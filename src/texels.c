// What a surface's state comes to for eight lanes at once (texels.h).
#ifdef __x86_64__
#include "texels.h"

/** sRGB's numbers of 1 to 10 bits, made linear. */
static float unsrgb[11][1024];
static __attribute__((constructor)) void tables(void) {
  for (u32 n = 1; n <= 10; n++)
    for (u32 v = 0; v < 1u << n; v++) unsrgb[n][v] = srgb_to_linear((float)((double)v / (double)((1u << n) - 1)));
}

static void spreading_of(struct spreading *s, const char *bits, char letter) {
  u32 mask[4] = {0}, up[4] = {0}, n = 0, groups = 0;
  for (u32 i = 0; bits[i] != 0; i++) {
    if (bits[i] != letter) continue;
    if (groups == 0 || up[groups - 1] != i - n) {
      if (groups == 4) bug("a tiling's bits are in too many places");
      up[groups++] = i - n;
    }
    mask[groups - 1] |= BIT(n);
    n++;
  }
  for (u32 i = 0; i < 4; i++) {
    for (u32 l = 0; l < 8; l++) s->mask[i][l] = mask[i];
    s->up[i] = _mm_cvtsi32_si128((i32)up[i]);
  }
}
/** false: it's of a kind that's looked at one after the other. */
static bool component_of(const struct format *f, u32 i, struct component *c) {
  const bool floats = format_is_float(f);
  const u32 from = f->spread == SPREAD_NONE || (f->spread == SPREAD_LUMINANCE && i == 3) ? i : 0;
  const struct channel *h = &f->c[from];
  *c = (struct component){.made = NOTHING, .word = h->at / 32, .at = h->at % 32, .bits = h->bits, .by = 1};
  const u32 n = h->bits;
  if (h->type == CH_NONE) {
    c->made = from == 3 ? ALL : NOTHING;
    c->at = c->bits = c->word = 0;
    return true;
  }
  if (n < (h->type == CH_SN ? 2 : 1) || h->at % 32 + n > 32) return false;
  // (1 / n isn't quite that as a float, and `rest` is what it lacks: with it the product is what's nearest, for every number up to 24 bits.)
  const double all = (double)((1ull << (h->type == CH_SN ? n - 1 : n)) - 1);
  switch (h->type) {
  case CH_UN:
  case CH_SN:
    if (n > 24) return false;
    if (f->srgb && from < 3) {
      if (n > 10 || h->type == CH_SN) return false;
      c->made = TABLE;
      c->table = unsrgb[n];
      return true;
    }
    c->made = h->type == CH_UN ? PART : PART_SIGNED;
    c->by = (float)(1 / all);
    c->rest = (float)(1 / all - (double)c->by);
    return true;
  case CH_SF: c->made = n == 16 ? HALF : BITS; return !f->srgb && (n == 16 || n == 32);
  case CH_UF: c->made = f->number == 237 ? SHARED : SMALL; return !f->srgb;
  case CH_UI: c->made = BITS; return floats == false;
  case CH_SI: c->made = BITS_SIGNED; return true;
  case CH_US: c->made = COUNTED; return n < 32;
  case CH_SS: c->made = COUNTED_SIGNED; return true;
  case CH_SX:
    c->made = COUNTED_SIGNED;
    c->by = 1.0f / 65536;
    return true;
  default: return false;
  }
}

