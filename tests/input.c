// The window's keyboard and mouse: a card in this process, a window of SDL's
// dummy driver, which nobody sees, events as SDL gives them, and a stand-in
// for QEMU's QMP socket that writes down what it's told.
#define _GNU_SOURCE
#include "client.h"
#include "../src/parts.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#ifndef HAVE_SDL3
int main(void) {
  puts("there's no SDL3, so no window to type in");
  return 0;
}
#else
#include <SDL3/SDL.h>

static struct card card;
static char path[108];

// ------------------------------------------------------ QEMU's stand-in

static struct {
  int listening, client;
  /** It reads, and answers. */
  bool awake;
  /** Its machine has no tablet. */
  bool no_tablet;
  char line[8192];
  size_t n;
  /** All events so far, short: "+a -a @100,200 +left", and how many commands they came in. */
  char told[65536];
  int commands;
  /** How often its power button was pressed. */
  int powered;
} qemu = {.listening = -1, .client = -1};

static void qemu_starts(void) {
  struct sockaddr_un to = {.sun_family = AF_UNIX};
  strcpy(to.sun_path, path);
  unlink(path);
  qemu.listening = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  check(bind(qemu.listening, (struct sockaddr *)&to, sizeof to) == 0 && listen(qemu.listening, 1) == 0, "no socket at %s", path);
  qemu.awake = true;
}
static void qemu_ends(void) {
  if (qemu.client >= 0) close(qemu.client);
  close(qemu.listening);
  unlink(path);
  qemu.client = qemu.listening = -1;
  qemu.n = 0;
}
static void answer(const char *text) { check(send(qemu.client, text, strlen(text), MSG_NOSIGNAL) == (ssize_t)strlen(text), "it doesn't hear"); }
/** What follows `name` in p, up to a quote or a comma: "" if it's not there. */
static const char *value(const char *p, const char *end, const char *name, char *to) {
  const char *at = memmem(p, (size_t)(end - p), name, strlen(name));
  size_t n = 0;
  if (at != NULL)
    for (at += strlen(name); at + n < end && strchr("\",}", at[n]) == NULL && n < 31; n++) to[n] = at[n];
  to[n] = 0;
  return to;
}
static void command(const char *line) {
  if (strstr(line, "\"qmp_capabilities\"") != NULL) return answer("{\"return\": {}}\r\n");
  if (strstr(line, "{\"execute\":\"system_powerdown\"}") == line) {
    qemu.powered++;
    return answer("{\"return\": {}}\r\n");
  }
  check(strstr(line, "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{") == line, "a command that nobody knows: %s", line);
  qemu.commands++;
  if (qemu.no_tablet && strstr(line, "\"abs\"") != NULL)
    return answer("{\"error\": {\"class\": \"GenericError\", \"desc\": \"Input handler not found for event type \\\"abs\\\"\"}}\r\n");
  char kind[32], a[32], b[32];
  static char x[32];
  for (const char *p = line; (p = strstr(p, "{\"type\":\"")) != NULL;) {
    const char *end = strstr(p + 9, "}},{\"type\"");
    if (end == NULL) end = p + strlen(p);
    char *to = qemu.told + strlen(qemu.told);
    const size_t room = (size_t)(qemu.told + sizeof qemu.told - to);
    value(p, end, "{\"type\":\"", kind);
    if (strcmp(kind, "key") == 0)
      snprintf(to, room, " %c%s", value(p, end, "\"down\":", a)[0] == 't' ? '+' : '-', value(p, end, "\"type\":\"qcode\",\"data\":\"", b));
    else if (strcmp(kind, "btn") == 0)
      snprintf(to, room, " %c%s", value(p, end, "\"down\":", a)[0] == 't' ? '+' : '-', value(p, end, "\"button\":\"", b));
    else if (value(p, end, "\"axis\":\"", a)[0] == 'x') value(p, end, "\"value\":", x);
    else snprintf(to, room, " @%s,%s", x, value(p, end, "\"value\":", b));
    p = end;
  }
  // (Something that happened to the machine comes in between.)
  answer("{\"timestamp\": {\"seconds\": 1, \"microseconds\": 2}, \"event\": \"RTC_CHANGE\", \"data\": {\"return\": \"}\\\"{\", \"error\": [1]}}\r\n");
  answer("{\"return\": {}}\r\n");
}
static void qemu_turn(void) {
  if (qemu.listening < 0 || !qemu.awake) return;
  if (qemu.client < 0) {
    qemu.client = accept4(qemu.listening, NULL, NULL, SOCK_NONBLOCK);
    // (In two pieces.)
    if (qemu.client >= 0) answer("{\"QMP\": {\"version\": {\"qemu\": {\"micro\": 4, "), answer("\"minor\": 1}, \"package\": \"\"}, \"capabilities\": [\"oob\"]}}\r\n");
    return;
  }
  for (ssize_t got; (got = recv(qemu.client, qemu.line + qemu.n, sizeof qemu.line - 1 - qemu.n, MSG_DONTWAIT)) > 0;) {
    qemu.n += (size_t)got;
    qemu.line[qemu.n] = 0;
    for (char *end; (end = strchr(qemu.line, '\n')) != NULL;) {
      *end = 0;
      command(qemu.line);
      qemu.n -= (size_t)(end + 1 - qemu.line);
      memmove(qemu.line, end + 1, qemu.n + 1);
    }
  }
}

