// Planes and pointers. What a driver writes to their registers is nothing
// yet: it's taken at the pipe's next vblank, and only if the write that arms
// it (PLANE_SURF, CURBASE) came after. What's on the screen from then on is
// looked at once: whether its memory is there, whether it has a part of the
// display's buffer, and enough of it to outlast memory's sleep.
#include "display.h"
#include <stdio.h>
#include <string.h>

static u32 word_at(const struct pipe *p, int layer, int word) {
  return 0x70080 + (u32)p->i * 0x1000 + (u32)layer * 0x100 + (u32)word * 4;
}
const char *layer_name(const struct pipe *p, int layer) {
  static char s[4][24];
  static int n;
  char *to = s[n++ % 4];
  if (layer == 0) snprintf(to, sizeof s[0], "the pointer of pipe %c", p->name);
  else snprintf(to, sizeof s[0], "plane %d of pipe %c", layer, p->name);
  return to;
}

// ---------------------------------------------------- what the registers say

u32 format_bytes(u32 control) {
  // (skl_universal_plane_regs.h: PLANE_CTL_FORMAT_...; bits 27:23 since Ice Lake.)
  switch (FIELD(control, 27, 23)) {
  case 0: return 2;                    // YUYV and its orders
  case 2: return 1;                    // NV12, the plane this is of
  case 1: case 3: case 5: return 4;    // Y210, Y212, Y216
  case 4: case 7: case 8: case 16: return 4; // XRGB2101010, Y410, XRGB8888, XYUV
  case 6: case 10: case 14: return 2;  // P010, P012, P016
  case 9: case 11: case 12: return 8;  // Y412, Y416, XRGB16161616F
  case 24: return 1;                   // indexed
  case 28: return 2;                   // RGB565
  default: return 0;
  }
}
u32 pointer_size(u32 control) {
  switch (control & 0x27) {
  case 0x27: return 64;
  case 0x22: return 128;
  case 0x23: return 256;
  default: return 0;
  }
}
static u32 tile_rows(u32 control) {
  switch (FIELD(control, 12, 10)) {
  case 1: return 8;
  case 4: case 5: return 32;
  default: return 1;
  }
}
/** As PLANE_STRIDE says. */
static u32 stride_asked(const struct layer *l, int layer) {
  if (layer == 0) return pointer_size(l->live[CTL]) * 4;
  // In 64 bytes, or tiles (512 bytes wide X's, 128 the others).
  static const u32 unit[] = {64, 512, 0, 0, 128, 128, 0, 0};
  return (l->live[STRIDE] & 0xfff) * unit[FIELD(l->live[CTL], 12, 10)];
}
bool layer_by_table(const struct layer *l, int layer) { return layer != 0 && FIELD(l->live[CTL], 12, 10) != 0 && !(l->live[PLANE_MORE] & BIT(19)); }
/** In a table a row has a power of two of tiles, 8 at least, whatever PLANE_STRIDE says (intel_fb.c, plane_view_dst_stride_tiles). */
u32 layer_stride(const struct layer *l, int layer) {
  const u32 stride = stride_asked(l, layer), tile = FIELD(l->live[CTL], 12, 10) == 1 ? 512 : 128;
  if (!layer_by_table(l, layer) || stride == 0) return stride;
  u32 tiles = 8;
  while (tiles < stride / tile) tiles *= 2;
  return tiles * tile;
}
u32 layer_surface(const struct layer *l, int layer) { return l->live[layer == 0 ? CURBASE : SURF] & ~(PAGE - 1); }
u64 layer_bytes(const struct layer *l, int layer) {
  const u64 stride = layer_stride(l, layer);
  if (layer == 0) return stride * stride / 4;
  const u32 rows = tile_rows(l->live[CTL]);
  const u32 height = (l->live[SIZE] >> 16) + 1 + (l->live[OFFSET] >> 16);
  return stride * ((height + rows - 1) / rows * rows);
}

// ----------------------------------------------------- what's wrong with one

