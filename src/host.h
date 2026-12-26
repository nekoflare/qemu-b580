// The host's own card of this architecture does what engines are for: a
// guest's batches are given to it as they are (native.c). The CPU keeps the
// books: whose context goes where, what's at which address, when it's done.
//
//   video memory    is the real card's, for the guest and for this one alike
//   address spaces  what a guest's page tables say, said again to xe: before
//                   each batch they're gone through, and what's another since
//                   the last time is mapped
//   contexts        each has a queue of the real card's, which keeps its state;
//                   what it had been told before its first batch there goes ahead
//                   of that. A context's image says which queue is its
//
// Batches with nothing to draw, dispatch or copy, before a context's first one
// that has, are carried out here: their state is in the context's image then,
// which drivers make other contexts of.
#pragma once
#include "engines.h"
#include "native.h"

struct host;
/** Before all else: video memory is made there. false: it can't be (told). */
bool host_open(struct card *c, u64 bytes);
u8 *host_vram(struct card *c);
/** Whether a batch in the context's own space goes there. It may only be asked where the ring starts one. */
bool host_takes(struct card *c, struct engine_state *e, u64 batch);
/** Gives it there; MORE, until it's done. */
enum result host_batch(struct card *c, struct engine_state *e, u64 batch);
/** It has a batch of the engine's. */
bool host_busy(struct card *c, const struct engine_state *e);
/**
 * The context that's on it is stopped, in the middle of a batch. That takes the host's card a while, in which it may still write to the guest's
 * memory: until host_ended() nobody hears that anything was reset, and the engine does nothing else.
 */
void host_stop(struct card *c, struct engine_state *e);
bool host_ended(struct card *c);
bool host_ending(const struct card *c, enum engine e);
/** The card is reset, and has no contexts any more. */
void host_reset(struct card *c);
/** Some of the guest's memory is about to be somewhere else in this process, or gone. */
void host_guest_goes(struct card *c);
/** What another process maps video memory by, and where in that it is. */
int host_file(struct card *c, u64 *offset);
/** How far its clock is ahead of the card's here, in ticks: batches read that one. */
u64 host_ticks_ahead(struct card *c);
void host_summary(struct card *c);
