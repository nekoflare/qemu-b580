// The first and only process of the VM that tests/linux.sh boots: loads the
// modules it finds in /modules, says what came of it, and powers off.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/module.h>
#include <stdarg.h>
#include <stdbool.h>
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
  static char value[2048];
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

/** xe's own settings that have to be there before it takes the card ("configfs.gt_types_allowed=primary": no media GT). */
static bool configures(void) { return strstr(arguments, "configfs.") != NULL; }
static bool write_file(const char *path, const char *text) {
  const int f = open(path, O_WRONLY | O_CLOEXEC);
  const bool done = f >= 0 && write(f, text, strlen(text)) == (ssize_t)strlen(text);
  if (!done) tell("%s isn't written to %s: %s", text, path, strerror(errno));
  if (f >= 0) close(f);
  return done;
}
/** Where the card is on the bus: "0000:01:00.0", or NULL. */
static const char *card(void) {
  static char where[64];
  char path[600], id[16];
  DIR *d = opendir("/sys/bus/pci/devices");
  where[0] = 0;
  for (struct dirent *e; where[0] == 0 && d != NULL && (e = readdir(d)) != NULL;) {
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/device", e->d_name);
    read_file(path, id, sizeof id);
    if (strcmp(id, "0xe20b") == 0) snprintf(where, sizeof where, "%.60s", e->d_name);
  }
  if (d != NULL) closedir(d);
  return where[0] == 0 ? NULL : where;
}
static void configure(void) {
  const char *where = card();
  char at[200], path[300], value[256];
  if (where == NULL) return;
  mount("config", "/sys/kernel/config", "configfs", 0, NULL);
  snprintf(at, sizeof at, "/sys/kernel/config/xe/%s", where);
  if (mkdir(at, 0755) != 0) tell("%s isn't made: %s", at, strerror(errno));
  for (const char *a = arguments; *a != 0; a += strcspn(a, " "), a += strspn(a, " ")) {
    if (strncmp(a, "configfs.", 9) != 0) continue;
    a += 9;
    const int name = (int)strcspn(a, "= ");
    snprintf(path, sizeof path, "%s/%.*s", at, name, a);
    snprintf(value, sizeof value, "%.*s", (int)strcspn(a + name, " ") - 1, a + name + 1);
    write_file(path, value);
  }
  const double began = seconds();
  if (write_file("/sys/bus/pci/drivers/xe/bind", where)) tell("xe has the card, after %.1f s", seconds() - began);
}

static void what_there_is(void) {
  char path[600], text[4096];
  struct stat s;
  const char *where = card();
  snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/driver", where != NULL ? where : "-");
  const ssize_t n = readlink(path, text, sizeof text - 1);
  text[n < 0 ? 0 : n] = 0;
  tell("the card is %s, its driver %s", where != NULL ? where : "nowhere", n < 0 ? "none" : strrchr(text, '/') + 1);
  for (const char *const *p = (const char *const[]){"/dev/dri/card0", "/dev/dri/renderD128", "/dev/fb0", NULL}; *p != NULL; p++)
    tell("%s %s", *p, stat(*p, &s) == 0 ? "is there" : "isn't there");
  DIR *d = opendir("/sys/class/drm");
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
/** What the command line has as cat=PATH,PATH: files of debugfs and sysfs; those without a slash in front are of the card's in debugfs. */
static void show(const char *paths) {
  static char list[2048];
  char *rest = list, text[1 << 16], path[512];
  snprintf(list, sizeof list, "%s", paths);
  for (char *p; (p = strsep(&rest, ",")) != NULL;) {
    tell("%s:", p);
    snprintf(path, sizeof path, "%s%s", p[0] == '/' ? "" : "/sys/kernel/debug/dri/0000:01:00.0/", p);
    const int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) tell("%s isn't opened: %s", path, strerror(errno));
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
  if (configures()) write_file("/sys/bus/pci/drivers_autoprobe", "0");
  for (char *rest = order, *m; (m = strsep(&rest, "\n")) != NULL;)
    if (*m != 0) load(m);
  if (configures()) configure();
  const char *after = argument("after");
  sleep(after != NULL ? (unsigned)atoi(after) : 1);
  what_there_is();
  if (argument("again") != NULL) {
    // xe lets go of the card, and starts on it a second time, as the first left it.
    char at[64];
    snprintf(at, sizeof at, "%s", card() != NULL ? card() : "");
    write_file("/sys/bus/pci/drivers/xe/unbind", at);
    tell("xe has let go of the card, after %.1f s", seconds());
    write_file("/sys/bus/pci/drivers/xe/bind", at);
    tell("and has it again, after %.1f s", seconds());
    sleep(1);
    what_there_is();
  }
  const char *cat = argument("cat");
  if (cat != NULL) show(cat);
  const char *test = argument("test");
  if (test != NULL) {
    char path[300];
    snprintf(path, sizeof path, "/%s", test);
    run(path);
  }
  // (xe switches the display off when the machine goes: tests/linux.sh takes its picture now.)
  tell("a picture, please");
  sleep(1);
  tell("the end, after %.1f s", seconds());
  sync();
  reboot(RB_POWER_OFF);
  return 0;
}
