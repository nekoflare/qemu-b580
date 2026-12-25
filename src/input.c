// What's typed and clicked in the window, for the guest: by QEMU's own QMP
// socket (-qmp unix:SOCKET,server=on,wait=off), as a USB keyboard's and
// tablet's. QEMU may start later than the card, end, and be started again.
//
// Nothing here waits. What QEMU doesn't take yet is queued: keys, buttons and
// the wheel in their order, and moves of the pointer put together, as only
// the last one counts. If the queue is ever full, what comes then is lost,
// but no key stays down that was let go of.
//
// Keys are numbered as USB has them (HID usage tables, page 7), which SDL's
// scancodes are, too: by their place, whatever is printed there.
#define _GNU_SOURCE
#include "parts.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/** QEMU's names (qapi/ui.json, QKeyCode). */
static const char *const KEYS[256] = {
    [4] = "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z",
    [30] = "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "ret", "esc", "backspace", "tab", "spc", "minus", "equal", "bracket_left",
    "bracket_right", "backslash", "backslash", "semicolon", "apostrophe", "grave_accent", "comma", "dot", "slash", "caps_lock",
    [58] = "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12", "print", "scroll_lock", "pause", "insert", "home",
    "pgup", "delete", "end", "pgdn", "right", "left", "down", "up",
    [83] = "num_lock", "kp_divide", "kp_multiply", "kp_subtract", "kp_add", "kp_enter", "kp_1", "kp_2", "kp_3", "kp_4", "kp_5", "kp_6",
    "kp_7", "kp_8", "kp_9", "kp_0", "kp_decimal", "less", "compose", "power", "kp_equals",
    [104] = "f13", "f14", "f15", "f16", "f17", "f18", "f19", "f20", "f21", "f22", "f23", "f24",
    [117] = "help", "menu", [120] = "stop", "again", "undo", "cut", "copy", "paste", "find", "audiomute", "volumeup", "volumedown",
    [133] = "kp_comma", [135] = "ro", "katakanahiragana", "yen", "henkan", "muhenkan", [144] = "lang1", "lang2",
    [224] = "ctrl", "shift", "alt", "meta_l", "ctrl_r", "shift_r", "alt_r", "meta_r",
};
static const char *const BUTTONS[BUTTON_KINDS] = {"left", "middle", "right", "side", "extra", "wheel-up", "wheel-down", "wheel-left", "wheel-right"};

enum { QUEUED = 256, UNANSWERED = 4, TICKS = 8, COMMAND = 2048 };
struct happening {
  enum { KEY, BUTTON, WHEEL, MOVE } kind;
  /** Which key or button; the wheel's ticks. */
  u8 which, ticks;
  bool down;
  u16 x, y;
};
struct input {
  struct sockaddr_un to;
  int socket;
  /** Nobody's there; QEMU has yet to greet, to answer that, and is ready. */
  enum { AWAY, SILENT, GREETED, READY } state;
  /** When it's tried again, and since when it has been silent. */
  u64 again, since;
  struct happening queue[QUEUED];
  u32 first, queued;
  /** Something didn't fit. */
  bool lost;
  /** The power button was pressed, and QEMU was told. */
  bool powered, powered_told;
  /** The last move that's in it, or was. */
  bool placed;
  u16 x, y;
  /** Keys and buttons that are down here, and that QEMU has as down. */
  bool keys[256], keys_told[256], buttons[BUTTON_KINDS], buttons_told[BUTTON_KINDS];
  /** What isn't sent yet, and commands without an answer. */
  char out[4 * COMMAND];
  u32 left;
  u32 unanswered;
  /** JSON, as it comes: how deep, whether in a string (or after a backslash there), the string, and the name it's the value of. */
  int depth;
  bool quoted, escaped;
  char word[160], name[16];
  u32 length;
  /** What an object at the top has. */
  bool greets, returns, fails;
  char why[160], why_said[160];
  char status[160];
};

bool input_open(struct card *c, const char *path) {
  struct input *i = c->input = calloc(1, sizeof *i);
  i->to.sun_family = AF_UNIX;
  i->socket = -1;
  if (strlen(path) >= sizeof i->to.sun_path) return false;
  strcpy(i->to.sun_path, path);
  return true;
}

// ----------------------------------------------------------- what happened

