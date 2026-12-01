// SPDX-License-Identifier: MIT
// Minimal live X11/ANGLE window-surface diagnostic. No Steam files or settings
// are changed. Runs in the existing guarded DroidDeck guest session.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES2/gl2.h>

static PFNEGLGETERRORPROC get_egl_error;

static void step(const char *name)
{
    printf("stage=%s\n", name);
    fflush(stdout);
}

static void egl_status(const char *name)
{
    printf("egl_error.%s=0x%04x\n", name, (unsigned)get_egl_error());
}

static void EGLAPIENTRY debug_cb(EGLenum error, const char *command,
                                 EGLint type, EGLLabelKHR thread,
                                 EGLLabelKHR object, const char *message)
{
    static unsigned count;
    (void)thread;
    (void)object;
    if (count++ >= 12)
        return;
    fprintf(stdout, "debug_error=0x%04x debug_type=0x%04x debug_command=%s\n",
            (unsigned)error, (unsigned)type, command ? command : "(null)");
    if (message)
        fprintf(stdout, "debug_message=%.220s\n", message);
}

#define RESOLVE(var, lib, sym) \
    do { \
        *(void **)(&var) = dlsym(lib, sym); \
        if (!(var)) { fprintf(stderr, "missing_export=%s\n", sym); goto out; } \
    } while (0)

