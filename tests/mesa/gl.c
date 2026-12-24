// Pictures by OpenGL, one for each thing the card's render engine has to get
// right. They're drawn twice: by iris on the simulated card, and by Mesa's
// own rasterizer (llvmpipe), and compared.
//
//   gl OUT [NAME...]       draws them (those whose names begin so) into a file
//   gl -c THIS THAT        compares two files; -p too: writes those that differ as PPMs
//   gl -a FILE             writes all of a file's pictures as PPMs, tmp/NAME-NUMBER-is.ppm
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 128, H = 96 };
static FILE *out;
static const char *name;
static int number;

static GLuint shader(GLenum kind, const char *text) {
  GLuint s = glCreateShader(kind);
  glShaderSource(s, 1, &text, NULL);
  glCompileShader(s);
  GLint ok;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[4096];
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    printf("%s: %s\n%s\n", name, log, text);
    exit(1);
  }
  return s;
}
static GLuint program(const char *vs, const char *fs) {
  GLuint p = glCreateProgram();
  glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
  if (fs != NULL) glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
  glLinkProgram(p);
  GLint ok;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[4096];
    glGetProgramInfoLog(p, sizeof log, NULL, log);
    printf("%s: it doesn't link: %s\n", name, log);
    exit(1);
  }
  glUseProgram(p);
  return p;
}
static GLuint compute(const char *cs) {
  GLuint p = glCreateProgram();
  glAttachShader(p, shader(GL_COMPUTE_SHADER, cs));
  glLinkProgram(p);
  GLint ok;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) printf("%s: it doesn't link\n", name), exit(1);
  glUseProgram(p);
  return p;
}
/** A picture that's kept: floats, four each. */
static void keep(const float *px, int w, int h) {
  char title[64] = {0};
  snprintf(title, sizeof title, "%s-%d", name, number++);
  int size[2] = {w, h};
  fwrite(title, 1, sizeof title, out);
  fwrite(size, 4, 2, out);
  fwrite(px, 16, (size_t)w * (size_t)h, out);
}
static bool mistakes;
/** What's wrong with a call: a picture that isn't drawn is the same by both. */
static void GLAPIENTRY told(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *what, const void *of) {
  (void)source, (void)id, (void)severity, (void)length, (void)of;
  if (type != GL_DEBUG_TYPE_ERROR) return;
  printf("%s-%d: %s\n", name, number, what);
  mistakes = true;
}
static void picture(void) {
  static float px[W * H * 4];
  glReadPixels(0, 0, W, H, GL_RGBA, GL_FLOAT, px);
  keep(px, W, H);
}
static void numbers(const float *v, int n) { keep(v, n / 4, 1); }

static GLuint target_of(GLenum format, GLenum depth, int samples) {
  GLuint fb, rb[2];
  glGenFramebuffers(1, &fb);
  glGenRenderbuffers(2, rb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
  glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, W, H);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
  if (depth) {
    glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, depth, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, depth == GL_DEPTH_COMPONENT16 || depth == GL_DEPTH_COMPONENT32F ? GL_DEPTH_ATTACHMENT : GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
  }
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) printf("%s: a framebuffer isn't complete\n", name);
  glViewport(0, 0, W, H);
  return fb;
}
static GLuint plain;
static void fresh(void) {
  glBindFramebuffer(GL_FRAMEBUFFER, plain);
  glViewport(0, 0, W, H);
  glClearColor(0.1f, 0.2f, 0.3f, 1);
  glClearDepth(1);
  glClearStencil(0);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}
static void vertices(const float *v, int n, int per) {
  static GLuint vb;
  if (vb == 0) glGenBuffers(1, &vb);
  glBindBuffer(GL_ARRAY_BUFFER, vb);
  glBufferData(GL_ARRAY_BUFFER, n * per * 4, v, GL_STREAM_DRAW);
  glVertexAttribPointer(0, 4, GL_FLOAT, 0, per * 4, 0);
  glEnableVertexAttribArray(0);
  if (per > 4) {
    glVertexAttribPointer(1, per - 4, GL_FLOAT, 0, per * 4, (void *)16);
    glEnableVertexAttribArray(1);
  } else
    glDisableVertexAttribArray(1);
}
#define PASS "#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 v; void main(){ v = c; gl_Position = p; }"
#define SHOW "#version 450\nin vec4 v; out vec4 o; void main(){ o = v; }"
#define WHOLE "#version 450\nout vec2 t; void main(){ t = vec2(gl_VertexID & 1, gl_VertexID >> 1); gl_Position = vec4(t * 2 - 1, 0, 1); }"

static float shuffled(void) {
  static unsigned s = 1;
  s = s * 1664525 + 1013904223;
  return (float)(s >> 8) / (float)(1 << 24);
}

// ---------------------------------------------------------------- the pictures

