// A real card of this architecture (Xe2), by Linux's xe driver and nothing
// else (drm/xe_drm.h): a guest's batches are in its language already, so they
// can be carried out by it as they are, if the memory they look at is at the
// same addresses there.
//
// What a batch does is held to its own address space by the card, as any
// program's is. One that never ends is given up by xe after some seconds, and
// so is its queue; the next run has a new one.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t i64;

/** What memory is made of, and what's mapped is multiples of, in video memory. */
#define NATIVE_PAGES 65536ull

struct native {
  int fd;
  /** Its PCI ID and revision, and its graphics' version: 20.01 is a B580, 20.04 what's in Lunar Lake. */
  u32 device, revision, major, minor;
  /** Of its video memory; 0: it has none of its own. */
  u64 vram;
  /** The regions' numbers. */
  u32 ours, cards;
  /** Why the last thing that was asked of it wasn't done. */
  char why[200];
};
/** Memory that both the card and this process have. */
struct native_buffer {
  u32 handle;
  bool cards;
  u8 *cpu;
  u64 bytes;
};
/** Some of a buffer at an address of the card's; without a buffer: nothing's there from now on. */
struct native_piece {
  const struct native_buffer *of;
  u64 offset, va, bytes;
};
enum native_engine { NATIVE_RENDER, NATIVE_COMPUTE, NATIVE_ENGINES };
struct native_space {
  struct native *n;
  u32 vm, queue[NATIVE_ENGINES];
  /** Syncobjs: the last mapping is done; a batch is. */
  u32 mapped, done;
  bool mapping;
  /** The word the card writes when a batch is done, and where that is for it; how many there were. */
  struct native_buffer fence;
  u64 fence_va, runs;
};
enum native_end {
  NATIVE_DONE,
  /** It hung, or came to where nothing is. What it had written is there. */
  NATIVE_HUNG,
  /** It never began. */
  NATIVE_REFUSED,
};

/** false: it isn't a card this can be done with, or isn't to be had; `why` says why. */
bool native_open(struct native *n, const char *path);
void native_close(struct native *n);
/** All 0. `cards`: in video memory, which is slow for the CPU to read. Whole NATIVE_PAGES. */
bool native_buffer_new(struct native *n, struct native_buffer *b, u64 bytes, bool cards);
void native_buffer_free(struct native *n, struct native_buffer *b);
/**
 * An address space. fence_va: NATIVE_PAGES of it that are never used otherwise. scratch: what comes to an address where nothing is gets
 * something, instead of being given up, as the card fetches ahead of what's asked for.
 */
bool native_space_new(struct native *n, struct native_space *s, u64 fence_va, bool scratch);
void native_space_free(struct native_space *s);
/** From the next batch on. All of them or, if it's false, perhaps some. */
bool native_map(struct native_space *s, const struct native_piece *pieces, u32 n);
/** Carries a batch out, until its end or for so many ns at the most. ns: how long it took, with all it takes to ask for it. */
enum native_end native_run(struct native_space *s, enum native_engine e, u64 batch, i64 most, u64 *ns);
