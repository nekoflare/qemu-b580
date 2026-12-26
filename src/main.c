// b580: an Intel Arc B580 for QEMU, by its vfio-user-pci.
#define _GNU_SOURCE
#include "host.h"
#include "parts.h"
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

static volatile sig_atomic_t ends;
static volatile sig_atomic_t asked, plugs;
static void on_signal(int s) {
  if (s == SIGUSR1) asked = 1;
  else if (s == SIGUSR2) plugs = 1;
  else ends = 1;
}
/** How long the window may go without being looked at. */
enum { TURN = 10 * MS };

/** The option ROM of our own, beside the program; NULL: it wasn't made. */
static const char *own_rom(void) {
  static char path[4096];
  static const char name[] = "rom/b580.rom";
  const ssize_t n = readlink("/proc/self/exe", path, sizeof path - sizeof name);
  char *end = n > 0 ? memrchr(path, '/', (size_t)n) : NULL;
  if (end == NULL) return NULL;
  strcpy(end + 1, name);
  return access(path, R_OK) == 0 ? path : NULL;
}

static _Noreturn void usage(int e) {
  fprintf(e == 0 ? stdout : stderr,
          "usage: b580 [OPTION]... SOCKET\n"
          "An Intel Arc B580 for QEMU. Start it, then QEMU with\n"
          "  -object memory-backend-memfd,id=ram,size=4G,share=on -machine q35,memory-backend=ram\n"
          "  -device '{\"driver\":\"vfio-user-pci\",\"socket\":{\"type\":\"unix\",\"path\":\"SOCKET\"}}'\n\n"
          "  --rom FILE          the option ROM (rom/b580.rom beside this program, if make rom has made it; none: without one)\n"
          "                      A file without a driver for UEFI gets that one's: Intel's data for the card, which Windows' driver wants\n"
          "  --window            shows the monitor in a window\n"
          "  --input SOCKET      what's typed and clicked in the window goes to the guest, by QEMU's -qmp unix:SOCKET,server=on,wait=off\n"
          "  --power-button      with --input: closing the window presses the machine's power button, and only closing it again ends the card\n"
          "  --monitor KIND      what's plugged in: hdmi (as it is unless said), dp, none; SIGUSR2 pulls its cable, or puts it in again\n"
          "  --monitor-size SIZE the most it shows: 2560x1440 (as it is unless said) or 1920x1080, which it does at 60, 85 and 100 Hz\n"
          "  --picture FILE      writes what the monitor shows there in the end, and at SIGUSR1\n"
          "  --fatal KIND        stops the card at the first that's said of a kind: wrong, danger, unknown\n"
          "  --bar2 SIZE         how large BAR 2 is, the window to video memory: 256M to 16G (as it is unless said)\n"
          "  --vram SIZE         how much video memory there is: 1G to 12G (as it is unless said)\n"
          "  --explain           says what's behind a message, too (--messages: all of that, and ends)\n"
          "  --shaders HOW       which threads of a shader are looked at closely: some (the first ones), all (slow), none\n"
          "  --gpu[=NAME]        shaders run on the host's GPU, too, by Vulkan: the first real one, or the one whose name has NAME in it\n"
          "  --native[=PATH]     has the host's own card of this kind (/dev/dri/renderD128) draw, compute and copy, through Linux's xe driver,\n"
          "                      with video memory of its, 8G of it unless --vram says otherwise\n"
          "  --trace             says every access to a register, the GGTT and configuration space, in words\n"
          "  --watch-ggtt        looks at each write of an entry of the GGTT (that enough is waited for, Wa_22019338487), 80 us each\n"
          "  --guc-log           says what the driver tells GuC and what it answers; with --ucode, what it writes to its log\n"
          "  --guc-accesses FILE writes every access of GuC's own code (--ucode) to registers and memory into a file\n"
          "  --ucode             runs GuC's own code, the file the driver loads, instead of what's done here in its place\n"
          "  --ucode=any         the same with a GuC that isn't known here, as other drivers bring: code of the guest's choosing\n"
          "  --record FOLDER     as long as there's such a folder, batches that draw or compute are written into it, with their memory\n"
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
      {"explain", no_argument, NULL, 'e'},       {"messages", no_argument, NULL, 'M'},
      {"trace", no_argument, NULL, 't'},         {"monitor", required_argument, NULL, 'o'},
      {"native", optional_argument, NULL, 'N'},
      {"monitor-size", required_argument, NULL, 'z'},
      {"verbose", no_argument, NULL, 'v'},       {"input", required_argument, NULL, 'i'},
      {"power-button", no_argument, NULL, 'P'},
      {"help", no_argument, NULL, 'h'},          {"watch-ggtt", no_argument, NULL, 'g'},
      {"shaders", required_argument, NULL, 's'}, {"ucode", optional_argument, NULL, 'u'},
      {"guc-accesses", required_argument, NULL, 'a'}, {"gpu", optional_argument, NULL, 'G'},
      {"guc-log", no_argument, NULL, 'l'},       {"record", required_argument, NULL, 'R'},
      {NULL, 0, NULL, 0},
  };
  bool vram_said = false;
  for (int o; (o = getopt_long(n, args, "vh", options, NULL)) != -1;) switch (o) {
    case 'r': c->o.rom = optarg; break;
    case 'w': c->o.window = true; break;
    case 'i': c->o.input = optarg; break;
    case 'P': c->o.power_button = true; break;
    case 'p': c->o.picture = optarg; break;
    case 'v': c->o.verbose = true; break;
    case 't': c->o.trace = c->o.guc_log = c->o.watch_ggtt = true; break;
    case 'l': c->o.guc_log = true; break;
    case 'G':
      c->o.gpu = true;
      c->o.gpu_name = optarg;
      break;
    case 'g': c->o.watch_ggtt = true; break;
    case 'R': c->o.record = optarg; break;
    case 'o':
      if (strcmp(optarg, "hdmi") == 0) c->o.monitor = MONITOR_HDMI;
      else if (strcmp(optarg, "dp") == 0) c->o.monitor = MONITOR_DP;
      else if (strcmp(optarg, "none") == 0) c->o.monitor = MONITOR_NONE;
      else usage(2);
      break;
    case 'z':
      c->o.monitor_1080 = strcmp(optarg, "1920x1080") == 0;
      if (!c->o.monitor_1080 && strcmp(optarg, "2560x1440") != 0) usage(2);
      break;
    case 'N': c->o.native = optarg != NULL ? optarg : "/dev/dri/renderD128"; break;
    case 'u':
      if (optarg != NULL && strcmp(optarg, "any") != 0) {
        fprintf(stderr, "--ucode takes nothing, or =any\n");
        return 2;
      }
      c->o.ucode = true;
      c->o.ucode_any = optarg != NULL;
      break;
    case 'a': c->o.guc_accesses = optarg; break;
    case 'e': c->o.explain = true; break;
    case 'M': explain_all(); return 0;
    case 's':
      if (strcmp(optarg, "all") == 0) c->o.shaders = SHADERS_ALL;
      else if (strcmp(optarg, "none") == 0) c->o.shaders = SHADERS_NONE;
      else if (strcmp(optarg, "some") != 0) usage(2);
      break;
    case 'b':
      c->o.bar2 = size_of(optarg);
      if (c->o.bar2 < 256 * MIB || c->o.bar2 > 16 * GIB || (c->o.bar2 & (c->o.bar2 - 1)) != 0) usage(2);
      break;
    case 'm':
      VRAM = size_of(optarg);
      vram_said = true;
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
  if (c->o.native != NULL && !vram_said) VRAM = 8 * GIB;
  if (c->o.native != NULL && (c->o.gpu || c->o.record != NULL)) usage(2);
  if (optind != n - 1 || (c->o.input != NULL && !c->o.window) || (c->o.power_button && c->o.input == NULL)) usage(2);
  c->o.socket = args[optind];
  c->o.own_rom = own_rom();
  if (c->o.rom == NULL) c->o.rom = c->o.own_rom;
  else if (strcmp(c->o.rom, "none") == 0) c->o.rom = NULL;

  card_new(c);
  gpu_start(c);
  const int e = vfu_listen(c, c->o.socket);
  if (e != 0) {
    fprintf(stderr, "b580: %s: %s\n", c->o.socket, strerror(e));
    return 1;
  }
  const struct sigaction act = {.sa_handler = on_signal};
  sigaction(SIGINT, &act, NULL);
  sigaction(SIGTERM, &act, NULL);
  sigaction(SIGUSR1, &act, NULL);
  sigaction(SIGUSR2, &act, NULL);
  // (They come while the card waits, and at no other time: vfu_serve.)
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGUSR1);
  sigaddset(&signals, SIGUSR2);
  sigaddset(&signals, SIGUSR2);
  sigprocmask(SIG_BLOCK, &signals, NULL);
  if (c->o.input != NULL && !input_open(c, c->o.input)) {
    fprintf(stderr, "b580: %s: %s\n", c->o.input, strerror(ENAMETOOLONG));
    return 1;
  }
  if (c->o.window && !window_open(c)) {
    fprintf(stderr, "b580: there's no window to be had\n");
    return 1;
  }
  fprintf(stderr, "an Arc B580 waits for QEMU at %s\n", c->o.socket);
  // (The kernel lets sleeps last 50 us longer than they were asked for, which is longer than most of what the card waits for.)
  prctl(PR_SET_TIMERSLACK, 1000);
  const char *why = "it was told to, by a signal";
  while (!ends) {
    i64 next = card_turn(c);
    if (c->o.window) {
      if (!window_waits(c)) {
        if (!window_turn(c)) {
          if (!c->o.power_button || !input_power(c)) {
            why = "its window was closed";
            break;
          }
          fprintf(stderr, "the window was closed: that's the machine's power button. Closing it again cuts the power\n");
        }
        input_turn(c);
      }
      if (next < 0 || next > TURN) next = TURN;
    }
    if (asked && c->o.picture != NULL) picture_write(c, c->o.picture);
    asked = 0;
    if (plugs) display_plug(c, !display_plugged(c));
    plugs = 0;
    vfu_serve(c, next);
  }
  // (Alt and F4 may have closed the window: the guest isn't to go on with them down.)
  input_release(c);
  input_turn(c);
  if (c->o.picture != NULL) picture_write(c, c->o.picture);
  fprintf(stderr, "the card ends: %s\n", why);
  vfu_end(c);
  unlink(c->o.socket);
  say_summary(c, true);
  gpu_summary(c);
  host_summary(c);
  gpu_end(c);
  return 0;
}
