// A frame as a game has it, by OpenGL, for measuring: a shadow map, a landscape
// of many triangles and some pillars, lit, with textures that have mipmaps and
// are filtered anisotropically, 4 samples a pixel, some hundred blended
// sprites, and a glow that compute shaders make of it.
//
//   frame [FILE.ppm [WIDTH HEIGHT]]     draws two frames, and writes the second (to /tmp/frame.ppm)
//
// It's what tests/speed.sh has as "frame": recorded with b580 --record.
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { GRID = 160, PILLARS = 60, SPRITES = 200, SHADOW = 1024 };
static int W = 960, H = 540;

static GLuint shader(GLenum kind, const char *text) {
  const GLuint s = glCreateShader(kind);
  const char *const all[] = {"#version 450\n", text};
  glShaderSource(s, 2, all, NULL);
  glCompileShader(s);
  GLint good;
  glGetShaderiv(s, GL_COMPILE_STATUS, &good);
  if (good) return s;
  char log[2000];
  glGetShaderInfoLog(s, sizeof log, NULL, log);
  printf("frame: a shader isn't compiled: %s\n", log);
  exit(1);
}
static GLuint program(const char *vs, const char *fs, const char *cs) {
  const GLuint p = glCreateProgram();
  if (vs != NULL) glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
  if (fs != NULL) glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
  if (cs != NULL) glAttachShader(p, shader(GL_COMPUTE_SHADER, cs));
  glLinkProgram(p);
  return p;
}

typedef struct {
  float m[16];
} matrix;
static matrix times(matrix a, matrix b) {
  matrix r;
  for (int c = 0; c < 4; c++)
    for (int l = 0; l < 4; l++) r.m[c * 4 + l] = a.m[l] * b.m[c * 4] + a.m[4 + l] * b.m[c * 4 + 1] + a.m[8 + l] * b.m[c * 4 + 2] + a.m[12 + l] * b.m[c * 4 + 3];
  return r;
}
static matrix perspective(float angle, float aspect, float near, float far) {
  const float f = 1 / tanf(angle / 2);
  return (matrix){{f / aspect, 0, 0, 0, 0, f, 0, 0, 0, 0, (far + near) / (near - far), -1, 0, 0, 2 * far * near / (near - far), 0}};
}
static matrix flat(float size, float far) { return (matrix){{1 / size, 0, 0, 0, 0, 1 / size, 0, 0, 0, 0, -2 / far, 0, 0, 0, -1, 1}}; }
static matrix looks(const float eye[3], const float at[3]) {
  float f[3] = {at[0] - eye[0], at[1] - eye[1], at[2] - eye[2]}, s[3], u[3];
  float n = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
  for (int i = 0; i < 3; i++) f[i] /= n;
  s[0] = -f[2], s[1] = 0, s[2] = f[0];
  n = sqrtf(s[0] * s[0] + s[2] * s[2]);
  s[0] /= n, s[2] /= n;
  u[0] = s[1] * f[2] - s[2] * f[1], u[1] = s[2] * f[0] - s[0] * f[2], u[2] = s[0] * f[1] - s[1] * f[0];
  matrix r = {{s[0], u[0], -f[0], 0, s[1], u[1], -f[1], 0, s[2], u[2], -f[2], 0, 0, 0, 0, 1}};
  for (int l = 0; l < 3; l++) r.m[12 + l] = -(r.m[l] * eye[0] + r.m[4 + l] * eye[1] + r.m[8 + l] * eye[2]);
  return r;
}

