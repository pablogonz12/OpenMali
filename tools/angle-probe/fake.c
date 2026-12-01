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

#ifdef FAKE_GLES

const GLubyte *glGetString(GLenum name)
{
    if (name == GL_VENDOR)
        return (const GLubyte *)"Google Inc.";
    if (name == GL_VERSION)
        return (const GLubyte *)"OpenGL ES 2.0 (ANGLE fake)";
    if (scenario("software"))
        return (const GLubyte *)"ANGLE (Google, Vulkan 1.3 (SwiftShader), Fake)";
    if (scenario("unknown"))
        return (const GLubyte *)"ANGLE (fake)";
    if (scenario("opengl"))
        return (const GLubyte *)"ANGLE (Mali, zink, OpenGL 4.6)";
    return (const GLubyte *)"ANGLE (Mali, Vulkan 1.3 (OpenMali), Fake)";
}

GLenum glGetError(void) { return GL_NO_ERROR; }
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    if (r != 1 || g != 0 || b != 1 || a != 1)
        abort();
}

void glClear(GLbitfield mask)
{
    if (mask != GL_COLOR_BUFFER_BIT)
        abort();
}

#ifndef OMIT_READ_PIXELS
void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
                  GLenum type, void *pixels)
{
    if (x != 0 || y != 0 || w != 1 || h != 1 || format != GL_RGBA ||
        type != GL_UNSIGNED_BYTE)
        abort();
    const GLubyte color[] = {255, 0, 255, 255};
    memcpy(pixels, color, sizeof(color));
}
#endif

#else

static int display_handle, config_handle, context_handle, surface_handle;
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
    return &display_handle;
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
    if (display == &display_handle && name == EGL_VENDOR)
        return "Google Inc.";
    abort();
}

#ifndef OMIT_INITIALIZE
EGLBoolean eglInitialize(EGLDisplay display, EGLint *major, EGLint *minor)
{
    if (display != &display_handle)
        abort();
    if (scenario("init_fail")) {
        error = EGL_NOT_INITIALIZED;
        if (callback) {
            for (int i = 0; i < 40; ++i)
                callback(error, "eglInitialize", EGL_DEBUG_MSG_ERROR_KHR,
                         NULL, NULL, "fake failure\nsecond=line%");
        }
        return EGL_FALSE;
    }
    *major = 1;
    *minor = 5;
    return EGL_TRUE;
}
#endif

EGLBoolean eglTerminate(EGLDisplay display)
{
    if (display != &display_handle)
        abort();
    puts("fake_cleanup=terminate");
    return EGL_TRUE;
}

EGLBoolean eglBindAPI(EGLenum api)
{
    return api == EGL_OPENGL_ES_API;
}

EGLBoolean eglChooseConfig(EGLDisplay display, const EGLint *attributes,
                           EGLConfig *config, EGLint size, EGLint *count)
{
    if (display != &display_handle || !attributes || size != 1)
        abort();
    *config = &config_handle;
    *count = 1;
    return EGL_TRUE;
}

EGLSurface eglCreatePbufferSurface(EGLDisplay display, EGLConfig config,
                                   const EGLint *attributes)
{
    if (display != &display_handle || config != &config_handle ||
        attributes[0] != EGL_WIDTH || attributes[1] != 1 ||
        attributes[2] != EGL_HEIGHT || attributes[3] != 1 || attributes[4] != EGL_NONE)
        abort();
    return &surface_handle;
}

EGLContext eglCreateContext(EGLDisplay display, EGLConfig config,
                            EGLContext share, const EGLint *attributes)
{
    if (display != &display_handle || config != &config_handle || share != EGL_NO_CONTEXT ||
        attributes[0] != EGL_CONTEXT_CLIENT_VERSION || attributes[1] != 2 ||
        attributes[2] != EGL_NONE)
        abort();
    return &context_handle;
}

EGLBoolean eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read,
                          EGLContext context)
{
    if (display != &display_handle)
        abort();
    if (context == EGL_NO_CONTEXT && draw == EGL_NO_SURFACE && read == EGL_NO_SURFACE) {
        puts("fake_cleanup=unbind");
        return EGL_TRUE;
    }
    if (context != &context_handle || draw != &surface_handle || read != &surface_handle)
        abort();
    if (scenario("make_current_fail")) {
        error = EGL_BAD_MATCH;
        return EGL_FALSE;
    }
    return EGL_TRUE;
}

EGLBoolean eglDestroyContext(EGLDisplay display, EGLContext context)
{
    if (display != &display_handle || context != &context_handle)
        abort();
    puts("fake_cleanup=context");
    return EGL_TRUE;
}

EGLBoolean eglDestroySurface(EGLDisplay display, EGLSurface surface)
{
    if (display != &display_handle || surface != &surface_handle)
        abort();
    puts("fake_cleanup=surface");
    return EGL_TRUE;
}

#endif
