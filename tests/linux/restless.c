// What's hard on a card whose shaders run elsewhere (b580 --gpu), by OpenGL in the VM (tests/linux.sh, test=restless): the machine's memory
// changes while shaders read and write it, shaders never end, so that the driver has the engine reset, and programs are killed with their work
// under way. All the while, and after each, what comes out has to be right.
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { N = 1 << 18, ROUNDS = 150, SIZE = 256 };
#define TEXT(...) #__VA_ARGS__

static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static GLuint program(GLenum kind, const char *text, const char *more) {
  const GLuint p = glCreateProgram();
  const char *const texts[] = {text, more};
  for (int i = 0; i < 2 && texts[i] != NULL; i++) {
    const GLuint s = glCreateShader(i == 0 ? kind : GL_FRAGMENT_SHADER);
    glShaderSource(s, 2, (const char *const[]){"#version 450\n", texts[i]}, NULL);
    glCompileShader(s);
    glAttachShader(p, s);
  }
  glLinkProgram(p);
  GLint good;
  glGetProgramiv(p, GL_LINK_STATUS, &good);
  if (good) return p;
  char log[2000];
  glGetProgramInfoLog(p, sizeof log, NULL, log);
  printf("restless: a shader isn't compiled: %s\n", log);
  exit(2);
}
static void context(void) {
  const EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
  const EGLint wants[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5, EGL_CONTEXT_OPENGL_ROBUST_ACCESS, EGL_TRUE,
                          EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY, EGL_LOSE_CONTEXT_ON_RESET, EGL_NONE};
  if (!eglInitialize(d, NULL, NULL) || !eglBindAPI(EGL_OPENGL_API)) exit(3);
  const EGLContext c = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, wants);
  if (c == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) exit(3);
}

/** Many turns for each number, so that it takes some milliseconds. */
static const char WORK[] = TEXT(
  layout(local_size_x = 64) in;
  layout(std430, binding = 0) readonly buffer From { uint from[]; };
  layout(std430, binding = 1) writeonly buffer To { uint to[]; };
  layout(location = 0) uniform uint turns;
  void main() {
    uint v = from[gl_GlobalInvocationID.x] ^ gl_GlobalInvocationID.x;
    for (uint i = 0u; i < turns; i++) v = v * 1664525u + (v >> 15);
    to[gl_GlobalInvocationID.x] = v;
  });
static const char ALL_OF_IT[] = TEXT(void main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0, 1); });
/** The same by pixels: their numbers are what's read. */
static const char PIXELS[] = TEXT(
  layout(std430, binding = 0) readonly buffer From { uint from[]; };
  layout(location = 0) uniform uint turns;
  layout(location = 0) out uint o;
  void main() {
    const uint at = uint(gl_FragCoord.y) * 256u + uint(gl_FragCoord.x);
    uint v = from[at] ^ at;
    for (uint i = 0u; i < turns; i++) v = v * 1664525u + (v >> 15);
    o = v;
  });
