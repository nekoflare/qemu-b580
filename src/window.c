// What the monitor shows, in a window (SDL3, if it was there when this was
// made) or in a file, PNG or PPM.
#include "parts.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_SDL3
#include <SDL3/SDL.h>
#endif

// ------------------------------------------------------------------ a file

/** PNG's: deflate with its fixed codes, where all that's found again is the pixel before. That makes much of flat surfaces, and is short. */
struct bits {
  u8 *to;
  size_t n;
  u64 held;
  u32 count;
};
static void put(struct bits *b, u32 v, u32 n) {
  b->held |= (u64)v << b->count;
  b->count += n;
  while (b->count >= 8) {
    b->to[b->n++] = (u8)b->held;
    b->held >>= 8;
    b->count -= 8;
  }
}
/** Codes go with their highest bit first. */
static void put_code(struct bits *b, u32 code, u32 n) {
  u32 r = 0;
  for (u32 i = 0; i < n; i++) r |= (code >> i & 1) << (n - 1 - i);
  put(b, r, n);
}
static void put_symbol(struct bits *b, u32 v) {
  if (v < 144) put_code(b, 0x30 + v, 8);
  else if (v < 256) put_code(b, 0x190 + v - 144, 9);
  else if (v < 280) put_code(b, v - 256, 7);
  else put_code(b, 0xc0 + v - 280, 8);
}
static void put_run(struct bits *b, u32 length) {
  static const u16 from[] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23,  27, 31,
                             35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258, 259};
  static const u8 extra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
  u32 k = 0;
  while (length >= from[k + 1]) k++;
  put_symbol(b, 257 + k);
  put(b, length - from[k], extra[k]);
  // Three bytes back.
  put_code(b, 2, 5);
}
static u32 crc_of(u32 crc, const u8 *p, size_t n) {
  static u32 table[256];
  if (table[1] == 0)
    for (u32 i = 0; i < 256; i++) {
      u32 v = i;
      for (int k = 0; k < 8; k++) v = v >> 1 ^ (v & 1 ? 0xedb88320 : 0);
      table[i] = v;
    }
  crc = ~crc;
  for (size_t i = 0; i < n; i++) crc = crc >> 8 ^ table[(crc ^ p[i]) & 255];
  return ~crc;
}
static void big(u8 *to, u32 v) {
  for (int i = 0; i < 4; i++) to[i] = (u8)(v >> (24 - 8 * i));
}
static void chunk(FILE *f, const char *type, const u8 *data, size_t n) {
  u8 head[8], tail[4];
  big(head, (u32)n);
  memcpy(head + 4, type, 4);
  big(tail, crc_of(crc_of(0, head + 4, 4), data, n));
  fwrite(head, 1, 8, f);
  fwrite(data, 1, n, f);
  fwrite(tail, 1, 4, f);
}
static void png(FILE *f, const u32 *pixels, u32 width, u32 height) {
  // Each row as what it adds to the one above (filter 2).
  const size_t row = (size_t)width * 3 + 1, size = row * height;
  u8 *raw = malloc(size), *out = malloc(size + size / 8 + 64);
  if (raw == NULL || out == NULL) bug("no memory for a picture of %ux%u", width, height);
  for (u32 y = 0; y < height; y++) {
    u8 *to = raw + y * row;
    *to++ = 2;
    for (u32 x = 0; x < width; x++) {
      const u32 v = pixels[(size_t)y * width + x], above = y > 0 ? pixels[(size_t)(y - 1) * width + x] : 0;
      for (int s = 16; s >= 0; s -= 8) *to++ = (u8)((v >> s) - (above >> s));
    }
  }
  struct bits b = {.to = out};
  put(&b, 0x0178, 16);
  put(&b, 3, 3);
  u32 s1 = 1, s2 = 0;
  for (size_t i = 0; i < size; i++) {
    s1 = (s1 + raw[i]) % 65521;
    s2 = (s2 + s1) % 65521;
  }
  for (size_t i = 0; i < size;) {
    u32 n = 0;
    while (i >= 3 && n < 258 && i + n < size && raw[i + n] == raw[i + n - 3]) n++;
    if (n >= 3) put_run(&b, n);
    else put_symbol(&b, raw[i]), n = 1;
    i += n;
  }
  put_symbol(&b, 256);
  put(&b, 0, (8 - b.count) % 8);
  big(out + b.n, s2 << 16 | s1);
  u8 head[13] = {0};
  big(head, width);
  big(head + 4, height);
  head[8] = 8;
  head[9] = 2;
  fwrite("\211PNG\r\n\032\n", 1, 8, f);
  chunk(f, "IHDR", head, sizeof head);
  chunk(f, "IDAT", out, b.n + 4);
  chunk(f, "IEND", NULL, 0);
  free(raw);
  free(out);
}
static void ppm(FILE *f, const u32 *pixels, u32 width, u32 height) {
  fprintf(f, "P6\n%u %u\n255\n", width, height);
  for (size_t i = 0; i < (size_t)width * height; i++) {
    const u8 rgb[3] = {(u8)(pixels[i] >> 16), (u8)(pixels[i] >> 8), (u8)pixels[i]};
    fwrite(rgb, 1, 3, f);
  }
}

