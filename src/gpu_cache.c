// What was compiled, on disk: files in $XDG_CACHE_HOME/qemu-b580/pipelines
// (~/.cache/...), or in $GPU_CACHE (none: nothing's kept). There are two kinds,
// translations of the guest's programs to SPIR-V (gpu.c), and what the host's
// driver made of those (gpu_device.c). Each is named by a SHA-256 of all that it
// comes from, the translator and the driver, too. So a file never gets old:
// another program, or another driver, has another name; and a guest can't make
// one that's taken for another's.
//
// Both are code, which nobody can look through. So the folder and the files
// have to be this user's, and nobody else may be able to write there: then only
// who could change this program as well can have put something there. What a
// crash or a full disk leaves is found out by a hash of all of it, and what's
// read is looked at for sense by those who asked.
//
// A file is written beside its place and then moved there, whole: several cards
// may do so at once. If there's too much, what wasn't used for the longest time
// goes.
#define _GNU_SOURCE
#include "gpu_cache.h"
#include "guc.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct head {
  char magic[8];
  u64 size;
  u8 name[32], hash[32];
};
static const char MAGIC[8] = {'B', '5', '8', '0', 'p', 'i', 'p', 'e'};
enum { NAME = 65, ONE_MOST = 32 << 20, FILES_MOST = 1 << 16, UNFINISHED_S = 3600 };
static struct {
  pthread_mutex_t lock;
  bool looked;
  int folder;
  /** How much there is, by what was counted at the start and written since; and may be. */
  u64 bytes, most;
} it = {PTHREAD_MUTEX_INITIALIZER, false, -1, 0, 256 << 20};

/** This user's alone. */
static bool ours(const struct stat *s) { return s->st_uid == geteuid() && (s->st_mode & (S_IWGRP | S_IWOTH)) == 0; }
static bool is_name(const char *s) { return strlen(s) == NAME - 1 && strspn(s, "0123456789abcdef") == NAME - 1; }

