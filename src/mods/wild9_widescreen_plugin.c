#include "cpu_state.h"
#include "func_override.h"
#include "mod_plugins.h"
#include "wild9_rig_hold.h"

#define PKG_WS "wild9.enhancement.widescreen"

#define W9_CLIP_BOUND_ADDR 0x80081264u

#define W9_SCREEN_W_ADDR 0x80081258u
#define W9_LAYER_TABLE_ADDR 0x8007C8C0u

/* The tiled layer routine also draws the title and loading images, so it
 * cannot be widened unconditionally like the other layer types. */
#define W9_TILED_LAYER_FUNC 0x80013774u
#define W9_TILED_LAYER_ENTRY_WORD 0x27BDFFC8u
#define W9_STATIC_SCREEN_RA_A 0x800154BCu
#define W9_STATIC_SCREEN_RA_B 0x80015698u

#define W9_TILE_COUNT_A_ADDR 0x80013848u
#define W9_TILE_COUNT_A_WORD 0x24750001u
#define W9_NARROW_BRANCH_ADDR 0x8001385Cu
#define W9_NARROW_BRANCH_WORD 0x10400003u
#define W9_NARROW_BRANCH_SKIP 0x10000003u
#define W9_TILE_INDEX_ADDR 0x80013A24u
#define W9_TILE_INDEX_WORD 0x24590001u
#define W9_GRID_START_A_ADDR 0x80013B58u
#define W9_GRID_START_A_WORD 0x2522FFE0u
#define W9_GRID_START_B_ADDR 0x80013B98u
#define W9_GRID_START_B_WORD 0x2522FFE0u

#define W9_TILE_COUNT_B_ADDR 0x800149ECu
#define W9_TILE_COUNT_B_WORD 0x24730001u

#define W9_TEXT_FLUSH_FUNC 0x80025CE8u
#define W9_OT_ADDR 0x800779A4u
#define W9_OT_HEAD_OFFSET 0xFFCu
#define W9_SCREEN_H_ADDR 0x8008125Au

/* Mirrors the runtime's nw_backdrop shape test (gpu.c). */
#define W9_BACKDROP_EDGE 24
#define W9_BACKDROP_MIN_H 64
/* A real full-frame backdrop reaches the screen edges; a panel is inset. */
#define W9_PANEL_INSET 4
#define W9_OT_WALK_MAX 32768u

#define W9_IRIS_DRAW_FUNC 0x8001F2D0u
#define W9_IRIS_SPRITE_ADDR 0x8007CA18u
#define W9_BUFFER_INDEX_ADDR 0x80077560u
#define W9_IRIS_WINDOW_ADDR 0x8007B1C0u
#define W9_IRIS_WINDOW_STRIDE 0x28u
#define W9_IRIS_MASKS_BUF0 0x8007B270u
#define W9_IRIS_MASKS_BUF1 0x8007B210u
#define W9_F4_BYTES 0x18u

#define W9_PULSE_DRAW_FUNC 0x80011B2Cu
#define W9_PULSE_PRIMS_BUF0 0x80077C10u
#define W9_PULSE_PRIMS_BUF1 0x80077D50u
#define W9_PULSE_BLEND_ADDR 0x80077A74u
#define W9_PULSE_COLUMNS_PER_QUAD 192
#define W9_PULSE_MAX_QUADS 8
#define W9_PULSE_TRAIL 4
#define W9_PULSE_TRAIL_STEP 2

#define W9_FT4_BYTES 0x28u
/* A full screen is at most 10 x 9 tiles, and a tile at most 4 quads. */
#define W9_ARENA_BYTES 0x4000u

static uint32_t s_arena[2];
static uint32_t s_arena_ot;
static uint32_t s_arena_buffer;
static uint32_t s_arena_used;
static uint32_t s_clip_base;
static uint32_t s_clip_applied;
static uint32_t s_tile_count_b;

static uint32_t w9_tile_cols(int32_t margin) {
  if (margin <= 0)
    return 1;

  return 1u + 2u * (uint32_t)((margin + 31) / 32);
}