bool picture_write(struct card *c, const char *path) {
  u32 width = 0, height = 0;
  const u32 *pixels = display_picture(c, &width, &height);
  u32 *dark = NULL;
  if (pixels == NULL) {
    width = 640;
    height = 360;
    pixels = dark = calloc((size_t)width * height, 4);
  }
  // (Whoever looks at the file never sees half a picture.)
  char part[4096];
  if (snprintf(part, sizeof part, "%s.part", path) >= (int)sizeof part) return false;
  FILE *f = fopen(part, "wb");
  if (f != NULL) {
    const char *end = strrchr(path, '.');
    if (end != NULL && strcmp(end, ".ppm") == 0) ppm(f, pixels, width, height);
    else png(f, pixels, width, height);
  }
  free(dark);
  const bool ok = f != NULL && fclose(f) == 0 && rename(part, path) == 0;
  if (ok) fprintf(stderr, "%s: %s\n", path, display_status(c));
  else fprintf(stderr, "b580: %s: %s\n", path, strerror(errno));
  return ok;
}

// ---------------------------------------------------------------- a window

#ifdef HAVE_SDL3
struct window {
  SDL_Window *window;
  SDL_Renderer *renderer;
  SDL_Texture *texture;
  u32 width, height;
  char title[400];
  /** When it's drawn next, when it's asked for events next, and when it was opened. */
  u64 next, asks, opened;
  bool calm;
  /** All of it is to be drawn again, whatever has changed: somebody covered it. */
  bool again;
  /** That it's dark is what's there. */
  bool dark;
  /** The pointer is over the picture; the host's isn't shown. */
  bool over, hidden;
  /** Parts of the wheel's ticks that touchpads give. */
  float wheel_x, wheel_y;
};

bool window_open(struct card *c) {
  // It's there to be looked at: it opens behind nothing and in front of nobody's typing. (X11 lets a window say that; by
  // Wayland it's the desktop that decides, so X11 is asked first. SDL_VIDEO_DRIVER goes before all this.)
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11,wayland");
  SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
  SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
  SDL_SetAppMetadata("b580", NULL, "b580");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    fprintf(stderr, "b580: SDL: %s\n", SDL_GetError());
    return false;
  }
  struct window *w = c->window = calloc(1, sizeof *w);
  w->window = SDL_CreateWindow("B580", 1280, 720, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_NOT_FOCUSABLE);
  if (w->window != NULL) w->renderer = SDL_CreateRenderer(w->window, NULL);
  if (w->renderer == NULL) {
    fprintf(stderr, "b580: SDL: %s\n", SDL_GetError());
    return false;
  }
  // (The guest would wait for the screen, too.)
  SDL_SetRenderVSync(w->renderer, 0);
  w->opened = now_ns(c);
  SDL_ShowWindow(w->window);
  return true;
}