void texture_sizes(struct texture *in, const struct surface *s) {
  in->first_layer = s->first_layer;
  in->layers = s->layers;
  in->first_level = s->first_level;
  in->levels = s->levels;
  in->one_level = s->levels == 1;
  for (u32 l = s->first_level; l < s->first_level + s->levels; l++) {
    in->w[l] = minified(s->width, l);
    in->h[l] = s->type == TYPE_1D ? 1 : minified(s->height, l);
    in->d[l] = s->type == TYPE_3D ? minified(s->depth, l) : s->layers;
    in->x[l] = s->at[l].x;
    in->y[l] = s->type == TYPE_1D && s->tiling == NULL ? 0 : s->at[l].y;
    in->z[l] = s->at[l].z;
  }
  const u32 l = s->first_level;
  for (u32 i = 0; i < 8; i++) {
    in->only.w[i] = (i32)in->w[l], in->only.h[i] = (i32)in->h[l], in->only.d[i] = (i32)in->d[l];
    in->only.x[i] = (i32)in->x[l], in->only.y[i] = (i32)in->y[l], in->only.z[i] = (i32)in->z[l];
    in->only.fw[i] = (float)in->w[l], in->only.fh[i] = (float)in->h[l];
  }
}
/** Where things are, and that no address of a texel is further from the base than 2 GiB. */
static bool lay(struct texture *in, const struct surface *s) {
  in->bytes = s->bytes;
  if (s->bytes == 0 || (s->bytes & (s->bytes - 1)) != 0 || s->bytes > 16) return false;
  in->bytes_log2 = (u32)__builtin_ctz(s->bytes);
  in->tiled = s->tiling != NULL;
  if (!surface_in_step(s)) return false;
  in->base = s->base & ~(u64)(PAGE - 1);
  in->skip = (u32)(s->base % PAGE);
  if (s->type == TYPE_BUFFER) {
    return (u64)s->width * s->pitch < BIT64(31) - PAGE;
  }
  const u32 across = s->format->across, down = s->format->down;
  u64 most_x = 0, most_y = 0, most_z = 0;
  for (u32 l = s->first_level; l < s->first_level + s->levels; l++) {
    most_x = most(most_x, in->x[l] + in->w[l] / across + 1);
    most_y = most(most_y, in->y[l] + in->h[l] / down + 1);
    most_z = most(most_z, in->z[l] + in->d[l] + in->first_layer);
  }
  in->layer = s->layer;
  if (!in->tiled) {
    // (A line's layers are so many texels apart.)
    in->stride = s->type == TYPE_1D ? s->bytes : s->pitch;
    return most_x * s->bytes + (most_z * s->layer + most_y) * in->stride < BIT64(31) - PAGE;
  }
  const struct tiling *t = s->tiling;
  in->tile_across = t->u;
  in->tile_down = t->v;
  in->tile_deep = t->r;
  in->tile_bits = t->u + t->v + t->r + t->s;
  const u64 stride = (u64)s->pitch << (t->v + t->r + t->s);
  spreading_of(&in->across, t->bits, 'u');
  spreading_of(&in->down, t->bits, 'v');
  spreading_of(&in->deeper, t->bits, t->r > 0 ? 'r' : 's');
  u32 bits = 0;
  for (u32 i = 0; i < 4; i++) bits |= (u32)_mm_cvtsi128_si32(_mm_sll_epi32(_mm_cvtsi32_si128((i32)in->across.mask[i][0]), in->across.up[i]));
  in->keep = bits | ~(BIT(in->tile_bits) - 1);
  in->next = ~in->keep + s->bytes;
  const u64 rows = (most_z + 1) * s->layer + most_y;
  in->stride = (u32)stride;
  return ((rows >> t->v) + 1) * stride + (((most_x * s->bytes >> t->u) + 1) << in->tile_bits) < BIT64(31) - PAGE;
}

bool texture_of(struct texture *in, const struct surface *s, const struct format *f) {
  in->one = s->floats ? as_bits(1) : 1;
  in->format = f;
  in->blocks = f->codec != PLAIN;
  in->block_format = (u32)s->format->number << 1 | f->srgb;
  in->calm = true;
  for (u32 i = 0; i < 4 && !in->blocks; i++) {
    if (!component_of(f, i, &in->c[i])) return false;
    in->calm &= in->c[i].made <= PART || in->c[i].made == TABLE;
  }
  if (s->type != TYPE_BUFFER) texture_sizes(in, s);
  return lay(in, s);
}
#endif
