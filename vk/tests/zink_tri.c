/* SPDX-License-Identifier: MIT */
/* Zink smoke test. The fake backend exercises command recording, not rasterization. */
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
has_extension(const char *list, const char *name)
{
   const size_t len = strlen(name);
   for (const char *p = list; p && (p = strstr(p, name)); p += len)
      if ((p == list || p[-1] == ' ') && (!p[len] || p[len] == ' ')) return 1;
   return 0;
}

/* Mesa's no-fd device may be the only device, or follow several render nodes. */
static EGLDisplay
device_display(const char *index)
{
   PFNEGLQUERYDEVICESEXTPROC query = (void *)eglGetProcAddress("eglQueryDevicesEXT");
   PFNEGLQUERYDEVICESTRINGEXTPROC string = (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
   PFNEGLGETPLATFORMDISPLAYEXTPROC get = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLint n = 0;
   if (!query || !get || (!index && !string) || !query(0, NULL, &n) || n <= 0) {
      puts("EGL device enumeration unavailable");
      return EGL_NO_DISPLAY;
   }
   EGLDeviceEXT *devices = calloc(n, sizeof *devices);
   EGLDisplay display = EGL_NO_DISPLAY;
   const EGLint cap = n;
   if (!devices || !query(cap, devices, &n) || n <= 0 || n > cap) goto done;
   EGLint i;
   if (index) {
      char *end;
      long value = strtol(index, &end, 10);
      if (!*index || *end || value < 0 || value >= n) {
         printf("invalid EGL device index '%s' for %d devices\n", index, n);
         goto done;
      }
      i = (EGLint)value;
   } else {
      for (i = 0; i < n; i++)
         if (has_extension(string(devices[i], EGL_EXTENSIONS), "EGL_MESA_device_software")) break;
      if (i == n) {
         printf("no Mesa software device among %d EGL devices\n", n);
         goto done;
      }
   }
   printf("EGL device %d of %d (zero-based)\n", i, n);
   display = get(EGL_PLATFORM_DEVICE_EXT, devices[i], NULL);
done:
   free(devices);
   return display;
}

static GLuint
shader(GLenum stage, const char *source)
{
   GLuint s = glCreateShader(stage);
   glShaderSource(s, 1, &source, NULL);
   glCompileShader(s);
   GLint ok = 0;
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512] = {0};
      glGetShaderInfoLog(s, sizeof log, NULL, log);
      printf("shader: %s\n", log);
      exit(1);
   }
   return s;
}

static int
draw(void)
{
   const GLfloat vertices[] = {-1, -1, 3, -1, -1, 3};
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices);
   glViewport(0, 0, 64, 64);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   unsigned char px[4] = {9, 9, 9, 9};
   glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   GLenum error = glGetError();
   printf("glGetError 0x%x pixel %u,%u,%u,%u (fake backend does not rasterize)\n", error, px[0], px[1], px[2], px[3]);
   return error != GL_NO_ERROR;
}

static int
draw_bc(void)
{
   static const struct { GLenum format; unsigned bytes; } cases[] = {
      {GL_COMPRESSED_RGB_S3TC_DXT1_EXT, 8}, {GL_COMPRESSED_SRGB_S3TC_DXT1_EXT, 8},
      {GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8}, {GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT, 8},
      {GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 16}, {GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT, 16},
      {GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 16}, {GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT, 16},
      {GL_COMPRESSED_RED_RGTC1_EXT, 8}, {GL_COMPRESSED_SIGNED_RED_RGTC1_EXT, 8},
      {GL_COMPRESSED_RED_GREEN_RGTC2_EXT, 16}, {GL_COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT, 16},
      {GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT_EXT, 16}, {GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT_EXT, 16},
      {GL_COMPRESSED_RGBA_BPTC_UNORM_EXT, 16}, {GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM_EXT, 16},
   };
   const char *ext = (const char *)glGetString(GL_EXTENSIONS);
   const char *need[] = {"GL_EXT_texture_compression_s3tc", "GL_EXT_texture_compression_s3tc_srgb",
                         "GL_EXT_texture_compression_rgtc", "GL_EXT_texture_compression_bptc"};
   for (unsigned i = 0; i < sizeof need / sizeof *need; i++) {
      if (!has_extension(ext, need[i])) { printf("missing %s\n", need[i]); return 1; }
   }
   /* Four by four blocks, then replace one block away from the origin. */
   unsigned char data[16 * 16];
   for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
      const GLenum format = cases[i].format;
      const unsigned bytes = cases[i].bytes;
      GLuint tex = 0;
      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      memset(data, 0x40, sizeof data);
      glCompressedTexImage2D(GL_TEXTURE_2D, 0, format, 16, 16, 0, 16 * bytes, data);
      memset(data, 0x41, bytes);
      glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 8, 8, 4, 4, format, bytes, data);
      printf("BC format 0x%x\n", format);
      if (draw()) return 1;
      glDeleteTextures(1, &tex);
   }
   printf("BC uploads and draws passed: %zu\n", sizeof cases / sizeof *cases);
   return 0;
}

int
main(int argc, char **argv)
{
   if (argc > 2) return 1;
   EGLDisplay d = device_display(argv[1]);
   EGLint maj, min;
   if (d == EGL_NO_DISPLAY || !eglInitialize(d, &maj, &min)) { printf("EGL setup failed 0x%x\n", eglGetError()); return 1; }
   printf("egl %d.%d vendor %s\n", maj, min, eglQueryString(d, EGL_VENDOR));
   if (!eglBindAPI(EGL_OPENGL_ES_API)) return 1;
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   EGLConfig cfg;
   EGLint nc;
   if (!eglChooseConfig(d, ca, &cfg, 1, &nc) || !nc) { printf("no config 0x%x\n", eglGetError()); return 1; }
   const EGLint pa[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
   EGLSurface surface = eglCreatePbufferSurface(d, cfg, pa);
   if (surface == EGL_NO_SURFACE) { printf("pbuffer failed 0x%x\n", eglGetError()); return 1; }
   const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(d, surface, surface, ctx)) {
      printf("context failed 0x%x\n", eglGetError());
      return 1;
   }
   printf("GL_RENDERER %s\nGL_VERSION %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
   const char *mode = getenv("ZINK_BC");
   int bc = mode && !strcmp(mode, "1");
   if (mode && !bc && strcmp(mode, "0")) { puts("ZINK_BC must be 0 or 1"); return 1; }
   GLuint program = glCreateProgram();
   glAttachShader(program, shader(GL_VERTEX_SHADER, "attribute vec2 a;void main(){gl_Position=vec4(a,0,1);}"));
   glAttachShader(program, shader(GL_FRAGMENT_SHADER, bc ?
      "precision mediump float;uniform sampler2D tex;void main(){gl_FragColor=texture2D(tex,gl_FragCoord.xy/64.0);}" :
      "precision mediump float;void main(){gl_FragColor=vec4(1,0,0,1);}"));
   glBindAttribLocation(program, 0, "a");
   glLinkProgram(program);
   GLint ok = 0;
   glGetProgramiv(program, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[512] = {0};
      glGetProgramInfoLog(program, sizeof log, NULL, log);
      printf("link: %s\n", log);
      return 1;
   }
   glUseProgram(program);
   int result = bc ? draw_bc() : draw();
   eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(d, ctx);
   eglDestroySurface(d, surface);
   eglTerminate(d);
   return result;
}