/** What has changed goes to the texture: rows, and those between them if they're few. */
static void upload(struct window *w, const u32 *pixels, const u8 *changed) {
  enum { FEW = 32 };
  for (u32 y = 0; y < w->height; y++) {
    if (!changed[y]) continue;
    u32 last = y;
    for (u32 i = y; i < w->height && i - last <= FEW; i++)
      if (changed[i]) last = i;
    const SDL_Rect rows = {0, (int)y, (int)w->width, (int)(last - y + 1)};
    SDL_UpdateTexture(w->texture, &rows, pixels + (size_t)y * w->width, (int)w->width * 4);
    y = last;
  }
}
/** Nothing is done if nothing has changed. false: what's to be seen isn't there yet. */
static bool draw(struct card *c, struct window *w) {
  u32 width = 0, height = 0;
  const u8 *changed;
  bool later;
  const u32 *pixels = display_look(c, &width, &height, &changed, &later);
  if (later) return false;
  const char *status = display_status(c), *deaf = input_status(c);
  char title[sizeof w->title];
  snprintf(title, sizeof title, "B580: %s%s%s", status, deaf != NULL ? "; " : "", deaf != NULL ? deaf : "");
  if (strcmp(title, w->title) != 0) {
    memcpy(w->title, title, sizeof title);
    SDL_SetWindowTitle(w->window, title);
    w->again |= pixels == NULL;
  }
  if (!w->again && (pixels != NULL ? changed == NULL : w->dark)) return true;
  w->again = false;
  w->dark = pixels == NULL;
  SDL_SetRenderDrawColor(w->renderer, 0, 0, 0, 255);
  SDL_RenderClear(w->renderer);
  if (pixels == NULL) {
    w->over = false;
    SDL_SetRenderLogicalPresentation(w->renderer, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
    SDL_SetRenderDrawColor(w->renderer, 150, 150, 150, 255);
    SDL_RenderDebugText(w->renderer, 16, 16, status);
    SDL_RenderPresent(w->renderer);
    return true;
  }
  if (w->texture == NULL || w->width != width || w->height != height) {
    if (w->texture != NULL) SDL_DestroyTexture(w->texture);
    w->texture = SDL_CreateTexture(w->renderer, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, (int)width, (int)height);
    w->width = width;
    w->height = height;
    if (w->texture != NULL) SDL_UpdateTexture(w->texture, NULL, pixels, (int)width * 4);
  } else if (changed != NULL)
    upload(w, pixels, changed);
  if (w->texture == NULL) return true;
  SDL_SetRenderLogicalPresentation(w->renderer, (int)width, (int)height, SDL_LOGICAL_PRESENTATION_LETTERBOX);
  SDL_RenderTexture(w->renderer, w->texture, NULL, NULL);
  SDL_RenderPresent(w->renderer);
  return true;
}

/** Where the pointer is on the picture, for a tablet: beside it, at its edge. */
static void move(struct card *c, struct window *w, float x, float y) {
  float px, py;
  w->over = false;
  if (w->texture == NULL || !SDL_RenderCoordinatesFromWindow(w->renderer, x, y, &px, &py)) return;
  w->over = px >= 0 && py >= 0 && px < (float)w->width && py < (float)w->height;
  const float right = (float)w->width - 1, down = (float)w->height - 1;
  px = SDL_clamp(SDL_floorf(px), 0, right);
  py = SDL_clamp(SDL_floorf(py), 0, down);
  input_move(c, (u32)(px * INPUT_MOST / right + 0.5f), (u32)(py * INPUT_MOST / down + 0.5f));
}
/** Whole ticks of it, a few at a time at the most. */
static void wheel(struct card *c, float *held, float by, enum button up, enum button down) {
  *held = SDL_clamp(*held + by, -8.0f, 8.0f);
  for (; *held >= 1; *held -= 1) input_wheel(c, up);
  for (; *held <= -1; *held += 1) input_wheel(c, down);
}
/** For the guest: keys by their place, and the pointer. The host's own shortcuts never get here, as nothing is grabbed. */
static void event(struct card *c, struct window *w, const SDL_Event *e) {
  switch (e->type) {
  case SDL_EVENT_KEY_DOWN:
  case SDL_EVENT_KEY_UP:
    // (A guest repeats keys itself.)
    if (!e->key.repeat) input_key(c, e->key.scancode, e->key.down);
    break;
  case SDL_EVENT_MOUSE_MOTION: move(c, w, e->motion.x, e->motion.y); break;
  case SDL_EVENT_MOUSE_BUTTON_DOWN:
  case SDL_EVENT_MOUSE_BUTTON_UP: {
    static const enum button is[] = {[SDL_BUTTON_LEFT] = BUTTON_LEFT, [SDL_BUTTON_MIDDLE] = BUTTON_MIDDLE, [SDL_BUTTON_RIGHT] = BUTTON_RIGHT,
                                     [SDL_BUTTON_X1] = BUTTON_SIDE, [SDL_BUTTON_X2] = BUTTON_EXTRA};
    if (e->button.button == 0 || e->button.button >= COUNT(is)) break;
    move(c, w, e->button.x, e->button.y);
    // (Beside the picture nothing is clicked, only let go of.)
    if (w->over || !e->button.down) input_button(c, is[e->button.button], e->button.down);
    break;
  }
  case SDL_EVENT_MOUSE_WHEEL:
    if (!w->over) break;
    wheel(c, &w->wheel_y, e->wheel.y, WHEEL_UP, WHEEL_DOWN);
    wheel(c, &w->wheel_x, e->wheel.x, WHEEL_RIGHT, WHEEL_LEFT);
    break;
  case SDL_EVENT_WINDOW_MOUSE_LEAVE: w->over = false; break;
  // The rest of what's done with those keys is somebody else's to hear.
  case SDL_EVENT_WINDOW_FOCUS_LOST: input_release(c); break;
  default: break;
  }
}

bool window_waits(struct card *c) {
  const u64 now = now_ns(c);
  return now < c->window->asks && now < c->window->next;
}
bool window_turn(struct card *c) {
  struct window *w = c->window;
  const u64 now = now_ns(c);
  w->asks = now + 4 * MS;
  for (SDL_Event e; SDL_PollEvent(&e);) {
    if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return false;
    if (c->o.input != NULL) event(c, w, &e);
    // U: the monitor's cable, out and in again, unless it's the guest's to know. (SIGUSR2 does it, too.)
    else if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_U && !e.key.repeat) display_plug(c, !display_plugged(c)), w->next = 0;
    // (The host's GPU forgot what it had: the texture is made anew.)
    if ((e.type == SDL_EVENT_RENDER_TARGETS_RESET || e.type == SDL_EVENT_RENDER_DEVICE_RESET) && w->texture != NULL)
      SDL_DestroyTexture(w->texture), w->texture = NULL, w->again = true, w->next = 0;
    if (e.type == SDL_EVENT_WINDOW_EXPOSED || e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) w->again = true, w->next = 0;
  }
  // From here on it's a window as others are, and may be typed to.
  if (!w->calm && now - w->opened > 1000 * MS) {
    w->calm = true;
    SDL_SetWindowFocusable(w->window, true);
  }
  if (now < w->next) return true;
  // (What nobody sees isn't drawn; it's exposed when it's seen again.)
  if (SDL_GetWindowFlags(w->window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED)) {
    w->again = true;
    w->next = now + 50 * MS;
    return true;
  }
  // (The host's card brings it: meanwhile others have their turn.)
  if (!draw(c, w)) return w->next = now + 100 * US, true;
  // Two pointers are one too many, if the guest has one of its own on the screen and moves it.
  const bool hide = w->over && c->o.input != NULL && input_status(c) == NULL && display_pointer(c);
  if (hide != w->hidden) {
    w->hidden = hide;
    if (hide) SDL_HideCursor();
    else SDL_ShowCursor();
  }
  // Each of the monitor's pictures, as it begins; but no more than a quarter of the card's time, whose one thread has a guest to answer.
  const u64 took = now_ns(c) - now;
  w->next = display_next(c, now + (took * 4 > 5 * MS ? took * 4 : 5 * MS));
  return true;
}
#else
bool window_open(struct card *c) {
  fprintf(stderr, "b580: this was made without SDL3 (pkg-config sdl3), so it has no window: --picture writes a file\n");
  return false;
}
bool window_turn(struct card *c) { return false; }
bool window_waits(struct card *c) { return false; }
#endif