static uint32_t right(uint32_t v, uint32_t turns) {
  for (uint32_t i = 0; i < turns; i++) v = v * 1664525u + (v >> 15);
  return v;
}
static uint32_t *shared(GLuint slot, GLuint *name) {
  const GLbitfield how = GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
  glCreateBuffers(1, name);
  glNamedBufferStorage(*name, N * 4, NULL, how | GL_CLIENT_STORAGE_BIT);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, *name);
  return glMapNamedBufferRange(*name, 0, N * 4, how);
}
/** Rounds with numbers that the CPU has just written, and goes on writing beside them; how many come out wrong. */
static int rounds(const char *who, int n) {
  GLuint names[2], picture, frame, none;
  uint32_t *const from = shared(0, &names[0]), *const to = shared(1, &names[1]);
  if (from == NULL || to == NULL) exit(4);
  const GLuint work = program(GL_COMPUTE_SHADER, WORK, NULL), pixels = program(GL_VERTEX_SHADER, ALL_OF_IT, PIXELS);
  glCreateVertexArrays(1, &none);
  glBindVertexArray(none);
  glCreateTextures(GL_TEXTURE_2D, 1, &picture);
  glTextureStorage2D(picture, 1, GL_R32UI, SIZE, SIZE);
  glCreateFramebuffers(1, &frame);
  glNamedFramebufferTexture(frame, GL_COLOR_ATTACHMENT0, picture, 0);
  glBindFramebuffer(GL_FRAMEBUFFER, frame);
  glViewport(0, 0, SIZE, SIZE);
  static uint32_t seen[SIZE * SIZE];
  int wrong = 0;
  uint32_t x = (uint32_t)getpid();
  const double began = seconds();
  double worst = 0;
  for (int r = 0; r < n; r++) {
    // (The second half of the buffer is what's written meanwhile.)
    const uint32_t turns = 200 + (uint32_t)r * 7, half = N / 2;
    for (uint32_t i = 0; i < half; i++) from[i] = x = x * 1664525 + 1013904223;
    const double then = seconds();
    glProgramUniform1ui(work, 0, turns);
    glProgramUniform1ui(pixels, 0, turns);
    glUseProgram(work);
    glDispatchCompute(half / 64, 1, 1);
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    glUseProgram(pixels);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    const GLsync end = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    for (uint32_t i = 0; glClientWaitSync(end, 0, 100000) == GL_TIMEOUT_EXPIRED; i++)
      for (uint32_t k = 0; k < 1000; k++) from[half + (i * 1000 + k) % half] = i, to[half + (i * 1000 + k) % half] = i;
    glDeleteSync(end);
    if (seconds() - then > worst) worst = seconds() - then;
    glReadPixels(0, 0, SIZE, SIZE, GL_RED_INTEGER, GL_UNSIGNED_INT, seen);
    const GLenum e = glGetError();
    if (e != GL_NO_ERROR && r == 0) printf("restless: %s: GL error %x\n", who, e);
    if (glGetGraphicsResetStatus() != GL_NO_ERROR) {
      printf("restless: %s: its context was reset in round %d\n", who, r);
      return -1;
    }
    for (uint32_t i = 0; i < half; i += 97) wrong += to[i] != right(from[i] ^ i, turns);
    for (uint32_t i = 0; i < SIZE * SIZE; i += 97) wrong += seen[i] != right(from[i] ^ i, turns);
  }
  printf("restless: %s: %d rounds in %.2f s, the longest %.0f ms, %d numbers are wrong\n", who, n, seconds() - began, worst * 1e3, wrong);
  fflush(stdout);
  return wrong;
}

static const char ENDLESS[] = TEXT(
  layout(local_size_x = 64) in;
  layout(std430, binding = 0) readonly buffer From { uint from[]; };
  layout(std430, binding = 1) writeonly buffer To { uint to[]; };
  void main() {
    uint v = gl_GlobalInvocationID.x;
    while (from[v % 4096u] != 7u) v = v * 1664525u + 1013904223u;
    to[gl_GlobalInvocationID.x] = v;
  });
/** A shader that never ends: the driver is to say that the context is lost. */
static int endless(void) {
  context();
  GLuint names[2];
  shared(0, &names[0]);
  shared(1, &names[1]);
  glUseProgram(program(GL_COMPUTE_SHADER, ENDLESS, NULL));
  const double began = seconds();
  glDispatchCompute(N / 64, 1, 1);
  glFinish();
  GLenum is = GL_NO_ERROR;
  while ((is = glGetGraphicsResetStatus()) == GL_NO_ERROR && seconds() - began < 20) usleep(1000);
  printf("restless: one that never ends: %s, after %.2f s\n", is != GL_NO_ERROR ? "its context was reset" : "NOBODY SAYS SO", seconds() - began);
  fflush(stdout);
  // (What a driver does with a context that's lost isn't what this is about.)
  _exit(is == GL_NO_ERROR);
}
static int ended(pid_t p) {
  int status = 0;
  waitpid(p, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
}
static pid_t another(const char *who, int n) {
  const pid_t p = fork();
  if (p != 0) return p;
  context();
  _exit(rounds(who, n) != 0);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  int bad = ended(another("alone", ROUNDS)) != 0;
  // Two at once.
  const pid_t one = another("one of two", ROUNDS), two = another("the other", ROUNDS);
  bad += (ended(one) != 0) + (ended(two) != 0);
  // While somebody's shader never ends. (Whose engine is reset isn't always the one who's to blame: that may be told of, too.)
  for (int i = 0; i < 2; i++) {
    const pid_t p = fork();
    if (p == 0) endless();
    bad += ended(p) != 0;
    bad += ended(another("after that", ROUNDS / 5)) != 0;
  }
  // Killed in the middle of it.
  for (int i = 0; i < 8; i++) {
    const pid_t p = another("one to be killed", 100000);
    usleep(300000 + (useconds_t)i * 37000);
    kill(p, SIGKILL);
    ended(p);
  }
  bad += ended(another("after all", ROUNDS / 3)) != 0;
  printf("restless: %s\n", bad == 0 ? "all is well" : "NOT all is well");
  return bad;
}
