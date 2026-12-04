// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

static int scenario(const char *name)
{
    const char *test = getenv("PROBE_TEST");
    return test && strcmp(test, name) == 0;
}

static int dual(void)
{
    const char *test = getenv("PROBE_TEST");
    return test && !strncmp(test, "dual", 4);
}

static const char *es_version(void)
{
    const char *es = getenv("PROBE_ES");
    return es ? es : "2";
}

#ifdef FAKE_GLES

static int active = -1;
static int iteration = -1;
static GLubyte last_color[2][4];
static GLubyte clear_color[2][4];

void fake_current(int slot)
{
    active = slot;
    if (slot >= 0)
        ++iteration;
}

const GLubyte *glGetString(GLenum name)
{
    if (name == GL_VENDOR)
        return (const GLubyte *)"Google Inc.";
    if (name == GL_VERSION) {
        const char *es = es_version();
        return (const GLubyte *)(es[0] == '2' ? "OpenGL ES 2.0 (ANGLE fake)" :
                                es[1] == '.' ? "OpenGL ES 3.1 (ANGLE fake)" :
                                               "OpenGL ES 3.0 (ANGLE fake)");
    }
    if (scenario("software") || (scenario("dual_software") && iteration == 1))
        return (const GLubyte *)"ANGLE (Google, Vulkan 1.3 (SwiftShader), Fake)";
    if (scenario("unknown") || (scenario("dual_unknown") && iteration == 2))
        return (const GLubyte *)"ANGLE (fake)";
    if (scenario("opengl") || (dual() && active == 0) ||
        (scenario("dual_mismatch") && iteration == 1))
        return (const GLubyte *)"ANGLE (Mali, zink, OpenGL 4.6)";
    return (const GLubyte *)"ANGLE (Mali, Vulkan 1.3 (OpenMali), Fake)";
}

GLenum glGetError(void) { return GL_NO_ERROR; }
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    if (!dual()) {
        if (r != 1 || g != 0 || b != 1 || a != 1)
            abort();
        return;
    }
    const GLfloat expected[][3] = {
        {1, 0, 1}, {0, 1, 1}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 0}
    };
    if (iteration < 0 || iteration >= 6 || active != iteration % 2 ||
        r != expected[iteration][0] || g != expected[iteration][1] ||
        b != expected[iteration][2] || a != 1)
        abort();
    const GLubyte color[] = {r * 255, g * 255, b * 255, a * 255};
    memcpy(clear_color[active], color, sizeof(color));
}

void glClear(GLbitfield mask)
{
    if (mask != GL_COLOR_BUFFER_BIT)
        abort();
    if (dual())
        memcpy(last_color[active], clear_color[active], sizeof(last_color[active]));
}

#ifndef OMIT_READ_PIXELS
void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
                  GLenum type, void *pixels)
{
    if (x != 0 || y != 0 || w != 1 || h != 1 || format != GL_RGBA ||
        type != GL_UNSIGNED_BYTE)
        abort();
    const GLubyte color[] = {255, 0, 255, 255};
    if (dual()) {
        printf("fake_readback=%d\n", active);
        const GLubyte *readback = last_color[active];
        if ((scenario("dual_bad_pixel") || scenario("dual_bad_pixel_and_cleanup")) &&
            iteration == 3)
            readback = last_color[1 - active];
        memcpy(pixels, readback, sizeof(color));
    } else {
        memcpy(pixels, color, sizeof(color));
    }
}
#endif

#else

struct handles {
    int initialized, context_live, surface_live;
    int config, context, surface;
};
static struct handles slots[2];
static struct handles *current;
static int binds;

void fake_current(int slot);

static struct handles *checked_display(EGLDisplay display)
{
    if (display != &slots[0] && display != &slots[1])
        abort();
    return display;
}

static struct handles *initialized_display(EGLDisplay display)
{
    struct handles *slot = checked_display(display);
    if (!slot->initialized)
        abort();
    return slot;
}

