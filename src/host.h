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
#include "parts.h"

struct host;
struct engine_state;
/** Before all else: video memory is made there. false: it can't be (told). */
bool host_open(struct card *c, u64 bytes);
u8 *host_vram(struct card *c);
/** Whether a batch in the context's own space goes there. It may only be asked where the ring starts one. */
bool host_takes(struct card *c, struct engine_state *e, u64 batch);
/**
 * A command that changes the context's state was carried out here, out of the ring or a batch of the kernel's: Windows' driver sets bases there
 * for its next batch. The real card has the context, and hears of it with that batch.
 */
void host_heard(struct card *c, struct engine_state *e, const u32 *words, u32 n);
/** Something was drawn, dispatched or copied here, though there's a card for it. */
void host_not(struct card *c);
/** Gives it there; MORE, until it's done. */
enum result host_batch(struct card *c, struct engine_state *e, u64 batch);
/** It has a batch of the engine's. */
bool host_busy(struct card *c, const struct engine_state *e);
/** The engine waits for it: for that, or for page tables before it. */
bool host_waits(struct card *c, const struct engine_state *e);
/** An eventfd that's readable once something it had is over, for who sleeps meanwhile: engines_host_woke() then. -1: there's no card of the host's. */
int host_wakes(struct card *c);
/** Whether something is that an engine waits for, for who's awake: it costs next to nothing to ask. */
bool host_said(struct card *c);
/**
 * The context that's on it is stopped, in the middle of a batch. That takes the host's card a while, in which it may still write to the guest's
 * memory: until host_ended() nobody hears that anything was reset, and the engine does nothing else.
 */
void host_stop(struct card *c, struct engine_state *e);
bool host_ended(struct card *c);
bool host_ending(const struct card *c, enum engine e);
/** Whether something was stopped by a reset, and isn't gone yet. */
bool host_resets(struct card *c);
/** The card is reset, and has no contexts any more. */
void host_reset(struct card *c);
/** Some of the guest's memory is about to be somewhere else in this process, or gone. */
void host_guest_goes(struct card *c);
/** What another process maps video memory by, and where in that it is. */
int host_file(struct card *c, u64 *offset);
/** How far its clock is ahead of the card's here, in ticks: batches read that one. */
u64 host_ticks_ahead(struct card *c);
/**
 * Pages of video memory that somebody here is to look at, all at once, whatever form the card has them in: it brings them into this
 * process's memory. *at[i], where they are in host_vram(), become where they will be once host_fetched() says so; one fetch at a time.
 * false: they stay where they are, which the CPU reads slowly.
 */
bool host_fetch(struct card *c, const u8 ***at, const u32 *n, u32 lists);
bool host_fetched(struct card *c, bool wait);
void host_summary(struct card *c);
