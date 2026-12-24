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
          "  --bar2 SIZE         how large BAR 2 is, the window to video memory: 256M to 16G (as it is unless said)\n"
          "  --vram SIZE         how much video memory there is: 1G to 12G (as it is unless said)\n"
          "  --trace             says every access to a register, the GGTT and configuration space, in words\n"
          "  --verbose           says more\n");
  exit(e);
}

/** "256M", "16G": 0 if it's none. */
static u64 size_of(const char *text) {
  char *end;
  const u64 v = strtoull(text, &end, 10);
  if (end == text || v > 1024 * 1024 || end[0] == 0 || end[1] != 0) return 0;
  return end[0] == 'M' ? v * MIB : end[0] == 'G' ? v * GIB : 0;
}

int main(int n, char **args) {
  static struct card card;
  struct card *c = &card;
  static const struct option options[] = {
      {"rom", required_argument, NULL, 'r'},     {"window", no_argument, NULL, 'w'},
      {"picture", required_argument, NULL, 'p'}, {"fatal", required_argument, NULL, 'f'},
      {"bar2", required_argument, NULL, 'b'},    {"vram", required_argument, NULL, 'm'},
      {"trace", no_argument, NULL, 't'},         {"verbose", no_argument, NULL, 'v'},
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };
  for (int o; (o = getopt_long(n, args, "vh", options, NULL)) != -1;) switch (o) {
    case 'r': c->o.rom = optarg; break;
    case 'w': c->o.window = true; break;
    case 'p': c->o.picture = optarg; break;
    case 'v': c->o.verbose = true; break;
    case 't': c->o.trace = true; break;
    case 'b':
      c->o.bar2 = size_of(optarg);
      if (c->o.bar2 < 256 * MIB || c->o.bar2 > 16 * GIB || (c->o.bar2 & (c->o.bar2 - 1)) != 0) usage(2);
      break;
    case 'm':
      VRAM = size_of(optarg);
      if (VRAM < GIB || VRAM > 12 * GIB || VRAM % GIB != 0) usage(2);
      break;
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

  card_new(c);
  const int e = vfu_listen(c, c->o.socket);
  if (e != 0) {
    fprintf(stderr, "b580: %s: %s\n", c->o.socket, strerror(e));
    return 1;
  }
  const struct sigaction act = {.sa_handler = on_signal};
  sigaction(SIGINT, &act, NULL);
  sigaction(SIGTERM, &act, NULL);
  sigaction(SIGUSR1, &act, NULL);
  // (They come while the card waits, and at no other time: vfu_serve.)
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGUSR1);
  sigprocmask(SIG_BLOCK, &signals, NULL);
  if (c->o.window && !window_open(c)) {
    fprintf(stderr, "b580: there's no window to be had\n");
    return 1;
  }
  fprintf(stderr, "an Arc B580 waits for QEMU at %s\n", c->o.socket);
  while (!ends) {
    i64 next = card_turn(c);
    if (c->o.window) {
      if (!window_turn(c)) break;
      if (next < 0 || next > TURN) next = TURN;
    }
    if (asked && c->o.picture != NULL) picture_write(c, c->o.picture);
    asked = 0;
    vfu_serve(c, next);
  }
  if (c->o.picture != NULL) picture_write(c, c->o.picture);
  unlink(c->o.socket);
  say_summary(c);
  return 0;
}