static void triangles(void) {
  program(PASS, SHOW);
  const float one[] = {-.9f, -.8f, 0, 1, 1, 0, 0, 1, .8f, -.6f, 0, 1, 0, 1, 0, 1, 0, .9f, 0, 1, 0, 0, 1, 1};
  fresh();
  vertices(one, 3, 8);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  picture();
  // In perspective, and through the near plane and the sides.
  float many[60 * 8];
  for (int i = 0; i < 60; i++) {
    float *v = &many[i * 8];
    v[0] = shuffled() * 6 - 3, v[1] = shuffled() * 6 - 3, v[2] = shuffled() * 3 - 1.5f, v[3] = shuffled() * 3 - .5f;
    for (int k = 0; k < 3; k++) v[4 + k] = shuffled();
    v[7] = 1;
  }
  fresh();
  glEnable(GL_DEPTH_TEST);
  vertices(many, 60, 8);
  glDrawArrays(GL_TRIANGLES, 0, 60);
  picture();
  glDisable(GL_DEPTH_TEST);
  // Culled, either way.
  glEnable(GL_CULL_FACE);
  for (int i = 0; i < 4; i++) {
    glCullFace(i & 1 ? GL_FRONT : GL_BACK);
    glFrontFace(i & 2 ? GL_CW : GL_CCW);
    fresh();
    glDrawArrays(GL_TRIANGLES, 0, 60);
    picture();
  }
  glFrontFace(GL_CCW);
  glDisable(GL_CULL_FACE);
  glEnable(GL_SCISSOR_TEST);
  glScissor(20, 10, 50, 60);
  fresh();
  glDrawArrays(GL_TRIANGLES, 0, 60);
  glDisable(GL_SCISSOR_TEST);
  picture();
}
static void primitives(void) {
  static const GLenum kinds[] = {GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_LINE_LOOP, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN, GL_LINES_ADJACENCY, GL_TRIANGLES_ADJACENCY};
  float v[24 * 8];
  for (int i = 0; i < 24; i++) {
    const float a = (float)i * .55f, r = .3f + .02f * (float)i;
    const float at[] = {cosf(a) * r, sinf(a) * r, 0, 1, (float)(i % 3) / 2, (float)(i % 5) / 4, (float)(i % 7) / 6, 1};
    memcpy(&v[i * 8], at, sizeof at);
  }
  program(PASS, SHOW);
  for (unsigned i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
    glPointSize(i == 0 ? 7 : 1);
    fresh();
    vertices(v, 24, 8);
    glDrawArrays(kinds[i], 0, 24);
    picture();
  }
  // Whose color is the whole one's.
  program("#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; flat out vec4 v; void main(){ v = c; gl_Position = p; }",
          "#version 450\nflat in vec4 v; out vec4 o; void main(){ o = v; }");
  for (int first = 0; first < 2; first++) {
    glProvokingVertex(first ? GL_FIRST_VERTEX_CONVENTION : GL_LAST_VERTEX_CONVENTION);
    for (unsigned i = 1; i < 6; i++) {
      fresh();
      glDrawArrays(kinds[i], 0, 24);
      picture();
    }
  }
  glProvokingVertex(GL_LAST_VERTEX_CONVENTION);
  // Indices of three sizes, cut, with a base; and instances.
  program("#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 v; void main(){ v = c * (1 - float(gl_InstanceID) * .2); gl_Position = p + vec4(gl_InstanceID * .1, gl_VertexID * .01, 0, 0); }", SHOW);
  GLuint ib;
  glGenBuffers(1, &ib);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
  glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
  for (int size = 0; size < 3; size++) {
    unsigned char b[32];
    unsigned short s[32];
    unsigned w[32];
    for (int i = 0; i < 20; i++) b[i] = (unsigned char)(i * 7 % 15), s[i] = b[i], w[i] = b[i];
    b[6] = 255, s[6] = 65535, w[6] = ~0u;
    const void *from[] = {b, s, w};
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, 20 << size, from[size], GL_STREAM_DRAW);
    fresh();
    glDrawElementsInstancedBaseVertexBaseInstance(GL_TRIANGLE_STRIP, 18, GL_UNSIGNED_BYTE + size * 2, (void *)(long)(2 << size), 3, 5, 0);
    picture();
  }
  glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
  // By what a buffer says.
  program("#version 460\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 v; void main(){ v = c; gl_Position = p + vec4(gl_BaseInstance * .1, gl_BaseVertex * .02 + gl_DrawID * .1, 0, 0); }", SHOW);
  GLuint db;
  glGenBuffers(1, &db);
  const unsigned draws[] = {3, 2, 0, 0, 1, 6, 1, 3, 4, 2};
  const unsigned plain_ones[] = {3, 2, 6, 0, 6, 1, 9, 2};
  glBindBuffer(GL_DRAW_INDIRECT_BUFFER, db);
  glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof draws, draws, GL_STATIC_DRAW);
  fresh();
  glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, NULL, 2, 0);
  picture();
  glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof plain_ones, plain_ones, GL_STATIC_DRAW);
  fresh();
  glMultiDrawArraysIndirect(GL_TRIANGLES, NULL, 2, 0);
  glDrawArraysIndirect(GL_LINE_LOOP, NULL);
  picture();
  // Outlines.
  glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
  fresh();
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 20);
  picture();
  glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
  // A number of its own for each, and planes that cut.
  program("#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 v; out float gl_ClipDistance[3]; void main(){ v = c; gl_Position = p; gl_ClipDistance[0] = p.x + .5; gl_ClipDistance[1] = .4 - p.y; gl_ClipDistance[2] = p.x + p.y + .6; }",
          "#version 450\nin vec4 v; out vec4 o; void main(){ o = vec4(v.rg, float(gl_PrimitiveID) / 20, gl_FrontFacing ? 1 : .5); }");
  for (int i = 0; i < 3; i++) glEnable(GL_CLIP_DISTANCE0 + (GLenum)i);
  fresh();
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 24);
  picture();
  for (int i = 0; i < 3; i++) glDisable(GL_CLIP_DISTANCE0 + (GLenum)i);
}
/** Lines and points: how wide they are, where they begin and end, and polygons that are only those. */
static void outlines(void) {
  float v[24 * 8];
  for (int i = 0; i < 24; i++) {
    const float w = .7f + shuffled(), at[] = {(shuffled() * 1.8f - .9f) * w, (shuffled() * 1.8f - .9f) * w, (shuffled() * 2 - 1) * w, w, shuffled(), shuffled(), shuffled(), 1};
    memcpy(&v[i * 8], at, sizeof at);
  }
  program(PASS, SHOW);
  vertices(v, 24, 8);
  // (Newer ones of Mesa ask for the thinnest lines without it, by diamonds: get_line_width() of iris.)
  glDisable(GL_MULTISAMPLE);
  static const GLenum lines[] = {GL_LINES, GL_LINE_STRIP, GL_LINE_LOOP};
  for (int i = 0; i < 3; i++) {
    fresh();
    glDrawArrays(lines[i], 0, 24);
    picture();
  }
  // Short ones, in all directions, a few pixels from each other: each is two or three pixels, or none.
  float small[256 * 8];
  for (int i = 0; i < 256; i += 2) {
    const float x = (float)(i / 2 % 16) * 8 + 2 + shuffled() * 2, y = (float)(i / 32) * 8 + 2 + shuffled() * 2, a = (float)i * .77f, r = (float)(i % 11) * .4f;
    for (int k = 0; k < 2; k++) {
      const float at[] = {(x + (float)k * cosf(a) * r) / W * 2 - 1, (y + (float)k * sinf(a) * r) / H * 2 - 1, 0, 1, 1, (float)k, .5f, 1};
      memcpy(&small[(i + k) * 8], at, sizeof at);
    }
  }
  fresh();
  vertices(small, 256, 8);
  glDrawArrays(GL_LINES, 0, 256);
  picture();
  // Points of sizes 1 to 8 whose edges go through pixels' middles, or don't. (Not up and down: iris has the other edge's there for what isn't a window.)
  for (int i = 0; i < 96; i++) {
    const float at[] = {(float)(i % 12 * 10 + 6 + i % 3) / W * 2 - 1, ((float)(i / 12 * 11 + 6) + (i % 3 == 2 ? .25f : .125f)) / H * 2 - 1, 0, 1, 1, (float)(i % 5) / 4, 0, 1};
    memcpy(&small[i * 8], at, sizeof at);
  }
  vertices(small, 96, 8);
  program("#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 v; void main(){ v = c; gl_Position = p; gl_PointSize = gl_VertexID / 12 + 1; }", SHOW);
  glEnable(GL_PROGRAM_POINT_SIZE);
  fresh();
  glDrawArrays(GL_POINTS, 0, 96);
  glDisable(GL_PROGRAM_POINT_SIZE);
  picture();
  program(PASS, SHOW);
  for (int way = 0; way < 2; way++) {
    vertices(v, 24, 8);
    glPolygonMode(GL_FRONT_AND_BACK, way == 0 ? GL_LINE : GL_POINT);
    glPointSize(5);
    fresh();
    glDrawArrays(GL_TRIANGLES, 0, 24);
    picture();
    // Of one side only, the last vertex's color, through a scissor.
    glEnable(GL_CULL_FACE);
    glEnable(GL_SCISSOR_TEST);
    glScissor(20, 10, 80, 70);
    program("#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; flat out vec4 v; void main(){ v = c; gl_Position = p; }",
            "#version 450\nflat in vec4 v; out vec4 o; void main(){ o = vec4(v.rg, float(gl_PrimitiveID) / 8, gl_FrontFacing ? 1 : .5); }");
    fresh();
    glDrawArrays(GL_TRIANGLES, 0, 24);
    picture();
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    // Moved, so that they're before what they're the outlines of; whose own plane says how far.
    program(PASS, SHOW);
    fresh();
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glDrawArrays(GL_TRIANGLES, 0, 24);
    glPolygonMode(GL_FRONT_AND_BACK, way == 0 ? GL_LINE : GL_POINT);
    glEnable(way == 0 ? GL_POLYGON_OFFSET_LINE : GL_POLYGON_OFFSET_POINT);
    glPolygonOffset(-2, -2);
    program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ o = vec4(1); }");
    glDrawArrays(GL_TRIANGLES, 0, 24);
    glDisable(way == 0 ? GL_POLYGON_OFFSET_LINE : GL_POLYGON_OFFSET_POINT);
    glDepthFunc(GL_LESS);
    glDisable(GL_DEPTH_TEST);
    picture();
    // Those without an inside. (Of one color, as nothing says which edge comes first.)
    const float flat[] = {-.8f, -.5f, 0, 1, 1, 0, 0, 1, .1f, .1f, 0, 1, 1, 0, 0, 1, .7f, .5f, 0, 1, 1, 0, 0, 1, -.5f, .7f, 0, 1, 1, 1, 0, 1, -.5f, .7f, 0, 1, 1, 1, 0, 1, .3f, .8f, 0, 1, 1, 1, 0, 1};
    fresh();
    vertices(flat, 6, 8);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    picture();
  }
  // Points that are a triangle's corners have places of their own within them.
  vertices(v, 24, 8);
  glPointSize(9);
  program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ o = vec4(gl_PointCoord, v.b, 1); }");
  fresh();
  glDrawArrays(GL_TRIANGLES, 0, 24);
  picture();
  glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
  glPointSize(1);
  // Wide ones, with depth.
  program(PASS, SHOW);
  glEnable(GL_DEPTH_TEST);
  for (int width = 2; width < 8; width += 3) {
    glLineWidth((float)width);
    fresh();
    glDrawArrays(GL_LINES, 0, 24);
    picture();
  }
  glDisable(GL_DEPTH_TEST);
  glLineWidth(1);
  glEnable(GL_MULTISAMPLE);
}
static void pixels_inputs(void) {
  const float one[] = {-1.2f, -.9f, .3f, 1.5f, 1, 0, 0, 1, .8f, -.6f, 0, .7f, 0, 1, 0, 1, 0, .9f, -.5f, 1, 0, 0, 1, 1};
  fresh();
  program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ o = vec4(fract(gl_FragCoord.xy / 16), gl_FragCoord.z, gl_FragCoord.w); }");
  vertices(one, 3, 8);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  picture();
  fresh();
  program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ o = vec4(abs(dFdx(v.r)) * 40, abs(dFdy(v.g)) * 40, fwidth(v.b) * 20, 1); }");
  glDrawArrays(GL_TRIANGLES, 0, 3);
  picture();
  fresh();
  program("#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; noperspective out vec4 v; out vec4 w; void main(){ v = c; w = c; gl_Position = p; }",
          "#version 450\nnoperspective in vec4 v; in vec4 w; out vec4 o; void main(){ o = vec4(v.r, w.g, v.b, 1); }");
  glDrawArrays(GL_TRIANGLES, 0, 3);
  picture();
  fresh();
  program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ if (fract(v.r * 5) < .5) discard; o = v; }");
  glDrawArrays(GL_TRIANGLES, 0, 3);
  picture();
  fresh();
  glEnable(GL_DEPTH_TEST);
  program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ o = v; gl_FragDepth = fract(v.g * 3); }");
  glDrawArrays(GL_TRIANGLES, 0, 3);
  program(WHOLE, "#version 450\nin vec2 t; out vec4 o; void main(){ o = vec4(t, 1, 1); gl_FragDepth = .5; }");
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisable(GL_DEPTH_TEST);
  picture();
  fresh();
  glEnable(GL_PROGRAM_POINT_SIZE);
  program("#version 450\nvoid main(){ gl_PointSize = 5 + gl_VertexID * 6; gl_Position = vec4(gl_VertexID * .4 - .8, .2 * gl_VertexID - .5, 0, 1); }",
          "#version 450\nout vec4 o; void main(){ o = vec4(gl_PointCoord, 0, 1); }");
  glDrawArrays(GL_POINTS, 0, 5);
  glDisable(GL_PROGRAM_POINT_SIZE);
  picture();
}
static void depth_stencil(void) {
  static const GLenum formats[] = {GL_DEPTH24_STENCIL8, GL_DEPTH32F_STENCIL8, GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT32F};
  float v[36 * 8];
  for (int i = 0; i < 36; i++) {
    const float at[] = {shuffled() * 2 - 1, shuffled() * 2 - 1, shuffled() * 2 - 1, 1, shuffled(), shuffled(), shuffled(), 1};
    memcpy(&v[i * 8], at, sizeof at);
  }
  for (int f = 0; f < 4; f++) {
    program(PASS, SHOW);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    const GLuint fb = target_of(GL_RGBA8, formats[f], 0);
    glEnable(GL_DEPTH_TEST);
    vertices(v, 36, 8);
    for (int k = 0; k < 8; k++) {
      glDepthFunc(GL_NEVER + (GLenum)k);
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glClearColor(0, 0, 0, 0);
      glClearDepth(.6);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 36);
      if (f == 0 || k == 1) picture();
      if (k == 1) {
        static float z[W * H], four[W * H * 4];
        glReadPixels(0, 0, W, H, GL_DEPTH_COMPONENT, GL_FLOAT, z);
        for (int i = 0; i < W * H; i++) four[i * 4] = four[i * 4 + 1] = four[i * 4 + 2] = z[i], four[i * 4 + 3] = 1;
        keep(four, W, H);
      }
    }
    glDepthFunc(GL_LESS);
    // Moved, so that it's before what's as deep.
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-1.5f, -4);
    glDrawArrays(GL_TRIANGLES, 0, 18);
    glDisable(GL_POLYGON_OFFSET_FILL);
    picture();
    glEnable(GL_DEPTH_CLAMP);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    float deep[36 * 8];
    memcpy(deep, v, sizeof v);
    for (int i = 0; i < 36; i++) deep[i * 8 + 2] *= 2;
    vertices(deep, 36, 8);
    glDrawArrays(GL_TRIANGLES, 0, 36);
    glDisable(GL_DEPTH_CLAMP);
    picture();
    glDisable(GL_DEPTH_TEST);
    if (f > 1) continue;
    // Stencil: counted, on both sides, then looked at.
    static const GLenum ops[] = {GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INCR_WRAP, GL_DECR_WRAP, GL_INVERT};
    glEnable(GL_STENCIL_TEST);
    glEnable(GL_DEPTH_TEST);
    vertices(v, 36, 8);
    for (int k = 0; k < 8; k++) {
      glClearStencil(k * 30);
      glStencilMask(0xff);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
      glStencilFuncSeparate(GL_FRONT, GL_NEVER + (GLenum)k, 100, 0x7f);
      glStencilFuncSeparate(GL_BACK, GL_ALWAYS, 7, 0xff);
      glStencilOpSeparate(GL_FRONT, ops[k], ops[(k + 1) % 8], ops[(k + 3) % 8]);
      glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INVERT, GL_INCR_WRAP);
      glStencilMask(k & 1 ? 0x3f : 0xff);
      glDrawArrays(GL_TRIANGLES, 0, 36);
      static unsigned char s[W * H];
      static float four[W * H * 4];
      glReadPixels(0, 0, W, H, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, s);
      for (int i = 0; i < W * H; i++) four[i * 4] = four[i * 4 + 1] = four[i * 4 + 2] = (float)s[i] / 255, four[i * 4 + 3] = 1;
      keep(four, W, H);
      picture();
    }
    glStencilMask(0xff);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
  }
}
static void blending(void) {
  static const GLenum factors[] = {GL_ZERO,      GL_ONE,           GL_SRC_COLOR,      GL_ONE_MINUS_SRC_COLOR,      GL_DST_COLOR,     GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA,         GL_ONE_MINUS_SRC_ALPHA,
                                   GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR, GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE};
  static const GLenum formats[] = {GL_RGBA8, GL_RGB10_A2, GL_RGBA16F, GL_SRGB8_ALPHA8, GL_R11F_G11F_B10F, GL_RGB565, GL_RGBA8_SNORM, GL_RG16, GL_R8};
  program(WHOLE, "#version 450\nin vec2 t; out vec4 o; void main(){ o = vec4(t.x, t.y, 1 - t.x, t.x * .8 + .1); }");
  glBlendColor(.2f, .4f, .6f, .8f);
  for (int f = 0; f < 9; f++) {
    const GLuint fb = target_of(formats[f], 0, 0);
    glEnable(GL_FRAMEBUFFER_SRGB);
    for (int i = 0; i < 15; i++) {
      if (f > 0 && i % 4 != 2) continue;
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glClearColor(.5f, .25f, .75f, .6f);
      glClear(GL_COLOR_BUFFER_BIT);
      glEnable(GL_BLEND);
      glBlendEquation(i % 5 == 1 ? GL_FUNC_SUBTRACT : i % 5 == 2 ? GL_FUNC_REVERSE_SUBTRACT : i % 5 == 3 ? GL_FUNC_ADD : i == 9 ? GL_MIN : i == 14 ? GL_MAX : GL_FUNC_ADD);
      glBlendFuncSeparate(factors[i], factors[(i * 4 + 1) % 14], factors[(i * 7) % 14], factors[(i * 3 + 2) % 14]);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glDisable(GL_BLEND);
      picture();
    }
    glColorMask(1, 0, 1, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glColorMask(1, 1, 1, 1);
    picture();
    glDisable(GL_FRAMEBUFFER_SRGB);
  }
  const GLuint fb = target_of(GL_RGBA8, 0, 0);
  for (int i = 0; i < 16; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_COLOR_LOGIC_OP);
    glLogicOp(GL_CLEAR + (GLenum)i);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_COLOR_LOGIC_OP);
    picture();
  }
  // Two colors for one target; and several targets.
  program(WHOLE, "#version 450\nin vec2 t; layout(location=0,index=0) out vec4 o; layout(location=0,index=1) out vec4 p; void main(){ o = vec4(t, 1, 1); p = vec4(1 - t.x, t.x, .5, .5); }");
  glClear(GL_COLOR_BUFFER_BIT);
  glEnable(GL_BLEND);
  glBlendEquation(GL_FUNC_ADD);
  glBlendFunc(GL_SRC1_COLOR, GL_ONE_MINUS_SRC1_COLOR);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisable(GL_BLEND);
  // (Mesa draws nothing to several targets while that's set, blending or not.)
  glBlendFunc(GL_ONE, GL_ZERO);
  picture();
  GLuint many, tex[4];
  glGenFramebuffers(1, &many);
  glGenTextures(4, tex);
  glBindFramebuffer(GL_FRAMEBUFFER, many);
  static const GLenum of[] = {GL_RGBA8, GL_RGBA16F, GL_R32F, GL_RGBA8UI};
  GLenum buffers[4];
  for (int i = 0; i < 4; i++) {
    glBindTexture(GL_TEXTURE_2D, tex[i]);
    glTexStorage2D(GL_TEXTURE_2D, 1, of[i], W, H);
    glFramebufferTexture2D(GL_FRAMEBUFFER, buffers[i] = GL_COLOR_ATTACHMENT0 + (GLenum)i, GL_TEXTURE_2D, tex[i], 0);
  }
  glDrawBuffers(4, buffers);
  program(WHOLE, "#version 450\nin vec2 t; layout(location=0) out vec4 a; layout(location=1) out vec4 b; layout(location=2) out float c; layout(location=3) out uvec4 d; void main(){ a = vec4(t, 0, 1); b = vec4(t * 5 - 2, 3, 1); c = t.x * 100; d = uvec4(gl_FragCoord.xyxy); }");
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  for (int i = 0; i < 3; i++) {
    glReadBuffer(buffers[i]);
    picture();
  }
  static unsigned whole[W * H * 4];
  static float as[W * H * 4];
  glReadBuffer(buffers[3]);
  glReadPixels(0, 0, W, H, GL_RGBA_INTEGER, GL_UNSIGNED_INT, whole);
  for (int i = 0; i < W * H * 4; i++) as[i] = (float)whole[i];
  keep(as, W, H);
}
/** Samples there are: only 4 by llvmpipe, so other numbers are only looked at (MANY=1). */
static int samples_first(void) { return getenv("MANY") != NULL ? 2 : 4; }
static int samples_most(void) { return getenv("MANY") != NULL ? 16 : 4; }
static void clears(void) {
  static const GLenum formats[] = {GL_RGBA8, GL_RGBA16F, GL_R8, GL_RG32F, GL_RGBA32F, GL_RGB565};
  for (int i = 0; i < 6; i++) {
    target_of(formats[i], GL_DEPTH32F_STENCIL8, 0);
    glClearColor(.3f, .6f, .9f, .5f);
    glClear(GL_COLOR_BUFFER_BIT);
    picture();
    glEnable(GL_SCISSOR_TEST);
    glScissor(13, 7, 71, 45);
    glClearColor(1, 0, .25f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    picture();
  }
  for (int samples = samples_first(); samples <= samples_most(); samples *= 2) {
    const GLuint fb = target_of(GL_RGBA8, GL_DEPTH24_STENCIL8, samples);
    glClearColor(.3f, .6f, .9f, .5f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, plain);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
    glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, plain);
    picture();
  }
}
static void multisampled(void) {
  float v[24 * 8];
  for (int i = 0; i < 24; i++) {
    const float at[] = {shuffled() * 2 - 1, shuffled() * 2 - 1, shuffled() * 2 - 1, 1, shuffled(), shuffled(), shuffled(), shuffled()};
    memcpy(&v[i * 8], at, sizeof at);
  }
  for (int samples = samples_first(); samples <= samples_most(); samples *= 2)
    for (int how = 0; how < 5; how++) {
      const GLuint fb = target_of(how == 4 ? GL_RGBA16F : GL_RGBA8, GL_DEPTH32F_STENCIL8, samples);
      program(how == 1   ? "#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; sample out vec4 v; void main(){ v = c; gl_Position = p; }"
              : how == 3 ? "#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; centroid out vec4 v; void main(){ v = c; gl_Position = p; }"
                         : PASS, how == 1   ? "#version 450\nsample in vec4 v; out vec4 o; void main(){ o = v; }"
                    : how == 2 ? "#version 450\nin vec4 v; out vec4 o; void main(){ o = v; gl_SampleMask[0] = int(gl_FragCoord.x) * 7; }"
                    : how == 3 ? "#version 450\ncentroid in vec4 v; out vec4 o; void main(){ o = vec4(v.rgb, float(gl_SampleMaskIn[0]) / 65536); }"
                               : SHOW);
      vertices(v, 24, 8);
      glEnable(GL_DEPTH_TEST);
      if (how == 4) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
      glClearColor(0, 0, 0, 0);
      glClearDepth(1);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 24);
      glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
      glDisable(GL_DEPTH_TEST);
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, plain);
      glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
      glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
      glBindFramebuffer(GL_FRAMEBUFFER, plain);
      picture();
    }
}
/** Shows a framebuffer's color as one with a sample a pixel. */
static void resolved(GLuint fb) {
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, plain);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
  glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  glBindFramebuffer(GL_FRAMEBUFFER, plain);
  picture();
}
/** What each sample is: the four of a pixel beside each other, of a quarter of the picture. */
static void each_sample(GLuint texture) {
  glBindFramebuffer(GL_FRAMEBUFFER, plain);
  glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, texture);
  program(WHOLE, "#version 450\nuniform sampler2DMS s; out vec4 o; void main(){ ivec2 p = ivec2(gl_FragCoord.xy); o = texelFetch(s, p / 2 + ivec2(20, 15), (p.x & 1) + (p.y & 1) * 2); }");
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  picture();
}
/** What decides which samples are drawn, and what they get. */
static void samples(void) {
  GLuint fb, t;
  glGenFramebuffers(1, &fb);
  glGenTextures(1, &t);
  glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, t);
  glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, W, H, GL_TRUE);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, t, 0);
  glClearColor(0, 0, 0, 0);
  // By alpha: dithered or not, and with a mask of the shader's too. (With a thread for each sample llvmpipe has it wrong: it keeps all.)
  void (*dither)(GLenum) = (void (*)(GLenum))eglGetProcAddress("glAlphaToCoverageDitherControlNV");
  static const char *const alphas[] = {"#version 450\nin vec2 t; out vec4 o; void main(){ o = vec4(1, t.y, 0, t.x * 1.2 - .1); }",
                                       "#version 450\nin vec2 t; out vec4 o; void main(){ o = vec4(1, t.y, 0, t.x * 1.2 - .1); gl_SampleMask[0] = t.y > .5 ? 15 : 7; }"};
  glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  for (int i = 0; i < 4; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glClear(GL_COLOR_BUFFER_BIT);
    dither(i & 1 ? 0x934F : 0x934E);
    program(WHOLE, alphas[i / 2]);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    resolved(fb);
    glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  }
  dither(0x934D);
  glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  // Two targets, and it's always the first one's alpha.
  GLuint more, two[2];
  glGenFramebuffers(1, &more);
  glGenTextures(2, two);
  glBindFramebuffer(GL_FRAMEBUFFER, more);
  for (int i = 0; i < 2; i++) {
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, two[i]);
    glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, i ? GL_RGBA16F : GL_RGBA8, W, H, GL_TRUE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + (GLenum)i, GL_TEXTURE_2D_MULTISAMPLE, two[i], 0);
  }
  glDrawBuffers(2, (GLenum[]){GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1});
  glClear(GL_COLOR_BUFFER_BIT);
  glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  program(WHOLE, "#version 450\nin vec2 t; layout(location=0) out vec4 o; layout(location=1) out vec4 p; void main(){ o = vec4(1, t, t.x); p = vec4(t.y, 1, 0, 1 - t.x); }");
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  for (int i = 0; i < 2; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, more);
    glReadBuffer(GL_COLOR_ATTACHMENT0 + (GLenum)i);
    resolved(more);
  }
  // Alpha that's one once it was looked at; what blending has of it.
  for (int i = 0; i < 2; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glClearColor(.5f, .5f, 0, .5f);
    glClear(GL_COLOR_BUFFER_BIT);
    program(WHOLE, alphas[0]);
    glEnable(GL_SAMPLE_ALPHA_TO_ONE);
    if (i == 1) glEnable(GL_BLEND), glBlendFunc(GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
    glDisable(GL_SAMPLE_ALPHA_TO_ONE);
    resolved(fb);
  }
  glClearColor(0, 0, 0, 0);
  // By the state's masks.
  static const struct {
    float value;
    bool inverted;
    unsigned mask;
  } masks[] = {{.5f, false, 15}, {.25f, true, 15}, {1, false, 5}, {1, false, 8}, {.75f, false, 10}, {1, false, 0}};
  for (int i = 0; i < 6; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SAMPLE_COVERAGE);
    glEnable(GL_SAMPLE_MASK);
    glSampleCoverage(masks[i].value, masks[i].inverted);
    glSampleMaski(0, masks[i].mask);
    program(WHOLE, "#version 450\nin vec2 t; out vec4 o; void main(){ o = vec4(t, float(gl_SampleMaskIn[0]) / 15, 1); }");
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_SAMPLE_COVERAGE);
    glDisable(GL_SAMPLE_MASK);
    resolved(fb);
  }
  // A thread for each sample, by the state and by what the shader looks at; and values at other places than the pixel's own.
  // (gl_FragCoord isn't looked at: Mesa's drivers for Intel have it in the pixel's middle all the same.)
  const float one[] = {-.9f, -.8f, -.9f, 1, 1, 0, 0, 1, .8f, -.6f, .3f, 1.5f, 0, 1, 0, 1, 0, .9f, .9f, 1, 0, 0, 1, 1};
  static const char *const looks[] = {"in vec4 v; out vec4 o; void main(){ o = v; }",
                                      "in vec4 v; out vec4 o; void main(){ o = vec4(gl_SamplePosition, float(gl_SampleID) / 4, 1); }",
                                      "in vec4 v; out vec4 o; void main(){ o = vec4(float(gl_SampleMaskIn[0]) / 15, fract(v.xy * 9), float(gl_SampleID + 1) / 4); }",
                                      "in vec4 v; out vec4 o; void main(){ o = vec4(interpolateAtCentroid(v).rgb, 1); }",
                                      "in vec4 v; out vec4 o; void main(){ o = vec4(interpolateAtSample(v, 2).rgb, 1); }",
                                      "in vec4 v; out vec4 o; void main(){ o = vec4(interpolateAtOffset(v, vec2(-.3, .45)).rgb, 1); }",
                                      "noperspective in vec4 v; out vec4 o; void main(){ o = vec4(interpolateAtOffset(v, vec2(.25, -.5)).rgb, 1); }"};
  for (int i = 0; i < 8; i++) {
    char fs[300];
    snprintf(fs, sizeof fs, "#version 450\n%s", looks[i == 0 ? 0 : i - 1]);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glClear(GL_COLOR_BUFFER_BIT);
    program(i == 7 ? "#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; noperspective out vec4 v; void main(){ v = c; gl_Position = p; }" : PASS, fs);
    if (i == 0) glEnable(GL_SAMPLE_SHADING), glMinSampleShading(1);
    vertices(one, 3, 8);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_SAMPLE_SHADING);
    each_sample(t);
  }
  // Lines and points, whose edges are by samples; and a logic operation, for each of them.
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glClear(GL_COLOR_BUFFER_BIT);
  program(PASS, SHOW);
  glLineWidth(3);
  glPointSize(11);
  vertices(one, 3, 8);
  glDrawArrays(GL_LINE_LOOP, 0, 3);
  glEnable(GL_COLOR_LOGIC_OP);
  glLogicOp(GL_XOR);
  glDrawArrays(GL_POINTS, 0, 3);
  glDisable(GL_COLOR_LOGIC_OP);
  glLineWidth(1);
  glPointSize(1);
  each_sample(t);
}
static GLuint texture(GLenum target, GLenum format, int w, int h, int d, int levels) {
  GLuint t;
  glGenTextures(1, &t);
  glBindTexture(target, t);
  if (d > 0) glTexStorage3D(target, levels, format, w, h, d);
  else glTexStorage2D(target, levels, format, w, h);
  return t;
}
static void bytes_of(unsigned char *b, int n) {
  for (int i = 0; i < n; i++) b[i] = (unsigned char)(shuffled() * 256);
}
static void textures(void) {
  static unsigned char b[64 * 64 * 16 * 16];
  bytes_of(b, sizeof b);
  const GLuint t = texture(GL_TEXTURE_2D, GL_RGBA8, 37, 23, 0, 6);
  (void)t;
  for (int l = 0; l < 6; l++) glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, 37 >> l ? 37 >> l : 1, 23 >> l ? 23 >> l : 1, GL_RGBA, GL_UNSIGNED_BYTE, b + l * 999);
  static const GLenum wraps[] = {GL_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT, GL_CLAMP_TO_BORDER, GL_MIRROR_CLAMP_TO_EDGE};
  static const GLenum filters[] = {GL_NEAREST, GL_LINEAR, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR};
  const float border[] = {1, 0, 1, .5f};
  glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
  for (int i = 0; i < 5; i++) {
    program(WHOLE, "#version 450\nin vec2 t; uniform sampler2D s; out vec4 o; void main(){ o = texture(s, t * 3.3 - 1.1); }");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wraps[i]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wraps[(i + 1) % 5]);
    for (int l = 0; l < 2; l++) {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, l ? GL_LINEAR : GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, l ? GL_LINEAR : GL_NEAREST);
      fresh();
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      picture();
    }
  }
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
  static const char *const ways[] = {
      "o = texture(s, t * 9);",
      "o = texture(s, t * 5, 1.3);",
      "o = textureLod(s, t * 2, t.x * 6 - 1);",
      "o = textureGrad(s, t, vec2(t.x * .3, 0), vec2(0, t.y * .3));",
      "o = textureOffset(s, t * 4, ivec2(3, -5));",
      "o = textureLodOffset(s, t * 2, t.y * 4, ivec2(-2, 1));",
      "o = texelFetch(s, ivec2(t * vec2(18, 11)), 1);",
      "o = textureGather(s, t * 2, 2);",
      "o = textureGatherOffset(s, t * 2, ivec2(-3, 2), 1);",
      "o = vec4(textureQueryLod(s, t * 7) / 8, textureSize(s, 1) / 32.);",
      "o = textureProj(s, vec3(t * 3, t.x + 1));",
      "o = textureGatherOffsets(s, t, ivec2[4](ivec2(0, 1), ivec2(2, 3), ivec2(-4, 5), ivec2(6, -7)));",
      "o = vec4(textureQueryLevels(s)) / 8;",
      "o = textureGradOffset(s, t * 2, vec2(.1, .02), vec2(.05, .1), ivec2(1, 2));",
      "o = textureOffset(s, t * 4, ivec2(1, -1), -1.5);",
  };
  for (unsigned k = 0; k < sizeof ways / sizeof ways[0]; k++) {
    char fs[512];
    snprintf(fs, sizeof fs, "#version 450\nin vec2 t; uniform sampler2D s; out vec4 o; void main(){ %s }", ways[k]);
    program(WHOLE, fs);
    for (unsigned f = k < 4 ? 0 : 5; f < 6; f++) {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)filters[f]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f & 1 ? GL_LINEAR : GL_NEAREST);
      fresh();
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      picture();
    }
  }
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, .7f);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_LOD, 1.4f);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, 2.6f);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 1);
  program(WHOLE, "#version 450\nin vec2 t; uniform sampler2D s; out vec4 o; void main(){ o = texture(s, t * 5); }");
  fresh();
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  picture();
  // Each of eleven levels is drawn to.
  const GLuint many = texture(GL_TEXTURE_2D, GL_RGBA8, 1024, 512, 0, 11);
  GLuint f;
  glGenFramebuffers(1, &f);
  glBindFramebuffer(GL_FRAMEBUFFER, f);
  for (int l = 0; l < 11; l++) {
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, many, l);
    glClearColor((float)l / 11, (float)(l * 5 % 11) / 11, 1 - (float)l / 11, 1);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
  program(WHOLE, "#version 450\nin vec2 t; uniform sampler2D s; out vec4 o; void main(){ o = textureLod(s, t, floor(t.x * 11)); }");
  fresh();
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  picture();
}
static void shapes(void) {
  static unsigned char b[64 * 64 * 4 * 24];
  bytes_of(b, sizeof b);
  static const struct {
    GLenum target;
    int w, h, d, levels;
    const char *kind, *at;
  } all[] = {{GL_TEXTURE_3D, 17, 13, 9, 4, "sampler3D", "vec3(t * 2, t.x + t.y)"},
             {GL_TEXTURE_2D_ARRAY, 21, 34, 7, 5, "sampler2DArray", "vec3(t * 2, t.x * 7)"},
             {GL_TEXTURE_CUBE_MAP, 32, 32, 0, 6, "samplerCube", "vec3(cos(t.x * 6.3), t.y * 3 - 1.5, sin(t.x * 6.3))"},
             {GL_TEXTURE_CUBE_MAP_ARRAY, 16, 16, 12, 5, "samplerCubeArray", "vec4(cos(t.x * 6.3), t.y * 3 - 1.5, sin(t.x * 6.3), t.y * 2)"},
             {GL_TEXTURE_1D_ARRAY, 53, 9, 0, 6, "sampler1DArray", "vec2(t.x * 2, t.y * 9)"},
             {GL_TEXTURE_RECTANGLE, 53, 29, 0, 1, "sampler2DRect", "t * vec2(60, 30)"}};
  glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
  for (int k = 0; k < 6; k++) {
    texture(all[k].target, GL_RGBA8, all[k].w, all[k].h, all[k].d, all[k].levels);
    for (int l = 0; l < all[k].levels; l++) {
      const int w = all[k].w >> l ? all[k].w >> l : 1, h = all[k].target == GL_TEXTURE_1D_ARRAY ? all[k].h : all[k].h >> l ? all[k].h >> l : 1;
      const int d = all[k].target != GL_TEXTURE_3D ? all[k].d : all[k].d >> l ? all[k].d >> l : 1;
      if (all[k].target == GL_TEXTURE_CUBE_MAP)
        for (int f = 0; f < 6; f++) glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f, l, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, b + f * 4096 + l * 77);
      else if (d > 0) glTexSubImage3D(all[k].target, l, 0, 0, 0, w, h, d, GL_RGBA, GL_UNSIGNED_BYTE, b + l * 1024);
      else glTexSubImage2D(all[k].target, l, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, b + l * 1024);
    }
    for (int way = 0; way < 4; way++) {
      if (k == 5 && way > 1) continue;
      char fs[700];
      snprintf(fs, sizeof fs, "#version 450\nin vec2 t; uniform %s s; out vec4 o; void main(){ o = %s; }", all[k].kind, way < 2 ? "texture(s, AT)" : way == 2 ? "textureLod(s, AT, 1.4)" : "texture(s, AT, 1.)");
      char *at;
      while ((at = strstr(fs, "AT")) != NULL) {
        char rest[700];
        snprintf(rest, sizeof rest, "%s%s", all[k].at, at + 2);
        strcpy(at, rest);
      }
      program(WHOLE, fs);
      glTexParameteri(all[k].target, GL_TEXTURE_MIN_FILTER, k == 5 ? (way ? GL_LINEAR : GL_NEAREST) : way ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
      glTexParameteri(all[k].target, GL_TEXTURE_MAG_FILTER, way ? GL_LINEAR : GL_NEAREST);
      fresh();
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      picture();
    }
  }
  // Depth that's compared.
  const GLuint t = texture(GL_TEXTURE_2D, GL_DEPTH_COMPONENT32F, 32, 32, 0, 1);
  (void)t;
  static float z[1024];
  for (int i = 0; i < 1024; i++) z[i] = shuffled();
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 32, 32, GL_DEPTH_COMPONENT, GL_FLOAT, z);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
  for (int i = 0; i < 8; i++) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_NEVER + i);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, i & 1 ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, i & 1 ? GL_LINEAR : GL_NEAREST);
    program(WHOLE, i & 2 ? "#version 450\nin vec2 t; uniform sampler2DShadow s; out vec4 o; void main(){ o = textureGather(s, t, t.x); }"
                         : "#version 450\nin vec2 t; uniform sampler2DShadow s; out vec4 o; void main(){ o = vec4(texture(s, vec3(t, t.x)), textureLod(s, vec3(t, .5), 0), 0, 1); }");
    fresh();
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    picture();
  }
}
static void formats(void) {
  static unsigned char b[64 * 64 * 16];
  bytes_of(b, sizeof b);
  static const GLenum all[] = {GL_R8,      GL_RG8,      GL_RGBA8,   GL_SRGB8_ALPHA8, GL_R16,     GL_RG16,    GL_RGBA16, GL_R16F,   GL_RG16F,   GL_RGBA16F, GL_R32F,         GL_RG32F,
                               GL_RGBA32F, GL_RGB10_A2, GL_RGB565,  GL_RGB5_A1,      GL_RGBA4,   GL_RGB9_E5, GL_R8_SNORM, GL_RG8_SNORM, GL_RGBA8_SNORM, GL_RGBA16_SNORM, GL_R11F_G11F_B10F, GL_RGB32F, GL_RGB8};
  program(WHOLE, "#version 450\nin vec2 t; uniform sampler2D s; out vec4 o; void main(){ o = texture(s, t) * .5; }");
  target_of(GL_RGBA32F, 0, 0);
  for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++) {
    texture(GL_TEXTURE_2D, all[i], 40, 30, 0, 1);
    const bool floats = i >= 7 && i <= 12;
    static float f[4800];
    for (int k = 0; k < 4800; k++) f[k] = shuffled() * 10 - 5;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 40, 30, GL_RGBA, floats ? GL_FLOAT : GL_UNSIGNED_BYTE, floats ? (void *)f : (void *)b);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    picture();
  }
  static const GLenum packed[] = {GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, GL_COMPRESSED_RED_RGTC1, GL_COMPRESSED_SIGNED_RED_RGTC1,
                                  GL_COMPRESSED_RG_RGTC2, GL_COMPRESSED_SIGNED_RG_RGTC2, GL_COMPRESSED_RGBA_BPTC_UNORM, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT, GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT};
  for (unsigned i = 0; i < sizeof packed / sizeof packed[0]; i++) {
    texture(GL_TEXTURE_2D, packed[i], 41, 30, 0, 3);
    const int block = i < 2 || i == 4 || i == 5 ? 8 : 16;
    glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 41, 30, packed[i], 11 * 8 * block, b);
    glCompressedTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 20, 15, packed[i], 5 * 4 * block, b + 99);
    glCompressedTexSubImage2D(GL_TEXTURE_2D, 2, 0, 0, 10, 7, packed[i], 3 * 2 * block, b + 300);
    program(WHOLE, "#version 450\nin vec2 t; uniform sampler2D s; out vec4 o; void main(){ o = textureLod(s, t, float(int(t.x * 3))) * .5; }");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    picture();
  }
  static const struct {
    GLenum format, of, type;
    const char *kind;
  } whole[] = {{GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, "u"}, {GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE, "i"},        {GL_RGBA16UI, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, "u"},
               {GL_R32I, GL_RED_INTEGER, GL_INT, "i"},              {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, "u"}, {GL_RGB10_A2UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT_2_10_10_10_REV, "u"}};
  for (int i = 0; i < 6; i++) {
    texture(GL_TEXTURE_2D, whole[i].format, 40, 30, 0, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 40, 30, whole[i].of, whole[i].type, b);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    char fs[300];
    snprintf(fs, sizeof fs, "#version 450\nin vec2 t; uniform %ssampler2D s; out vec4 o; void main(){ o = vec4(texture(s, t) %% 256) / 256; }", whole[i].kind);
    program(WHOLE, fs);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    picture();
  }
  // From a buffer.
  GLuint tb, t;
  glGenBuffers(1, &tb);
  glBindBuffer(GL_TEXTURE_BUFFER, tb);
  glBufferData(GL_TEXTURE_BUFFER, 4096, b, GL_STATIC_DRAW);
  glGenTextures(1, &t);
  glBindTexture(GL_TEXTURE_BUFFER, t);
  glTexBuffer(GL_TEXTURE_BUFFER, GL_RG8, tb);
  program(WHOLE, "#version 450\nin vec2 t; uniform samplerBuffer s; out vec4 o; void main(){ o = texelFetch(s, int(gl_FragCoord.x) + 16 * int(gl_FragCoord.y)); }");
  glClear(GL_COLOR_BUFFER_BIT);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  picture();
  // Vertices of all kinds.
  static const struct {
    GLenum type;
    int n, bytes;
    bool normal;
  } attributes[] = {{GL_BYTE, 4, 4, true},   {GL_UNSIGNED_BYTE, 4, 4, true}, {GL_SHORT, 2, 4, true}, {GL_UNSIGNED_SHORT, 4, 8, true}, {GL_HALF_FLOAT, 4, 8, false}, {GL_INT_2_10_10_10_REV, 4, 4, true}, {GL_UNSIGNED_BYTE, 3, 4, false},
                    {GL_SHORT, 3, 8, false}, {GL_FIXED, 2, 8, false},        {GL_DOUBLE, 2, 16, false}, {GL_UNSIGNED_INT, 1, 4, false}, {GL_FLOAT, 3, 12, false}};
  for (int i = 0; i < 12; i++) {
    program("#version 450\nlayout(location=0) in vec4 c; out vec4 v; void main(){ v = fract(abs(c) / (length(c) < 1000 ? 7 : 1e7)); vec2 t = vec2(gl_VertexID % 8, gl_VertexID / 8 * 2 + gl_VertexID % 2) / 5; gl_Position = vec4(t - .8, 0, 1); }", SHOW);
    static union {
      unsigned char raw[1024];
      double d[128];
      unsigned short h[512];
    } data;
    memcpy(data.raw, b, 1024);
    if (attributes[i].type == GL_DOUBLE)
      for (int k = 0; k < 128; k++) data.d[k] = shuffled() * 9;
    if (attributes[i].type == GL_HALF_FLOAT)
      for (int k = 0; k < 512; k++) data.h[k] = (unsigned short)(0x3000 + k * 13);
    if (attributes[i].type == GL_FLOAT)
      for (int k = 0; k < 256; k++) ((float *)&data)[k] = shuffled() * 9;
    GLuint vb;
    glGenBuffers(1, &vb);
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glBufferData(GL_ARRAY_BUFFER, sizeof data, &data, GL_STATIC_DRAW);
    glDisableVertexAttribArray(1);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, attributes[i].n, attributes[i].type, attributes[i].normal, attributes[i].bytes, NULL);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 32);
    picture();
  }
}
static void copies(void) {
  static unsigned char b[128 * 96 * 4];
  bytes_of(b, sizeof b);
  GLuint t = texture(GL_TEXTURE_2D, GL_RGBA8, W, H, 0, 7), fb;
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, b);
  glGenerateMipmap(GL_TEXTURE_2D);
  glGenFramebuffers(1, &fb);
  for (int l = 0; l < 3; l++) {
    fresh();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, l);
    glBlitFramebuffer(0, 0, W >> l, H >> l, 10, 5, 100, 90, GL_COLOR_BUFFER_BIT, l & 1 ? GL_LINEAR : GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, plain);
    picture();
  }
  glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 17, 9, 3, 4, 60, 50);
  glCopyImageSubData(t, GL_TEXTURE_2D, 0, 5, 6, 0, t, GL_TEXTURE_2D, 1, 7, 3, 0, 40, 30, 1);
  for (int l = 0; l < 2; l++) {
    static float px[W * H * 4];
    glGetTexImage(GL_TEXTURE_2D, l, GL_RGBA, GL_FLOAT, px);
    keep(px, W >> l, H >> l);
  }
  // Drawn, then read as a texture, and drawn again, some times.
  GLuint two[2], of[2];
  glGenFramebuffers(2, of);
  for (int i = 0; i < 2; i++) {
    two[i] = texture(GL_TEXTURE_2D, GL_RGBA16F, W, H, 0, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, of[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, two[i], 0);
    glClearColor(.2f, .5f, .7f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  program(WHOLE, "#version 450\nin vec2 t; uniform sampler2D s; out vec4 o; void main(){ o = texture(s, t * .9 + .03) * .9 + vec4(fract(t * 4), 0, 0) * .2; }");
  for (int i = 0; i < 6; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, of[i & 1]);
    glBindTexture(GL_TEXTURE_2D, two[~i & 1]);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  }
  picture();
  // Layers, chosen by the vertex shader.
  GLuint layers = texture(GL_TEXTURE_2D_ARRAY, GL_RGBA8, W, H, 5, 1), lf;
  glGenFramebuffers(1, &lf);
  glBindFramebuffer(GL_FRAMEBUFFER, lf);
  glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, layers, 0);
  glClear(GL_COLOR_BUFFER_BIT);
  program("#version 450\n#extension GL_ARB_shader_viewport_layer_array : require\nout vec4 v; void main(){ vec2 t = vec2(gl_VertexID & 1, gl_VertexID >> 1); gl_Layer = gl_InstanceID; v = vec4(t, gl_InstanceID * .2, 1); gl_Position = vec4(t * 1.5 - 1 + gl_InstanceID * .1, 0, 1); }", SHOW);
  glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 5);
  for (int l = 0; l < 5; l += 2) {
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, layers, 0, l);
    picture();
  }
}
/** Whole numbers that were drawn, as floats: so much of each. */
static void whole_ones(bool sign, float by) {
  static union {
    int i[W * H * 4];
    unsigned u[W * H * 4];
  } whole;
  static float as[W * H * 4];
  glReadPixels(0, 0, W, H, GL_RGBA_INTEGER, sign ? GL_INT : GL_UNSIGNED_INT, &whole);
  for (int i = 0; i < W * H * 4; i++) as[i] = (sign ? (float)whole.i[i] : (float)whole.u[i]) * by;
  keep(as, W, H);
}
/** What's drawn to: formats of whole numbers, layers and slices, several viewports; and with two colors, or logic, or only some channels. */
static void targets(void) {
  static const struct {
    GLenum format;
    bool sign;
    float by;
  } wholes[] = {{GL_RGBA8I, true, 1.f / 127},      {GL_R8UI, false, 1.f / 255},         {GL_RG16I, true, 1.f / 32767},      {GL_RGBA16UI, false, 1.f / 65535}, {GL_R32I, true, 1e-9f},
                {GL_RGBA32UI, false, 1.f / 4e9f}, {GL_RGB10_A2UI, false, 1.f / 1023}, {GL_RG32I, true, 1e-9f},            {GL_RG8UI, false, 1.f / 255}};
  for (int i = 0; i < 9; i++) {
    target_of(wholes[i].format, 0, 0);
    if (wholes[i].sign) glClearBufferiv(GL_COLOR, 0, (int[]){-5, 100, 7, 120});
    else glClearBufferuiv(GL_COLOR, 0, (unsigned[]){5, 100, 255, 3});
    // (What's too large for a channel is cut off by a few of them, or held: so none is.)
    char fs[300];
    snprintf(fs, sizeof fs, "#version 450\nin vec2 t; out %svec4 o; void main(){ o = %svec4(gl_FragCoord.xyxy * vec4(.9, 1, 1, .03)) %s; }", wholes[i].sign ? "i" : "u", wholes[i].sign ? "i" : "u", wholes[i].sign ? "- 60" : "");
    program(WHOLE, fs);
    glEnable(GL_SCISSOR_TEST);
    glScissor(9, 5, 100, 80);
    glEnable(GL_BLEND); // (Which isn't for whole numbers.)
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
    // Logic is, for some of the channels.
    glScissor(40, 30, 40, 30);
    glEnable(GL_COLOR_LOGIC_OP);
    glLogicOp(GL_XOR);
    glColorMask(1, 0, 1, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glColorMask(1, 1, 1, 1);
    glDisable(GL_COLOR_LOGIC_OP);
    glDisable(GL_SCISSOR_TEST);
    whole_ones(wholes[i].sign, wholes[i].by);
  }
  // Logic with what's rounded, too. (Not with sRGB and floats: OpenGL has none there, but the hardware does as it's told, by the PRM's "Logic Ops",
  // and iris tells it. Nor with 5 bits, where llvmpipe rounds down.)
  static const GLenum rounded[] = {GL_RGB10_A2, GL_RG8, GL_RGBA16, GL_RGBA8_SNORM};
  for (int i = 0; i < 4; i++) {
    target_of(rounded[i], 0, 0);
    glClearColor(.3f, .6f, .9f, .5f);
    glClear(GL_COLOR_BUFFER_BIT);
    program(WHOLE, "#version 450\nin vec2 t; out vec4 o; void main(){ o = vec4(t, 1 - t.x, .7); }");
    glEnable(GL_COLOR_LOGIC_OP);
    glLogicOp(i & 1 ? GL_EQUIV : GL_AND_REVERSE);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_COLOR_LOGIC_OP);
    picture();
  }
  // Two colors, by all the factors that take the second.
  static const GLenum seconds[] = {GL_SRC1_COLOR, GL_ONE_MINUS_SRC1_COLOR, GL_SRC1_ALPHA, GL_ONE_MINUS_SRC1_ALPHA};
  const GLuint two = target_of(GL_RGBA16F, 0, 0);
  program(WHOLE, "#version 450\nin vec2 t; layout(location=0,index=0) out vec4 o; layout(location=0,index=1) out vec4 p; void main(){ o = vec4(t, 1, .8); p = vec4(1 - t.x, t.x, .5, t.y); }");
  for (int i = 0; i < 4; i++) {
    glBindFramebuffer(GL_FRAMEBUFFER, two);
    glClearColor(.3f, .6f, .9f, .5f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, i & 1 ? GL_FUNC_SUBTRACT : GL_MAX);
    glBlendFuncSeparate(seconds[i], seconds[(i + 1) % 4], seconds[3 - i], GL_ONE);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ZERO);
    picture();
  }
  // Each target has its own blending and mask.
  GLuint many, tex[3];
  glGenFramebuffers(1, &many);
  glGenTextures(3, tex);
  glBindFramebuffer(GL_FRAMEBUFFER, many);
  GLenum buffers[3];
  for (int i = 0; i < 3; i++) {
    glBindTexture(GL_TEXTURE_2D, tex[i]);
    glTexStorage2D(GL_TEXTURE_2D, 1, i == 1 ? GL_SRGB8_ALPHA8 : GL_RGBA8, W, H);
    glFramebufferTexture2D(GL_FRAMEBUFFER, buffers[i] = GL_COLOR_ATTACHMENT0 + (GLenum)i, GL_TEXTURE_2D, tex[i], 0);
  }
  // (The second output goes to the third target, the first nowhere but to the first.)
  glDrawBuffers(3, (GLenum[]){buffers[0], buffers[2], buffers[1]});
  glClear(GL_COLOR_BUFFER_BIT);
  program(WHOLE, "#version 450\nin vec2 t; layout(location=0) out vec4 a; layout(location=1) out vec4 b; layout(location=2) out vec4 c; void main(){ a = vec4(t, 0, .5); b = vec4(1, t, .25); c = vec4(t.yyx, .6); }");
  glEnablei(GL_BLEND, 0);
  glEnablei(GL_BLEND, 2);
  glBlendFunci(0, GL_SRC_ALPHA, GL_ONE);
  glBlendFunci(2, GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA);
  glBlendEquationi(2, GL_FUNC_REVERSE_SUBTRACT);
  glColorMaski(1, 0, 1, 1, 0);
  glEnable(GL_FRAMEBUFFER_SRGB);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisable(GL_FRAMEBUFFER_SRGB);
  glDisable(GL_BLEND);
  glBlendEquation(GL_FUNC_ADD);
  glColorMask(1, 1, 1, 1);
  for (int i = 0; i < 3; i++) {
    glReadBuffer(buffers[i]);
    picture();
  }
  // Slices, sides of a cube, and layers' levels: all are cleared at once, then drawn to by number, with depth of their own.
  static const struct {
    GLenum target;
    int d, level;
  } deep[] = {{GL_TEXTURE_3D, 6, 0}, {GL_TEXTURE_3D, 6, 1}, {GL_TEXTURE_CUBE_MAP, 0, 0}, {GL_TEXTURE_2D_ARRAY, 6, 1}, {GL_TEXTURE_CUBE_MAP_ARRAY, 12, 1}};
  static const char *const layered = "#version 450\n#extension GL_ARB_shader_viewport_layer_array : require\nout vec4 v; void main(){ vec2 t = vec2(gl_VertexID & 1, gl_VertexID >> 1); int i = gl_InstanceID; gl_Layer = i * 5 % 3; v = vec4(t, i * .1, 1); gl_Position = vec4(t * 1.5 - 1 + i % 4 * .1, .5 - i * .05, 1); }";
  for (int k = 0; k < 5; k++) {
    const bool cube = deep[k].target == GL_TEXTURE_CUBE_MAP || deep[k].target == GL_TEXTURE_CUBE_MAP_ARRAY;
    const int w = cube ? 256 : W << deep[k].level, h = cube ? 256 : H << deep[k].level;
    GLuint f;
    glGenFramebuffers(1, &f);
    const GLuint t = texture(deep[k].target, GL_RGBA8, w, h, deep[k].d, 3);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, deep[k].level);
    if (k > 1) {
      const GLuint z = texture(deep[k].target, GL_DEPTH_COMPONENT32F, w, h, deep[k].d, 3);
      glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, z, deep[k].level);
      glEnable(GL_DEPTH_TEST);
    }
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) printf("%s: layers %d aren't complete\n", name, k);
    glClearColor(.1f, .1f * (float)k, .5f, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    program(layered, SHOW);
    glViewport(0, 0, W, H);
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 9);
    glDisable(GL_DEPTH_TEST);
    for (int l = 0; l < 3; l++) {
      GLuint of;
      glGenFramebuffers(1, &of);
      glBindFramebuffer(GL_FRAMEBUFFER, of);
      if (deep[k].target == GL_TEXTURE_CUBE_MAP) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)l * 2, t, deep[k].level);
      else glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, deep[k].level, l);
      picture();
    }
  }
  // Viewports and scissors, each with its own depths.
  for (int i = 0; i < 6; i++) {
    glViewportIndexedf((GLuint)i, (float)(i % 3) * 42.5f + .5f, (float)(i / 3) * 48, 40.25f, 45);
    glScissorIndexed((GLuint)i, i % 3 * 42, i / 3 * 48 + i, 42 - i * 2, 40);
    glDepthRangeIndexed((GLuint)i, i * .1, 1 - i * .15);
    if (i & 1) glEnablei(GL_SCISSOR_TEST, (GLuint)i);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, plain);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  program("#version 450\n#extension GL_ARB_shader_viewport_layer_array : require\nout vec4 v; void main(){ vec2 t = vec2(gl_VertexID & 1, gl_VertexID >> 1); gl_ViewportIndex = gl_InstanceID % 7; v = vec4(t, 0, 1); gl_Position = vec4(t * 2.5 - 1.2, t.x * 1.8 - .9, 1); }",
          "#version 450\nin vec4 v; out vec4 o; void main(){ o = vec4(v.xy, gl_FragCoord.z, float(gl_ViewportIndex) / 6); }");
  glEnable(GL_DEPTH_TEST);
  glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 7);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_SCISSOR_TEST);
  picture();
  glScissor(0, 0, W, H);
  glDepthRange(0, 1);
  glViewport(0, 0, W, H);
}
/** What's taken off before anything is drawn: by planes of the program's, by near and far; and how depth is counted. */
static void clipping(void) {
  float v[36 * 8];
  for (int i = 0; i < 36; i++) {
    const float w = .7f + shuffled(), at[] = {(shuffled() * 2 - 1) * w, (shuffled() * 2 - 1) * w, (shuffled() * 2.8f - 1.4f) * w, w, shuffled(), shuffled(), shuffled(), 1};
    memcpy(&v[i * 8], at, sizeof at);
  }
#define PLANES(what) "#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 v; out float " what "; void main(){ v = c; gl_Position = p; gl_PointSize = 9; "
  static const char *const planes[] = {PLANES("gl_ClipDistance[2]") "gl_ClipDistance[0] = p.x + .5; gl_ClipDistance[1] = .5 - p.y; }",
                                       PLANES("gl_CullDistance[2]") "gl_CullDistance[0] = p.x + .5; gl_CullDistance[1] = .5 - p.y; }",
                                       PLANES("gl_ClipDistance[1]; out float gl_CullDistance[1]") "gl_ClipDistance[0] = p.x + .5; gl_CullDistance[0] = .3 - p.y; }"};
  static const GLenum kinds[] = {GL_POINTS, GL_LINES, GL_TRIANGLES};
  glEnable(GL_PROGRAM_POINT_SIZE);
  for (int p = 0; p < 3; p++)
    for (int k = 0; k < 3; k++) {
      program(planes[p], SHOW);
      if (p != 1) glEnable(GL_CLIP_DISTANCE0);
      if (p == 0) glEnable(GL_CLIP_DISTANCE1);
      vertices(v, 36, 8);
      fresh();
      glDrawArrays(kinds[k], 0, 36);
      glDisable(GL_CLIP_DISTANCE0);
      glDisable(GL_CLIP_DISTANCE1);
      picture();
    }
  glDisable(GL_PROGRAM_POINT_SIZE);
  // Depth from 0 to 1, or turned around; the picture, too; both ends of the range nearer to each other; and nothing cut off by depth.
  program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ o = vec4(v.rg, gl_FragCoord.z, gl_FrontFacing ? 1 : .5); }");
  for (int i = 0; i < 6; i++) {
    glClipControl(i & 2 ? GL_UPPER_LEFT : GL_LOWER_LEFT, i & 1 ? GL_ZERO_TO_ONE : GL_NEGATIVE_ONE_TO_ONE);
    glDepthRange(i == 3 ? 1 : i == 4 ? .25 : 0, i == 3 ? 0 : i == 4 ? .6 : 1);
    glDepthFunc(i == 3 ? GL_GREATER : GL_LESS);
    glEnable(GL_DEPTH_TEST);
    if (i > 3) glEnable(GL_DEPTH_CLAMP);
    fresh();
    glClearDepth(i == 3 ? 0 : 1);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_CULL_FACE);
    if (i == 2) glCullFace(GL_FRONT);
    glDrawArrays(GL_TRIANGLES, 0, 36);
    glCullFace(GL_BACK);
    glDisable(GL_CULL_FACE);
    glDrawArrays(GL_LINES, 0, 12);
    glDisable(GL_DEPTH_CLAMP);
    glDisable(GL_DEPTH_TEST);
    picture();
  }
  glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
  glDepthRange(0, 1);
  glDepthFunc(GL_LESS);
  glClearDepth(1);
}
/** Depth and stencil that a shader has a say in, or that are drawn in several samples, or to nothing else. */
static void depths(void) {
  float v[24 * 8];
  for (int i = 0; i < 24; i++) {
    const float at[] = {shuffled() * 2 - 1, shuffled() * 2 - 1, shuffled() * 2 - 1, 1, shuffled(), shuffled(), shuffled(), 1};
    memcpy(&v[i * 8], at, sizeof at);
  }
  vertices(v, 24, 8);
  static const char *const looks[] = {"in vec4 v; out vec4 o; layout(depth_greater) out float gl_FragDepth; void main(){ o = v; gl_FragDepth = gl_FragCoord.z + .1 * v.r; }",
                                      "in vec4 v; out vec4 o; layout(depth_less) out float gl_FragDepth; void main(){ o = v; gl_FragDepth = gl_FragCoord.z - .1 * v.r; }",
                                      "layout(early_fragment_tests) in; in vec4 v; out vec4 o; void main(){ if (v.g < .5) discard; o = v; gl_FragDepth = 0; }",
                                      "in vec4 v; out vec4 o; void main(){ if (v.g < .5) discard; o = v; }",
                                      "#extension GL_ARB_shader_stencil_export : require\nin vec4 v; out vec4 o; void main(){ o = v; gl_FragStencilRefARB = int(v.r * 8); }",
                                      "#extension GL_ARB_shader_stencil_export : require\nin vec4 v; out vec4 o; void main(){ o = v; gl_FragStencilRefARB = int(v.r * 8); gl_FragDepth = v.b; }"};
  for (int i = 0; i < 6; i++) {
    char fs[400];
    snprintf(fs, sizeof fs, "#version 450\n%s", looks[i]);
    program(PASS, fs);
    fresh();
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(i < 4 ? GL_ALWAYS : GL_GEQUAL, 3, 0xff);
    glStencilOp(GL_KEEP, GL_INCR, i < 4 ? GL_DECR_WRAP : GL_REPLACE);
    glDrawArrays(GL_TRIANGLES, 0, 24);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    picture();
    static struct {
      float z;
      unsigned s;
    } both[W * H];
    static float four[W * H * 4];
    glReadPixels(0, 0, W, H, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, both);
    for (int k = 0; k < W * H; k++) four[k * 4] = both[k].z, four[k * 4 + 1] = (float)(both[k].s & 255) / 255, four[k * 4 + 2] = 0, four[k * 4 + 3] = 1;
    keep(four, W, H);
  }
  // Depth and stencil alone, in four samples, counted; then each sample of them as a texture.
  GLuint fb, t, q, n;
  glGenFramebuffers(1, &fb);
  glGenTextures(1, &t);
  glGenQueries(1, &q);
  glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, t);
  glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_DEPTH24_STENCIL8, W, H, GL_TRUE);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D_MULTISAMPLE, t, 0);
  glDrawBuffer(GL_NONE);
  glClearStencil(100);
  glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
  glClearStencil(0);
  glEnable(GL_DEPTH_TEST);
  glEnable(GL_STENCIL_TEST);
  glStencilFunc(GL_ALWAYS, 0, 0xff);
  glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_INCR, GL_INCR);
  glStencilOpSeparate(GL_BACK, GL_KEEP, GL_DECR, GL_KEEP);
  program(PASS, NULL);
  glBeginQuery(GL_SAMPLES_PASSED, q);
  glDrawArrays(GL_TRIANGLES, 0, 24);
  glEndQuery(GL_SAMPLES_PASSED);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_DEPTH_TEST);
  glGetQueryObjectuiv(q, GL_QUERY_RESULT, &n);
  numbers((float[]){(float)n / 1000, 0, 0, 0}, 4);
  each_sample(t);
  glTexParameteri(GL_TEXTURE_2D_MULTISAMPLE, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
  program(WHOLE, "#version 450\nuniform usampler2DMS s; out vec4 o; void main(){ ivec2 p = ivec2(gl_FragCoord.xy); o = vec4(texelFetch(s, p / 2 + ivec2(20, 15), (p.x & 1) + (p.y & 1) * 2).r) / 200; }");
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  picture();
}
static void computes(void) {
  GLuint b;
  glGenBuffers(1, &b);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b);
  static float v[4096 * 4];
  for (int i = 0; i < 4096 * 4; i++) v[i] = shuffled();
  static const char *const texts[] = {
      "layout(local_size_x=64) in; layout(std430,binding=0) buffer B { vec4 v[]; }; void main(){ uint i = gl_GlobalInvocationID.x; v[i] = v[i] * 2 + vec4(gl_LocalInvocationID.x, gl_WorkGroupID.x, gl_LocalInvocationIndex, 1); }",
      "layout(local_size_x=8,local_size_y=8) in; layout(std430,binding=0) buffer B { vec4 v[]; }; shared vec4 s[64]; void main(){ uint i = gl_LocalInvocationIndex; s[i] = v[i + gl_WorkGroupID.x * 64]; barrier(); vec4 a = vec4(0); for (int k = 0; k < 64; k++) a += s[k]; barrier(); v[i + gl_WorkGroupID.x * 64] = a / 64 + s[63 - i]; }",
      "layout(local_size_x=5,local_size_y=3,local_size_z=2) in; layout(std430,binding=0) buffer B { vec4 v[]; }; void main(){ uint i = gl_LocalInvocationIndex + 30 * (gl_WorkGroupID.x + gl_WorkGroupID.y * 4); v[i].xyz = vec3(gl_GlobalInvocationID); }",
      "layout(local_size_x=100) in; layout(std430,binding=0) buffer B { uint n; uint least; uint xs; uint d; vec4 v[]; }; shared uint c; void main(){ atomicAdd(n, 1u); atomicMin(least, gl_GlobalInvocationID.x + 5u); atomicXor(xs, gl_GlobalInvocationID.x * 77u); atomicAdd(c, 3u); barrier(); if (gl_LocalInvocationIndex == 0) v[gl_WorkGroupID.x] = vec4(1); }",
      "#extension GL_KHR_shader_subgroup_arithmetic : enable\n#extension GL_KHR_shader_subgroup_ballot : enable\n#extension GL_KHR_shader_subgroup_shuffle : enable\nlayout(local_size_x=32) in; layout(std430,binding=0) buffer B { vec4 v[]; }; void main(){ uint i = gl_GlobalInvocationID.x; v[i] = v[i].wzyx; if ((i & 3) == 1) v[i].x = sin(v[i].y); else for (int k = 0; k < int(i % 7); k++) v[i].z = v[i].z * 1.5 + .25; }",
  };
  for (int i = 0; i < 5; i++) {
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof v, v, GL_DYNAMIC_COPY);
    char text[1500];
    snprintf(text, sizeof text, "#version 450\n%s", texts[i]);
    compute(text);
    if (i & 1) {
      GLuint d;
      glGenBuffers(1, &d);
      const unsigned n[] = {i == 2 ? 4 : 12, i == 2 ? 3 : 1, 1};
      glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, d);
      glBufferData(GL_DISPATCH_INDIRECT_BUFFER, 12, n, GL_STATIC_DRAW);
      glDispatchComputeIndirect(0);
    } else
      glDispatchCompute(i == 2 ? 4 : 16, i == 2 ? 3 : 1, 1);
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    static float back[4096 * 4];
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof back, back);
    if (i == 3)
      for (int k = 0; k < 4; k++) {
        unsigned w;
        memcpy(&w, &back[k], 4);
        back[k] = (float)(w % 65536);
      }
    numbers(back, 4096);
  }
  // Images.
  static const struct {
    GLenum format;
    const char *of;
  } images[] = {{GL_RGBA8, "rgba8"}, {GL_RGBA16F, "rgba16f"}, {GL_R32F, "r32f"}, {GL_RGBA32F, "rgba32f"}, {GL_RG16, "rg16"}, {GL_R11F_G11F_B10F, "r11f_g11f_b10f"}, {GL_RGBA8_SNORM, "rgba8_snorm"}};
  for (int i = 0; i < 7; i++) {
    const GLuint t = texture(GL_TEXTURE_2D, images[i].format, W, H, 0, 1);
    glBindImageTexture(0, t, 0, 0, 0, GL_READ_WRITE, images[i].format);
    char text[700];
    snprintf(text, sizeof text, "#version 450\nlayout(local_size_x=8,local_size_y=4) in; layout(%s,binding=0) uniform image2D m; void main(){ ivec2 p = ivec2(gl_GlobalInvocationID.xy); if ((p.x & 8) == 0) imageStore(m, p, vec4(vec2(p) / imageSize(m), .3, .7)); barrier(); memoryBarrierImage(); if ((p.x & 8) == 0) imageStore(m, p + ivec2(8, 0), imageLoad(m, p) * .5); }", images[i].of);
    compute(text);
    glDispatchCompute(W / 8, H / 4, 1);
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    static float px[W * H * 4];
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_FLOAT, px);
    keep(px, W, H);
  }
  {
    const GLuint t = texture(GL_TEXTURE_3D, GL_R32UI, 16, 16, 8, 1);
    glClearTexImage(t, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, NULL);
    glBindImageTexture(0, t, 0, 1, 0, GL_READ_WRITE, GL_R32UI);
    compute("#version 450\nlayout(local_size_x=16) in; layout(r32ui,binding=0) uniform uimage3D m; void main(){ uint i = gl_GlobalInvocationID.x; imageAtomicAdd(m, ivec3(i & 15u, i >> 4 & 15u, i & 7u), i); imageAtomicMax(m, ivec3(i & 15u, 3, 2), i * 3u); }");
    glDispatchCompute(64, 1, 1);
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    static unsigned w[2048];
    static float f[2048];
    glGetTexImage(GL_TEXTURE_3D, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, w);
    for (int i = 0; i < 2048; i++) f[i] = (float)w[i];
    numbers(f, 2048);
  }
}
static void questions(void) {
  GLuint q[4];
  glGenQueries(4, q);
  const float one[] = {-.9f, -.8f, 0, 1, 1, 0, 0, 1, .8f, -.6f, 0, 1, 0, 1, 0, 1, 0, .9f, 0, 1, 0, 0, 1, 1};
  program(PASS, SHOW);
  vertices(one, 3, 8);
  fresh();
  glBeginQuery(GL_SAMPLES_PASSED, q[0]);
  glBeginQuery(GL_PRIMITIVES_GENERATED, q[1]);
  glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 5);
  glEndQuery(GL_SAMPLES_PASSED);
  glEndQuery(GL_PRIMITIVES_GENERATED);
  glBeginQuery(GL_ANY_SAMPLES_PASSED, q[2]);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glEndQuery(GL_ANY_SAMPLES_PASSED);
  float v[4] = {0};
  for (int i = 0; i < 3; i++) {
    GLuint n;
    glGetQueryObjectuiv(q[i], GL_QUERY_RESULT, &n);
    // (Where edges go through pixels' middles, one more or less.)
    v[i] = i == 0 ? (float)((n + 50) / 100) : (float)n;
  }
  numbers(v, 4);
  // Drawn, or not, by what a query gave.
  glBeginQuery(GL_ANY_SAMPLES_PASSED, q[3]);
  glViewport(-500, -500, 10, 10);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glEndQuery(GL_ANY_SAMPLES_PASSED);
  glViewport(0, 0, W, H);
  for (int i = 2; i < 4; i++) {
    fresh();
    glBeginConditionalRender(q[i], GL_QUERY_WAIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glEndConditionalRender();
    picture();
  }
  // What vertices come to, into buffers.
  GLuint p = glCreateProgram(), b[2], tq;
  glAttachShader(p, shader(GL_VERTEX_SHADER, "#version 450\nlayout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 a; out vec2 d; void main(){ a = c * 3; d = p.xy + gl_InstanceID; gl_Position = p; }"));
  const char *const names[] = {"a", "gl_NextBuffer", "d"};
  glTransformFeedbackVaryings(p, 3, names, GL_INTERLEAVED_ATTRIBS);
  glLinkProgram(p);
  glUseProgram(p);
  glGenBuffers(2, b);
  static float back[2][64];
  for (int i = 0; i < 2; i++) {
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, (GLuint)i, b[i]);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 256, back[i], GL_DYNAMIC_READ);
  }
  glGenQueries(1, &tq);
  glEnable(GL_RASTERIZER_DISCARD);
  glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, tq);
  glBeginTransformFeedback(GL_TRIANGLES);
  glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 3);
  glEndTransformFeedback();
  glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
  glDisable(GL_RASTERIZER_DISCARD);
  for (int i = 0; i < 2; i++) {
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, b[i]);
    glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 256, back[i]);
    numbers(back[i], 64);
  }
  GLuint n;
  glGetQueryObjectuiv(tq, GL_QUERY_RESULT, &n);
  numbers((float[]){(float)n, 0, 0, 0}, 4);
  // Lines and points, a pause in between, buffers that are too small for all, and draws of as many as that gave.
  const GLenum kinds[][2] = {{GL_LINES, GL_LINE_STRIP}, {GL_POINTS, GL_POINTS}, {GL_TRIANGLES, GL_TRIANGLE_STRIP}};
  float v3[8 * 8];
  for (int i = 0; i < 64; i++) v3[i] = i % 8 == 3 ? 1 : shuffled() * 1.6f - .8f;
  for (int k = 0; k < 3; k++) {
    GLuint feedback, two[2], qs[2];
    glGenTransformFeedbacks(1, &feedback);
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, feedback);
    glGenBuffers(2, two);
    glGenQueries(2, qs);
    glUseProgram(p);
    vertices(v3, 8, 8);
    static float empty[2][64];
    for (int i = 0; i < 2; i++) {
      glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, (GLuint)i, two[i]);
      glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, i == 0 ? 200 : 88, empty[i], GL_DYNAMIC_COPY);
    }
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, qs[0]);
    glBeginQuery(GL_PRIMITIVES_GENERATED, qs[1]);
    glBeginTransformFeedback(kinds[k][0]);
    glDrawArrays(kinds[k][1], 0, 5);
    glPauseTransformFeedback();
    glDrawArrays(kinds[k][1], 3, 4);
    glResumeTransformFeedback();
    glDrawArrays(kinds[k][1], 2, 6);
    glEndTransformFeedback();
    glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
    glEndQuery(GL_PRIMITIVES_GENERATED);
    glDisable(GL_RASTERIZER_DISCARD);
    float counts[4] = {0};
    for (int i = 0; i < 2; i++) {
      GLuint of;
      glGetQueryObjectuiv(qs[i], GL_QUERY_RESULT, &of);
      counts[i] = (float)of;
      static float got[64];
      glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 88, got);
      glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, two[0]);
      numbers(got, 20);
    }
    numbers(counts, 4);
    program("#version 450\nlayout(location=0) in vec4 p; out vec4 v; void main(){ v = vec4(1, gl_VertexID * .1, 0, 1); gl_PointSize = 6; gl_Position = vec4(p.xy / 3, 0, 1); }", SHOW);
    glBindBuffer(GL_ARRAY_BUFFER, two[0]);
    glVertexAttribPointer(0, 4, GL_FLOAT, 0, 16, 0);
    glDisableVertexAttribArray(1);
    fresh();
    glEnable(GL_PROGRAM_POINT_SIZE);
    glDrawTransformFeedback(kinds[k][0], feedback);
    glDisable(GL_PROGRAM_POINT_SIZE);
    picture();
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
  }
  // Pixels that a shader throws away aren't counted, nor hidden ones; and what each stage did.
  static const GLenum of[] = {GL_SAMPLES_PASSED, GL_VERTICES_SUBMITTED, GL_PRIMITIVES_SUBMITTED, GL_VERTEX_SHADER_INVOCATIONS, GL_CLIPPING_INPUT_PRIMITIVES, GL_CLIPPING_OUTPUT_PRIMITIVES, GL_FRAGMENT_SHADER_INVOCATIONS};
  GLuint many[7];
  float counted[8] = {0};
  glGenQueries(7, many);
  fresh();
  glEnable(GL_DEPTH_TEST);
  vertices(one, 3, 8);
  program(PASS, "#version 450\nin vec4 v; out vec4 o; void main(){ if (gl_FragCoord.x > 60) discard; o = v; }");
  for (int i = 0; i < 7; i++) glBeginQuery(of[i], many[i]);
  glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 2);
  for (int i = 0; i < 7; i++) glEndQuery(of[i]);
  glDisable(GL_DEPTH_TEST);
  for (int i = 0; i < 7; i++) {
    GLuint c;
    glGetQueryObjectuiv(many[i], GL_QUERY_RESULT, &c);
    // (Shaded is by squares or not, and hidden ones too or not: each as it likes.)
    counted[i] = i == 0 ? (float)((c + 50) / 100) : i == 6 ? c > 100 : (float)c;
  }
  numbers(counted, 8);
}
static void uniforms(void) {
  static float v[1024 * 4];
  for (int i = 0; i < 4096; i++) v[i] = shuffled();
  GLuint b;
  glGenBuffers(1, &b);
  glBindBufferBase(GL_UNIFORM_BUFFER, 0, b);
  glBufferData(GL_UNIFORM_BUFFER, sizeof v, v, GL_STATIC_DRAW);
  GLuint p = program("#version 450\nuniform mat4 m; uniform vec4 k[8]; out vec2 t; out vec4 c; void main(){ t = vec2(gl_VertexID & 1, gl_VertexID >> 1); c = k[gl_VertexID * 2]; gl_Position = m * vec4(t * 2 - 1, 0, 1); }",
                     "#version 450\nlayout(std140,binding=0) uniform B { vec4 v[1024]; }; uniform vec4 k[8]; uniform int n; in vec2 t; in vec4 c; out vec4 o; void main(){ o = v[int(t.x * 1023)] * .5 + v[5] * .1 + k[int(t.y * 7.9)] * .3 + c * .2; for (int i = 0; i < n; i++) o = o.yzwx * 1.01; }");
  const float m[] = {.8f, .1f, 0, .2f, -.1f, .7f, 0, 0, 0, 0, 1, 0, .1f, .05f, 0, 1};
  glUniformMatrix4fv(glGetUniformLocation(p, "m"), 1, 0, m);
  glUniform4fv(glGetUniformLocation(p, "k"), 8, v + 100);
  glUniform1i(glGetUniformLocation(p, "n"), 5);
  fresh();
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  picture();
  // What a pixel shader writes to memory.
  GLuint s;
  glGenBuffers(1, &s);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, s);
  static float zero[256];
  glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof zero, zero, GL_DYNAMIC_COPY);
  program(WHOLE, "#version 450\nlayout(std430,binding=1) buffer S { uint n[256]; }; in vec2 t; out vec4 o; void main(){ atomicAdd(n[int(gl_FragCoord.x) & 63], 1u); o = vec4(t, 0, 1); }");
  fresh();
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glMemoryBarrier(GL_ALL_BARRIER_BITS);
  unsigned n[256];
  glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof n, n);
  float f[256];
  for (int i = 0; i < 256; i++) f[i] = (float)n[i];
  numbers(f, 256);
  picture();
}

