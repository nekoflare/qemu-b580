// What the two files of an execution unit's messages to memory share:
// eu_mem.c, which can do all of them, and eu_mem_lanes.h, which is made for
// one that's known, and does what's usual for sixteen lanes at once.
#pragma once
#include "eu.h"

/** Operations. */
enum {
  LOAD,
  LOAD_SOME = 2,
  LOAD_BLOCK,
  STORE,
  STORE_SOME = 6,
  STORE_BLOCK,
  ADD_ONE,
  SUB_ONE,
  A_LOAD,
  A_STORE,
  A_ADD,
  A_SUB,
  A_MIN,
  A_MAX,
  A_UMIN,
  A_UMAX,
  A_SWAP_IF,
  A_FADD,
  A_FSUB,
  A_FMIN,
  A_FMAX,
  A_FSWAP_IF,
  A_AND,
  A_OR,
  A_XOR,
  FENCE = 31,
};
/** How an address is told: all of it, in a surface by its state's place, or by a slot of the binding table. */
enum { FLAT, BINDLESS, STATE_AT, SLOT };
/** The slot of a binding table that is none. */
enum { STATELESS = 255 };
#define ADDRESS_BITS 0xffffffffffffull

/** A buffer, or scratch memory: where its first byte is, and how many there are; what there is of them if nothing is. */
struct place {
  u64 at, size;
};
/**
 * What was found, of the host's thread that found it (several carry out shaders at once): pages by the context's addresses, and surfaces by
 * where their states are. It's good until eu_memory_forget(): the card stands still between two of those.
 */
enum { PAGES_KEPT = 4096, PLACES_KEPT = 64 };
struct memory_seen {
  /** Counted up whenever all is forgotten. */
  u64 age;
  /** What's added to a page's number, above its 36 bits: another each time that all is forgotten, so that no page of before is taken for one. */
  u64 key;
  /** What it's of: whose addresses, and how often eu_look() had been called. */
  const struct card *card;
  u64 root, looks;
  u32 asid;
  struct {
    /** A state's address, + 1; its buffer. Of scratch memory each thread has a part, and this is thread 0's: so many bytes. */
    u64 state;
    struct place place;
    u64 each;
  } places[PLACES_KEPT];
  /** To be read, and to be written. */
  struct page_seen {
    u64 page;
    u8 *at;
  } pages[2][PAGES_KEPT];
};
extern _Thread_local struct memory_seen eu_seen;
/** Where a page is in there if it is, and a state. (Buffers often begin 2 MiB apart, or 64 KiB: those shouldn't all be at the same place.) */
#define PAGE_KEPT(page) (((page) ^ (page) >> 9) & (PAGES_KEPT - 1))
static inline struct page_seen *page_seen(u64 page, bool write) { return &eu_seen.pages[write][PAGE_KEPT(page)]; }
static inline u32 place_kept(u64 state) { return (u32)(state >> 6 ^ state >> 12) % PLACES_KEPT; }
/** Finds a page that isn't in there, by the byte of it that's used: where it begins, or NULL if it isn't there, or loses what's written (that's eu_memory()'s, then). */
u8 *eu_memory_page(struct card *c, struct thread *t, u64 va, bool write);
/** Reads a state that isn't in there. false: it's none of a buffer, or isn't there. */
bool eu_memory_state(struct card *c, struct thread *t, u64 state);

/** What's in memory after an atomic operation of `size` bytes, if `was` was there. */
u64 eu_atomic(u32 op, u64 was, u64 x, u64 y, u32 size);

/** What a send to memory says. */
struct sending {
  /** Where its addresses, its data and what comes back begin among the registers, in bytes, and how far apart numbers of a vector are there. */
  u32 addresses, data, to, step;
  /** Its addresses have 64 bits, not 32; it's a block of numbers one after the other, for one lane. */
  bool wide, block;
  /** Sixteens of lanes. */
  u8 rows;
  /** Numbers of a vector, bytes of one in memory and in registers, and of all of them in memory. */
  u8 many, size, room;
  u32 span;
  u8 op;
  /** FLAT and so on; and whose memory it is. */
  u8 how, sfid;
  /** By slot 255: from the thread's `general` on. */
  bool stateless;
  /** The extended descriptor (where a state is) is in a0: at that byte. */
  bool in_a0;
  u8 a0;
  /** Bytes of the binding table, or of the states, to where its is. */
  u32 state;
  /** What's added to each address. */
  i64 more;
  /** The last buffer it went to (not of scratch memory): it's the same one if nothing was forgotten since, and it's found by the same way. */
  struct {
    u64 age, state, table;
    struct place place;
  } last;
};
/** What a send to memory says; false: it's in a0, or odd, or hardly ever asked for, and eu_memory() has to do it. */
bool eu_memory_of(const struct inst *i, u32 grfs, struct sending *m);
/** What carries it out: for any CPU, and for x86-64-v3. */
send_fn *eu_memory_any(const struct sending *m);
send_fn *eu_memory_v3(const struct sending *m);
