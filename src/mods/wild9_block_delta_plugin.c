#include "cpu_state.h"
#include "mod_plugins.h"
#include "wild9_block_delta_data.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Serves rebuilt W9.CDD blocks while the stock disc stays mounted. The blocks
 * come from a W9BD v1 delta, specified in Wild9-Map-Exporter's
 * src/w9map/replace/delta.py: per block, ops that copy ranges of the stock
 * block, copy literal bytes from a shared pool, or write zeros.
 *
 * cdd_block_read 0x8001D04C stores the block's byte range from W9.IDX and
 * calls cd_file_read_by_name, which allocates end - start bytes on the heap
 * and starts the CD read. The caller then polls W9_READ_POLL_FUNC until it
 * returns nonzero: 0 while sectors are missing, the size once the read is
 * complete (0x8001C694, which also clears the flags), -1 with no read in
 * progress.
 *
 * The game code always runs; the plugin only adds to it:
 *  - read (declines): for a target block, end becomes start + the rebuilt
 *    size, so the game allocates and reads the stock block followed by the
 *    first sectors of the next one;
 *  - poll (wraps): on completion, the stock bytes are checked against their
 *    SHA-256 and the buffer is replaced with the rebuilt block. Nothing has
 *    read the buffer yet, because the chunk walk starts after the poll.
 * A block whose stock bytes do not match is left alone: the chunk walk stops at
 * EXIT and heap_shrink trims the larger buffer, so it loads as on the disc.
 *
 * Every decision is taken from guest RAM, so savestates and rewind taken in the
 * middle of a load stay correct (snapshots wait for the wrap to return). The
 * host keeps only the delta, which is game data and therefore compiled in from
 * the generated/ bundle; without it the game loads the stock blocks.
 */

#define PLUGIN_ID "wild9.block_delta"

#define W9_READ_BY_NAME_FUNC 0x8001C938u
#define W9_READ_POLL_FUNC 0x8001D1B4u

#define W9_CD_FLAGS 0x80077894u
#define W9_READ_START 0x800778F4u
#define W9_READ_END 0x80077B78u
#define W9_READ_SIZE 0x800777DCu
#define W9_READ_BUFFER 0x80077B80u
#define W9_READ_NAME 0x8007C278u

/* W9_CD_FLAGS bits. CD_FROM_CD is clear for reads from the PC file server. */
#define CD_ACTIVE 0x08u
#define CD_FROM_CD 0x10u

#define W9_CDD_NAME "\\W9.CDD;1"
#define W9_IDX_PATH "W9.IDX"
#define W9_CDD_PATH "W9.CDD"

#define GUEST_RAM_BYTES 0x200000u
#define SECTOR 2048u

#define W9BD_MAGIC "W9BD"
#define W9BD_VERSION 1u
#define W9BD_HEADER 128u
#define W9BD_ENTRY 96u
#define W9BD_OP 12u
#define OP_COPY 1u
#define OP_DATA 2u
#define OP_ZERO 3u

#define MAX_BLOCK_NUMBER 255u
#define COUNTER_NAME 48

typedef struct {
  uint32_t kind, src, length;
} Op;

typedef struct {
  uint32_t number, stock_offset, stock_size, new_size, read_size;
  uint32_t first_op, op_count;
  uint8_t stock_sha[32], new_sha[32];
} Block;

static int s_enabled;
static const uint8_t *s_pool;
static Block *s_blocks;
static uint32_t s_block_count;
static Op *s_ops;
static uint8_t *s_stock;
static uint8_t *s_new;
static uint8_t s_stock_idx_sha[32];
static uint32_t s_stock_cdd_size;

/* The counter registry keeps the name pointer, so per-block names live here
 * for the whole process; a slot's text depends only on its block number. */
static char s_resized_names[MAX_BLOCK_NUMBER + 1][COUNTER_NAME];
static char s_rebuilt_names[MAX_BLOCK_NUMBER + 1][COUNTER_NAME];

/* SHA-256 as specified in FIPS 180-4. */
typedef struct {
  uint32_t h[8];
  uint64_t bytes;
  uint8_t block[64];
  uint32_t used;
} Sha256;

