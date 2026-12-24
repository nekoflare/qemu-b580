// What --record writes down (src/record.c), where that isn't a drawing's memory
// as usual: null pages, memory of the machine's that goes meanwhile, and a
// context that was told of everything. The card is in this process.
// (tests/render_replay.test.sh has whole drawings recorded, and drawn again.)
#define _GNU_SOURCE
#include "../src/render.c"
#include "../src/engines.h"
#include "../src/gt.h"
#include "client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static struct card card;
static struct card *const c = &card;

enum { ROOT = 0x100000, L3 = 0x101000, L2 = 0x102000, L1 = 0x103000, L0 = 0x104000, BATCH = 0x200000 };
#define VA (1ull << 30)
#define SYSTEM (256 * MIB)
#define FOLDER "tmp/recorded-odd"
static const struct space space = {ROOT, 7};
static void entry(u64 at, u64 v) { memcpy(vram(c, at, 8, "the test"), &v, 8); }

/** A batch begins, and ends: whatever comes to pages between those is in the file, if there's any. */
static struct engine_state *begin(void) {
  struct engine_state *const e = state_of(c, RCS0);
  e->has_space = true;
  e->space = space;
  e->depth = 1;
  e->batch[0] = (struct place){VA, false};
  record_look(c, e);
  check(c->recording, "nothing's recorded");
  c->render->contexts[RCS0].draws++;
  return e;
}
static FILE *end(struct engine_state *e, u32 number) {
  e->depth = 0;
  record_look(c, e);
  check(!c->recording, "it's recorded still");
  char name[100];
  snprintf(name, sizeof name, FOLDER "/%05u-rcs0.b580", number);
  return fopen(name, "rb");
}

/** All of a null page is 0, and none of what's beside it in the host's memory, or of what was written there and is lost. */
static void null_pages(void) {
  u8 other[PAGE];
  memset(other, 0xa5, PAGE);
  check(space_write(c, &space, VA + PAGE, other, PAGE, "rcs0", NULL), "a null page isn't written");
  struct engine_state *const e = begin();
  u32 v = 0x11111111;
  check(space_write(c, &space, VA + PAGE + 2048, &v, 4, "rcs0", NULL), "a null page isn't written in its middle");
  check(space_read(c, &space, VA + 2 * PAGE + 2048, &v, 4, "rcs0", NULL) && v == 0, "a null page has %x", v);
  FILE *const f = end(e, 0);
  check(f != NULL, "there's no file");
  if (f == NULL) return;
  u64 head[3], piece[3];
  bool found = false;
  check(fread(head, 8, 3, f) == 3, "the file is too short");
  for (u64 k = 0; k < head[2] && fread(piece, 8, 3, f) == 3; k++) {
    if (piece[0] != VA + PAGE) continue;
    found = true;
    check(piece[1] == 2 * PAGE && (piece[2] & 2) != 0, "%llx bytes of null pages have something in them", (unsigned long long)piece[1]);
  }
  check(found, "null pages aren't in the file");
  fclose(f);
}

static void memory_that_goes(void) {
  const int fd = memfd_create("machine", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, MIB) != 0) bug("no memory");
  check(guest_map(c, SYSTEM, MIB, 0, fd, true) == 0, "the machine's memory isn't taken");
  struct engine_state *const e = begin();
  const u32 v = 5;
  check(space_write(c, &space, VA + 3 * PAGE, &v, 4, "rcs0", NULL), "the machine's memory isn't written");
  check(guest_unmap(c, SYSTEM, MIB, false) == 0, "it can't be taken away");
  FILE *const f = end(e, 1);
  check(f == NULL, "there's a file of memory that's gone");
  if (f != NULL) fclose(f);
}

/** There's room for all that a context may ever have been told. */
static void everything(void) {
  struct state *const s = &c->render->contexts[RCS0].state;
  memset(s->sent, 0xff, sizeof s->sent);
  memset(s->buffers, 1, sizeof s->buffers);
  s->elements_n = VERTEX_ELEMENTS;
  for (u32 at = 0; at < 0x8000; at += 4) {
    const struct reg *const r = reg_find(c, at);
    if (r != NULL && at != 0x4d0) poke(c, at, ~r->reset);
  }
  FILE *const f = end(begin(), 1);
  check(f != NULL, "there's no file of a context that was told everything");
  if (f != NULL) fclose(f);
}

int main(void) {
  mkdir("tmp", 0777);
  if (system("rm -rf " FOLDER) != 0 || mkdir(FOLDER, 0777) != 0) return 1;
  if (freopen("tmp/record-card.txt", "w", stderr) == NULL) return 1;
  VRAM = 1 * GIB;
  c->o.record = FOLDER;
  card_new(c);
  const u16 command = 6;
  config_write(c, 4, &command, 2);
  poke(c, 0x4804, 2);
  entry(ROOT, L3 | 3);
  entry(L3, L2 | 3);
  entry(L2 + 8, L1 | 3);
  entry(L1, L0 | 3);
  entry(L0, BATCH | 0x803);
  entry(L0 + 8, 0x203);
  entry(L0 + 16, 0x203);
  entry(L0 + 24, SYSTEM | 0xb);
  null_pages();
  memory_that_goes();
  everything();
  return checks_failed != 0;
}
