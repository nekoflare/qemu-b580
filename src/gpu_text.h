// Programs as they are in the guest's memory: gpu_text.c.
#pragma once
#include "b580.h"

/** A message to the sampler: all that's to be known of it. */
struct gpu_message {
  u32 ip, next, descriptor, extended;
  /** Its registers, two runs of them, and those of the answer, if it `answers`. */
  u8 from[2], many, more, to, back;
  /** Lanes, and which of the thread's is the first. */
  u8 lanes, first, flag;
  /** It's as it's written: nothing is in a0, and no predicate but each lane's own flag. */
  bool fixed;
  /** Its extended descriptor is in a0, from byte `extended` on. */
  bool in_a0;
  bool answers, bindless, predicated, inverse, no_mask;
};
enum { GPU_MESSAGES = 32 };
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
  /** It reads that register for something else (its number among the threads that run at a time): then it's not known what for. */
  bool numbered;
  /** Its messages to the sampler: the first of them. */
  struct gpu_message messages[GPU_MESSAGES];
  u32 messages_n;
  /** Its first two rows of messages to render targets: where they are (ONES: there's none), and if the thread ends with the row, all that's read of
   *  its registers from there on. */
  struct gpu_target {
    u32 ip;
    bool ends;
    u64 reads[4];
  } targets[2];
};
struct gpu_texts;
struct gpu_texts *gpu_texts_new(void);
void gpu_texts_free(struct gpu_texts *all);
/** The program at an address, as it is now: up to its last message that's come to, with 16 bytes of 0 behind it. NULL: it's none whose way is
 *  known (jumps to where registers say), or that ends, or some of it isn't there. */
const struct gpu_text *gpu_text_at(struct gpu_texts *all, struct card *c, const struct space *s, u64 at);