// ------------------------------------------------------------ the window

static u64 longest;
/** So many ms go by, for all of them. */
static void turns(int ms) {
  for (int i = 0; i < ms; i++) {
    const u64 from = now_ns(&card);
    check(window_turn(&card), "the window closes by itself");
    input_turn(&card);
    const u64 took = now_ns(&card) - from;
    if (took > longest) longest = took;
    qemu_turn();
    usleep(1000);
  }
}
/** What it was told since the last time. */
static void told(const char *what, const char *where) {
  turns(30);
  check(strcmp(qemu.told[0] == ' ' ? qemu.told + 1 : qemu.told, what) == 0, "%s: it's told \"%s\", not \"%s\"", where, qemu.told, what);
  qemu.told[0] = 0;
}
static SDL_WindowID id;
static void key(SDL_Scancode code, bool down, bool repeat) {
  SDL_Event e = {.key = {.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, .windowID = id, .scancode = code, .down = down, .repeat = repeat}};
  SDL_PushEvent(&e);
}
static void motion(float x, float y) {
  SDL_Event e = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .windowID = id, .x = x, .y = y}};
  SDL_PushEvent(&e);
}
static void button(u8 which, bool down, float x, float y) {
  SDL_Event e = {.button = {.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP, .windowID = id, .button = which, .down = down, .x = x, .y = y}};
  SDL_PushEvent(&e);
}
static void wheel(float x, float y) {
  SDL_Event e = {.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .windowID = id, .x = x, .y = y}};
  SDL_PushEvent(&e);
}
static bool title_has(const char *words) {
  // (It's drawn 60 times a second at the most.)
  turns(60);
  return strstr(SDL_GetWindowTitle(SDL_GetWindowFromID(id)), words) != NULL;
}

