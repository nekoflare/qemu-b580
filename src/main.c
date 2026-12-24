// b580: an Intel Arc B580 for QEMU, by its vfio-user-pci.
#define _GNU_SOURCE
#include "parts.h"
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t ends;
static volatile sig_atomic_t asked;
static void on_signal(int s) {
  if (s == SIGUSR1) asked = 1;
  else ends = 1;
}
/** How long the window may go without being looked at. */
enum { TURN = 10 * MS };

void work_add(struct card *c, bool (*f)(struct card *c)) {
  if (c->works == (int)COUNT(c->work)) bug("too much to do");
  c->work[c->works++] = f;
}
void card_reset(struct card *c) {
  engines_reset(c);
  render_reset(c);
  regs_reset(c);
  irq_reset(c);
  guc_reset(c, true);
  display_reset(c);
  tlb_forget_ggtt(c);
  tlb_forget(c, ONES, 0, ~0ull);
  pci_reset(c);
}

static _Noreturn void usage(int e) {
  fprintf(e == 0 ? stdout : stderr,
          "usage: b580 [OPTION]... SOCKET\n"
          "An Intel Arc B580 for QEMU. Start it, then QEMU with\n"
          "  -object memory-backend-memfd,id=ram,size=4G,share=on -machine q35,memory-backend=ram\n"
          "  -device '{\"driver\":\"vfio-user-pci\",\"socket\":{\"type\":\"unix\",\"path\":\"SOCKET\"}}'\n\n"
          "  --rom FILE          the option ROM\n"
          "  --window            shows the monitor in a window\n"
          "  --picture FILE      writes what the monitor shows there in the end, and at SIGUSR1\n"
          "  --fatal KIND        stops the card at the first that's said of a kind: wrong, danger, unknown\n"
          "  --verbose           says more\n");
  exit(e);
}

int main(int n, char **args) {
  static struct card card;
  struct card *c = &card;
  static const struct option options[] = {
      {"rom", required_argument, NULL, 'r'},     {"window", no_argument, NULL, 'w'},
      {"picture", required_argument, NULL, 'p'}, {"fatal", required_argument, NULL, 'f'},
      {"verbose", no_argument, NULL, 'v'},       {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };
  for (int o; (o = getopt_long(n, args, "vh", options, NULL)) != -1;) switch (o) {
    case 'r': c->o.rom = optarg; break;
    case 'w': c->o.window = true; break;
    case 'p': c->o.picture = optarg; break;
    case 'v': c->o.verbose = true; break;
    case 'f':
      if (strcmp(optarg, "wrong") == 0) c->o.fatal |= BIT(WRONG);
      else if (strcmp(optarg, "danger") == 0) c->o.fatal |= BIT(DANGER);
      else if (strcmp(optarg, "unknown") == 0) c->o.fatal |= BIT(UNKNOWN);
      else usage(2);
      break;
    case 'h': usage(0);
    default: usage(2);
    }
  if (optind != n - 1) usage(2);
  c->o.socket = args[optind];

  now_ns(c);
  mem_new(c);
  regs_new(c);
  pci_new(c);
  whole_new(c);
  gt_new(c);
  irq_new(c);
  guc_new(c);
  engines_new(c);
  render_new(c);
  eu_new(c);
  display_new(c);
  const int e = vfu_listen(c, c->o.socket);
  if (e != 0) {
    fprintf(stderr, "b580: %s: %s\n", c->o.socket, strerror(e));
    return 1;
  }
  const struct sigaction act = {.sa_handler = on_signal};
  sigaction(SIGINT, &act, NULL);
  sigaction(SIGTERM, &act, NULL);
  sigaction(SIGUSR1, &act, NULL);
  if (c->o.window && !window_open(c)) {
    fprintf(stderr, "b580: there's no window to be had\n");
    return 1;
  }
  fprintf(stderr, "an Arc B580 waits for QEMU at %s\n", c->o.socket);
  while (!ends) {
    bool more = false;
    for (int i = 0; i < c->works; i++) more |= c->work[i](c);
    i64 next = timers_run(c);
    if (c->o.window) {
      if (!window_turn(c)) break;
      if (next < 0 || next > TURN) next = TURN;
    }
    if (asked && c->o.picture != NULL) picture_write(c, c->o.picture);
    asked = 0;
    vfu_serve(c, more ? 0 : next);
  }
  if (c->o.picture != NULL) picture_write(c, c->o.picture);
  unlink(c->o.socket);
  say_summary(c);
  return 0;
}
