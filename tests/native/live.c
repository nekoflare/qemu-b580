// The outer VM's part of live.sh: a card that has its batches carried out by this
// machine's, a VM with that, and what came of it into /tmp, which goes home.
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char append[4096], options[1024];
static void words(const char *path, char *to, size_t room) {
  FILE *f = fopen(path, "r");
  if (f == NULL) return;
  to[fread(to, 1, room - 1, f)] = 0;
  fclose(f);
}
static pid_t start(char **args, const char *log) {
  const pid_t p = fork();
  if (p != 0) return p;
  if (log != NULL) {
    const int f = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    dup2(f, 1), dup2(f, 2);
  }
  execv(args[0], args);
  perror(args[0]);
  _exit(127);
}
int main(void) {
  words("/in/append", append, sizeof append);
  words("/in/options", options, sizeof options);
  setenv("NO_COLOR", "1", 1);
  setvbuf(stdout, NULL, _IOLBF, 0);
  // (A window nobody sees, for what it takes; and a picture of what's on the monitor when the inner one asks for it.)
  setenv("SDL_VIDEO_DRIVER", "dummy", 1);
  setenv("SDL_RENDER_DRIVER", "software", 1);
  char *card[32] = {"/b580", "--native", "--verbose", "--window", "--picture", "/tmp/inner.ppm"};
  int n = 6;
  for (char *w = strtok(options, " "); w != NULL && n < 30; w = strtok(NULL, " ")) card[n++] = w;
  card[n] = "/in/card";
  const int disk = open("/in/disk", O_RDWR | O_CREAT, 0644);
  if (disk < 0 || ftruncate(disk, 1 << 30) != 0) return perror("/in/disk"), 1;
  const pid_t b580 = start(card, "/tmp/card.txt");
  for (int i = 0; access("/in/card", F_OK) != 0; i++) {
    if (i == 1000 || waitpid(b580, NULL, WNOHANG) != 0) return fprintf(stderr, "live: there's no card\n"), 1;
    usleep(10000);
  }
  printf("live: the card is there\n");
  const pid_t vm = start((char *[]){"/qemu", "-L", "/bios", "-M", "q35,memory-backend=ram", "-enable-kvm", "-cpu", "host", "-smp", "2", "-m", "3G", "-no-reboot",
      "-nodefaults", "-display", "none", "-audio", "none", "-vga", "none", "-serial", "file:/tmp/serial.txt",
      "-object", "memory-backend-memfd,id=ram,size=3G,share=on", "-device", "pcie-root-port,id=port1,chassis=1",
      "-device", "{\"driver\":\"vfio-user-pci\",\"bus\":\"port1\",\"socket\":{\"type\":\"unix\",\"path\":\"/in/card\"}}",
      "-drive", "if=virtio,format=raw,file=/in/disk", "-kernel", "/in/kernel", "-initrd", "/in/initrd", "-append", append, NULL}, "/tmp/qemu.txt");
  // (As it comes: whoever looks on sees where it stands. And no longer than was asked for.)
  int s = 0;
  const char *const most = getenv("seconds");
  const int until = (most != NULL ? atoi(most) : 60) * 50;
  bool traces = false;
  for (int i = 0; i < n; i++) traces |= strcmp(card[i], "--trace") == 0;
  static struct {
    const char *path, *who;
    long at;
  } logs[] = {{"/tmp/serial.txt", "in", 0}, {"/tmp/card.txt", "card", 0}, {"/tmp/qemu.txt", "qemu", 0}};
  for (int i = 0, over = 0; !over; i++) {
    over = waitpid(vm, &s, WNOHANG) != 0;
    if (!over && i == until) printf("live: it hasn't ended, and is ended\n"), kill(vm, SIGKILL);
    for (int k = 0; k < 3; k++) {
      // (A trace is for the file alone.)
      if (k == 1 && traces) continue;
      FILE *f = fopen(logs[k].path, "r");
      if (f == NULL) continue;
      static char line[1000];
      fseek(f, logs[k].at, SEEK_SET);
      while (fgets(line, sizeof line, f) != NULL && strchr(line, '\n') != NULL) {
        printf("%s: %s", logs[k].who, line);
        logs[k].at = ftell(f);
        // (Kept: it writes another one as it ends, when the monitor is dark.)
        if (k == 0 && strstr(line, "a picture, please") != NULL) kill(b580, SIGUSR1), usleep(500000), rename("/tmp/inner.ppm", "/tmp/monitor.ppm");
      }
      fclose(f);
    }
    fflush(stdout);
    usleep(20000);
  }
  printf("live: the inner VM ended with %d\n", WIFEXITED(s) ? WEXITSTATUS(s) : -WTERMSIG(s));
  kill(b580, SIGTERM);
  waitpid(b580, &s, 0);
  printf("live: its card ended with %d\n", WIFEXITED(s) ? WEXITSTATUS(s) : -WTERMSIG(s));
  // What the inner one wrote to its disk, up to the last of it.
  off_t end = 0;
  for (off_t at = 0; (at = lseek(disk, at, SEEK_DATA)) >= 0;) end = at = lseek(disk, at, SEEK_HOLE);
  const int out = open("/tmp/files.cpio", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  static char some[1 << 20];
  for (off_t at = 0; at < end;) {
    const ssize_t k = pread(disk, some, sizeof some, at);
    if (k <= 0 || write(out, some, (size_t)k) != k) break;
    at += k;
  }
  return 0;
}