static uint32_t w9_left_tiles(int32_t margin) {
  if (margin <= 0)
    return 0;

  return (uint32_t)((margin + 30) / 32);
}

static void w9_patch_clip(int32_t margin) {
  uint32_t word = psx_mod_read_word(W9_CLIP_BOUND_ADDR);

  if (word != s_clip_applied)
    s_clip_base = word;

  if (s_clip_base == 0)
    return;

  uint32_t max_y = s_clip_base >> 16;
  uint32_t max_x = s_clip_base & 0xFFFFu;

  if (margin > 0 && max_x <= 0xFFFFu - (uint32_t)margin)
    max_x += (uint32_t)margin;

  uint32_t want = (max_y << 16) | max_x;

  if (word != want)
    psx_mod_write_word(W9_CLIP_BOUND_ADDR, want);

  s_clip_applied = want;
}

static void w9_patch_imm16(uint32_t addr, uint32_t vanilla, uint32_t *applied,
                           uint32_t imm) {
  uint32_t word = psx_mod_read_word(addr);

  if (word != vanilla && word != *applied)
    return;

  uint32_t want = (vanilla & 0xFFFF0000u) | (imm & 0xFFFFu);

  if (word != want)
    psx_mod_write_code_word(addr, want);

  *applied = want;
}

/* Compare only opcode and target register: the immediate and the branch
 * source register are the parts this plugin rewrites. */
static void w9_set_code(uint32_t addr, uint32_t vanilla, uint32_t want) {
  uint32_t word = psx_mod_read_word(addr);

  if ((word & 0xFC1F0000u) != (vanilla & 0xFC1F0000u))
    return;

  if (word != want)
    psx_mod_write_code_word(addr, want);
}

enum { W9_LAYER_VANILLA = 0, W9_LAYER_FIT = 1, W9_LAYER_WIDE = 2 };

static void w9_tiled_layer_code(int mode, int32_t margin) {
  uint32_t cols = 1u, index = 1u, grid = 0xFFE0u;
  uint32_t branch = W9_NARROW_BRANCH_WORD;

  if (mode == W9_LAYER_FIT) {
    /* Stock code leaves a wrapped column at X -32, hidden at 4:3 but visible
     * in the left band, so start at X 0 with exactly one screen of tiles. */
    cols = 0u;
    index = 0u;
    grid = 0u;
  } else if (mode == W9_LAYER_WIDE) {
    uint32_t left = w9_left_tiles(margin);

    cols = w9_tile_cols(margin);
    /* Without moving the tile index by the same amount as the screen X, the
     * whole layer would shift left instead of extending into the band. */
    index = 1u + left;
    grid = (uint32_t)(-32 - 32 * (int32_t)left) & 0xFFFFu;
    /* The extra columns can exceed the layer width; the stock no-wrap clamp
     * would then draw only the layer's own columns and leave a gap. */
    branch = W9_NARROW_BRANCH_SKIP;
  }

  w9_set_code(W9_TILE_COUNT_A_ADDR, W9_TILE_COUNT_A_WORD,
              (W9_TILE_COUNT_A_WORD & 0xFFFF0000u) | cols);
  w9_set_code(W9_NARROW_BRANCH_ADDR, W9_NARROW_BRANCH_WORD, branch);
  w9_set_code(W9_TILE_INDEX_ADDR, W9_TILE_INDEX_WORD,
              (W9_TILE_INDEX_WORD & 0xFFFF0000u) | index);
  w9_set_code(W9_GRID_START_A_ADDR, W9_GRID_START_A_WORD,
              (W9_GRID_START_A_WORD & 0xFFFF0000u) | grid);
  w9_set_code(W9_GRID_START_B_ADDR, W9_GRID_START_B_WORD,
              (W9_GRID_START_B_WORD & 0xFFFF0000u) | grid);
}

static int w9_static_screen_call(uint32_t ra) {
  ra &= 0x1FFFFFFFu;
  return ra == (W9_STATIC_SCREEN_RA_A & 0x1FFFFFFFu) ||
         ra == (W9_STATIC_SCREEN_RA_B & 0x1FFFFFFFu);
}