/** The same of one that has its pages by a table. (Those past its width aren't looked at: xe_fb_pin.c, write_dpt_padding.) */
static bool check_table(struct card *c, const struct layer *l, int layer, const char *name) {
  const u32 tile = FIELD(l->live[CTL], 12, 10) == 1 ? 512 : 128, table = layer_surface(l, layer);
  const u32 across = ((l->live[OFFSET] & 0xffff) + (l->live[SIZE] & 0xffff) + 1) * format_bytes(l->live[CTL]), stride = layer_stride(l, layer) / tile;
  const u32 n = (u32)(layer_bytes(l, layer) / PAGE), columns = (across + tile - 1) / tile;
  if (stride == 0) return true;
  // (It's read a page at a time: video memory that's a real card's (--native) is slow to read, whether a line of it is for one entry or for eight.)
  u64 list[PAGE / 8];
  const u32 most = PAGE / 8;
  for (u32 i = 0; i < n; i++) {
    if (i % most == 0 && !ggtt_look(c, table + i * 8, list, (n - i < most ? n - i : most) * 8)) memset(list, 0, sizeof list);
    const u64 e = list[i % most];
    if (i % stride >= columns) continue;
    if ((e & 3) == 3 && (e & 0xffffffffff000ull) < VRAM) continue;
    say(c, WRONG, "%s is in tiles, so its address (%08x) is a table's of its %u pages, and entry %u of that (%016llx) %s", name, table, n, i,
        (unsigned long long)e, !(e & 1) ? "isn't there (bit 0)" : !(e & 2) ? "is the machine's memory (bit 1 isn't set): this card shows video memory only" : "is past video memory's end");
    return false;
  }
  return true;
}
/** Every page of it is there, and in video memory. */
static bool check_memory(struct card *c, struct pipe *p, int layer) {
  const struct layer *l = &p->layer[layer];
  const char *name = layer_name(p, layer);
  if (layer_by_table(l, layer)) return check_table(c, l, layer, name);
  const u64 from = layer_surface(l, layer), end = from + layer_bytes(l, layer);
  if (end > 4 * GIB) {
    say(c, WRONG, "%s reaches past the GGTT's end: from %08llx on, %llu bytes", name, (unsigned long long)from,
        (unsigned long long)(end - from));
    return false;
  }
  for (u64 at = from; at < end; at += PAGE) {
    const u64 e = ggtt_peek(c, (u32)(at / PAGE));
    if ((e & 3) == 3 && (e & 0xffffffffff000ull) < VRAM) continue;
    say(c, WRONG, "%s scans out the GGTT from %08llx to %08llx, and at %08llx %s", name, (unsigned long long)from,
        (unsigned long long)end, (unsigned long long)at,
        !(e & 1)  ? "nothing's there (its entry's bit 0 isn't set)"
        : !(e & 2) ? "is the machine's memory (its entry's bit 1 isn't set): this card shows video memory only"
                   : "is an address past video memory's end");
    return false;
  }
  return true;
}

/** Blocks [from, end) of the display's 4096: its registers count from the half its pipe has, unless the halves are joined (MBUS_CTL bit 31). */
static void blocks_of(struct card *c, const struct pipe *p, const struct layer *l, u32 *from, u32 *end) {
  const u32 v = l->live[BUF_CFG];
  const u32 half = peek(c, 0x4438c) >> 31 || p->i == 0 || p->i == 3 ? 0 : 2048;
  *from = (v & 0x1fff) + half;
  *end = FIELD(v, 28, 16) + 1 + half;
}

