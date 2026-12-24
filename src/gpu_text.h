// Programs as they are in the guest's memory: gpu_text.c.
#pragma once
#include "b580.h"

/** What's at an address: found to be a program, or none, when it was last looked at. */
struct gpu_text {
  u64 at, root;
  u8 *bytes;
  u32 n;
  bool good;
  /** It has messages that change memory by atomics (or may have). */
  bool atomics;
  /** It looks at r0.5: which part of scratch memory is a thread's own. There are fewer parts than threads on the host's GPU at once. */
  bool scratch;
};
struct gpu_texts;
struct gpu_texts *gpu_texts_new(void);
void gpu_texts_free(struct gpu_texts *all);
/** The program at an address, as it is now: up to its last message that's come to, with 16 bytes of 0 behind it. NULL: it's none whose way is
 *  known (jumps to where registers say), or that ends, or some of it isn't there. */
const struct gpu_text *gpu_text_at(struct gpu_texts *all, struct card *c, const struct space *s, u64 at);