static int32_t w9_stretch_x(int32_t x, int32_t screen_w, int32_t margin) {
  int32_t d = x - screen_w / 2;
  int32_t n = d * (screen_w + 2 * margin);

  return screen_w / 2 +
         (n + (n >= 0 ? screen_w / 2 : -screen_w / 2)) / screen_w;
}

static uint32_t w9_xy(int32_t x, int32_t y) {
  return ((uint32_t)(y & 0xFFFF) << 16) | (uint32_t)(x & 0xFFFF);
}

static uint32_t w9_arena_take(uint32_t bytes) {
  uint32_t ot = psx_mod_read_word(W9_OT_ADDR);
  uint32_t buffer = psx_mod_read_byte(W9_BUFFER_INDEX_ADDR) & 1u;

  if (!s_arena[buffer])
    return 0;
  if (ot != s_arena_ot || buffer != s_arena_buffer) {
    s_arena_ot = ot;
    s_arena_buffer = buffer;
    s_arena_used = 0;
  }
  if (s_arena_used + bytes > W9_ARENA_BYTES)
    return 0;

  uint32_t addr = s_arena[buffer] + s_arena_used;

  s_arena_used += bytes;
  return addr;
}

/* An 8-bit UV cannot end at 256, so a span reaching texel 255 gives that
 * texel its own quad with a constant coordinate. */
static int w9_span_count(int32_t t0, int32_t size, int32_t pos, int32_t *edge,
                         int32_t *tex) {
  edge[0] = pos;
  tex[0] = t0;
  if (t0 + size <= 0xFF) {
    edge[1] = pos + size;
    tex[1] = t0 + size;
    return 1;
  }
  edge[1] = pos + (0xFF - t0);
  tex[1] = 0xFF;
  edge[2] = pos + size;
  tex[2] = 0xFF;
  return 2;
}

static uint32_t w9_stretch_tile(uint32_t sprite, uint32_t next, uint32_t tpage,
                                int32_t screen_w, int32_t margin,
                                uint32_t *tail) {
  uint32_t cmd = psx_mod_read_word(sprite + 4u);
  uint32_t pos = psx_mod_read_word(sprite + 8u);
  uint32_t uv = psx_mod_read_word(sprite + 12u);
  uint32_t size = psx_mod_read_word(sprite + 16u);
  int32_t xe[3], ue[3], ye[3], ve[3];
  int nx = w9_span_count((int32_t)(uv & 0xFFu), (int32_t)(size & 0xFFFFu),
                         (int16_t)(pos & 0xFFFFu), xe, ue);
  int ny = w9_span_count((int32_t)((uv >> 8) & 0xFFu), (int32_t)(size >> 16),
                         (int16_t)(pos >> 16), ye, ve);
  uint32_t head = next;
  uint32_t q = w9_arena_take((uint32_t)(nx * ny) * W9_FT4_BYTES);

  if (!q)
    return 0;

  uint32_t color = (cmd & 0x00FFFFFFu) | ((0x2Cu | ((cmd >> 24) & 3u)) << 24);
  uint32_t clut = uv & 0xFFFF0000u;

  for (int j = ny - 1; j >= 0; --j) {
    for (int i = nx - 1; i >= 0; --i, q += W9_FT4_BYTES) {
      int32_t x0 = w9_stretch_x(xe[i], screen_w, margin);
      int32_t x1 = w9_stretch_x(xe[i + 1], screen_w, margin);
      uint32_t u0 = (uint32_t)ue[i], u1 = (uint32_t)ue[i + 1];
      uint32_t v0 = (uint32_t)ve[j] << 8, v1 = (uint32_t)ve[j + 1] << 8;

      psx_mod_write_word(q, 0x09000000u | (head & 0xFFFFFFu));
      psx_mod_write_word(q + 4u, color);
      psx_mod_write_word(q + 8u, w9_xy(x0, ye[j]));
      psx_mod_write_word(q + 12u, clut | v0 | u0);
      psx_mod_write_word(q + 16u, w9_xy(x1, ye[j]));
      psx_mod_write_word(q + 20u, (tpage << 16) | v0 | u1);
      psx_mod_write_word(q + 24u, w9_xy(x0, ye[j + 1]));
      psx_mod_write_word(q + 28u, v1 | u0);
      psx_mod_write_word(q + 32u, w9_xy(x1, ye[j + 1]));
      psx_mod_write_word(q + 36u, v1 | u1);
      if (head == next)
        *tail = q;
      head = q;
    }
  }
  return head;
}