/** What skl_compute_plane_wm (skl_watermark.c) comes to at least: blocks of 512 bytes that last until memory has woken. */
static u32 least_blocks(const struct pipe *p, u32 width, u32 bytes, bool tiled, u32 us) {
  const u64 rate = p->t.clock;
  const u32 rows = tiled ? 4 : 1;
  const u32 four = (width * bytes * rows + 511) / 512 + 1;
  // (In quarters of a line for tiled ones.)
  const u64 lines = (us * rate + p->t.htotal * 1000ull - 1) / (p->t.htotal * 1000ull);
  const u64 two = lines * four / rows;
  const u64 one = us * rate * bytes / (1000 * 512) + 1;
  if (tiled) return (u32)(two > four ? two : four);
  return (u32)(one < two ? one : two) + 1;
}
static bool check_watermarks(struct card *c, struct pipe *p, int layer, u32 blocks) {
  const struct layer *l = &p->layer[layer];
  const char *name = layer_name(p, layer);
  const u32 width = layer == 0 ? pointer_size(l->live[CTL]) : (l->live[SIZE] & 0xffff) + 1;
  const u32 bytes = layer == 0 ? 4 : format_bytes(l->live[CTL]);
  const bool tiled = layer != 0 && tile_rows(l->live[CTL]) == 32;
  if (!(l->live[WM] >> 31)) {
    say(c, WRONG, "%s is on, and its watermark 0 is off (bit 31): it's never told when to ask for memory", name);
    return false;
  }
  for (int i = 0; i < 6; i++) {
    const u32 v = l->live[WM + i];
    if (!(v >> 31)) continue;
    const u32 has = v & 0x1fff;
    if (has >= blocks) {
      say(c, WRONG, "%s's watermark %d is %u blocks, and all it has of the buffer is %u: that level has to be off", name, i, has, blocks);
      return false;
    }
    const u32 us = latency(c, i), least = least_blocks(p, width, bytes, tiled, us);
    // (The firmware's own picture has far less than Linux gives watermark 0, and nothing goes wrong.)
    if (has >= least * 9 / 10) continue;
    say(c, i == 0 ? NOTE : WRONG, "%s's watermark %d is %u blocks: %u are what it needs for the %u us memory takes to wake at that level%s",
        name, i, has, least, us, i == 0 ? "" : ", so it runs out of pixels then");
    if (i > 0) return false;
  }
  return true;
}
static bool check_buffer(struct card *c, struct pipe *p, int layer) {
  const struct layer *l = &p->layer[layer];
  const char *name = layer_name(p, layer);
  u32 from, end;
  blocks_of(c, p, l, &from, &end);
  if ((l->live[BUF_CFG] & 0x1fff1fff) == 0 || end <= from) {
    say(c, WRONG, "%s is on, and has no part of the display's buffer (BUF_CFG is %08x)", name, l->live[BUF_CFG]);
    return false;
  }
  if (end > 4096) {
    say(c, WRONG, "%s has the buffer's blocks %u to %u, and there are 4096%s", name, from, end - 1,
        peek(c, 0x4438c) >> 31 ? "" : " (pipes B and C count from 2048 on while MBUS_CTL's bit 31 is off)");
    return false;
  }
  for (u32 s = from / 1024; s <= (end - 1) / 1024; s++)
    if (!(slices_on(c) & BIT(s))) {
      say(c, WRONG, "%s has the buffer's blocks %u to %u, and slice %u of it is off (DBUF_CTL_S%u)", name, from, end - 1, s, s);
      return false;
    }
  for (int i = 0; i < PIPES; i++)
    for (int k = 0; k < LAYERS; k++) {
      struct pipe *other = &c->display->pipe[i];
      if ((other == p && k == layer) || !other->layer[k].on) continue;
      u32 a, b;
      blocks_of(c, other, &other->layer[k], &a, &b);
      if (a >= end || from >= b) continue;
      say(c, WRONG, "%s and %s have blocks of the display's buffer in common (%u to %u, %u to %u): both get garbage", name,
          layer_name(other, k), from, end - 1, a, b - 1);
      return false;
    }
  return check_watermarks(c, p, layer, end - from);
}