/** What only OpenGL's old ways have, in a context of their own: quads and polygons, and what's done without a shader. */
static void old(void) {
  static const GLenum kinds[] = {GL_QUADS, GL_QUAD_STRIP, GL_POLYGON, GL_TRIANGLE_FAN};
  float at[16][2];
  // (Each strip's next two go the same way as the last ones, and each quad's four around; none is over another.)
  for (int way = 0; way < 6; way++)
    for (int k = 0; k < 4; k++) {
      for (int i = 0; i < 16; i++) {
        const float x = (float)(i / 4) * .45f - .85f + (i % 4 == 1 || i % 4 == 2 ? .4f : 0), y = i % 4 < 2 ? -.7f : .6f, a = (float)i * .39f;
        at[i][0] = k == 0 ? x : k == 1 ? (float)(i / 2) * .22f - .8f : cosf(a) * (.6f + .02f * (float)i);
        at[i][1] = k == 0 ? y + .1f * (float)(i / 4) : k == 1 ? (i % 2 ? .6f : -.5f) + .03f * (float)i : sinf(a) * .8f;
      }
      fresh();
      glShadeModel(way == 1 || way == 2 ? GL_FLAT : GL_SMOOTH);
      glProvokingVertex(way == 2 ? GL_FIRST_VERTEX_CONVENTION : GL_LAST_VERTEX_CONVENTION);
      // Outlines and corners, of both sides or of one; what's between two triangles of a polygon isn't one.
      glPolygonMode(GL_FRONT, way == 3 || way == 5 ? GL_LINE : way == 4 ? GL_POINT : GL_FILL);
      glPolygonMode(GL_BACK, way == 3 ? GL_LINE : way == 4 ? GL_POINT : GL_FILL);
      glFrontFace(way == 5 && (k & 1) ? GL_CW : GL_CCW);
      glPointSize(way == 4 ? 5 : 1);
      if (way == 4) glEnable(GL_BLEND), glBlendFunc(GL_ONE, GL_ONE);
      glBegin(kinds[k]);
      for (int i = 0; i < 16; i++) {
        // (Between a quad's corners as between three of them, whichever two triangles it's drawn as.)
        if (way == 0) glColor3f(at[i][0] / 2 + .5f, at[i][1] / 2 + .5f, .5f);
        else glColor3f((float)(i % 3) / 2, (float)(i % 5) / 4, (float)(i % 7) / 6);
        glVertex2fv(at[i]);
      }
      glEnd();
      glDisable(GL_BLEND);
      picture();
    }
  glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
  glProvokingVertex(GL_LAST_VERTEX_CONVENTION);
  glFrontFace(GL_CCW);
  glShadeModel(GL_SMOOTH);
  glPointSize(1);
  // Alpha that's compared.
  glEnable(GL_ALPHA_TEST);
  for (int i = 0; i < 8; i++) {
    fresh();
    glAlphaFunc(GL_NEVER + (GLenum)i, .5f);
    glBegin(GL_QUADS);
    glColor4f(1, 0, 0, 0), glVertex2f(-.9f, -.9f), glColor4f(0, 0, 0, 1), glVertex2f(.9f, -.9f), glColor4f(0, 1, 1, 1), glVertex2f(.9f, .9f), glColor4f(1, 1, 1, 0), glVertex2f(-.9f, .9f);
    glColor4f(1, 1, 0, .5f), glVertex2f(-.2f, -.2f), glVertex2f(.2f, -.2f), glVertex2f(.2f, .2f), glVertex2f(-.2f, .2f);
    glEnd();
    picture();
  }
  glDisable(GL_ALPHA_TEST);
  // Other colors for the back.
  glEnable(GL_VERTEX_PROGRAM_TWO_SIDE);
  program("#version 130\nvoid main(){ gl_FrontColor = gl_Color; gl_BackColor = vec4(1) - gl_Color; gl_Position = gl_Vertex; }", "#version 130\nvoid main(){ gl_FragColor = gl_Color; }");
  for (int i = 0; i < 2; i++) {
    fresh();
    glFrontFace(i ? GL_CW : GL_CCW);
    glBegin(GL_TRIANGLE_STRIP);
    for (int k = 0; k < 9; k++) glColor3f((float)(k % 3) / 2, (float)(k % 4) / 3, .2f), glVertex2f((float)k * .2f - .8f, k % 2 ? (k < 5 ? .7f : -.7f) : 0);
    glEnd();
    picture();
  }
  glUseProgram(0);
  glDisable(GL_VERTEX_PROGRAM_TWO_SIDE);
  glFrontFace(GL_CCW);
}