/* Title and loading images were composed for 4:3. The stock routine prepends
 * one E1 + sprite pair per tile to the back OT slot, so the run to rebuild
 * ends at the slot's previous head. */
static void w9_stretch_static_screen(uint32_t slot, uint32_t old_head) {
  int32_t margin = psx_mod_widescreen_view_x_margin();
  int32_t screen_w = (int16_t)psx_mod_read_half(W9_SCREEN_W_ADDR);

  if (margin <= 0 || screen_w <= 0)
    return;

  uint32_t prev = slot, tpage = 0, tiles = 0;
  uint32_t packet = 0x80000000u | (psx_mod_read_word(slot) & 0xFFFFFFu);

  for (uint32_t n = 0; n < W9_OT_WALK_MAX; ++n) {
    if ((packet & 0xFFFFFFu) == (old_head & 0xFFFFFFu) ||
        (packet & 0xFFFFFFu) == 0xFFFFFFu)
      break;

    uint32_t tag = psx_mod_read_word(packet);
    uint32_t next = 0x80000000u | (tag & 0xFFFFFFu);
    uint32_t op = psx_mod_read_word(packet + 4u) >> 24;

    if ((tag >> 24) == 1u && op == 0xE1u) {
      tpage = psx_mod_read_word(packet + 4u) & 0x9FFu;
    } else if ((tag >> 24) == 4u && (op & 0xFCu) == 0x64u) {
      uint32_t tail = 0;
      uint32_t quads =
          w9_stretch_tile(packet, next, tpage, screen_w, margin, &tail);

      if (!quads) {
        psx_mod_counter_add("wild9.widescreen.static_stretch_full", 1);
        break;
      }
      psx_mod_write_word(prev, (psx_mod_read_word(prev) & 0xFF000000u) |
                                   (quads & 0xFFFFFFu));
      tiles++;
      prev = tail;
      packet = next;
      continue;
    }
    prev = packet;
    packet = next;
  }

  if (tiles)
    psx_mod_counter_add("wild9.widescreen.static_stretch_tiles", tiles);
}

/* Decided per call rather than per frame because a frame can draw layers
 * that need different treatment. Gameplay layers wrap and can fill the
 * bands; title and loading images are stretched after the stock draw. */
static int w9_tiled_layer_prehook(struct CPUState *cpu) {
  int32_t margin = psx_mod_widescreen_x_margin();
  int mode = W9_LAYER_VANILLA;

  if (margin > 0) {
    uint32_t slot = cpu->gpr[4];
    uint32_t id = psx_mod_read_word(slot);
    uint32_t header =
        id < 0x100u ? psx_mod_read_word(W9_LAYER_TABLE_ADDR + id * 8u) : 0u;

    if (header != 0) {
      int32_t layer_cols = (int32_t)psx_mod_read_half(header + 0x10u);
      int32_t screen_w = (int16_t)psx_mod_read_half(W9_SCREEN_W_ADDR);
      int32_t vanilla_cols = ((screen_w + 0x1F) >> 5) + 1;
      uint32_t scroll_x = psx_mod_read_word(slot + 0x14u);

      if (w9_static_screen_call(cpu->gpr[31])) {
        if (layer_cols * 32 == screen_w && (scroll_x & 0x1Fu) == 0)
          mode = W9_LAYER_FIT;
      } else if (layer_cols + 1 >= vanilla_cols) {
        mode = W9_LAYER_WIDE;
      }
    }
  }

  psx_mod_counter_add(mode == W9_LAYER_WIDE  ? "wild9.widescreen.layer_wide"
                      : mode == W9_LAYER_FIT ? "wild9.widescreen.layer_fit"
                                             : "wild9.widescreen.layer_stock",
                      1);
  w9_tiled_layer_code(mode, margin);

  uint32_t ot = psx_mod_read_word(W9_OT_ADDR);

  if (mode != W9_LAYER_FIT || !ot)
    return 0;

  uint32_t slot = ot + W9_OT_HEAD_OFFSET;
  uint32_t old_head = psx_mod_read_word(slot);

  func_override_call_original(cpu);
  w9_stretch_static_screen(slot, old_head);
  return 1;
}