static bool check_plane(struct card *c, struct pipe *p, int layer) {
  const struct layer *l = &p->layer[layer];
  const char *name = layer_name(p, layer);
  const u32 ctl = l->live[CTL], bytes = format_bytes(ctl), tiling = FIELD(ctl, 12, 10);
  const u32 width = (l->live[SIZE] & 0xffff) + 1, height = (l->live[SIZE] >> 16) + 1;
  if (bytes == 0) {
    say(c, WRONG, "%s has the format %u (PLANE_CTL bits 27:23), which there isn't", name, FIELD(ctl, 27, 23));
    return false;
  }
  if (tiling != 0 && tiling != 1 && tiling != 5) {
    say(c, WRONG, "%s has the tiling %u (PLANE_CTL bits 12:10): this display knows linear (0), X (1) and Tile4 (5)", name, tiling);
    return false;
  }
  const u32 stride = stride_asked(l, layer);
  if (stride < (width + (l->live[OFFSET] & 0xffff)) * bytes) {
    say(c, WRONG, "%s is %u pixels wide, and a row of its memory only %u bytes (PLANE_STRIDE counts %u bytes each)", name, width, stride,
        tiling == 0 ? 64 : tiling == 1 ? 512 : 128);
    return false;
  }
  const u32 source = peek(c, 0x6001c + (u32)p->i * 0x1000);
  const u32 x = l->live[POS] & 0xffff, y = l->live[POS] >> 16;
  bool scaled = false;
  for (u32 s = 0; s < 2; s++) {
    const u32 ps = peek(c, 0x68180 + (u32)p->i * 0x800 + s * 0x100);
    scaled |= ps >> 31 && FIELD(ps, 27, 25) == (u32)layer;
  }
  if (!scaled && (x + width > (source >> 16) + 1 || y + height > (source & 0xffff) + 1)) {
    say(c, WRONG, "%s is %ux%u at %u,%u, and the pipe %ux%u (PIPESRC): what's beyond makes the pipe run out of pixels", name, width,
        height, x, y, (source >> 16) + 1, (source & 0xffff) + 1);
    return false;
  }
  if (FIELD(ctl, 1, 0) & 1) say(c, UNKNOWN, "%s is turned by 90 degrees: that isn't shown here", name);
  return true;
}
static bool check(struct card *c, struct pipe *p, int layer) {
  const struct layer *l = &p->layer[layer];
  if (layer == 0) {
    if (pointer_size(l->live[CTL]) == 0) {
      say(c, UNKNOWN, "%s is of the kind %02x (CURCNTR): only 27, 22 and 23 (64, 128, 256 pixels of ARGB) are shown here", layer_name(p, 0),
          l->live[CTL] & 0x27);
      return false;
    }
  } else if (!check_plane(c, p, layer))
    return false;
  if (!check_memory(c, p, layer)) {
    // Bits of what faulted: planes 1 to 4 from 7 on, the pointer 11, plane 5 20.
    happened(c, &c->display->of_pipe[p->i], layer == 0 ? 1 << 11 : layer == 5 ? 1 << 20 : 1u << (6 + layer));
    return true;
  }
  return check_buffer(c, p, layer);
}

// ------------------------------------------------------------- taking over

static void use(struct card *c, struct pipe *p, int layer) {
  const struct layer *l = &p->layer[layer];
  struct use *u = &c->display->uses[p->i * LAYERS + layer];
  u->name[0] = '\0';
  const u64 shown = l->on ? layer_bytes(l, layer) : 0, bytes = layer_by_table(l, layer) ? shown / PAGE * 8 : shown;
  if (bytes == 0) return;
  u->first = layer_surface(l, layer) / PAGE;
  u->last = (u32)((layer_surface(l, layer) + bytes - 1) / PAGE);
  snprintf(u->name, sizeof u->name, "%s", layer_name(p, layer));
}
static bool is_on(int layer, u32 control) { return layer == 0 ? (control & 0x27) != 0 : control >> 31; }
bool layer_goes(struct card *c, const struct pipe *p, int layer) {
  const struct reg *r = reg_find(c, word_at(p, layer, CTL));
  return p->layer[layer].is_armed && r != NULL && !is_on(layer, r->value);
}
/** The registers are what's shown now. */
static void take(struct card *c, struct pipe *p, int layer) {
  struct layer *l = &p->layer[layer];
  for (int i = 0; i < WORDS; i++) {
    const struct reg *r = reg_find(c, word_at(p, layer, i));
    l->live[i] = r != NULL ? r->value : 0;
  }
  l->is_armed = false;
  l->on = is_on(layer, l->live[CTL]);
  use(c, p, layer);
}
u32 planes_latch(struct card *c, struct pipe *p) {
  u32 done = 0;
  bool taken[LAYERS] = {false};
  for (int i = 0; i < LAYERS; i++) {
    if (!p->layer[i].is_armed) continue;
    take(c, p, i);
    taken[i] = true;
    if (i == 0) continue;
    p->flips++;
    done |= i == 5 ? 1 << 16 : 1u << (2 + i);
  }
  // (After all have changed: blocks of the buffer go from one to another at once.)
  for (int i = 0; i < LAYERS; i++)
    if (taken[i] && p->layer[i].on && !check(c, p, i)) underrun(c, p);
  return done;
}
void planes_forget(struct card *c, struct pipe *p) {
  for (int i = 0; i < LAYERS; i++) {
    struct layer *l = &p->layer[i];
    memset(l, 0, sizeof *l);
    use(c, p, i);
  }
}