static void happens(struct input *i, struct happening h) {
  // (To nobody: a machine that comes later begins with no key down.)
  if (i->state != READY) return;
  if (h.kind == MOVE) {
    // (A click comes with its place, where the pointer mostly is already.)
    if (i->placed && i->x == h.x && i->y == h.y) return;
    i->placed = i->queued < QUEUED;
    i->x = h.x;
    i->y = h.y;
  }
  struct happening *last = i->queued > 0 ? &i->queue[(i->first + i->queued - 1) % QUEUED] : NULL;
  if (last != NULL && last->kind == h.kind) {
    if (h.kind == MOVE) {
      *last = h;
      return;
    }
    if (h.kind == WHEEL && last->which == h.which && last->ticks < TICKS) {
      last->ticks++;
      return;
    }
  }
  if (i->queued == QUEUED) {
    i->lost = true;
    return;
  }
  i->queue[(i->first + i->queued++) % QUEUED] = h;
}
void input_key(struct card *c, u32 usage, bool down) {
  struct input *i = c->input;
  if (i == NULL || usage >= COUNT(KEYS) || KEYS[usage] == NULL || i->keys[usage] == down) return;
  i->keys[usage] = down;
  happens(i, (struct happening){.kind = KEY, .which = (u8)usage, .down = down});
}
void input_button(struct card *c, enum button b, bool down) {
  struct input *i = c->input;
  if (i == NULL || b >= WHEEL_UP || i->buttons[b] == down) return;
  i->buttons[b] = down;
  happens(i, (struct happening){.kind = BUTTON, .which = (u8)b, .down = down});
}
void input_wheel(struct card *c, enum button b) {
  if (c->input != NULL && b >= WHEEL_UP && b < BUTTON_KINDS) happens(c->input, (struct happening){.kind = WHEEL, .which = (u8)b, .ticks = 1});
}
void input_move(struct card *c, u32 x, u32 y) {
  if (c->input == NULL) return;
  happens(c->input, (struct happening){.kind = MOVE, .x = (u16)(x < INPUT_MOST ? x : INPUT_MOST), .y = (u16)(y < INPUT_MOST ? y : INPUT_MOST)});
}
bool input_power(struct card *c) {
  struct input *i = c->input;
  if (i == NULL || i->state != READY || i->powered) return false;
  input_release(c);
  return i->powered = true;
}
void input_release(struct card *c) {
  struct input *i = c->input;
  if (i == NULL) return;
  for (u32 k = 0; k < COUNT(i->keys); k++) input_key(c, k, false);
  for (u32 b = 0; b < WHEEL_UP; b++) input_button(c, b, false);
}

// -------------------------------------------------------------------- QMP

static void hang_up(struct input *i, u64 now) {
  if (i->socket >= 0) close(i->socket);
  i->socket = -1;
  i->state = AWAY;
  i->again = now + 250 * MS;
  i->queued = i->left = i->unanswered = 0;
  i->lost = i->placed = i->powered = i->powered_told = false;
  memset(i->keys_told, 0, sizeof i->keys_told);
  memset(i->buttons_told, 0, sizeof i->buttons_told);
}
static void dial(struct input *i, u64 now) {
  i->socket = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  // (A socket of this kind is connected at once or not at all.)
  if (i->socket < 0 || connect(i->socket, (struct sockaddr *)&i->to, sizeof i->to) != 0) return hang_up(i, now);
  i->state = SILENT;
  i->since = now;
  i->depth = 0;
  i->quoted = i->greets = i->returns = i->fails = false;
}
/** There's room for it: whoever calls has looked. */
static void command(struct input *i, const char *text) {
  const size_t n = strlen(text);
  if (i->left + n > sizeof i->out) bug("a command for QEMU has no room");
  memcpy(i->out + i->left, text, n);
  i->left += (u32)n;
  i->unanswered++;
}
/** input-send-event, with those events; nothing if there are none. */
static void send_events(struct input *i, const char *events) {
  char text[COMMAND];
  snprintf(text, sizeof text, "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[%s]}}\n", events);
  command(i, text);
}
static void send_key(struct input *i, u32 k, bool down) {
  if (i->keys_told[k] == down) return;
  i->keys_told[k] = down;
  char text[160];
  snprintf(text, sizeof text, "{\"type\":\"key\",\"data\":{\"down\":%s,\"key\":{\"type\":\"qcode\",\"data\":\"%s\"}}}", down ? "true" : "false", KEYS[k]);
  send_events(i, text);
}
static int button_text(char *to, size_t n, u32 b, bool down) {
  return snprintf(to, n, "{\"type\":\"btn\",\"data\":{\"down\":%s,\"button\":\"%s\"}}", down ? "true" : "false", BUTTONS[b]);
}
static void send_button(struct input *i, u32 b, bool down) {
  if (i->buttons_told[b] == down) return;
  i->buttons_told[b] = down;
  char text[160];
  button_text(text, sizeof text, b, down);
  send_events(i, text);
}
static void send_happening(struct input *i, const struct happening *h) {
  char text[COMMAND - 100];
  switch (h->kind) {
  case KEY: send_key(i, h->which, h->down); break;
  case BUTTON: send_button(i, h->which, h->down); break;
  case WHEEL: {
    // A tick is its button's going down; all of them go to the guest as one turn.
    int n = 0;
    for (u32 t = 0; t < 2u * h->ticks; t++) {
      if (t > 0) text[n++] = ',';
      n += button_text(text + n, sizeof text - (size_t)n, h->which, t % 2 == 0);
    }
    send_events(i, text);
    break;
  }
  case MOVE:
    snprintf(text, sizeof text,
             "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":%u}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":%u}}", h->x, h->y);
    send_events(i, text);
  }
}
/** What's queued, as far as QEMU answers. */
static void send_queue(struct input *i) {
  while (i->queued > 0 && i->unanswered < UNANSWERED && i->left + COMMAND <= sizeof i->out) {
    const struct happening h = i->queue[i->first];
    // (A move waits until all before it is answered: the next ones become one with it meanwhile.)
    if (h.kind == MOVE && i->unanswered > 0) return;
    i->first = (i->first + 1) % QUEUED;
    i->queued--;
    send_happening(i, &h);
  }
  if (!i->lost || i->queued > 0) return;
  for (u32 k = 0; k < COUNT(i->keys); k++)
    if (i->keys_told[k] && !i->keys[k]) {
      if (i->left + COMMAND > sizeof i->out) return;
      send_key(i, k, false);
    }
  for (u32 b = 0; b < WHEEL_UP; b++)
    if (i->buttons_told[b] && !i->buttons[b]) {
      if (i->left + COMMAND > sizeof i->out) return;
      send_button(i, b, false);
    }
  i->lost = false;
}