static int w9_quad_vertex_words(uint32_t op, uint32_t idx[4]) {
  uint32_t stride, count;

  if (op >= 0x28u && op <= 0x2Bu) {
    stride = 1u;
    count = 5u;
  } else if (op >= 0x2Cu && op <= 0x2Fu) {
    stride = 2u;
    count = 9u;
  } else if (op >= 0x38u && op <= 0x3Bu) {
    stride = 2u;
    count = 8u;
  } else if (op >= 0x3Cu && op <= 0x3Fu) {
    stride = 3u;
    count = 12u;
  } else {
    return 0;
  }

  for (uint32_t i = 0; i < 4u; ++i)
    idx[i] = 1u + i * stride;
  return (int)count;
}

/* Japanese dialogue boxes are wide enough for the runtime's nw_backdrop test
 * to mistake them for a full-frame backdrop and stretch them to 16:9. */
static int w9_is_inset_panel(uint32_t cmd, uint32_t words, int32_t screen_w) {
  uint32_t idx[4];
  int32_t vx[4], vy[4];
  int need = w9_quad_vertex_words(psx_mod_read_word(cmd) >> 24, idx);

  if (!need || (uint32_t)need > words)
    return 0;

  int32_t minx = 0x7FFF, maxx = -0x8000, miny = 0x7FFF, maxy = -0x8000;

  for (int i = 0; i < 4; ++i) {
    uint32_t xy = psx_mod_read_word(cmd + idx[i] * 4u);

    vx[i] = (int16_t)(xy & 0xFFFFu);
    vy[i] = (int16_t)(xy >> 16);
    minx = vx[i] < minx ? vx[i] : minx;
    maxx = vx[i] > maxx ? vx[i] : maxx;
    miny = vy[i] < miny ? vy[i] : miny;
    maxy = vy[i] > maxy ? vy[i] : maxy;
  }

  if (minx > W9_BACKDROP_EDGE || maxx < screen_w - W9_BACKDROP_EDGE ||
      maxy - miny < W9_BACKDROP_MIN_H)
    return 0;
  if (minx < W9_PANEL_INSET || maxx > screen_w - W9_PANEL_INSET)
    return 0;

  for (int i = 0; i < 4; ++i) {
    int xe =
        vx[i] - minx <= W9_BACKDROP_EDGE || maxx - vx[i] <= W9_BACKDROP_EDGE;
    int ye =
        vy[i] - miny <= W9_BACKDROP_EDGE || maxy - vy[i] <= W9_BACKDROP_EDGE;

    if (!xe || !ye)
      return 0;
  }
  return 1;
}

/* Runs at the text flush because the ordering table is complete by then.
 * A centred HUD anchor exempts the panel from the backdrop stretch. */
static void wild9_widescreen_panels(CPUState *cpu, uint32_t address) {
  (void)cpu;
  (void)address;

  if (psx_mod_widescreen_view_x_margin() <= 0)
    return;

  int32_t screen_w = (int16_t)psx_mod_read_half(W9_SCREEN_W_ADDR);
  int32_t screen_h = (int16_t)psx_mod_read_half(W9_SCREEN_H_ADDR);
  uint32_t ot = psx_mod_read_word(W9_OT_ADDR);

  if (screen_w <= 2 * W9_BACKDROP_EDGE || screen_h < W9_BACKDROP_MIN_H || !ot)
    return;

  uint32_t packet = ot + W9_OT_HEAD_OFFSET;
  uint32_t tagged = 0;

  for (uint32_t n = 0; n < W9_OT_WALK_MAX; ++n) {
    uint32_t tag = psx_mod_read_word(packet);
    uint32_t words = tag >> 24;

    if (words) {
      uint32_t cmd = packet + 4u;

      /* The runtime anchors compound E1 packets by their E1 word. */
      if ((psx_mod_read_word(cmd) >> 24) == 0xE1u && words > 1u) {
        if (w9_is_inset_panel(cmd + 4u, words - 1u, screen_w)) {
          psx_mod_anchor_hud_primitive(packet + 4u, 0);
          tagged++;
        }
      } else if (w9_is_inset_panel(cmd, words, screen_w)) {
        psx_mod_anchor_hud_primitive(packet, 0);
        tagged++;
      }
    }

    if ((tag & 0xFFFFFFu) == 0xFFFFFFu)
      break;
    packet = 0x80000000u | (tag & 0xFFFFFFu);
  }

  if (tagged)
    psx_mod_counter_add("wild9.widescreen.panel_unstretched", tagged);
}

