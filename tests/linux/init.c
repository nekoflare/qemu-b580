// The first and only process of the VM that tests/linux.sh boots: loads the
// modules it finds in /modules, says what came of it, and powers off.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/module.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char arguments[4096];

/** A line for the console, which tests/linux.sh shows. */
static void __attribute__((format(printf, 1, 2))) tell(const char *fmt, ...) {
  char line[1024];
  va_list args;
  va_start(args, fmt);
  vsnprintf(line, sizeof line, fmt, args);
  va_end(args);
  dprintf(1, "init: %s\n", line);
}
static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static size_t read_file(const char *path, char *to, size_t size) {
  const int f = open(path, O_RDONLY | O_CLOEXEC);
  ssize_t n = f < 0 ? 0 : read(f, to, size - 1);
  if (f >= 0) close(f);
  if (n < 0) n = 0;
  to[n] = 0;
  while (n > 0 && to[n - 1] == '\n') to[--n] = 0;
  return (size_t)n;
}
/** What the kernel's command line has after `name=`, or NULL. */
static const char *argument(const char *name) {
  static char value[256];
  const size_t n = strlen(name);
  for (const char *a = arguments; *a != 0; a += strcspn(a, " "), a += strspn(a, " "))
    if (strncmp(a, name, n) == 0 && a[n] == '=') {
      snprintf(value, sizeof value, "%.*s", (int)strcspn(a + n + 1, " "), a + n + 1);
      return value;
    }
  return NULL;
}

/** Loads one, with what the command line has for it ("xe.guc_log_level=5"), as modprobe does. */
static void load(const char *file) {
  char path[300], name[100], parameters[1024] = "";
  snprintf(path, sizeof path, "/modules/%s", file);
  snprintf(name, sizeof name, "%.*s", (int)strcspn(file, "."), file);
  for (char *p = name; *p != 0; p++)
    if (*p == '-') *p = '_';
  const size_t n = strlen(name);
  for (const char *a = arguments; *a != 0; a += strcspn(a, " "), a += strspn(a, " "))
    if (strncmp(a, name, n) == 0 && a[n] == '.') {
      const size_t have = strlen(parameters);
      snprintf(parameters + have, sizeof parameters - have, "%.*s ", (int)strcspn(a + n + 1, " "), a + n + 1);
    }
  const int f = open(path, O_RDONLY | O_CLOEXEC);
  const double began = seconds();
  if (f < 0 || syscall(SYS_finit_module, f, parameters, strstr(file, ".ko.") != NULL ? MODULE_INIT_COMPRESSED_FILE : 0) != 0)
    tell("%s isn't loaded: %s", name, strerror(errno));
  else if (strcmp(name, "xe") == 0)
    tell("xe is loaded, in %.1f s", seconds() - began);
  if (f >= 0) close(f);
}

static void what_there_is(void) {
  char path[600], text[4096];
  struct stat s;
  // (The first PCI device of Intel's that's a B580.)
  DIR *d = opendir("/sys/bus/pci/devices");
  for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;) {
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/device", e->d_name);
    read_file(path, text, sizeof text);
    if (strcmp(text, "0xe20b") != 0) continue;
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/driver", e->d_name);
    const ssize_t n = readlink(path, text, sizeof text - 1);
    text[n < 0 ? 0 : n] = 0;
    tell("the card is %s, its driver %s", e->d_name, n < 0 ? "none" : strrchr(text, '/') + 1);
  }
  if (d != NULL) closedir(d);
  for (const char *const *p = (const char *const[]){"/dev/dri/card0", "/dev/dri/renderD128", "/dev/fb0", NULL}; *p != NULL; p++)
    tell("%s %s", *p, stat(*p, &s) == 0 ? "is there" : "isn't there");
  d = opendir("/sys/class/drm");
  for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;) {
    char mode[4096];
    snprintf(path, sizeof path, "/sys/class/drm/%s/status", e->d_name);
    if (read_file(path, text, sizeof text) == 0) continue;
    snprintf(path, sizeof path, "/sys/class/drm/%s/modes", e->d_name);
    read_file(path, mode, sizeof mode);
    mode[strcspn(mode, "\n")] = 0;
    tell("%s is %s %s", e->d_name, text, mode);
  }
  if (d != NULL) closedir(d);
}
/** What the command line has as cat=PATH,PATH: files of debugfs and sysfs. */
static void show(const char *paths) {
  char list[256], *rest = list, text[1 << 16];
  snprintf(list, sizeof list, "%s", paths);
  for (char *p; (p = strsep(&rest, ",")) != NULL;) {
    tell("%s:", p);
    const int f = open(p, O_RDONLY | O_CLOEXEC);
    for (ssize_t n; f >= 0 && (n = read(f, text, sizeof text)) > 0;)
      if (write(1, text, (size_t)n) < 0) break;
    if (f >= 0) close(f);
  }
}
static void run(const char *program) {
  const pid_t p = fork();
  if (p == 0) {
    execl(program, program, (char *)NULL);
    _exit(127);
  }
  int status = 0;
  waitpid(p, &status, 0);
  tell("%s ended with %d", program, WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status));
}

int main(void) {
  if (getpid() != 1) return fprintf(stderr, "this is for a VM of its own (tests/linux.sh)\n"), 2;
  mount("dev", "/dev", "devtmpfs", 0, NULL);
  mount("proc", "/proc", "proc", 0, NULL);
  mount("sys", "/sys", "sysfs", 0, NULL);
  mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
  const int console = open("/dev/console", O_RDWR);
  for (int i = 0; i < 3; i++) dup2(console, i);
  read_file("/proc/cmdline", arguments, sizeof arguments);

  char order[4096];
  read_file("/modules/order", order, sizeof order);
  for (char *rest = order, *m; (m = strsep(&rest, "\n")) != NULL;)
    if (*m != 0) load(m);
  const char *after = argument("after");
  sleep(after != NULL ? (unsigned)atoi(after) : 1);
  what_there_is();
  const char *cat = argument("cat");
  if (cat != NULL) show(cat);
  const char *test = argument("test");
  if (test != NULL) {
    char path[300];
    snprintf(path, sizeof path, "/%s", test);
    run(path);
  }
  tell("the end, after %.1f s", seconds());
  sync();
  reboot(RB_POWER_OFF);
  return 0;
}