static float height(float x, float z) { return 1.6f * sinf(x * .21f) * cosf(z * .17f) + .5f * sinf(x * .9f + z * .6f); }
static float *vertices;
static unsigned *indices, vertices_n, indices_n;
static void vertex(float x, float y, float z, float nx, float ny, float nz, float u, float v) {
  const float all[8] = {x, y, z, nx, ny, nz, u, v};
  memcpy(vertices + 8 * vertices_n++, all, sizeof all);
}
static void world(void) {
  vertices = malloc(8 * 4 * (GRID * GRID + PILLARS * 34));
  indices = malloc(4 * 6 * (GRID * GRID + PILLARS * 16));
  for (int z = 0; z < GRID; z++)
    for (int x = 0; x < GRID; x++) {
      const float a = (float)(x - GRID / 2) * .5f, b = (float)(z - GRID / 2) * .5f, e = .05f;
      const float dx = (height(a + e, b) - height(a - e, b)) / (2 * e), dz = (height(a, b + e) - height(a, b - e)) / (2 * e), n = sqrtf(dx * dx + dz * dz + 1);
      vertex(a, height(a, b), b, -dx / n, 1 / n, -dz / n, a * .35f, b * .35f);
      if (x == GRID - 1 || z == GRID - 1) continue;
      const unsigned i = (unsigned)(z * GRID + x), all[6] = {i, i + GRID, i + 1, i + 1, i + GRID, i + GRID + 1};
      memcpy(indices + indices_n, all, sizeof all);
      indices_n += 6;
    }
  for (int k = 0; k < PILLARS; k++) {
    const float a = (float)(k * 37 % 61) - 30, b = (float)(k * 23 % 53) - 30, r = .4f + .1f * (float)(k % 4), low = height(a, b) - 1, high = low + 4 + (float)(k % 3);
    for (int i = 0; i <= 16; i++) {
      const float t = (float)i / 16 * 6.2831853f, c = cosf(t), s = sinf(t);
      const unsigned n = vertices_n, all[6] = {n, n + 1, n + 2, n + 2, n + 1, n + 3};
      vertex(a + r * c, low, b + r * s, c, 0, s, (float)i / 4, 0);
      vertex(a + r * c, high, b + r * s, c, 0, s, (float)i / 4, (high - low) / 2);
      if (i == 16) continue;
      memcpy(indices + indices_n, all, sizeof all);
      indices_n += 6;
    }
  }
}
static GLuint picture(int size, int kind) {
  unsigned char *p = malloc((size_t)(size * size * 4));
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      unsigned char *q = p + 4 * (y * size + x);
      const int grain = (x * 71 ^ y * 113 ^ (x * y) >> 3) & 63, joint = y % 64 < 4 || (x + (y & 64)) % 128 < 4;
      const float dx = (float)x / (float)size - .5f, dy = (float)y / (float)size - .5f, d = 1 - 2 * sqrtf(dx * dx + dy * dy);
      q[0] = (unsigned char)(kind == 0 ? 60 + grain : kind == 1 ? (joint ? 110 : 150 + grain) : 255);
      q[1] = (unsigned char)(kind == 0 ? 110 + grain : kind == 1 ? (joint ? 110 : 80 + grain) : 200);
      q[2] = (unsigned char)(kind == 0 ? 50 + grain / 2 : kind == 1 ? (joint ? 105 : 60 + grain) : 120);
      q[3] = (unsigned char)(kind == 2 ? (d > 0 ? d * 255 : 0) : 255);
    }
  GLuint t;
  glCreateTextures(GL_TEXTURE_2D, 1, &t);
  glTextureStorage2D(t, 10, GL_SRGB8_ALPHA8, size, size);
  glTextureSubImage2D(t, 0, 0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, p);
  glGenerateTextureMipmap(t);
  glTextureParameteri(t, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
  glTextureParameterf(t, GL_TEXTURE_MAX_ANISOTROPY, 8);
  free(p);
  return t;
}
static GLuint target(GLenum format, int w, int h, int samples) {
  GLuint t;
  glCreateTextures(samples > 0 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D, 1, &t);
  if (samples > 0) glTextureStorage2DMultisample(t, samples, format, w, h, GL_TRUE);
  else glTextureStorage2D(t, 1, format, w, h);
  return t;
}
static GLuint framebuffer(GLuint color, GLuint depth) {
  GLuint f;
  glCreateFramebuffers(1, &f);
  if (color != 0) glNamedFramebufferTexture(f, GL_COLOR_ATTACHMENT0, color, 0);
  else glNamedFramebufferDrawBuffer(f, GL_NONE);
  if (depth != 0) glNamedFramebufferTexture(f, GL_DEPTH_ATTACHMENT, depth, 0);
  if (glCheckNamedFramebufferStatus(f, GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) printf("frame: a framebuffer isn't complete\n"), exit(1);
  return f;
}

int main(int argc, char **argv) {
  if (argc != 1 && argc != 2 && argc != 4) return 2;
  if (argc == 4) W = atoi(argv[2]), H = atoi(argv[3]);
  EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
  if (!eglInitialize(d, NULL, NULL)) return printf("frame: no EGL\n"), 1;
  eglBindAPI(EGL_OPENGL_API);
  const EGLint asked[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 6, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
  EGLContext x = eglCreateContext(d, EGL_NO_CONFIG_KHR, NULL, asked);
  if (!eglMakeCurrent(d, NULL, NULL, x)) return printf("frame: no context\n"), 1;
  printf("frame: %dx%d by %s\n", W, H, glGetString(GL_RENDERER));

  const GLuint shadows = program("layout(location=0) in vec3 p; layout(location=0) uniform mat4 light; void main(){ gl_Position = light * vec4(p, 1); }", "void main(){}", NULL);
  const GLuint lit = program(
      "layout(location=0) in vec3 p; layout(location=1) in vec3 n; layout(location=2) in vec2 t; layout(location=0) uniform mat4 light; layout(location=1) uniform mat4 view;\n"
      "out vec3 at, normal; out vec2 uv; out vec4 inlight; void main(){ at = p; normal = n; uv = t; inlight = light * vec4(p, 1); gl_Position = view * vec4(p, 1); }",
      "in vec3 at, normal; in vec2 uv; in vec4 inlight; out vec4 o; layout(binding=0) uniform sampler2D ground; layout(binding=1) uniform sampler2DShadow shadow;\n"
      "layout(location=2) uniform vec3 eye; layout(location=3) uniform vec3 sun; layout(location=4) uniform vec4 lamps[8];\n"
      "void main(){ vec3 color = texture(ground, uv).rgb, n = normalize(normal), v = normalize(eye - at); vec3 s = inlight.xyz / inlight.w * .5 + .5; float free = 0;\n"
      "for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++) free += texture(shadow, vec3(s.xy + vec2(x, y) / 1024., s.z - .004)); free /= 9.;\n"
      "vec3 sum = color * (.18 + free * max(dot(n, sun), 0.) * vec3(1.1, 1., .85)) + free * pow(max(dot(n, normalize(sun + v)), 0.), 40.) * .3;\n"
      "for (int i = 0; i < 8; i++) { vec3 l = lamps[i].xyz - at; float q = dot(l, l); l *= inversesqrt(q); float near = lamps[i].w / (1. + q);\n"
      "sum += color * near * max(dot(n, l), 0.) * (.5 + .5 * cos(vec3(0, 2, 4) + float(i))) + near * pow(max(dot(n, normalize(l + v)), 0.), 60.) * .2; }\n"
      "float far = 1. - exp(-.0009 * dot(eye - at, eye - at)); o = vec4(mix(sum, vec3(.45, .55, .7), far), 1); }",
      NULL);
  const GLuint sprites = program(
      "layout(location=1) uniform mat4 view; layout(location=2) uniform float time; out vec2 uv; out vec4 tint;\n"
      "void main(){ float i = float(gl_InstanceID); vec3 at = vec3(mod(i * 7.31, 40.) - 20., 1. + mod(i * 1.7 + time, 4.), mod(i * 3.77, 36.) - 20.);\n"
      "uv = vec2(gl_VertexID & 1, gl_VertexID >> 1); tint = vec4(.5 + .5 * sin(i * vec3(1, 2, 3)), .5); gl_Position = view * vec4(at, 1); gl_Position.xy += (uv - .5) * vec2(.9, 1.6) * 1.6; }",
      "in vec2 uv; in vec4 tint; out vec4 o; layout(binding=0) uniform sampler2D spark; void main(){ o = texture(spark, uv) * tint; if (o.a < .004) discard; }", NULL);
  // (Bright parts are blurred by rows, then by columns, at half the size, and put over the picture.)
  const GLuint blur = program(NULL, NULL,
      "layout(local_size_x=8, local_size_y=8) in; layout(binding=0) uniform sampler2D from; layout(binding=0, rgba16f) uniform writeonly image2D to; layout(location=0) uniform vec2 by; layout(location=1) uniform float least;\n"
      "void main(){ vec2 size = vec2(imageSize(to)); vec2 uv = (vec2(gl_GlobalInvocationID.xy) + .5) / size; vec4 sum = vec4(0); float all = 0.;\n"
      "for (int i = -6; i <= 6; i++) { float w = exp(-float(i * i) / 14.); sum += w * max(textureLod(from, uv + float(i) * by / size, 0.) - least, 0.); all += w; } imageStore(to, ivec2(gl_GlobalInvocationID.xy), sum / all); }");
  const GLuint last = program("out vec2 uv; void main(){ uv = vec2(gl_VertexID & 1, gl_VertexID >> 1) * 2; gl_Position = vec4(uv * 2 - 1, 0, 1); }",
      "in vec2 uv; out vec4 o; layout(binding=0) uniform sampler2D scene; layout(binding=1) uniform sampler2D glow; void main(){ vec3 c = texture(scene, uv).rgb + texture(glow, uv).rgb * 1.5; o = vec4(pow(c / (1. + c * .4), vec3(1 / 2.2)), 1); }", NULL);

  world();
  GLuint buffer[2], arrays[2];
  glCreateBuffers(2, buffer);
  glNamedBufferStorage(buffer[0], vertices_n * 32, vertices, 0);
  glNamedBufferStorage(buffer[1], indices_n * 4, indices, 0);
  glCreateVertexArrays(2, arrays);
  glVertexArrayVertexBuffer(arrays[0], 0, buffer[0], 0, 32);
  glVertexArrayElementBuffer(arrays[0], buffer[1]);
  for (unsigned i = 0; i < 3; i++) {
    glEnableVertexArrayAttrib(arrays[0], i);
    glVertexArrayAttribFormat(arrays[0], i, i == 2 ? 2 : 3, GL_FLOAT, GL_FALSE, i * 12);
    glVertexArrayAttribBinding(arrays[0], i, 0);
  }
  const GLuint grass = picture(512, 0), bricks = picture(512, 1), spark = picture(512, 2);
  const GLuint shadow = target(GL_DEPTH_COMPONENT32F, SHADOW, SHADOW, 0);
  glTextureParameteri(shadow, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
  glTextureParameteri(shadow, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  const GLuint many = framebuffer(target(GL_RGBA16F, W, H, 4), target(GL_DEPTH_COMPONENT24, W, H, 4));
  const GLuint scene = target(GL_RGBA16F, W, H, 0), one = framebuffer(scene, 0), dark = framebuffer(0, shadow);
  const GLuint glow[2] = {target(GL_RGBA16F, W / 2, H / 2, 0), target(GL_RGBA16F, W / 2, H / 2, 0)};
  for (int i = 0; i < 2; i++) glTextureParameteri(glow[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTextureParameteri(scene, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  const GLuint shown = framebuffer(target(GL_RGBA8, W, H, 0), 0);
  unsigned char *px = malloc((size_t)(W * H * 3));
  const unsigned ground = 6 * (GRID - 1) * (GRID - 1);

  for (int frame = 0; frame < 2; frame++) {
    const float time = 3 + (float)frame * .1f, sun[3] = {.55f, .7f, .45f}, eye[3] = {14 * sinf(time * .3f), 5, 22}, at[3] = {0, 0, 0}, from[3] = {sun[0] * 50, sun[1] * 50, sun[2] * 50};
    const matrix light = times(flat(34, 120), looks(from, at)), view = times(perspective(1, (float)W / (float)H, .3f, 200), looks(eye, at));
    glBindVertexArray(arrays[0]);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);

    glBindFramebuffer(GL_FRAMEBUFFER, dark);
    glViewport(0, 0, SHADOW, SHADOW);
    glClear(GL_DEPTH_BUFFER_BIT);
    glUseProgram(shadows);
    glUniformMatrix4fv(0, 1, GL_FALSE, light.m);
    glDrawElements(GL_TRIANGLES, (GLsizei)indices_n, GL_UNSIGNED_INT, NULL);

    glBindFramebuffer(GL_FRAMEBUFFER, many);
    glViewport(0, 0, W, H);
    glClearColor(.45f, .55f, .7f, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(lit);
    glUniformMatrix4fv(0, 1, GL_FALSE, light.m);
    glUniformMatrix4fv(1, 1, GL_FALSE, view.m);
    glUniform3fv(2, 1, eye);
    glUniform3fv(3, 1, sun);
    float lamps[8][4];
    for (int i = 0; i < 8; i++) lamps[i][0] = 12 * cosf(time + (float)i), lamps[i][1] = 3, lamps[i][2] = 12 * sinf(time * .7f + (float)i * 2), lamps[i][3] = 9;
    glUniform4fv(4, 8, lamps[0]);
    glBindTextureUnit(1, shadow);
    glBindTextureUnit(0, grass);
    glDrawElements(GL_TRIANGLES, (GLsizei)ground, GL_UNSIGNED_INT, NULL);
    glBindTextureUnit(0, bricks);
    glDrawElements(GL_TRIANGLES, (GLsizei)(indices_n - ground), GL_UNSIGNED_INT, (void *)(size_t)(ground * 4));

    glBindVertexArray(arrays[1]);
    glUseProgram(sprites);
    glUniformMatrix4fv(1, 1, GL_FALSE, view.m);
    glUniform1f(2, time);
    glBindTextureUnit(0, spark);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glDepthMask(GL_FALSE);
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, SPRITES);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    glBlitNamedFramebuffer(many, one, 0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glUseProgram(blur);
    for (int pass = 0; pass < 2; pass++) {
      glBindTextureUnit(0, pass == 0 ? scene : glow[0]);
      glBindImageTexture(0, glow[pass], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
      glUniform2f(0, pass == 0 ? 1 : 0, pass == 0 ? 0 : 1);
      glUniform1f(1, pass == 0 ? .7f : 0);
      glDispatchCompute((GLuint)(W / 2 + 7) / 8, (GLuint)(H / 2 + 7) / 8, 1);
      glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, shown);
    glUseProgram(last);
    glBindTextureUnit(0, scene);
    glBindTextureUnit(1, glow[1]);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, px);
  }
  const GLenum e = glGetError();
  if (e != 0) printf("frame: GL error %x\n", e);
  FILE *f = fopen(argc > 1 ? argv[1] : "/tmp/frame.ppm", "wb");
  if (f == NULL) return 2;
  fprintf(f, "P6 %d %d 255\n", W, H);
  for (int y = H - 1; y >= 0; y--) fwrite(px + y * W * 3, 3, (size_t)W, f);
  fclose(f);
  return e != 0;
}