int main(void) {
  // Never the user's own desktop.
  setenv("SDL_VIDEO_DRIVER", "dummy", 1);
  setenv("SDL_RENDER_DRIVER", "software", 1);
  snprintf(path, sizeof path, "/tmp/b580-input-%d", (int)getpid());
  card.o.window = true;
  card.o.input = path;
  card_new(&card);
  check(!input_open(&card, "/a/path/that/is/much/longer/than/a/socket's/address/can/be/because/it/goes/on/and/on/and/on/and/on/and/does/not/end"), "too long a path is taken");
  check(input_open(&card, path) && window_open(&card), "there's no window");
  check(strcmp(SDL_GetCurrentVideoDriver(), "dummy") == 0, "it's a real window");
  int n = 0;
  SDL_Window **all = SDL_GetWindows(&n);
  if (n != 1) return check(false, "there are %d windows", n), 1;
  id = SDL_GetWindowID(all[0]);
  SDL_free(all);

  // Nobody's there: the title says so, and what's typed is forgotten.
  check(title_has("; no input: there's no QEMU at"), "the title says nothing of QEMU: %s", SDL_GetWindowTitle(SDL_GetWindowFromID(id)));
  key(SDL_SCANCODE_Q, true, false);
  turns(5);
  qemu_starts();
  turns(320);
  check(!title_has("input"), "QEMU is there, and the title is %s", SDL_GetWindowTitle(SDL_GetWindowFromID(id)));
  key(SDL_SCANCODE_Q, false, false);
  told("", "a key from before QEMU");

  // Keys, by their place; those that are held aren't repeated.
  key(SDL_SCANCODE_A, true, false);
  key(SDL_SCANCODE_A, true, true);
  key(SDL_SCANCODE_A, true, true);
  key(SDL_SCANCODE_A, false, false);
  key(SDL_SCANCODE_LGUI, true, false);
  key(SDL_SCANCODE_KP_ENTER, true, false);
  key(SDL_SCANCODE_KP_ENTER, false, false);
  key(SDL_SCANCODE_NONUSBACKSLASH, true, false);
  told("+a -a +meta_l +kp_enter -kp_enter +less", "keys");
  SDL_Event lost = {.window = {.type = SDL_EVENT_WINDOW_FOCUS_LOST, .windowID = id}};
  SDL_PushEvent(&lost);
  told("-less -meta_l", "the focus is lost");
  key(SDL_SCANCODE_LGUI, false, false);
  told("", "a key that was let go of");
  // All of a keyboard's 105 have a name, and no two the same one, but for the one that's left of Return in Europe.
  char seen[128][24];
  int keys = 0;
  for (int k = SDL_SCANCODE_A; k <= SDL_SCANCODE_RGUI; k = k == SDL_SCANCODE_APPLICATION ? SDL_SCANCODE_LCTRL : k + 1) {
    key((SDL_Scancode)k, true, false);
    turns(3);
    key((SDL_Scancode)k, false, false);
    turns(3);
    char down[24] = "", up[24] = "";
    check(sscanf(qemu.told, " +%23s -%23s", down, up) == 2 && strcmp(down, up) == 0, "key %d is \"%s\"", k, qemu.told);
    qemu.told[0] = 0;
    for (int i = 0; i < keys; i++)
      check(strcmp(seen[i], down) != 0 || strcmp(down, "backslash") == 0, "key %d is %s, which another one is", k, down);
    strcpy(seen[keys++], down);
  }
  check(keys == 106, "%d keys", keys);

  // The pointer: 1920x1080 in a window of 1280x720, then in one that's higher, with bars above and below.
  motion(0, 0);
  told("@0,0", "the upper left corner");
  motion(640, 360);
  told("@16392,16399", "the middle");
  motion(1279.9f, 719.9f);
  told("@32767,32767", "the lower right corner");
  SDL_SetWindowSize(SDL_GetWindowFromID(id), 1280, 920);
  turns(60);
  motion(640, 460);
  told("@16392,16399", "the middle, with bars");
  motion(640, 50);
  told("@16392,0", "the bar above");
  button(SDL_BUTTON_LEFT, true, 640, 50);
  told("", "a click on the bar");
  button(SDL_BUTTON_LEFT, true, 640, 460);
  motion(700, 460);
  button(SDL_BUTTON_LEFT, false, 700, 950);
  button(SDL_BUTTON_X1, true, 640, 460);
  button(SDL_BUTTON_X1, false, 640, 460);
  told("@16392,16399 +left @17929,32767 -left @16392,16399 +side -side", "a drag, and a button at the side");
  wheel(0, 1);
  wheel(0, 0.5f);
  wheel(0, 0.5f);
  wheel(0, -1);
  wheel(1, 0);
  told("+wheel-up -wheel-up +wheel-up -wheel-up +wheel-down -wheel-down +wheel-right -wheel-right", "the wheel");

  // A thousand moves are a few.
  const int before = qemu.commands;
  for (int i = 0; i < 1000; i++) motion((float)(i % 1280), 460);
  turns(30);
  check(qemu.commands - before <= 5, "a thousand moves are %d", qemu.commands - before);
  motion(640, 460);
  turns(10);
  const char *last = strrchr(qemu.told, '@');
  check(last != NULL && strcmp(last, "@16392,16399") == 0, "the last move is %s", last);
  qemu.told[0] = 0;

  // A QEMU that stands still: nobody waits for it, and in the end nothing's down that isn't.
  qemu.awake = false;
  longest = 0;
  key(SDL_SCANCODE_LSHIFT, true, false);
  button(SDL_BUTTON_RIGHT, true, 640, 460);
  turns(5);
  for (int i = 0; i < 3000; i++) {
    key(SDL_SCANCODE_A + i % 26, i / 26 % 2 == 0, false);
    motion((float)(i % 1280), (float)(i % 700));
    if (i % 100 == 0) turns(1);
  }
  key(SDL_SCANCODE_LSHIFT, false, false);
  button(SDL_BUTTON_RIGHT, false, 640, 460);
  turns(20);
  check(longest < 100 * MS, "it waited for QEMU: %llu us", (unsigned long long)longest / 1000);
  for (int k = SDL_SCANCODE_A; k <= SDL_SCANCODE_Z; k++) key((SDL_Scancode)k, false, false);
  qemu.awake = true;
  turns(500);
  bool down[26] = {0}, shift = false, right = false;
  for (char *p = strtok(qemu.told, " "); p != NULL; p = strtok(NULL, " ")) {
    if (p[0] == '@') continue;
    if (strcmp(p + 1, "shift") == 0) shift = p[0] == '+';
    else if (strcmp(p + 1, "right") == 0) right = p[0] == '+';
    else down[p[1] - 'a'] = p[0] == '+';
  }
  for (int i = 0; i < 26; i++) check(!down[i], "%c stays down", 'a' + i);
  check(!shift && !right, "Shift or the right button stays down");
  qemu.told[0] = 0;

  // It ends, with a key down, and another one comes, which has no tablet.
  key(SDL_SCANCODE_B, true, false);
  told("+b", "a key");
  qemu_ends();
  check(title_has("no input"), "QEMU has gone, and the title says nothing");
  key(SDL_SCANCODE_B, false, false);
  qemu.no_tablet = true;
  qemu_starts();
  turns(320);
  motion(10, 460);
  key(SDL_SCANCODE_C, true, false);
  key(SDL_SCANCODE_C, false, false);
  told("+c -c", "another QEMU");
  check(!title_has("input"), "another QEMU is there, and the title says it isn't");

  // The power button: once, and after a key that's down was let go of.
  key(SDL_SCANCODE_D, true, false);
  turns(5);
  check(qemu.powered == 0 && input_power(&card), "the power button can't be pressed");
  check(!input_power(&card), "it's pressed twice");
  told("+d -d", "a key before the power button");
  check(qemu.powered == 1, "the power button was pressed %d times", qemu.powered);
  check(title_has("cuts its power"), "the title says nothing of the power button: %s", SDL_GetWindowTitle(SDL_GetWindowFromID(id)));

  // One that's silent, as it speaks to somebody else, and one that speaks something else.
  qemu_ends();
  turns(5);
  check(!input_power(&card), "nobody's power button was pressed");
  turns(5);
  qemu_starts();
  qemu.awake = false;
  turns(1300);
  check(title_has("nobody answers"), "a silent QEMU isn't told: %s", SDL_GetWindowTitle(SDL_GetWindowFromID(id)));
  qemu.client = accept4(qemu.listening, NULL, NULL, SOCK_NONBLOCK);
  answer("SSH-2.0-nonsense]]]]\r\n");
  turns(5);
  char b;
  check(recv(qemu.client, &b, 1, MSG_DONTWAIT) == 0, "whoever speaks no JSON isn't left");
  qemu_ends();
  return checks_failed > 0;
}
#endif