static const struct {
  const char *name;
  void (*draw)(void);
} ALL[] = {{"clears", clears},       {"triangles", triangles}, {"primitives", primitives}, {"outlines", outlines}, {"inputs", pixels_inputs}, {"depth", depth_stencil}, {"blending", blending}, {"multisampled", multisampled}, {"samples", samples}, {"textures", textures},
           {"shapes", shapes},       {"formats", formats},     {"copies", copies}, {"targets", targets}, {"clipping", clipping}, {"depths", depths},          {"computes", computes},    {"questions", questions}, {"uniforms", uniforms}, {"old", old}};

// ---------------------------------------------------------------- comparing

static void ppm(const char *title, const char *which, const float *px, int w, int h) {
  char path[128];
  snprintf(path, sizeof path, "tmp/%s-%s.ppm", title, which);
  FILE *f = fopen(path, "wb");
  if (f == NULL) return;
  fprintf(f, "P6 %d %d 255\n", w, h);
  for (int y = h - 1; y >= 0; y--)
    for (int x = 0; x < w; x++)
      for (int k = 0; k < 3; k++) {
        const float v = px[(y * w + x) * 4 + k];
        fputc(v > 0 ? v < 1 ? (int)(v * 255) : 255 : 0, f);
      }
  fclose(f);
}
/** Pictures that may be otherwise than llvmpipe's: in how many of 100 pixels, by how much, and why. */
static const struct {
  const char *name;
  int pixels;
  float most;
  const char *why;
} OPEN[] = {
    // Nor does it say whose a pixel is that's in the middle of a point's edge. iris has the right one's: RASTRULE_UPPER_RIGHT.
    {"outlines-4", 4, 1, "points' edges go through pixels' middles"},
    // OpenGL leaves it to each how alpha makes a mask of samples (4.6, 17.3.3), but that none are left at 0, all at 1, and never fewer for more.
    {"multisampled-4", 6, .5f, "at edges it matters which samples alpha takes away, not only how many"},
    {"samples-1", 100, .26f, "without dithering a sample is there once alpha is enough for all of it, by llvmpipe as soon as there's some"},
    {"samples-2", 100, .51f, "the shader's mask is of three samples, and alpha's of any"},
    {"samples-3", 100, .51f, "both"},
};
static int compare(const char *a, const char *b, bool shows) {
  FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
  if (f == NULL || g == NULL) return 2;
  char title[2][64];
  int size[2][2], bad = 0, all = 0;
  while (fread(title[0], 64, 1, f) == 1 && fread(size[0], 8, 1, f) == 1) {
    if (fread(title[1], 64, 1, g) != 1 || fread(size[1], 8, 1, g) != 1 || strcmp(title[0], title[1]) != 0 || memcmp(size[0], size[1], 8) != 0) {
      printf("%s isn't in both\n", title[0]);
      return 1;
    }
    const int n = size[0][0] * size[0][1];
    float *p = malloc((size_t)n * 16), *q = malloc((size_t)n * 16);
    if (fread(p, 16, (size_t)n, f) != (size_t)n || fread(q, 16, (size_t)n, g) != (size_t)n) return 2;
    int off = 0, first = -1;
    float worst = 0;
    for (int i = 0; i < n; i++) {
      float d = 0;
      for (int k = 0; k < 4; k++) {
        const float x = p[i * 4 + k], y = q[i * 4 + k], big = fabsf(y) > 1 ? fabsf(y) : 1;
        const float e = x == y || (x != x && y != y) ? 0 : fabsf(x - y) / big;
        if (!(e <= d)) d = e != e ? 9 : e;
      }
      // (Between levels of a texture llvmpipe is off by some hundredths.)
      if (d > (strstr(title[0], "textures") == title[0] || strstr(title[0], "shapes") == title[0] ? .08f : .035f)) {
        off++;
        if (first < 0) first = i;
      }
      if (d > worst) worst = d;
    }
    all++;
    // (Edges and texels' borders: they're rounded by each as it likes.)
    int pixels = 2;
    float most = 9;
    for (unsigned i = 0; i < sizeof OPEN / sizeof OPEN[0]; i++)
      if (strcmp(OPEN[i].name, title[0]) == 0) pixels = OPEN[i].pixels, most = OPEN[i].most;
    if (off * 100 > n * pixels || worst > most) {
      bad++;
      printf("%s: %d of %d pixels are off, the most by %g; the first at %d, %d: %g %g %g %g, not %g %g %g %g\n", title[0], off, n, worst, first % size[0][0], first / size[0][0], p[first * 4], p[first * 4 + 1],
             p[first * 4 + 2], p[first * 4 + 3], q[first * 4], q[first * 4 + 1], q[first * 4 + 2], q[first * 4 + 3]);
      if (shows) ppm(title[0], "is", p, size[0][0], size[0][1]), ppm(title[0], "right", q, size[0][0], size[0][1]);
    } else if (shows && off > 0)
      printf("(%s: %d pixels are off, the most by %g)\n", title[0], off, worst);
    free(p);
    free(q);
  }
  printf("%d of %d pictures are something else\n", bad, all);
  return bad != 0;
}