static const uint32_t k_sha256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static uint32_t ror32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

static void sha256_block(Sha256 *s, const uint8_t *p) {
  uint32_t w[64], a, b, c, d, e, f, g, h;
  for (unsigned i = 0; i < 16; ++i)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
           (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (unsigned i = 16; i < 64; ++i) {
    const uint32_t s0 =
        ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 =
        ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
  e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
  for (unsigned i = 0; i < 64; ++i) {
    const uint32_t t1 = h + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) +
                        ((e & f) ^ (~e & g)) + k_sha256[i] + w[i];
    const uint32_t t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) +
                        ((a & b) ^ (a & c) ^ (b & c));
    h = g, g = f, f = e, e = d + t1;
    d = c, c = b, b = a, a = t1 + t2;
  }
  s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d;
  s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}

static void sha256(const uint8_t *data, size_t size, uint8_t out[32]) {
  static const uint32_t init[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                   0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                   0x1f83d9abu, 0x5be0cd19u};
  Sha256 s;
  memcpy(s.h, init, sizeof(init));
  s.bytes = size;
  for (; size >= 64; data += 64, size -= 64)
    sha256_block(&s, data);
  memset(s.block, 0, sizeof(s.block));
  memcpy(s.block, data, size);
  s.used = (uint32_t)size;
  s.block[s.used++] = 0x80u;
  if (s.used > 56) {
    sha256_block(&s, s.block);
    memset(s.block, 0, sizeof(s.block));
  }
  for (unsigned i = 0; i < 8; ++i)
    s.block[63 - i] = (uint8_t)((s.bytes * 8u) >> (8u * i));
  sha256_block(&s, s.block);
  for (unsigned i = 0; i < 8; ++i) {
    out[4 * i] = (uint8_t)(s.h[i] >> 24);
    out[4 * i + 1] = (uint8_t)(s.h[i] >> 16);
    out[4 * i + 2] = (uint8_t)(s.h[i] >> 8);
    out[4 * i + 3] = (uint8_t)s.h[i];
  }
}

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | p[1] << 8; }

static uint32_t le32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
         (uint32_t)p[3] << 24;
}

static int all_zero(const uint8_t *p, size_t n) {
  while (n--)
    if (*p++)
      return 0;
  return 1;
}

static void release(void) {
  s_enabled = 0;
  free(s_blocks);
  free(s_ops);
  free(s_stock);
  free(s_new);
  s_stock = s_new = NULL;
  s_pool = NULL;
  s_blocks = NULL;
  s_ops = NULL;
  s_block_count = 0;
}

/* Mirrors delta.parse: one fixed layout, reserved bytes zero, every op inside
 * its source, and the ops of a block writing exactly its new size. Every read
 * must also fit in guest RAM and end inside W9.CDD, because
 * cd_file_read_by_name refuses a range past the end of the file. */
