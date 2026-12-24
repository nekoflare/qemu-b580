// Copies of the textures that programs read by themselves, in the GPU's own
// memory. Across the bus a texel takes a thread more than a microsecond, and
// most threads read some dozens, one after the other: a pass of DOOM's that
// filters light took eight times as long so as it does with a copy, which is
// there within the time of a few hundred of them.
//
// gpu_table.c has copies, too, of 2 MiB each, for all that shaders may read:
// what they'll read isn't known there, so all are held against memory each time
// that may have been written, which has to be worth it. Of a texture it's known
// where it is before anybody reads it, so it's only that which is looked at. It
// lies in one piece here, whatever its pages are like.
//
// It's copied if as much is drawn with it as it's large, about: a picture of
// which somebody wants a few texels is read where it is.
#include "gpu_image.h"
#include "render.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
  IMAGES = 64,
  /** Of all copies together, and of one, at most. */
  ALL_MOST = 512 << 20,
  ONE_MOST = 96 << 20,
  /** Bytes that are copied, or held against what was copied, for each pixel that's drawn. */
  COPIED = 128,
  COMPARED = 512,
  /** Pages that a worker looks at in one go. */
  SOME = 32,
};
struct image {
  u64 root, from, bytes;
  u32 asid;
  /** What's there, and the same on this side, from which it's copied. */
  struct gpu_buffer copy, same;
  /** 0: there's nothing in it yet. */
  u64 epoch, used, pixels;
};
struct gpu_images {
  struct card *c;
  struct gpu_device *d;
  struct image image[IMAGES];
  u64 all, now, copied;
  /** What's to be looked at: pages, where they are, and which of what image; and whether they were found to be others. */
  struct due {
    const u8 *host;
    u32 image, page;
    bool changed;
  } *due;
  u32 due_n, due_room;
  _Atomic u32 next;
  /** Images that are due, and which epoch they'll be of. */
  u64 images, epoch;
};
struct gpu_images *gpu_images_new(struct card *c, struct gpu_device *d) {
  struct gpu_images *const a = calloc(1, sizeof *a);
  if (a != NULL) a->c = c, a->d = d;
  return a;
}
static void drop(struct gpu_images *a, struct image *i) {
  a->all -= i->copy.size;
  gpu_buffer_free(a->d, &i->copy);
  gpu_buffer_free(a->d, &i->same);
  *i = (struct image){0};
}
void gpu_images_free(struct gpu_images *a) {
  if (a == NULL) return;
  for (u32 i = 0; i < IMAGES; i++) drop(a, &a->image[i]);
  free(a->due);
  free(a);
}
u64 gpu_images_copied(const struct gpu_images *a) { return a->copied; }