// -------------------------------------------------------------- registers

struct of_layer {
  struct pipe *p;
  int layer;
};
static void arm(struct card *c, struct pipe *p, int layer) {
  p->layer[layer].is_armed = true;
  // Nothing's double buffered on a pipe that stands still.
  if (!p->runs) take(c, p, layer);
}
static u32 surface_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct of_layer *o = whose(r);
  r->value = now;
  if ((now & 0xff8) != 0)
    say(c, WRONG, "%s is %08x: a surface begins with a page, and the bits below 12 aren't its address's", r->name, now);
  arm(c, o->p, o->layer);
  // An asynchronous flip doesn't wait: the lines that come are of the new picture.
  if (o->p->runs && o->layer != 0 && o->p->layer[o->layer].on && peek(c, word_at(o->p, o->layer, CTL)) & 1 << 9)
    happened(c, &c->display->of_pipe[o->p->i], planes_latch(c, o->p));
  return now;
}
/** PLANE_CTL and CURCNTR arm by themselves while it's off (skl_universal_plane.c, icl_plane_update_arm; intel_cursor.c, i9xx_cursor_update_arm). */
static u32 control_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct of_layer *o = whose(r);
  r->value = now;
  struct layer *l = &o->p->layer[o->layer];
  if (!l->on) arm(c, o->p, o->layer);
  else if (o->layer == 0) l->is_armed = false;
  return now;
}
/** Any write to the pointer's registers takes back what CURBASE had armed. */
static u32 pointer_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct of_layer *o = whose(r);
  o->p->layer[0].is_armed = false;
  return now;
}
/** Of a plane that's off, too: Intel's driver for Windows turns one off with an address of its own, and waits until that's here. */
static u32 live_read(struct card *c, struct reg *r) {
  const struct of_layer *o = whose(r);
  return layer_surface(&o->p->layer[o->layer], o->layer);
}