static int parse_delta(const uint8_t *data, uint32_t size) {
  uint32_t count, op_count, ops_off, pool_off, pool_size, at, prev_number = 0;
  uint64_t prev_end = 0, max_read = 0;
  uint8_t digest[32];
  if (size < W9BD_HEADER || memcmp(data, W9BD_MAGIC, 4) != 0 ||
      le16(data + 4) != W9BD_VERSION || le16(data + 6) != W9BD_HEADER ||
      le32(data + 0x0C) != W9BD_ENTRY || le32(data + 0x10) != W9BD_HEADER ||
      le32(data + 0x2C) != 0 || !all_zero(data + 0x70, 16) ||
      le32(data + 0x28) != size)
    return 0;
  count = le32(data + 0x08);
  op_count = le32(data + 0x14);
  ops_off = le32(data + 0x18);
  pool_off = le32(data + 0x1C);
  pool_size = le32(data + 0x20);
  if (count == 0 || count > MAX_BLOCK_NUMBER ||
      (uint64_t)ops_off != W9BD_HEADER + (uint64_t)W9BD_ENTRY * count ||
      (uint64_t)pool_off != ops_off + (uint64_t)W9BD_OP * op_count ||
      (uint64_t)pool_off + pool_size != size)
    return 0;
  sha256(data + pool_off, pool_size, digest);
  if (memcmp(digest, data + 0x50, 32) != 0)
    return 0;
  s_stock_cdd_size = le32(data + 0x24);
  memcpy(s_stock_idx_sha, data + 0x30, 32);
  s_blocks = (Block *)calloc(count, sizeof(Block));
  s_ops = (Op *)calloc(op_count ? op_count : 1u, sizeof(Op));
  if (!s_blocks || !s_ops)
    return 0;
  at = ops_off;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t *e = data + W9BD_HEADER + W9BD_ENTRY * i;
    Block *b = &s_blocks[i];
    uint64_t written = 0;
    b->number = le32(e);
    b->stock_offset = le32(e + 4);
    b->stock_size = le32(e + 8);
    b->new_size = le32(e + 12);
    b->op_count = le32(e + 20);
    b->read_size = b->new_size > b->stock_size ? b->new_size : b->stock_size;
    memcpy(b->stock_sha, e + 32, 32);
    memcpy(b->new_sha, e + 64, 32);
    if (b->number <= prev_number || b->number > MAX_BLOCK_NUMBER ||
        !all_zero(e + 24, 8) || b->stock_offset % SECTOR ||
        b->stock_size % SECTOR || b->new_size % SECTOR || !b->stock_size ||
        !b->new_size || b->stock_offset < prev_end ||
        (uint64_t)b->stock_offset + b->stock_size > s_stock_cdd_size ||
        (uint64_t)b->stock_offset + b->read_size > s_stock_cdd_size ||
        b->read_size > GUEST_RAM_BYTES || le32(e + 16) != at ||
        (uint64_t)b->op_count > ((uint64_t)pool_off - at) / W9BD_OP)
      return 0;
    b->first_op = (at - ops_off) / W9BD_OP;
    for (uint32_t k = 0; k < b->op_count; ++k) {
      const uint8_t *o = data + at + W9BD_OP * k;
      Op *op = &s_ops[b->first_op + k];
      uint64_t limit;
      op->kind = le32(o);
      op->src = le32(o + 4);
      op->length = le32(o + 8);
      if (op->kind == OP_COPY)
        limit = b->stock_size;
      else if (op->kind == OP_DATA)
        limit = pool_size;
      else if (op->kind == OP_ZERO && op->src == 0)
        limit = op->length;
      else
        return 0;
      if (op->length == 0 || (uint64_t)op->src + op->length > limit)
        return 0;
      written += op->length;
    }
    if (written != b->new_size)
      return 0;
    at += W9BD_OP * b->op_count;
    prev_number = b->number;
    prev_end = (uint64_t)b->stock_offset + b->stock_size;
    if (b->read_size > max_read)
      max_read = b->read_size;
  }
  if (at != pool_off)
    return 0;
  s_pool = data + pool_off;
  s_block_count = count;
  s_stock = (uint8_t *)malloc((size_t)max_read);
  s_new = (uint8_t *)malloc((size_t)max_read);
  return s_stock && s_new;
}

/* The delta is only valid for the W9.IDX it was made from, and its entries
 * must match that index's extents. Returns the counter naming the mismatch,
 * or NULL. */
static const char *check_disc(void) {
  uint32_t idx_size = 0, cdd_lba = 0, cdd_size = 0, count;
  uint8_t digest[32], *idx;
  const char *why = NULL;
  if (!psx_mod_disc_file_extent(W9_CDD_PATH, &cdd_lba, &cdd_size))
    return PLUGIN_ID ".disabled_no_cdd";
  if (cdd_size != s_stock_cdd_size)
    return PLUGIN_ID ".disabled_cdd_size";
  if (!psx_mod_read_disc_file(W9_IDX_PATH, NULL, 0, &idx_size) ||
      idx_size < 8 || !(idx = (uint8_t *)malloc(idx_size)))
    return PLUGIN_ID ".disabled_no_idx";
  if (!psx_mod_read_disc_file(W9_IDX_PATH, idx, idx_size, &idx_size)) {
    free(idx);
    return PLUGIN_ID ".disabled_no_idx";
  }
  sha256(idx, idx_size, digest);
  count = le32(idx);
  if (memcmp(digest, s_stock_idx_sha, 32) != 0)
    why = PLUGIN_ID ".disabled_idx_hash";
  for (uint32_t i = 0; !why && i < s_block_count; ++i) {
    const Block *b = &s_blocks[i];
    /* The count takes word 0, so block N starts at the word at byte 4 * N. */
    const uint64_t at = 4ull * b->number;
    if (b->number > count || at + 8 > idx_size ||
        le32(idx + at) != b->stock_offset ||
        le32(idx + at + 4) - b->stock_offset != b->stock_size)
      why = PLUGIN_ID ".disabled_idx_extent";
  }
  free(idx);
  return why;
}