static uint32_t w9_iris_mask(uint32_t quad, uint32_t ot, int32_t x0, int32_t y0,
                             int32_t x1, int32_t y1) {
  psx_mod_write_word(quad + 4u, 0x28000000u);
  psx_mod_write_word(quad + 8u, w9_xy(x0, y0));
  psx_mod_write_word(quad + 12u, w9_xy(x1, y0));
  psx_mod_write_word(quad + 16u, w9_xy(x0, y1));
  psx_mod_write_word(quad + 20u, w9_xy(x1, y1));
  psx_mod_write_word(quad, psx_mod_read_word(ot) | 0x05000000u);
  psx_mod_write_word(ot, quad & 0xFFFFFFu);
  return quad + W9_F4_BYTES;
}

/* The stock black masks stop at the 4:3 edges, so the bands kept showing the
 * scene while the iris closed. The side masks are rebuilt to reach the band
 * edges and are tested against them, since the window can end inside a band.
 * There are still at most four, so the stock buffer always has room. */
static int w9_iris_draw_wrap(CPUState *cpu) {
  func_override_call_original(cpu);

  int32_t margin = psx_mod_widescreen_x_margin();

  if (margin <= 0 || !psx_mod_read_word(W9_IRIS_SPRITE_ADDR))
    return 1;

  uint32_t buffer = psx_mod_read_byte(W9_BUFFER_INDEX_ADDR) ? 1u : 0u;
  uint32_t window = W9_IRIS_WINDOW_ADDR + buffer * W9_IRIS_WINDOW_STRIDE;
  uint32_t quad = buffer ? W9_IRIS_MASKS_BUF1 : W9_IRIS_MASKS_BUF0;
  uint32_t ot = psx_mod_read_word(W9_OT_ADDR);
  int32_t screen_w = (int16_t)psx_mod_read_half(W9_SCREEN_W_ADDR);
  int32_t screen_h = (int16_t)psx_mod_read_half(W9_SCREEN_H_ADDR);
  int32_t left = (int16_t)psx_mod_read_half(window + 8u);
  int32_t top = (int16_t)psx_mod_read_half(window + 10u);
  int32_t right = (int16_t)psx_mod_read_half(window + 16u);
  int32_t bottom = (int16_t)psx_mod_read_half(window + 26u);

  if (!ot)
    return 1;

  /* Unlink the stock masks: the window was linked just before them. */
  psx_mod_write_word(ot, window & 0xFFFFFFu);

  if (left > -margin)
    quad = w9_iris_mask(quad, ot, -margin, 0, left + 1, screen_h);
  if (right < screen_w + margin)
    quad = w9_iris_mask(quad, ot, right, 0, screen_w + margin, screen_h);
  if (top > 0)
    quad = w9_iris_mask(quad, ot, left, 0, right, top + 1);
  if (bottom < screen_h)
    (void)w9_iris_mask(quad, ot, left, bottom, right, screen_h);

  psx_mod_counter_add("wild9.widescreen.iris_masks", 1);
  return 1;
}

