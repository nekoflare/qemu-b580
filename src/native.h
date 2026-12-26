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

/** What memory is had by. */
#define NATIVE_PAGES 65536ull

struct native {
  int fd;
  /** An eventfd: there's something to read once a batch is over, any queue's, however it ended. */
  int wakes;
  /** Its PCI ID and revision, and its graphics' version: 20.01 is a B580, 20.04 what's in Lunar Lake. */
  u32 device, revision, major, minor;
  /** Of its video memory; 0: it has none of its own. */
  u64 vram;
  /** What of its memory is mapped is multiples of this: 4 KiB or, on some, 64. */
  u64 grain;
  /** A queue may have render targets told apart by their whole address (native_queue_new). */
  bool targets;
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
  /** Where in the card's file another process maps it. */
  u64 offset;
};
/** Entries of the PAT, as xe has it (xe_pat.c, xe2_pat_table): not compressed, and the first two cached by the card; the first and the last are snooped. */
enum { NATIVE_SNOOPED = 1, NATIVE_PLAIN = 0, NATIVE_UNCACHED = 5 };
/** What's at an address of the card's from now on: some of a buffer, or of this process's memory, or what reads as 0; or nothing any more. */
struct native_piece {
  enum { NATIVE_NOTHING, NATIVE_BUFFER, NATIVE_OURS, NATIVE_NULL } what;
  u16 pat;
  bool readonly;
  u32 handle;
  /** Into the buffer; or the address in this process. */
  u64 from;
  u64 va, bytes;
};
enum native_engine { NATIVE_RENDER, NATIVE_COMPUTE, NATIVE_COPY };
/** How many queues a space may have. */
enum { NATIVE_QUEUES = 512 };
struct native_space {
  struct native *n;
  u32 vm;
  /** A syncobj: the last mapping is done. */
  u32 mapped;
  bool mapping;
  /** The words the card writes when a batch is done, one for each queue, and where they are for it. */
  struct native_buffer fences;
  u64 fence_va;
  bool taken[NATIVE_QUEUES];
};
/** A context of the card's, which keeps its state from one batch to the next. */
struct native_queue {
  struct native_space *s;
  enum native_engine e;
  u32 id, slot, done;
  /** The last batch that was given to it. */
  u64 number;
  bool busy;
};
enum native_end {
  NATIVE_DONE,
  NATIVE_BUSY,
  /** It hung, or came to where nothing is. What it had written is there, and the queue takes nothing more. */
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
/** Its queues have to be gone. */
void native_space_free(struct native_space *s);
/** From the next batch on. All of them or, if it's false, perhaps some. */
bool native_map(struct native_space *s, const struct native_piece *pieces, u32 n);
bool native_queue_new(struct native_space *s, struct native_queue *q, enum native_engine e);
/** What it's at is stopped by force, which takes the card up to a second: until it's gone, it may still write to memory. */
void native_queue_stop(struct native_queue *q);
bool native_queue_gone(const struct native_queue *q);
/** Stops it, if it wasn't, and waits until it's gone. */
void native_queue_free(struct native_queue *q);
/** What the engines' clock says, which batches read, and when that was by CLOCK_MONOTONIC. */
bool native_clock(struct native *n, u64 *ticks, u64 *ns);
/** Has it carry a batch out, and doesn't wait; false: it doesn't. One at a time. */
bool native_give(struct native_queue *q, u64 batch);
/** Whether that's over: a call of the kernel's, if it isn't. */
enum native_end native_look(struct native_queue *q);
/** Whether the card has said so, which costs next to nothing to ask. It doesn't say so of one that hangs. */
bool native_said(const struct native_queue *q);
/** Sleeps until it's over, or for so many ns at the most. */
void native_wait(struct native_queue *q, i64 most);
/** Both, and waits until its end or for so many ns at the most. ns: how long it took, with all it takes to ask for it. */
enum native_end native_run(struct native_queue *q, u64 batch, i64 most, u64 *ns);