#ifdef WILD9_HAVE_BLOCK_DELTA
static const uint8_t *embedded_delta(uint32_t *size) {
  *size = wild9_block_delta_size;
  return wild9_block_delta;
}
#else
static const uint8_t *embedded_delta(uint32_t *size) {
  *size = 0;
  return NULL;
}
#endif

static void activate_with(const uint8_t *data, uint32_t size) {
  const char *why;
  release();
  if (!data || !size) {
    psx_mod_counter_add(PLUGIN_ID ".disabled_no_data", 1u);
    return;
  }
  if (!parse_delta(data, size)) {
    release();
    psx_mod_counter_add(PLUGIN_ID ".disabled_format", 1u);
    return;
  }
  why = check_disc();
  if (why) {
    release();
    psx_mod_counter_add(why, 1u);
    return;
  }
  s_enabled = 1;
  psx_mod_counter_add(PLUGIN_ID ".armed", 1u);
}

static void w9bd_activate(void) {
  uint32_t size;
  const uint8_t *data = embedded_delta(&size);
  activate_with(data, size);
}

static void w9bd_session_reset(void) { release(); }

static const Block *target_at(uint32_t start) {
  for (uint32_t i = 0; i < s_block_count; ++i)
    if (s_blocks[i].stock_offset == start)
      return &s_blocks[i];
  return NULL;
}

static int guest_name_is_cdd(uint32_t address) {
  static const char name[] = W9_CDD_NAME;
  for (uint32_t i = 0; i < sizeof(name); ++i)
    if (psx_mod_read_byte(address + i) != (uint8_t)name[i])
      return 0;
  return 1;
}

static const char *block_counter(char names[][COUNTER_NAME], const char *what,
                                 uint32_t number) {
  if (!names[number][0])
    (void)snprintf(names[number], COUNTER_NAME, PLUGIN_ID ".%s.b%03u", what,
                   (unsigned)number);
  return names[number];
}

static int buffer_ok(uint32_t address, uint32_t size) {
  const uint32_t phys = address & 0x1FFFFFFFu;
  return (address & 3u) == 0 && address < 0xC0000000u &&
         phys < GUEST_RAM_BYTES && size <= GUEST_RAM_BYTES - phys;
}

static void read_guest(uint32_t address, uint8_t *out, uint32_t size) {
  for (uint32_t i = 0; i < size; i += 4u) {
    const uint32_t w = psx_mod_read_word(address + i);
    out[i] = (uint8_t)w;
    out[i + 1] = (uint8_t)(w >> 8);
    out[i + 2] = (uint8_t)(w >> 16);
    out[i + 3] = (uint8_t)(w >> 24);
  }
}