static void cleanup(const char *stage, struct handles *slot)
{
    if (dual())
        printf("fake_cleanup=%s:%td\n", stage, slot - slots);
    else
        printf("fake_cleanup=%s\n", stage);
}
static EGLint error = EGL_SUCCESS;
static EGLDEBUGPROCKHR callback;

static EGLint debug_control(EGLDEBUGPROCKHR handler, const EGLAttrib *attributes)
{
    (void)attributes;
    callback = handler;
    return EGL_SUCCESS;
}

static EGLDisplay get_display(EGLenum platform, void *native, const EGLint *attrs)
{
    printf("fake_platform=0x%04X\n", platform);
    printf("fake_type_key=0x%04X\nfake_type=0x%04X\n", attrs[0], attrs[1]);
    printf("fake_device_key=0x%04X\nfake_device=0x%04X\n", attrs[2], attrs[3]);
    printf("fake_terminator=0x%04X\n", attrs[4]);
    if (native != EGL_DEFAULT_DISPLAY)
        abort();
    if (!dual())
        return &slots[0];
    if (attrs[1] == 0x320D && !slots[0].initialized && !current)
        return &slots[0];
    if (attrs[1] == 0x3450 && current == &slots[0] && binds == 1 &&
        slots[0].context_live && slots[0].surface_live && !slots[1].initialized)
        return scenario("dual_alias") ? &slots[0] : &slots[1];
    abort();
}

EGLint eglGetError(void)
{
    EGLint previous = error;
    error = EGL_SUCCESS;
    return previous;
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name)
{
    if (!strcmp(name, "eglGetPlatformDisplayEXT") && !scenario("missing_platform"))
        return (__eglMustCastToProperFunctionPointerType)get_display;
    if (!strcmp(name, "eglDebugMessageControlKHR"))
        return (__eglMustCastToProperFunctionPointerType)debug_control;
    return NULL;
}

const char *eglQueryString(EGLDisplay display, EGLint name)
{
    if (display == EGL_NO_DISPLAY && name == EGL_EXTENSIONS)
        return "EGL_KHR_debug EGL_ANGLE_platform_angle EGL_ANGLE_platform_angle_vulkan "
               "EGL_ANGLE_platform_angle_opengl";
    if (name == EGL_VENDOR && initialized_display(display))
        return "Google Inc.";
    abort();
}