/** Where all of its pages are. false: not all of them are there, or there's something about one that's to be said when it's used. */
static bool pages_of(struct gpu_images *a, const struct space *s, u32 image, u64 from, u64 bytes) {
  const u32 n = (u32)(bytes / PAGE);
  if (a->due_n + n > a->due_room) {
    const u32 room = 2 * (a->due_n + n);
    struct due *const more = realloc(a->due, room * sizeof *more);
    if (more == NULL) return false;
    a->due = more;
    a->due_room = room;
  }
  struct region_look l;
  for (u32 k = 0; k < n; k++) {
    const u64 va = from + k * (u64)PAGE, page = va / PAGE % 512;
    if (k == 0 || page == 0) space_look(a->c, s, va, &l);
    const u64 e = l.pages != NULL ? l.pages[page] : l.large;
    bool writable, plain;
    const u8 *const host = entry_look(a->c, e, va, l.pages == NULL, &writable, &plain);
    if (host == NULL) return false;
    // (Compressed, and nobody says that it may be. Bit 11: it's in video memory.)
    if (plain && (e & 0x800) != 0 && vram_any_compressed(a->c, l.pages != NULL ? e & 0xffffffffff000ull : (e & 0xfffffffe00000ull) + page * PAGE, PAGE)) return false;
    a->due[a->due_n + k] = (struct due){host, image, k, false};
  }
  a->due_n += n;
  return true;
}
u64 gpu_image_of(struct gpu_images *a, const struct space *s, u64 from, u64 bytes, u64 epoch, u64 pixels) {
  bytes = (bytes + PAGE - 1) & ~(u64)(PAGE - 1);
  if (bytes > ONE_MOST) return 0;
  struct image *i = NULL, *oldest = NULL;
  for (u32 k = 0; k < IMAGES; k++) {
    struct image *const one = &a->image[k];
    if (one->bytes == bytes && one->from == from && one->root == s->root && one->asid == s->asid) i = one;
    if (!(a->images >> k & 1) && (oldest == NULL || one->used < oldest->used)) oldest = one;
  }
  if (i == NULL) {
    if (oldest == NULL) return 0;
    drop(a, oldest);
    i = oldest;
    *i = (struct image){.root = s->root, .asid = s->asid, .from = from, .bytes = bytes};
  }
  const u32 number = (u32)(i - a->image);
  i->used = ++a->now;
  if (i->copy.at != 0 && i->epoch == epoch) return i->copy.at;
  if (a->images >> number & 1) return i->copy.at;
  i->pixels += pixels;
  if (i->pixels * (i->epoch == 0 ? COPIED : COMPARED) < bytes) return 0;
  if (!pages_of(a, s, number, from, bytes)) return 0;
  if (i->copy.at == 0) {
    // (Those that nobody has asked for for the longest time make room.)
    while (a->all + bytes > ALL_MOST) {
      struct image *old = NULL;
      for (u32 k = 0; k < IMAGES; k++)
        if (a->image[k].copy.at != 0 && !(a->images >> k & 1) && (old == NULL || a->image[k].used < old->used)) old = &a->image[k];
      if (old == NULL) break;
      drop(a, old);
    }
    if (a->all + bytes > ALL_MOST || !gpu_buffer_new(a->d, &i->copy, bytes, GPU_NEAR) || !gpu_buffer_new(a->d, &i->same, bytes, GPU_FAR) || i->copy.at % PAGE != 0) {
      a->all += i->copy.size;
      drop(a, i);
      a->due_n -= (u32)(bytes / PAGE);
      return 0;
    }
    a->all += i->copy.size;
  }
  i->pixels = 0;
  a->images |= BIT64(number);
  a->epoch = epoch;
  return i->copy.at;
}

static void look(struct worker *w, void *arg) {
  struct gpu_images *const a = arg;
  for (u32 n; (n = atomic_fetch_add(&a->next, SOME)) < a->due_n && pool_goes_on(w);)
    for (u32 k = n; k < n + SOME && k < a->due_n; k++) {
      struct due *const e = &a->due[k];
      const struct image *const i = &a->image[e->image];
      u8 *const same = (u8 *)i->same.map + e->page * (u64)PAGE;
      if (i->epoch != 0 && memcmp(same, e->host, PAGE) == 0) continue;
      memcpy(same, e->host, PAGE);
      e->changed = true;
    }
}
bool gpu_images_go(struct gpu_images *a, struct worker *w) {
  if (a->images == 0) return true;
  atomic_store(&a->next, 0);
  // (For less than that the others needn't be woken.)
  if (a->due_n > 4 * SOME) pool_all(w, look, a);
  else look(w, a);
  bool good = pool_goes_on(w), any = false;
  for (u32 n = 0; n < a->due_n; n++) any |= a->due[n].changed;
  if (good && any) {
    if ((good = gpu_begin(a->d))) {
      gpu_together(a->d);
      for (u32 n = 0; n < a->due_n;) {
        if (!a->due[n].changed) {
          n++;
          continue;
        }
        // As many as lie together.
        const u32 from = n;
        while (n < a->due_n && a->due[n].changed && a->due[n].image == a->due[from].image) n++;
        const struct image *const i = &a->image[a->due[from].image];
        gpu_copy(a->d, &i->same, a->due[from].page * (u64)PAGE, &i->copy, a->due[from].page * (u64)PAGE, (n - from) * (u64)PAGE);
        a->copied += (n - from) * (u64)PAGE;
      }
      good = gpu_submit(a->d) != 0;
    }
  }
  // (If it was called off nobody knows which of them were looked at.)
  for (u32 k = 0; k < IMAGES; k++)
    if (a->images >> k & 1) a->image[k].epoch = good ? a->epoch : 0;
  a->images = 0;
  a->due_n = 0;
  return good;
}