static void rebuild(const Block *b, uint32_t buffer) {
  uint8_t digest[32];
  uint8_t *out = s_new;
  if (!buffer_ok(buffer, b->read_size)) {
    psx_mod_counter_add(PLUGIN_ID ".bad_buffer", 1u);
    return;
  }
  read_guest(buffer, s_stock, b->read_size);
  sha256(s_stock, b->stock_size, digest);
  if (memcmp(digest, b->stock_sha, 32) != 0) {
    /* Separates a buffer that already holds the rebuilt block from foreign
     * data. */
    sha256(s_stock, b->new_size, digest);
    psx_mod_counter_add(memcmp(digest, b->new_sha, 32) == 0
                            ? PLUGIN_ID ".already_rebuilt"
                            : PLUGIN_ID ".hash_miss",
                        1u);
    return;
  }
  for (uint32_t k = 0; k < b->op_count; ++k) {
    const Op *op = &s_ops[b->first_op + k];
    if (op->kind == OP_COPY)
      memcpy(out, s_stock + op->src, op->length);
    else if (op->kind == OP_DATA)
      memcpy(out, s_pool + op->src, op->length);
    else
      memset(out, 0, op->length);
    out += op->length;
  }
  sha256(s_new, b->new_size, digest);
  if (memcmp(digest, b->new_sha, 32) != 0) {
    psx_mod_counter_add(PLUGIN_ID ".rebuild_mismatch", 1u);
    return;
  }
  /* The stock bytes arrived by CD DMA, so the new ones take the same path
   * (lba -1: no CD sector log entry). */
  if (!psx_mod_dma_write_ram(buffer, s_new, b->new_size, -1)) {
    psx_mod_counter_add(PLUGIN_ID ".write_failed", 1u);
    return;
  }
  psx_mod_counter_add(PLUGIN_ID ".rebuilt", 1u);
  psx_mod_counter_add(block_counter(s_rebuilt_names, "rebuilt", b->number), 1u);
}

/* cd_file_read_by_name(name, buffer, capacity): a0 = name, a1 = 0 asks for a
 * heap buffer of end - start bytes. */
static int w9bd_read(struct CPUState *cpu) {
  const Block *b;
  if (!s_enabled || (psx_mod_read_word(W9_CD_FLAGS) & CD_ACTIVE) ||
      cpu->gpr[5] != 0)
    return 0;
  b = target_at(psx_mod_read_word(W9_READ_START));
  if (!b || psx_mod_read_word(W9_READ_END) != b->stock_offset + b->stock_size ||
      !guest_name_is_cdd(cpu->gpr[4]))
    return 0;
  psx_mod_counter_add(PLUGIN_ID ".target_reads", 1u);
  if (b->read_size != b->stock_size) {
    psx_mod_write_word(W9_READ_END, b->stock_offset + b->read_size);
    psx_mod_counter_add(PLUGIN_ID ".resized", 1u);
    psx_mod_counter_add(block_counter(s_resized_names, "resized", b->number),
                        1u);
  }
  return 0;
}

/* Wraps the poll only while a target read is in progress. The last sector's
 * interrupt can be taken inside the poll itself, so completion is only known
 * from its result. The buffer and range globals are read before the call,
 * because completion clears the flags. */
static int w9bd_poll(struct CPUState *cpu) {
  uint32_t buffer;
  const Block *b;
  if (!s_enabled || (psx_mod_read_word(W9_CD_FLAGS) &
                     (CD_ACTIVE | CD_FROM_CD)) != (CD_ACTIVE | CD_FROM_CD))
    return 0;
  b = target_at(psx_mod_read_word(W9_READ_START));
  if (!b || psx_mod_read_word(W9_READ_SIZE) != b->read_size ||
      !guest_name_is_cdd(W9_READ_NAME))
    return 0;
  buffer = psx_mod_read_word(W9_READ_BUFFER);
  func_override_call_original(cpu);
  if ((int32_t)cpu->gpr[2] > 0)
    rebuild(b, buffer);
  return 1;
}

PSX_MOD_CONSTRUCTOR(wild9_register_block_delta_plugin) {
  /* lw v0,0x430(gp); addiu sp,sp,-0x30 */
  static const uint32_t read_entry[2] = {0x8F820430u, 0x27BDFFD0u};
  /* lw v0,0x430(gp); addiu sp,sp,-0x18 */
  static const uint32_t poll_entry[2] = {0x8F820430u, 0x27BDFFE8u};

  (void)psx_mod_register_activation_plugin(PLUGIN_ID, w9bd_activate);
  (void)psx_mod_register_session_reset_plugin(PLUGIN_ID, w9bd_session_reset);
  (void)psx_mod_register_function_override(
      PLUGIN_ID ":read", W9_READ_BY_NAME_FUNC, w9bd_read, read_entry, 2, 0);
  (void)psx_mod_register_function_override(PLUGIN_ID ":poll", W9_READ_POLL_FUNC,
                                           w9bd_poll, poll_entry, 2,
                                           FO_CREDIT_SELF);
}