void planes_new(struct card *c, struct pipe *p) {
  static struct of_layer all[PIPES][LAYERS];
  const u32 well = PWA << p->i;
  static const struct {
    int word, n;
    const char *name;
    u32 value;
  } plane[] = {
      {STRIDE, 1, "PLANE_STRIDE", 0},      {POS, 1, "PLANE_POS", 0},          {SIZE, 1, "PLANE_SIZE", 0},
      {KEYVAL, 1, "PLANE_KEYVAL", 0},      {KEYMSK, 1, "PLANE_KEYMSK", 0},    {KEYMAX, 1, "PLANE_KEYMAX", 0},
      {OFFSET, 1, "PLANE_OFFSET", 0},      {13, 2, "PLANE_CC_VAL", 0},        {AUX_DIST, 1, "PLANE_AUX_DIST", 0},
      {AUX_OFFSET, 1, "PLANE_AUX_OFFSET", 0}, {CUS_CTL, 1, "PLANE_CUS_CTL", 0}, {COLOR_CTL, 1, "PLANE_COLOR_CTL", 0},
      {20, 4, "PLANE_GAMC", 0},            {24, 6, "PLANE_INPUT_CSC_COEFF", 0}, {30, 3, "PLANE_INPUT_CSC_PREOFF", 0},
      {33, 3, "PLANE_INPUT_CSC_POSTOFF", 0}, {36, 6, "PLANE_CSC_COEFF", 0},   {42, 3, "PLANE_CSC_PREOFF", 0},
      {45, 3, "PLANE_CSC_POSTOFF", 0},     {WM, 8, "PLANE_WM", 0x4007},       {56, 2, "PLANE_GAMC_SEG0", 0},
      {WM_TRANS, 1, "PLANE_WM_TRANS", 0x4007}, {59, 1, "PLANE_CHICKEN", 0},   {62, 1, "PLANE_NV12_BUF_CFG", 0},
      {BUF_CFG, 1, "PLANE_BUF_CFG", 0},
  };
  for (int i = 1; i < LAYERS; i++) {
    struct of_layer *o = &all[p->i][i];
    *o = (struct of_layer){p, i};
    for (u32 k = 0; k < COUNT(plane); k++)
      for (int w = 0; w < plane[k].n; w++) {
        const char *name = plane[k].n > 1 ? named("%s%d_%d%c", plane[k].name, w, i, p->name) : named("%s_%d%c", plane[k].name, i, p->name);
        dreg(c, word_at(p, i, plane[k].word + w), name, plane[k].value, ONES, well);
      }
    does(dreg(c, word_at(p, i, CTL), named("PLANE_CTL_%d%c", i, p->name), 8, ONES, well), NULL, control_write, o);
    does(dreg(c, word_at(p, i, SURF), named("PLANE_SURF_%d%c", i, p->name), 0, ONES, well), NULL, surface_write, o);
    does(dreg(c, word_at(p, i, SURFLIVE), named("PLANE_SURFLIVE_%d%c", i, p->name), 0, 0, well), live_read, NULL, o);
  }
  static const struct {
    int word, n;
    const char *name;
    u32 value;
  } pointer[] = {
      {CURPOS, 1, "CURPOS", 0}, {3, 1, "CURPOS_ERLY_TPT", 0}, {4, 4, "CURPAL", 0},     {CUR_FBC, 1, "CUR_FBC_CTL", 0},
      {9, 1, "CUR_CHICKEN", 0}, {WM, 8, "CUR_WM", 0x4007},    {WM_TRANS, 1, "CUR_WM_TRANS", 0x4007},
      {BUF_CFG, 1, "CUR_BUF_CFG", 0},
  };
  struct of_layer *o = &all[p->i][0];
  *o = (struct of_layer){p, 0};
  for (u32 k = 0; k < COUNT(pointer); k++)
    for (int w = 0; w < pointer[k].n; w++) {
      const char *name = pointer[k].n > 1 ? named("%s%d_%c", pointer[k].name, w, p->name) : named("%s_%c", pointer[k].name, p->name);
      does(dreg(c, word_at(p, 0, pointer[k].word + w), name, pointer[k].value, ONES, well), NULL, pointer_write, o);
    }
  dregs(c, word_at(p, 0, 56), 2, named("PLANE_GAMC_SEG0_1%c", p->name), 0, well);
  does(dreg(c, word_at(p, 0, CTL), named("CURCNTR_%c", p->name), 0, ONES, well), NULL, control_write, o);
  does(dreg(c, word_at(p, 0, CURBASE), named("CURBASE_%c", p->name), 0, ONES, well), NULL, surface_write, o);
  does(dreg(c, word_at(p, 0, SURFLIVE), named("CURSURFLIVE_%c", p->name), 0, 0, well), live_read, NULL, o);

  // Two scalers for each pipe.
  for (u32 s = 0; s < 2; s++) {
    const u32 at = 0x68100 + (u32)p->i * 0x800 + s * 0x100;
    static const struct {
      u32 at;
      const char *name;
      u32 value;
    } scaler[] = {
        {0x60, "PS_PWR_GATE", 0}, {0x70, "PS_WIN_POS", 0}, {0x74, "PS_WIN_SZ", 0},  {0x80, "PS_CTRL", 0},
        {0x84, "PS_VSCALE", 0},   {0x88, "PS_VPHASE", 0},  {0x90, "PS_HSCALE", 0},  {0x94, "PS_HPHASE", 0},
        {0xd0, "PS_ECC_STAT", 0}, {0x98, "PS_COEF_SET0_INDEX", 0}, {0x9c, "PS_COEF_SET0_DATA", 0}, {0xa0, "PS_COEF_SET1_INDEX", 0},
        {0xa4, "PS_COEF_SET1_DATA", 0},
    };
    for (u32 k = 0; k < COUNT(scaler); k++)
      dreg(c, at + scaler[k].at, named("%s_%u%c", scaler[k].name, s + 1, p->name), k == 3 && s == 1 ? 0x200 : 0, ONES, well);
  }
}