static void w9_link_ft4(uint32_t q, uint32_t slot, uint32_t color,
                        const int32_t x[2], const int32_t y[2], uint32_t u,
                        const uint32_t v[2], uint32_t clut, uint32_t tpage) {
  psx_mod_write_word(q, 0x09000000u | (psx_mod_read_word(slot) & 0xFFFFFFu));
  psx_mod_write_word(q + 4u, color);
  psx_mod_write_word(q + 8u, w9_xy(x[0], y[0]));
  psx_mod_write_word(q + 12u, clut | v[0] | u);
  psx_mod_write_word(q + 16u, w9_xy(x[1], y[0]));
  psx_mod_write_word(q + 20u, tpage | v[0] | u);
  psx_mod_write_word(q + 24u, w9_xy(x[0], y[1]));
  psx_mod_write_word(q + 28u, v[1] | u);
  psx_mod_write_word(q + 32u, w9_xy(x[1], y[1]));
  psx_mod_write_word(q + 36u, v[1] | u);
  psx_mod_write_word(slot,
                     (psx_mod_read_word(slot) & 0xFF000000u) | (q & 0xFFFFFFu));
}

/* The band texels exist only in the host's wide surface, so each band row
 * repeats the stock quad's edge columns. Mirroring them duplicated objects;
 * with a linear blend mode, W9_PULSE_TRAIL passes at a fraction of the tint
 * add up to the average of that many columns instead. */
static void w9_pulse_band(uint32_t stock, int right, int32_t margin,
                          uint32_t slot, int32_t blend) {
  uint32_t xy_l = psx_mod_read_word(stock + 8u);
  uint32_t xy_r = psx_mod_read_word(stock + 16u);
  uint32_t uv_l = psx_mod_read_word(stock + 12u);
  uint32_t uv_r = psx_mod_read_word(stock + 20u);
  int32_t x_l = (int16_t)(xy_l & 0xFFFFu), x_r = (int16_t)(xy_r & 0xFFFFu);
  int32_t u_l = (int32_t)(uv_l & 0xFFu), u_r = (int32_t)(uv_r & 0xFFu);
  int32_t top = (int16_t)(xy_l >> 16);
  int32_t bottom = (int16_t)(psx_mod_read_word(stock + 24u) >> 16);
  uint32_t v_top = uv_l & 0xFF00u;
  uint32_t v_bottom = psx_mod_read_word(stock + 28u) & 0xFF00u;

  if (u_r - u_l <= W9_PULSE_TRAIL * W9_PULSE_TRAIL_STEP || x_r <= x_l)
    return;

  int32_t width = (margin * (x_r - x_l) + (u_r - u_l) / 2) / (u_r - u_l);
  int32_t edge = right ? x_r : x_l;
  const int32_t x[2] = {right ? edge : edge - width,
                        right ? edge + width : edge};
  const int32_t y[2] = {top, bottom};
  const uint32_t v[2] = {v_top, v_bottom};
  /* Blend 0 halves the background on every pass, so it cannot be split. */
  int passes = blend == 1 || blend == 2 || blend == 3 ? W9_PULSE_TRAIL : 1;
  uint32_t color = psx_mod_read_word(stock + 4u);
  uint32_t q = w9_arena_take((uint32_t)passes * W9_FT4_BYTES);

  if (!q || width <= 0)
    return;

  if (passes > 1) {
    uint32_t tint = 0;

    for (uint32_t shift = 0; shift < 24u; shift += 8u)
      tint |= (((color >> shift) & 0xFFu) / (uint32_t)passes) << shift;
    color = (color & 0xFF000000u) | tint;
  }

  for (int i = 0; i < passes; ++i, q += W9_FT4_BYTES) {
    int32_t step = i * W9_PULSE_TRAIL_STEP;
    uint32_t u = (uint32_t)(right ? u_r - 1 - step : u_l + step);

    w9_link_ft4(q, slot, color, x, y, u, v, uv_l & 0xFFFF0000u,
                uv_r & 0xFFFF0000u);
  }
}

/* The pulse redraws the other framebuffer scaled about the centre, but only
 * its 4:3 part exists in VRAM, so the bands showed the live scene. Stretching
 * the stock quads misplaced the ghost, so they stay and each outer edge gets
 * a band instead. */