static int show_all(const char *path) {
  FILE *f = fopen(path, "rb");
  char title[64];
  int size[2];
  if (f == NULL) return 2;
  while (fread(title, 64, 1, f) == 1 && fread(size, 8, 1, f) == 1) {
    const size_t n = (size_t)size[0] * (size_t)size[1];
    float *p = malloc(n * 16);
    if (p == NULL || fread(p, 16, n, f) != n) return 2;
    ppm(title, "is", p, size[0], size[1]);
    free(p);
  }
  fclose(f);
  return 0;
}

/** What's so for all pictures of a context. */
static void prepare(void) {
  glEnable(GL_DEBUG_OUTPUT);
  glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
  glDebugMessageCallback(told, NULL);
  GLuint va;
  glGenVertexArrays(1, &va);
  glBindVertexArray(va);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  // (Which is each driver's own.)
  glDisable(GL_DITHER);
  plain = target_of(GL_RGBA8, GL_DEPTH24_STENCIL8, 0);
}

int main(int argc, char **argv) {
  if (argc >= 4 && (strcmp(argv[1], "-c") == 0 || strcmp(argv[1], "-p") == 0)) return compare(argv[2], argv[3], argv[1][1] == 'p');
  if (argc == 3 && strcmp(argv[1], "-a") == 0) return show_all(argv[2]);
  if (argc < 2) return 2;
  EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
  if (!eglInitialize(d, NULL, NULL)) return printf("no EGL\n"), 1;
  eglBindAPI(EGL_OPENGL_API);
  const EGLint asked[] = {EGL_CONTEXT_OPENGL_DEBUG, EGL_TRUE, EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
  EGLint older[sizeof asked / sizeof asked[0]];
  memcpy(older, asked, sizeof asked);
  older[7] = EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT;
  EGLContext x[2] = {eglCreateContext(d, EGL_NO_CONFIG_KHR, NULL, asked), eglCreateContext(d, EGL_NO_CONFIG_KHR, NULL, older)};
  if (!eglMakeCurrent(d, NULL, NULL, x[0])) return printf("no context\n"), 1;
  fprintf(stderr, "%s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
  out = fopen(argv[1], "wb");
  if (out == NULL) return 2;
  name = "";
  prepare();
  for (unsigned i = 0; i < sizeof ALL / sizeof ALL[0]; i++) {
    bool wanted = argc == 2;
    for (int k = 2; k < argc; k++) wanted |= strncmp(ALL[i].name, argv[k], strlen(argv[k])) == 0;
    if (!wanted) continue;
    name = ALL[i].name;
    number = 0;
    if (ALL[i].draw == old) {
      if (!eglMakeCurrent(d, NULL, NULL, x[1])) return printf("no old context\n"), 1;
      prepare();
    }
    ALL[i].draw();
    fflush(out);
  }
  fclose(out);
  return mistakes;
}
