// docs/messages.md and --explain: each of the entries is still a message's,
// and the page is what the program would write.
#include "client.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** All of src's, one after another, with strings that go on in the next line put together. */
static char *sources(void) {
  char *all = calloc(1, 8 << 20);
  size_t n = 0;
  DIR *d = opendir("src");
  for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL;) {
    char path[300];
    const char *dot = strrchr(e->d_name, '.');
    if (dot == NULL || strcmp(dot, ".c") != 0 || strcmp(e->d_name, "explain.c") == 0) continue;
    snprintf(path, sizeof path, "src/%s", e->d_name);
    FILE *f = fopen(path, "r");
    const size_t from = n, got = f != NULL ? fread(all + n, 1, (8 << 20) - n - 1, f) : 0;
    if (f != NULL) fclose(f);
    for (size_t i = from; i < from + got; i++) {
      if (all[i] == '"') {
        size_t j = i + 1;
        while (j < from + got && strchr(" \n", all[j]) != NULL) j++;
        if (j > i + 1 && all[j] == '"') {
          i = j;
          continue;
        }
      }
      all[n++] = all[i];
    }
    all[n] = 0;
  }
  if (d != NULL) closedir(d);
  return all;
}

int main(void) {
  char *all = sources();
  check(strlen(all) > 100000, "the sources aren't there");
  for (u32 i = 0; explained(i) != NULL; i++) check(strstr(all, explained(i)) != NULL, "no message has \"%s\" any more", explained(i));
  free(all);
  const char *program = getenv("B580");
  char command[300];
  snprintf(command, sizeof command, "%s --messages | cmp -s - docs/messages.md", program != NULL ? program : "./b580");
  check(system(command) == 0, "docs/messages.md isn't up to date: make docs/messages.md");

  struct client *k = client_start((const char *[]){"--explain", NULL});
  wr32(k, 0xa188, 1);
  check(client_said(k, "It's a masked register"), "nothing's explained");
  return client_end(k);
}