static int w9_pulse_draw_wrap(CPUState *cpu) {
  func_override_call_original(cpu);

  int32_t margin = psx_mod_widescreen_view_x_margin();
  int32_t screen_w = (int16_t)psx_mod_read_half(W9_SCREEN_W_ADDR);
  uint32_t ot = psx_mod_read_word(W9_OT_ADDR);

  if (margin <= 0 || screen_w <= 0 || !ot)
    return 1;

  uint32_t stock = (psx_mod_read_byte(W9_BUFFER_INDEX_ADDR) & 1u)
                       ? W9_PULSE_PRIMS_BUF1
                       : W9_PULSE_PRIMS_BUF0;
  int count =
      (screen_w + W9_PULSE_COLUMNS_PER_QUAD - 1) / W9_PULSE_COLUMNS_PER_QUAD;
  int32_t blend = (int32_t)psx_mod_read_word(W9_PULSE_BLEND_ADDR);
  /* Same slot as the stock quads: back when opaque (-1), front otherwise. */
  uint32_t slot = blend == -1 ? ot + W9_OT_HEAD_OFFSET : ot;

  if (count > W9_PULSE_MAX_QUADS)
    count = W9_PULSE_MAX_QUADS;

  w9_pulse_band(stock, 0, margin, slot, blend);
  w9_pulse_band(stock + (uint32_t)(count - 1) * W9_FT4_BYTES, 1, margin, slot,
                blend);
  psx_mod_counter_add("wild9.widescreen.pulse_bands", 1);
  return 1;
}

static void wild9_widescreen_vblank(void) {
  if (!psx_mod_game_started())
    return;

  int32_t margin = psx_mod_widescreen_x_margin();

  w9_patch_clip(margin);

  uint32_t tile_imm = margin > 0 ? w9_tile_cols(margin) : 1u;
  w9_patch_imm16(W9_TILE_COUNT_B_ADDR, W9_TILE_COUNT_B_WORD, &s_tile_count_b,
                 tile_imm);
}

static void wild9_widescreen_activate(void) {
  psx_mod_set_fixed_display_aspect(16, 9);
  wild9_rigrange_set_widescreen(1);
  if (!s_arena[0]) {
    s_arena[0] = psx_mod_alloc_gpu_dma_memory(W9_ARENA_BYTES, 4u);
    s_arena[1] = psx_mod_alloc_gpu_dma_memory(W9_ARENA_BYTES, 4u);
  }
  if (!s_arena[0] || !s_arena[1])
    s_arena[0] = s_arena[1] = 0;
  s_arena_ot = 0;
}

PSX_MOD_CONSTRUCTOR(wild9_register_widescreen_plugin) {
  static const uint32_t tiled_layer_entry[1] = {W9_TILED_LAYER_ENTRY_WORD};
  static const uint32_t iris_draw_entry[2] = {0x3C028008u, 0x8C48CA18u};
  static const uint32_t pulse_draw_entry[2] = {0x27BDFFB8u, 0xAFBF0044u};

  (void)psx_mod_register_activation_plugin("wild9.widescreen",
                                           wild9_widescreen_activate);
  (void)psx_mod_register_vblank_plugin("wild9.widescreen",
                                       wild9_widescreen_vblank);
  (void)psx_mod_register_function_entry_plugin(
      "wild9.widescreen", W9_TEXT_FLUSH_FUNC, wild9_widescreen_panels);
  (void)psx_mod_register_function_override(
      "wild9.widescreen:tiled_layer", W9_TILED_LAYER_FUNC,
      w9_tiled_layer_prehook, tiled_layer_entry, 1, FO_CREDIT_SELF);
  (void)psx_mod_register_function_override("wild9.widescreen:iris",
                                           W9_IRIS_DRAW_FUNC, w9_iris_draw_wrap,
                                           iris_draw_entry, 2, FO_CREDIT_SELF);
  (void)psx_mod_register_function_override(
      "wild9.widescreen:pulse", W9_PULSE_DRAW_FUNC, w9_pulse_draw_wrap,
      pulse_draw_entry, 2, FO_CREDIT_SELF);
}