/** An object has ended: the greeting, an answer, or something that happened to the machine, which is nothing to us. */
static void object(struct input *i) {
  if (i->greets && i->state == SILENT) {
    command(i, "{\"execute\":\"qmp_capabilities\"}\n");
    i->state = GREETED;
  }
  if (i->returns || i->fails) {
    if (i->unanswered > 0) i->unanswered--;
    if (i->state == GREETED && i->returns) i->state = READY;
  }
  // Mostly that the machine has no tablet or no keyboard. Once is enough.
  if (i->fails && strcmp(i->why, i->why_said) != 0) {
    fprintf(stderr, "input: QEMU says: %s (the machine should have -device usb-kbd and -device usb-tablet)\n", i->why);
    strcpy(i->why_said, i->why);
  }
  i->greets = i->returns = i->fails = false;
  i->why[0] = 0;
}
/** JSON, as much of it as it takes to know which names an object at the top has; false: that's no JSON. */
static bool hear(struct input *i, char b) {
  if (i->quoted) {
    if (i->escaped) i->escaped = false;
    else if (b == '\\') {
      i->escaped = true;
      return true;
    } else if (b == '"') {
      i->quoted = false;
      i->word[i->length] = 0;
      if (strcmp(i->name, "desc") == 0) strcpy(i->why, i->word);
      return true;
    }
    if (i->length < sizeof i->word - 1) i->word[i->length++] = b >= ' ' && b < 127 ? b : '?';
    return true;
  }
  switch (b) {
  case '"':
    i->quoted = true;
    i->length = 0;
    return true;
  case ':':
    snprintf(i->name, sizeof i->name, "%.15s", i->word);
    if (i->depth != 1) return true;
    if (strcmp(i->name, "QMP") == 0) i->greets = true;
    if (strcmp(i->name, "return") == 0) i->returns = true;
    if (strcmp(i->name, "error") == 0) i->fails = true;
    return true;
  case '{':
  case '[':
    i->name[0] = 0;
    return ++i->depth < 100;
  case ',': i->name[0] = 0; return true;
  case '}':
  case ']':
    if (--i->depth == 0) object(i);
    return i->depth >= 0;
  default: return true;
  }
}

void input_turn(struct card *c) {
  struct input *i = c->input;
  if (i == NULL) return;
  const u64 now = now_ns(c);
  if (i->state == AWAY) {
    if (now < i->again) return;
    dial(i, now);
  }
  for (int most = 16; most > 0 && i->state != AWAY; most--) {
    char in[4096];
    const ssize_t n = recv(i->socket, in, sizeof in, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
    bool good = n > 0;
    for (ssize_t k = 0; k < n && good; k++) good = hear(i, in[k]);
    if (!good) hang_up(i, now);
  }
  if (i->state == READY) send_queue(i);
  if (i->powered && !i->powered_told && i->queued == 0 && !i->lost && i->left + COMMAND <= sizeof i->out) {
    command(i, "{\"execute\":\"system_powerdown\"}\n");
    i->powered_told = true;
  }
  while (i->state != AWAY && i->left > 0) {
    const ssize_t n = send(i->socket, i->out, i->left, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
    if (n <= 0) return hang_up(i, now);
    i->left -= (u32)n;
    memmove(i->out, i->out + n, i->left);
  }
}

const char *input_status(struct card *c) {
  struct input *i = c->input;
  if (i == NULL) return NULL;
  if (i->powered) return "its power button was pressed: closing the window again cuts its power";
  if (i->state == READY) return NULL;
  // (QEMU has one at a time at such a socket, and lets others wait without a word.)
  if (i->state == SILENT && now_ns(c) - i->since > 1000 * MS)
    snprintf(i->status, sizeof i->status, "no input: at %s nobody answers; has somebody else that socket?", i->to.sun_path);
  else
    snprintf(i->status, sizeof i->status, "no input: there's no QEMU at %s", i->to.sun_path);
  return i->status;
}