int main(int argc, char **argv)
{
    const char *backend = "vulkan";
    const char *egl_path = NULL, *gles_path = NULL;
    int es_version = 3, result = 1;
    void *egl_lib = NULL, *gles_lib = NULL;
    Display *xdisplay = NULL;
    Window window = 0;
    Colormap colormap = 0;
    Visual *argb_visual = NULL;
    int argb_depth = 0;
    int argb_window = 0, chromium_display_attrs = 0;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    int initialized = 0;
    PFNEGLGETPROCADDRESSPROC get_proc = NULL;
    PFNEGLINITIALIZEPROC initialize = NULL;
    PFNEGLTERMINATEPROC terminate = NULL;
    PFNEGLCHOOSECONFIGPROC choose = NULL;
    PFNEGLGETCONFIGATTRIBPROC config_attrib = NULL;
    PFNEGLBINDAPIPROC bind_api = NULL;
    PFNEGLCREATEWINDOWSURFACEPROC create_window_surface = NULL;
    PFNEGLDESTROYSURFACEPROC destroy_surface = NULL;
    PFNEGLCREATECONTEXTPROC create_context = NULL;
    PFNEGLDESTROYCONTEXTPROC destroy_context = NULL;
    PFNEGLMAKECURRENTPROC make_current = NULL;
    PFNEGLSWAPBUFFERSPROC swap_buffers = NULL;
    PFNEGLQUERYSTRINGPROC query_string = NULL;
    PFNGLGETSTRINGPROC gl_get_string = NULL;
    PFNGLGETERRORPROC gl_get_error = NULL;
    PFNGLCLEARCOLORPROC gl_clear_color = NULL;
    PFNGLCLEARPROC gl_clear = NULL;
    PFNGLREADPIXELSPROC gl_read_pixels = NULL;
    PFNEGLDEBUGMESSAGECONTROLKHRPROC debug_control = NULL;
    int debug_active = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--egl") && ++i < argc && !egl_path)
            egl_path = argv[i];
        else if (!strcmp(argv[i], "--gles") && ++i < argc && !gles_path)
            gles_path = argv[i];
        else if (!strcmp(argv[i], "--backend") && ++i < argc)
            backend = argv[i];
        else if (!strcmp(argv[i], "--es") && ++i < argc)
            es_version = atoi(argv[i]);
        else if (!strcmp(argv[i], "--argb-window"))
            argb_window = 1;
        else if (!strcmp(argv[i], "--chromium-display-attrs"))
            chromium_display_attrs = 1;
        else
            goto usage;
    }
    if (!egl_path || !gles_path || (strcmp(backend, "opengl") && strcmp(backend, "vulkan")) ||
        (es_version != 2 && es_version != 3))
        goto usage;
    printf("requested_backend=%s\nrequested_es=%d\n", backend, es_version);
    step("dlopen_egl");
    egl_lib = dlopen(egl_path, RTLD_NOW | RTLD_LOCAL);
    if (!egl_lib) { fprintf(stderr, "dlopen_egl_error=%s\n", dlerror()); goto out; }
    step("dlopen_gles");
    gles_lib = dlopen(gles_path, RTLD_NOW | RTLD_LOCAL);
    if (!gles_lib) { fprintf(stderr, "dlopen_gles_error=%s\n", dlerror()); goto out; }
    RESOLVE(get_egl_error, egl_lib, "eglGetError");
    RESOLVE(get_proc, egl_lib, "eglGetProcAddress");
    RESOLVE(initialize, egl_lib, "eglInitialize");
    RESOLVE(terminate, egl_lib, "eglTerminate");
    RESOLVE(choose, egl_lib, "eglChooseConfig");
    RESOLVE(config_attrib, egl_lib, "eglGetConfigAttrib");
    RESOLVE(bind_api, egl_lib, "eglBindAPI");
    RESOLVE(create_window_surface, egl_lib, "eglCreateWindowSurface");
    RESOLVE(destroy_surface, egl_lib, "eglDestroySurface");
    RESOLVE(create_context, egl_lib, "eglCreateContext");
    RESOLVE(destroy_context, egl_lib, "eglDestroyContext");
    RESOLVE(make_current, egl_lib, "eglMakeCurrent");
    RESOLVE(swap_buffers, egl_lib, "eglSwapBuffers");
    RESOLVE(query_string, egl_lib, "eglQueryString");
    RESOLVE(gl_get_string, gles_lib, "glGetString");
    RESOLVE(gl_get_error, gles_lib, "glGetError");
    RESOLVE(gl_clear_color, gles_lib, "glClearColor");
    RESOLVE(gl_clear, gles_lib, "glClear");
    RESOLVE(gl_read_pixels, gles_lib, "glReadPixels");

    step("XOpenDisplay");
    printf("env_DISPLAY=%s\n", getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
    xdisplay = XOpenDisplay(NULL);
    if (!xdisplay) { puts("failed=XOpenDisplay"); goto out; }
    int screen = DefaultScreen(xdisplay);
    Visual *visual = DefaultVisual(xdisplay, screen);
    VisualID root_visual = XVisualIDFromVisual(visual);
    printf("x_root_visual=0x%lx\nx_root_depth=%d\n",
           root_visual, DefaultDepth(xdisplay, screen));
    char cm_selection[32];
    snprintf(cm_selection, sizeof(cm_selection), "_NET_WM_CM_S%d", screen);
    Atom cm_atom = XInternAtom(xdisplay, cm_selection, False);
    Window compositor_owner = XGetSelectionOwner(xdisplay, cm_atom);
    printf("x_compositor_owner=0x%lx\n", compositor_owner);

    XVisualInfo criteria = {.screen = screen};
    int n_visuals = 0;
    XVisualInfo *infos = XGetVisualInfo(xdisplay, VisualScreenMask, &criteria,
                                      &n_visuals);
    VisualID argb_id = 0;
    for (int i = 0; i < n_visuals; ++i) {
        if (infos[i].depth == 32 &&
            infos[i].red_mask == 0xff0000ul &&
            infos[i].green_mask == 0x00ff00ul &&
            infos[i].blue_mask == 0x0000fful) {
            argb_visual = infos[i].visual;
            argb_depth = infos[i].depth;
            argb_id = infos[i].visualid;
            break;
        }
    }
    if (infos)
        XFree(infos);
    VisualID chromium_visual = compositor_owner && argb_id ? argb_id : root_visual;
    printf("x_argb32_visual=0x%lx\n", argb_id);
    printf("x_chromium_expected_visual=0x%lx\n", chromium_visual);
    if (argb_window) {
        if (!argb_visual) { puts("failed=missing_argb32_visual"); goto out; }
        colormap = XCreateColormap(xdisplay, RootWindow(xdisplay, screen),
                                   argb_visual, AllocNone);
        if (!colormap) { puts("failed=XCreateColormap"); goto out; }
        XSetWindowAttributes attrs = {.colormap = colormap, .border_pixel = 0};
        window = XCreateWindow(xdisplay, RootWindow(xdisplay, screen),
                               20, 20, 64, 64, 0, argb_depth, InputOutput,
                               argb_visual, CWColormap | CWBorderPixel, &attrs);
    } else {
        window = XCreateSimpleWindow(xdisplay, RootWindow(xdisplay, screen),
                                     20, 20, 64, 64, 0, 0, 0);
    }
    if (!window) { puts("failed=XCreateWindow"); goto out; }
    printf("x_window_visual=0x%lx\nx_window=0x%lx\n",
           argb_window ? argb_id : root_visual, window);
    XMapWindow(xdisplay, window);
    XSync(xdisplay, False);

    step("eglGetPlatformDisplayEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC platform =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)get_proc("eglGetPlatformDisplayEXT");
    if (!platform) { puts("failed=no_platform_display"); goto out; }
    EGLint attrs[9] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE,
        !strcmp(backend, "vulkan") ? EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE :
                                     EGL_PLATFORM_ANGLE_TYPE_OPENGL_ANGLE,
        EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_DEVICE_TYPE_HARDWARE_ANGLE,
        EGL_NONE
    };
    if (chromium_display_attrs) {
        /* Exact Chromium 126 ui/base/x/x11_gl_egl_utility.cc attributes,
         * including the requested ARGB visual and X11 native platform. */
        attrs[4] = 0x33A3;  /* EGL_X11_VISUAL_ID_ANGLE */
        attrs[5] = (EGLint)chromium_visual;
        attrs[6] = 0x348F;  /* EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE */
        attrs[7] = 0x31D5;  /* EGL_PLATFORM_X11_EXT */
        attrs[8] = EGL_NONE;
    }
    printf("chromium_display_attrs=%d\n", chromium_display_attrs);
    display = platform(EGL_PLATFORM_ANGLE_ANGLE, EGL_DEFAULT_DISPLAY, attrs);
    egl_status("eglGetPlatformDisplayEXT");
    if (display == EGL_NO_DISPLAY) { puts("failed=eglGetPlatformDisplayEXT"); goto out; }
    step("eglInitialize");
    EGLint major = 0, minor = 0;
    if (!initialize(display, &major, &minor)) {
        egl_status("eglInitialize"); puts("failed=eglInitialize"); goto out;
    }
    initialized = 1;
    egl_status("eglInitialize");
    printf("egl_version=%d.%d\n", major, minor);
    printf("egl_vendor=%s\n", query_string(display, EGL_VENDOR));
    debug_control = (PFNEGLDEBUGMESSAGECONTROLKHRPROC)get_proc("eglDebugMessageControlKHR");
    if (debug_control) {
        EGLint d = debug_control(debug_cb, NULL);
        printf("debug_control_status=0x%04x\n", (unsigned)d);
        debug_active = d == EGL_SUCCESS;
    }

    step("eglChooseConfig");
    const EGLint choose_attrs[] = {
        EGL_BUFFER_SIZE, 32, EGL_ALPHA_SIZE, 8,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_RENDERABLE_TYPE, es_version == 3 ? EGL_OPENGL_ES3_BIT_KHR : EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_NONE
    };
    EGLConfig config = NULL;
    EGLint count = 0, available = 0;
    if (!choose(display, choose_attrs, NULL, 0, &available)) {
        egl_status("eglChooseConfigCount"); puts("failed=eglChooseConfigCount"); goto out;
    }
    printf("config_available=%d\n", available);
    if (available <= 0 || available > 256) {
        puts("failed=no_bounded_window_pbuffer_configs"); goto out;
    }
    EGLConfig configs[256] = {0};
    if (!choose(display, choose_attrs, configs, available, &count)) {
        egl_status("eglChooseConfig"); puts("failed=eglChooseConfig"); goto out;
    }
    egl_status("eglChooseConfig");
    if (count <= 0 || count > available || !configs[0]) {
        puts("failed=no_window_pbuffer_config"); goto out;
    }
    config = configs[0];
    printf("config_count=%d\nconfig_ptr=%p\n", count, (void *)config);
    unsigned chromium_visual_matches = 0;
    for (EGLint i = 0; i < count; ++i) {
        EGLint native_id = -1;
        if (!config_attrib(display, configs[i], EGL_NATIVE_VISUAL_ID, &native_id)) {
            egl_status("eglGetConfigAttribNativeVisual");
            puts("failed=eglGetConfigAttribNativeVisual"); goto out;
        }
        if ((VisualID)native_id == chromium_visual)
            chromium_visual_matches++;
        if (i < 16)
            printf("config_visual_%d=0x%x\n", i, (unsigned)native_id);
    }
    printf("chromium_visual_matching_configs=%u\n", chromium_visual_matches);
    const struct {const char *key; EGLint attr;} query[] = {
        {"surface_type", EGL_SURFACE_TYPE},
        {"renderable_type", EGL_RENDERABLE_TYPE},
        {"native_visual_id", EGL_NATIVE_VISUAL_ID},
        {"native_visual_type", EGL_NATIVE_VISUAL_TYPE},
        {"alpha_size", EGL_ALPHA_SIZE},
        {"buffer_size", EGL_BUFFER_SIZE},
    };
    for (unsigned i = 0; i < sizeof(query)/sizeof(query[0]); ++i) {
        EGLint value = -1;
        EGLBoolean ok = config_attrib(display, config, query[i].attr, &value);
        printf("config_%s=%d query_ok=%u\n", query[i].key, value, (unsigned)ok);
        if (!ok) { egl_status("eglGetConfigAttrib"); goto out; }
    }
    step("eglCreateWindowSurface");
    surface = create_window_surface(display, config, (EGLNativeWindowType)window, NULL);
    egl_status("eglCreateWindowSurface");
    if (surface == EGL_NO_SURFACE) { puts("failed=eglCreateWindowSurface"); goto out; }

    step("eglBindAPI");
    if (!bind_api(EGL_OPENGL_ES_API)) { egl_status("eglBindAPI"); goto out; }
    EGLint context_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, es_version, EGL_NONE};
    step("eglCreateContext");
    context = create_context(display, config, EGL_NO_CONTEXT, context_attrs);
    egl_status("eglCreateContext");
    if (context == EGL_NO_CONTEXT) { puts("failed=eglCreateContext"); goto out; }
    step("eglMakeCurrent");
    if (!make_current(display, surface, surface, context)) {
        egl_status("eglMakeCurrent"); puts("failed=eglMakeCurrent"); goto out;
    }
    egl_status("eglMakeCurrent");
    const GLubyte *renderer = gl_get_string(GL_RENDERER);
    const GLubyte *version = gl_get_string(GL_VERSION);
    printf("gl_renderer=%s\ngl_version=%s\n", renderer ? (char *)renderer : "(null)",
           version ? (char *)version : "(null)");
    if (!renderer || !version || strstr((const char *)renderer, "SwiftShader") ||
        strstr((const char *)renderer, "llvmpipe") ||
        (!strcmp(backend, "vulkan") && !strstr((const char *)renderer, ", Vulkan "))) {
        puts("failed=renderer_mismatch"); goto out;
    }
    gl_clear_color(0, 1, 0, 1);
    gl_clear(GL_COLOR_BUFFER_BIT);
    GLubyte pixel[4] = {0};
    gl_read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    printf("gl_error=0x%04x\npixel_rgba=%u,%u,%u,%u\n", (unsigned)gl_get_error(),
           pixel[0], pixel[1], pixel[2], pixel[3]);
    if (pixel[0] != 0 || pixel[1] != 255 || pixel[2] != 0 || pixel[3] != 255) {
        puts("failed=readback"); goto out;
    }
    step("eglSwapBuffers");
    if (!swap_buffers(display, surface)) { egl_status("eglSwapBuffers"); goto out; }
    egl_status("eglSwapBuffers");
    result = 0;
    puts("result=window_ok");
    goto out;

usage:
    fputs("usage: angle-window-probe --egl FILE --gles FILE "
          "[--backend vulkan|opengl] [--es 2|3] [--argb-window]"
          " [--chromium-display-attrs]\n", stderr);
    return 64;
out:
    if (context != EGL_NO_CONTEXT && make_current)
        make_current(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (context != EGL_NO_CONTEXT && destroy_context)
        destroy_context(display, context);
    if (surface != EGL_NO_SURFACE && destroy_surface)
        destroy_surface(display, surface);
    if (initialized && terminate)
        terminate(display);
    if (debug_active)
        debug_control(NULL, NULL);
    if (window && xdisplay)
        XDestroyWindow(xdisplay, window);
    if (colormap && xdisplay)
        XFreeColormap(xdisplay, colormap);
    if (xdisplay)
        XCloseDisplay(xdisplay);
    if (gles_lib)
        dlclose(gles_lib);
    if (egl_lib)
        dlclose(egl_lib);
    if (result)
        puts("result=failed");
    return result;
}