/** Makes the folders of a path that aren't there: this user's alone. */
static void folders(char *path) {
  for (char *p = path + 1;; p++) {
    if (*p != '/' && *p != 0) continue;
    const char was = *p;
    *p = 0;
    mkdir(path, 0700);
    *p = was;
    if (was == 0) return;
  }
}
struct old {
  struct timespec at;
  u64 bytes;
  char name[NAME];
};
static int older(const void *a, const void *b) {
  const struct timespec *const x = &((const struct old *)a)->at, *const y = &((const struct old *)b)->at;
  if (x->tv_sec != y->tv_sec) return x->tv_sec < y->tv_sec ? -1 : 1;
  return x->tv_nsec < y->tv_nsec ? -1 : x->tv_nsec > y->tv_nsec;
}
/** Counts what's there. If it's too much, the oldest go until a quarter is free. Files that aren't of here aren't touched. */
static void count(void) {
  const int fd = openat(it.folder, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  DIR *const d = fd < 0 ? NULL : fdopendir(fd);
  if (d == NULL) {
    if (fd >= 0) close(fd);
    return;
  }
  struct old *all = NULL;
  u32 n = 0, room = 0;
  it.bytes = 0;
  for (const struct dirent *e; (e = readdir(d)) != NULL && n < FILES_MOST;) {
    struct stat s;
    const bool unfinished = strncmp(e->d_name, ".new-", 5) == 0;
    if ((!unfinished && !is_name(e->d_name)) || fstatat(it.folder, e->d_name, &s, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(s.st_mode)) continue;
    if (unfinished) {
      // (Whoever wrote it is long gone.)
      if (s.st_mtim.tv_sec + UNFINISHED_S < time(NULL)) unlinkat(it.folder, e->d_name, 0);
      continue;
    }
    if (n == room) {
      struct old *const more = realloc(all, (room = room * 2 + 256) * sizeof *all);
      if (more == NULL) break;
      all = more;
    }
    all[n].at = s.st_mtim;
    all[n].bytes = (u64)s.st_size;
    memcpy(all[n++].name, e->d_name, NAME);
    it.bytes += (u64)s.st_size;
  }
  closedir(d);
  if (it.bytes > it.most && n > 0) {
    qsort(all, n, sizeof *all, older);
    for (u32 i = 0; i < n && it.bytes > it.most / 4 * 3; i++)
      if (unlinkat(it.folder, all[i].name, 0) == 0 || errno == ENOENT) it.bytes -= all[i].bytes;
  }
  free(all);
}
/** The folder; -1: there's none that may be used. */
static int folder(void) {
  if (it.looked) return it.folder;
  it.looked = true;
  const char *const said = getenv("GPU_CACHE"), *const cache = getenv("XDG_CACHE_HOME"), *const home = getenv("HOME");
  char path[4096];
  int n;
  if (said != NULL && strcmp(said, "none") == 0) return -1;
  if (said != NULL && said[0] != 0) n = snprintf(path, sizeof path, "%s", said);
  else if (cache != NULL && cache[0] == '/') n = snprintf(path, sizeof path, "%s/qemu-b580/pipelines", cache);
  else if (home != NULL && home[0] == '/') n = snprintf(path, sizeof path, "%s/.cache/qemu-b580/pipelines", home);
  else return -1;
  if (n < 0 || (size_t)n >= sizeof path) return -1;
  folders(path);
  const int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  struct stat s;
  if (fd < 0) {
    fprintf(stderr, "b580: --gpu: %s: %s: what's compiled isn't kept for the next time\n", path, strerror(errno));
    return -1;
  }
  if (fstat(fd, &s) != 0 || !ours(&s)) {
    fprintf(stderr, "b580: --gpu: %s isn't this user's alone to write to: what's compiled isn't kept there, and nothing's taken from there\n", path);
    close(fd);
    return -1;
  }
  it.folder = fd;
  count();
  return fd;
}
void gpu_cache_anew(u64 most) {
  pthread_mutex_lock(&it.lock);
  if (it.folder >= 0) close(it.folder);
  it.folder = -1;
  it.looked = false;
  it.most = most;
  pthread_mutex_unlock(&it.lock);
}

static void spell(const u8 name[32], char to[NAME]) {
  for (int i = 0; i < 32; i++) snprintf(to + 2 * i, 3, "%02x", name[i]);
}
static bool read_all(int fd, void *to, u64 n) {
  for (u64 at = 0; at < n;) {
    const ssize_t got = read(fd, (u8 *)to + at, n - at);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return false;
    at += (u64)got;
  }
  return true;
}
static bool write_all(int fd, const void *from, u64 n) {
  for (u64 at = 0; at < n;) {
    const ssize_t did = write(fd, (const u8 *)from + at, n - at);
    if (did < 0 && errno == EINTR) continue;
    if (did <= 0) return false;
    at += (u64)did;
  }
  return true;
}
void *gpu_cache_get(const u8 name[32], u64 *n) {
  char path[NAME];
  spell(name, path);
  pthread_mutex_lock(&it.lock);
  const int in = folder(), fd = in < 0 ? -1 : openat(in, path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  pthread_mutex_unlock(&it.lock);
  if (fd < 0) return NULL;
  struct stat s;
  struct head h;
  void *data = NULL;
  u8 hash[32];
  if (fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && ours(&s) && s.st_size > (off_t)sizeof h && s.st_size <= ONE_MOST && read_all(fd, &h, sizeof h) &&
      memcmp(h.magic, MAGIC, sizeof MAGIC) == 0 && h.size == (u64)s.st_size - sizeof h && memcmp(h.name, name, 32) == 0 && (data = malloc(h.size)) != NULL &&
      read_all(fd, data, h.size)) {
    // (Of the copy that's used, whatever somebody does to the file.)
    sha256(data, h.size, hash);
    if (memcmp(hash, h.hash, sizeof hash) == 0) {
      // It was of use: so it isn't old.
      futimens(fd, NULL);
      close(fd);
      *n = h.size;
      return data;
    }
  }
  free(data);
  close(fd);
  return NULL;
}
void gpu_cache_put(const u8 name[32], const void *data, u64 n) {
  static _Atomic u32 many;
  if (n == 0 || n > ONE_MOST - sizeof(struct head)) return;
  char path[NAME], new[64];
  spell(name, path);
  snprintf(new, sizeof new, ".new-%d-%u", (int)getpid(), atomic_fetch_add(&many, 1));
  struct head h = {.size = n};
  memcpy(h.magic, MAGIC, sizeof MAGIC);
  memcpy(h.name, name, sizeof h.name);
  sha256(data, n, h.hash);
  pthread_mutex_lock(&it.lock);
  const int in = folder(), fd = in < 0 ? -1 : openat(in, new, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd >= 0) {
    const bool good = write_all(fd, &h, sizeof h) && write_all(fd, data, n);
    if (close(fd) != 0 || !good || renameat(in, new, in, path) != 0) unlinkat(in, new, 0);
    else if ((it.bytes += sizeof h + n) > it.most) count();
  }
  pthread_mutex_unlock(&it.lock);
}
