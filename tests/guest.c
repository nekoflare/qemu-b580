// The machine's memory as the card sees it: in several pieces, not shared,
// taken away, and in a file that becomes shorter. (The card is in this
// process.)
#define _GNU_SOURCE
#include "client.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int memory(u64 size) {
  const int f = memfd_create("some", MFD_CLOEXEC);
  check(ftruncate(f, (off_t)size) == 0, "no memory");
  return f;
}
int main(void) {
  static struct card card;
  struct card *c = &card;
  // (What it says isn't looked at here.)
  if (freopen("tmp/guest-card.txt", "w", stderr) == NULL) return 1;
  card_new(c);
  const int f = memory(8 * PAGE);
  const u32 word = 0x12345678;
  check(pwrite(f, &word, 4, 5 * PAGE) == 4, "nothing's written");

  check(guest_map(c, 0x100000, 4 * PAGE, 0, dup(f), true) == 0, "a piece");
  check(guest_map(c, 0x104000, 2 * PAGE, 4 * PAGE, dup(f), false) == 0, "a second one, only to be read");
  check(guest_map(c, 0x200000, PAGE, 0, -1, true) == 0, "one that isn't shared");
  check(guest(c, 0x105000, 4, false, "it") == NULL, "it isn't a bus master, and reaches memory");
  config_write(c, 4, (u8[]){6, 0}, 2);
  const u32 *w = (const u32 *)guest(c, 0x105000, 4, false, "it");
  check(w != NULL && *w == word, "the second piece isn't what was written");
  check(guest(c, 0x105000, 4, true, "it") == NULL, "what's only to be read is written");
  check(guest(c, 0x103ffc, 8, false, "it") == NULL, "two pieces are one");
  check(guest(c, 0x105ffc, 4, false, "it") != NULL && guest(c, 0x105ffd, 4, false, "it") == NULL, "a piece's end");
  check(guest(c, 0xfffff, 1, false, "it") == NULL && guest(c, 0x106000, 1, false, "it") == NULL,
        "there's memory beside it");
  check(guest(c, 0x100000, ~0ull, false, "it") == NULL && guest(c, ~0ull, 1, false, "it") == NULL, "all there is");
  check(guest(c, 0x200000, 4, false, "it") == NULL, "memory that isn't shared");

  // By the GGTT, and gone while its entry is still there.
  ggtt_set(c, 7, 0x100000 | 1);
  u32 v = 5;
  check(ggtt_write(c, 7 * PAGE + 8, &v, 4, "it") && ggtt_read(c, 7 * PAGE + 8, &v, 4, "it") && v == 5,
        "memory by the GGTT");
  check(guest_unmap(c, 0x100000, 4 * PAGE, false) == 0, "it can't be taken away");
  check(!ggtt_read(c, 7 * PAGE + 8, &v, 4, "it"), "it's still there");

  // A file that's shorter now: what's gone is 0, and nobody dies of it.
  w = (const u32 *)guest(c, 0x105000, 4, false, "it");
  check(!guest_gone(c), "something's gone already");
  check(ftruncate(f, 0) == 0, "it doesn't become shorter");
  check(w != NULL && *(volatile const u32 *)w == 0 && guest_gone(c), "what's gone is still there");
  check(guest_unmap(c, 0, 0, true) == 0 && !guest_gone(c) && guest(c, 0x105000, 4, false, "it") == NULL,
        "all of it can't be taken away");

  // Huge pages, if this computer has some to give: pieces of them needn't begin where one does.
  const int huge = memfd_create("huge", MFD_CLOEXEC | MFD_HUGETLB);
  if (huge >= 0 && ftruncate(huge, 4 << 20) == 0) {
    const int e = guest_map(c, 0, 0xa0000, 0, dup(huge), true),
              e2 = guest_map(c, 0x100000, 0x300000, 0x100000, dup(huge), true);
    check((e == 0 || e == ENOMEM) && (e2 == 0 || e2 == ENOMEM), "huge pages: %d %d", e, e2);
    guest_unmap(c, 0, 0, true);
  }
  fflush(stderr);
  if (checks_failed == 0) return 0;
  printf("see tmp/guest-card.txt\n");
  return 1;
}
