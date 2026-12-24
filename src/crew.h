// A few of the host's threads for work that's divided, and done before
// whoever asked goes on: so for everybody else the card is one thread still.
#pragma once
#include "b580.h"

/** Calls f with each of 0 to n - 1, in any order, by this thread and some others, and comes back when all are through. f may only compute, and copy between memory that's been found: nothing in it may ask for memory by an address, or say something. */
void crew(void (*f)(void *arg, u32 i), void *arg, u32 n);
/** How many threads that takes at the most, this one counted. */
u32 crew_size(void);