#ifndef OMIT_INITIALIZE
EGLBoolean eglInitialize(EGLDisplay display, EGLint *major, EGLint *minor)
{
    struct handles *slot = checked_display(display);
    if (slot->initialized || (slot == &slots[1] && current != &slots[0]))
        abort();
    if (scenario("dual_init_fail") && slot == &slots[1]) {
        error = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    if (scenario("dual_opengl_unsupported") && slot == &slots[0]) {
        error = EGL_BAD_MATCH;
        return EGL_FALSE;
    }
    if (scenario("init_fail")) {
        error = EGL_NOT_INITIALIZED;
        if (callback) {
            for (int i = 0; i < 40; ++i)
                callback(error, "eglInitialize", EGL_DEBUG_MSG_ERROR_KHR,
                         NULL, NULL, "fake failure\nsecond=line%");
        }
        return EGL_FALSE;
    }
    slot->initialized = 1;
    *major = 1;
    *minor = 5;
    return EGL_TRUE;
}
#endif

EGLBoolean eglTerminate(EGLDisplay display)
{
    struct handles *slot = initialized_display(display);
    if (slot == current || slot->context_live || slot->surface_live)
        abort();
    slot->initialized = 0;
    cleanup("terminate", slot);
    if (slot == &slots[1] &&
        (scenario("dual_cleanup_fail") || scenario("dual_bad_pixel_and_cleanup"))) {
        error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    return EGL_TRUE;
}

EGLBoolean eglBindAPI(EGLenum api)
{
    return api == EGL_OPENGL_ES_API;
}

EGLBoolean eglChooseConfig(EGLDisplay display, const EGLint *attributes,
                           EGLConfig *config, EGLint size, EGLint *count)
{
    struct handles *slot = initialized_display(display);
    if (size != 1 || attributes[0] != 0x3033 || attributes[1] != 0x0001 ||
        attributes[2] != 0x3040 || attributes[3] != (es_version()[0] == '2' ? 0x0004 : 0x0040) ||
        attributes[4] != 0x3024 || attributes[5] != 8 || attributes[6] != 0x3023 ||
        attributes[7] != 8 || attributes[8] != 0x3022 || attributes[9] != 8 ||
        attributes[10] != 0x3021 || attributes[11] != 8 || attributes[12] != 0x3038)
        abort();
    *config = &slot->config;
    *count = 1;
    return EGL_TRUE;
}

EGLSurface eglCreatePbufferSurface(EGLDisplay display, EGLConfig config,
                                   const EGLint *attributes)
{
    struct handles *slot = initialized_display(display);
    if (slot->surface_live || config != &slot->config ||
        attributes[0] != EGL_WIDTH || attributes[1] != 1 ||
        attributes[2] != EGL_HEIGHT || attributes[3] != 1 || attributes[4] != EGL_NONE)
        abort();
    slot->surface_live = 1;
    return &slot->surface;
}

EGLContext eglCreateContext(EGLDisplay display, EGLConfig config,
                            EGLContext share, const EGLint *attributes)
{
    struct handles *slot = initialized_display(display);
    const char *es = es_version();
    if (slot->context_live || config != &slot->config || share != EGL_NO_CONTEXT ||
        attributes[0] != 0x3098 || attributes[1] != es[0] - '0')
        abort();
    if (es[1] == '.') {
        if (attributes[2] != 0x30FB || attributes[3] != 1 || attributes[4] != 0x3038)
            abort();
    } else if (attributes[2] != 0x3038) {
        abort();
    }
    if (slot == &slots[1] && scenario("dual_context_fail")) {
        error = EGL_BAD_ATTRIBUTE;
        return EGL_NO_CONTEXT;
    }
    slot->context_live = 1;
    return &slot->context;
}

EGLBoolean eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read,
                          EGLContext context)
{
    struct handles *slot = initialized_display(display);
    if (context == EGL_NO_CONTEXT && draw == EGL_NO_SURFACE && read == EGL_NO_SURFACE) {
        if (current != slot)
            abort();
        current = NULL;
        fake_current(-1);
        cleanup("unbind", slot);
        return EGL_TRUE;
    }
    if (!slot->context_live || !slot->surface_live ||
        context != &slot->context || draw != &slot->surface || read != &slot->surface)
        abort();
    if (dual()) {
        if (slot != &slots[binds % 2] || (binds > 0 &&
            (!slots[0].context_live || !slots[0].surface_live ||
             !slots[1].context_live || !slots[1].surface_live)))
            abort();
        printf("fake_bind=%td\n", slot - slots);
    }
    if (scenario("make_current_fail") || (scenario("dual_restore_fail") && binds == 2)) {
        error = EGL_BAD_MATCH;
        return EGL_FALSE;
    }
    current = slot;
    fake_current(slot - slots);
    ++binds;
    return EGL_TRUE;
}

EGLBoolean eglDestroyContext(EGLDisplay display, EGLContext context)
{
    struct handles *slot = initialized_display(display);
    if (slot == current || !slot->context_live || context != &slot->context)
        abort();
    slot->context_live = 0;
    cleanup("context", slot);
    return EGL_TRUE;
}

EGLBoolean eglDestroySurface(EGLDisplay display, EGLSurface surface)
{
    struct handles *slot = initialized_display(display);
    if (slot == current || !slot->surface_live || surface != &slot->surface)
        abort();
    slot->surface_live = 0;
    cleanup("surface", slot);
    return EGL_TRUE;
}

#endif
