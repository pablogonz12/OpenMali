// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES2/gl2.h>

static PFNEGLGETERRORPROC egl_error;
static atomic_uint debug_messages;

static void field(const char *key, const char *value)
{
    flockfile(stdout);
    printf("%s=", key);
    if (value) {
        for (size_t i = 0; i < 512 && value[i]; ++i) {
            unsigned char ch = value[i];
            if (ch < 32 || ch >= 127 || ch == '%' || ch == '=')
                printf("%%%02X", ch);
            else
                putchar(ch);
        }
    }
    putchar('\n');
    funlockfile(stdout);
}

static void EGLAPIENTRY debug_message(EGLenum error, const char *command,
                                      EGLint type, EGLLabelKHR thread,
                                      EGLLabelKHR object, const char *message)
{
    (void)thread;
    (void)object;
    unsigned int index = atomic_load(&debug_messages);
    do {
        if (index >= 32)
            return;
    } while (!atomic_compare_exchange_weak(&debug_messages, &index, index + 1));

    flockfile(stdout);
    printf("debug_error=0x%04X\ndebug_type=0x%04X\n", error, (unsigned int)type);
    field("debug_command", command);
    field("debug_message", message);
    funlockfile(stdout);
}

static void egl_status(const char *stage)
{
    printf("egl_error.%s=0x%04X\n", stage, (unsigned int)egl_error());
}

static int has_extension(const char *extensions, const char *name)
{
    if (!extensions)
        return 0;
    size_t length = strlen(name);
    for (const char *match = extensions; (match = strstr(match, name));
         match += length) {
        if ((match == extensions || match[-1] == ' ') &&
            (match[length] == ' ' || match[length] == '\0'))
            return 1;
    }
    return 0;
}

static void *load_library(const char *kind, const char *path)
{
    char *resolved = realpath(path, NULL);
    if (!resolved) {
        field("library_path_error", kind);
        field("realpath_error", strerror(errno));
        return NULL;
    }

    field(kind, resolved);
    void *handle = dlopen(resolved, RTLD_NOW | RTLD_LOCAL);
    if (!handle)
        field("dlopen_error", dlerror());
    else
        field("loaded_library", kind);
    free(resolved);
    return handle;
}

static void *lookup(void *handle, const char *name)
{
    dlerror();
    void *address = dlsym(handle, name);
    const char *error = dlerror();
    if (error || !address)
        return NULL;

    // dlsym(handle, ...) also searches the library's dependencies.
    struct link_map *map;
    Dl_info info;
    if (dlinfo(handle, RTLD_DI_LINKMAP, &map) != 0 ||
        !dladdr(address, &info) || info.dli_fbase != (void *)map->l_addr)
        return NULL;
    return address;
}

#define LOAD(handle, type, var, name) \
    type var = (type)lookup(handle, #name); \
    if (!var) { field("missing_export", #name); field("failed", #name); goto cleanup; }

#define EGL_STEP(name, expression) \
    do { \
        field("stage", #name); \
        int ok = (expression); \
        egl_status(#name); \
        if (!ok) { field("failed", #name); goto cleanup; } \
    } while (0)

#define GL_STEP(name, expression) \
    do { \
        field("stage", #name); \
        expression; \
        GLenum status = get_error(); \
        printf("gl_error.%s=0x%04X\n", #name, status); \
        if (status != GL_NO_ERROR) { field("failed", #name); goto cleanup; } \
    } while (0)

static int software_renderer(const char *vendor, const char *renderer)
{
    const char *const markers[] = {
        "swiftshader", "llvmpipe", "softpipe", "lavapipe", "swrast",
        "software", "warp", "basic render", "cpu renderer", "openswr"
    };
    for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); ++i) {
        if (strcasestr(vendor, markers[i]) || strcasestr(renderer, markers[i]))
            return 1;
    }
    return 0;
}

static int probe_context(void *gles, const char *requested_backend,
                         const GLubyte expected[4])
{
    int result = 1;
    field("stage", "load_gles_exports");
    LOAD(gles, PFNGLGETSTRINGPROC, get_string, glGetString)
    LOAD(gles, PFNGLGETERRORPROC, get_error, glGetError)
    LOAD(gles, PFNGLCLEARCOLORPROC, clear_color, glClearColor)
    LOAD(gles, PFNGLCLEARPROC, clear, glClear)
    LOAD(gles, PFNGLREADPIXELSPROC, read_pixels, glReadPixels)

    field("stage", "glGetString");
    const char *vendor = (const char *)get_string(GL_VENDOR);
    const char *renderer = (const char *)get_string(GL_RENDERER);
    const char *version = (const char *)get_string(GL_VERSION);
    GLenum error = get_error();
    printf("gl_error.glGetString=0x%04X\n", error);
    field("gl_vendor", vendor);
    field("gl_renderer", renderer);
    field("gl_version", version);
    if (!vendor || !renderer || !version || error != GL_NO_ERROR) {
        field("failed", "glGetString");
        goto cleanup;
    }

    GLubyte pixel[4] = {0};
    GL_STEP(glClearColor, clear_color(expected[0] / 255.0f, expected[1] / 255.0f,
                                      expected[2] / 255.0f, expected[3] / 255.0f));
    GL_STEP(glClear, clear(GL_COLOR_BUFFER_BIT));
    GL_STEP(glReadPixels, read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel));
    printf("pixel_rgba=%u,%u,%u,%u\n", pixel[0], pixel[1], pixel[2], pixel[3]);
    if (memcmp(pixel, expected, sizeof(pixel))) {
        field("failed", "clear_readback");
        goto cleanup;
    }
    if (software_renderer(vendor, renderer)) {
        field("failed", "software_renderer");
        goto cleanup;
    }
    const char *backend = "unverified";
    if (!strncasecmp(renderer, "ANGLE (", strlen("ANGLE ("))) {
        const char *separator = strchr(renderer, ',');
        if (separator && !strncasecmp(separator, ", Vulkan ", strlen(", Vulkan ")))
            backend = "vulkan";
        else if (strcasestr(renderer, ", OpenGL "))
            backend = "opengl";
    }
    field("renderer_reported_backend", backend);
    if (!strcmp(backend, "unverified")) {
        result = 2;
    } else if (strcmp(backend, requested_backend)) {
        field("failed", "backend_mismatch");
    } else {
        result = 0;
    }

cleanup:
    return result;
}

struct target {
    const char *backend;
    EGLDisplay display;
    EGLSurface surface;
    EGLContext context;
    int initialized;
};

struct context_api {
    PFNEGLBINDAPIPROC bind_api;
    PFNEGLCHOOSECONFIGPROC choose_config;
    PFNEGLCREATEPBUFFERSURFACEPROC create_surface;
    PFNEGLCREATECONTEXTPROC create_context;
    PFNEGLDESTROYSURFACEPROC destroy_surface;
    PFNEGLDESTROYCONTEXTPROC destroy_context;
    PFNEGLMAKECURRENTPROC make_current;
};

static int open_display(struct target *target, EGLDisplay other_display,
                        const char *extensions, PFNEGLGETPLATFORMDISPLAYEXTPROC get_display,
                        PFNEGLINITIALIZEPROC initialize, PFNEGLQUERYSTRINGPROC query_string)
{
    int vulkan = !strcmp(target->backend, "vulkan");
    printf("client_platform_angle=%d\nclient_requested_backend_extension=%d\n",
           has_extension(extensions, "EGL_ANGLE_platform_angle"),
           has_extension(extensions, vulkan ? "EGL_ANGLE_platform_angle_vulkan" :
                                              "EGL_ANGLE_platform_angle_opengl"));
    const EGLint platform_attributes[] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE,
        vulkan ? EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE : EGL_PLATFORM_ANGLE_TYPE_OPENGL_ANGLE,
        EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_DEVICE_TYPE_HARDWARE_ANGLE,
        EGL_NONE
    };
    printf("platform=0x%04X\nbackend_attribute_value=0x%04X\n"
           "device_attribute_value=0x%04X\n", EGL_PLATFORM_ANGLE_ANGLE,
           (unsigned int)platform_attributes[1], (unsigned int)platform_attributes[3]);
    EGL_STEP(eglGetPlatformDisplayEXT,
             (target->display = get_display(EGL_PLATFORM_ANGLE_ANGLE, EGL_DEFAULT_DISPLAY,
                                            platform_attributes)) != EGL_NO_DISPLAY);
    if (target->display == other_display) {
        field("failed", "display_alias");
        goto cleanup;
    }
    EGLint major, minor;
    EGL_STEP(eglInitialize, initialize(target->display, &major, &minor));
    target->initialized = 1;
    printf("egl_version=%d.%d\n", major, minor);
    field("egl_vendor", query_string(target->display, EGL_VENDOR));
    egl_status("query_display_vendor");
    return 0;

cleanup:
    return 1;
}

static int create_pbuffer(struct target *target, const struct context_api *api,
                          int es_major, int es_minor)
{
    const EGLint config_attributes[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, es_major == 2 ? EGL_OPENGL_ES2_BIT : EGL_OPENGL_ES3_BIT_KHR,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE
    };
    const EGLint surface_attributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    const EGLint context_attributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, es_major, EGL_NONE
    };
    const EGLint minor_attributes[] = {
        EGL_CONTEXT_MAJOR_VERSION_KHR, es_major, EGL_CONTEXT_MINOR_VERSION_KHR, es_minor, EGL_NONE
    };
    EGLConfig config;
    EGLint count = 0;
    EGL_STEP(eglBindAPI, api->bind_api(EGL_OPENGL_ES_API));
    EGL_STEP(eglChooseConfig, api->choose_config(target->display, config_attributes,
                                                &config, 1, &count));
    if (count < 1) {
        field("failed", "no_matching_pbuffer_config");
        goto cleanup;
    }
    EGL_STEP(eglCreatePbufferSurface,
             (target->surface = api->create_surface(target->display, config, surface_attributes))
             != EGL_NO_SURFACE);
    EGL_STEP(eglCreateContext,
             (target->context = api->create_context(target->display, config, EGL_NO_CONTEXT,
                                                   es_minor ? minor_attributes : context_attributes))
             != EGL_NO_CONTEXT);
    return 0;

cleanup:
    return 1;
}

static void failure_location(const struct target *target, int index)
{
    field("failed_backend", target->backend);
    printf("failed_iteration=%d\n", index);
}

static void cleanup_status(const char *stage, EGLBoolean success, int *result,
                           const struct target *target, int index)
{
    egl_status(stage);
    if (!success) {
        field("cleanup_failed", stage);
        if (!*result) {
            field("failed", stage);
            if (target)
                failure_location(target, index);
        }
        *result = 1;
    }
}

enum mode { INIT_ONLY, CONTEXT, DUAL_BACKEND };

static int run_probe(void *egl, void *gles, const char *backend, enum mode mode,
                     int es_major, int es_minor)
{
    const GLubyte colors[][4] = {
        {255, 0, 255, 255}, {0, 255, 255, 255}, {255, 0, 0, 255},
        {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}
    };
    int result = 1;
    int debug_enabled = 0;
    int dual = mode == DUAL_BACKEND;
    int index = 0;
    struct target targets[2] = {
        {.backend = dual ? "opengl" : backend},
        {.backend = "vulkan"}
    };
    struct target *target = &targets[0];
    struct target *current = NULL;
    PFNEGLDEBUGMESSAGECONTROLKHRPROC debug_control = NULL;
    PFNEGLTERMINATEPROC terminate = NULL;
    struct context_api api = {0};

    if (dual) {
        field("active_backend", target->backend);
        printf("iteration=%d\n", index);
    }
    field("stage", "load_egl_exports");
    LOAD(egl, PFNEGLGETERRORPROC, get_error, eglGetError)
    egl_error = get_error;
    LOAD(egl, PFNEGLGETPROCADDRESSPROC, get_proc, eglGetProcAddress)
    LOAD(egl, PFNEGLQUERYSTRINGPROC, query_string, eglQueryString)
    LOAD(egl, PFNEGLINITIALIZEPROC, initialize, eglInitialize)
    LOAD(egl, PFNEGLTERMINATEPROC, terminate_export, eglTerminate)
    terminate = terminate_export;

    field("stage", "query_client_extensions");
    const char *extensions = query_string(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    egl_status("query_client_extensions");
    if (has_extension(extensions, "EGL_KHR_debug")) {
        debug_control = (PFNEGLDEBUGMESSAGECONTROLKHRPROC)get_proc("eglDebugMessageControlKHR");
        if (debug_control) {
            const EGLAttrib levels[] = {
                EGL_DEBUG_MSG_CRITICAL_KHR, EGL_TRUE, EGL_DEBUG_MSG_ERROR_KHR, EGL_TRUE,
                EGL_DEBUG_MSG_WARN_KHR, EGL_TRUE, EGL_DEBUG_MSG_INFO_KHR, EGL_TRUE,
                EGL_NONE
            };
            field("stage", "enable_debug");
            EGLint status = debug_control(debug_message, levels);
            printf("debug_control_status=0x%04X\n", (unsigned int)status);
            egl_status("enable_debug");
            debug_enabled = status == EGL_SUCCESS;
        } else {
            field("debug", "missing_entrypoint");
        }
    } else {
        field("debug", "unavailable");
    }

    field("stage", "get_platform_display_entrypoint");
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)get_proc("eglGetPlatformDisplayEXT");
    egl_status("get_platform_display_entrypoint");
    if (!get_display) {
        field("missing_entrypoint", "eglGetPlatformDisplayEXT");
        field("failed", "get_platform_display_entrypoint");
        goto cleanup;
    }
    if (open_display(target, EGL_NO_DISPLAY, extensions, get_display, initialize, query_string))
        goto cleanup;
    if (mode == INIT_ONLY) {
        field("renderer_reported_backend", "unverified");
        result = 0;
        goto cleanup;
    }

    field("stage", "load_context_exports");
    LOAD(egl, PFNEGLBINDAPIPROC, bind_api, eglBindAPI)
    LOAD(egl, PFNEGLCHOOSECONFIGPROC, choose_config, eglChooseConfig)
    LOAD(egl, PFNEGLCREATEPBUFFERSURFACEPROC, create_surface, eglCreatePbufferSurface)
    LOAD(egl, PFNEGLCREATECONTEXTPROC, create_context, eglCreateContext)
    LOAD(egl, PFNEGLDESTROYSURFACEPROC, destroy_surface_export, eglDestroySurface)
    LOAD(egl, PFNEGLDESTROYCONTEXTPROC, destroy_context_export, eglDestroyContext)
    LOAD(egl, PFNEGLMAKECURRENTPROC, make_current_export, eglMakeCurrent)
    api = (struct context_api){
        bind_api, choose_config, create_surface, create_context,
        destroy_surface_export, destroy_context_export, make_current_export
    };

    for (index = 0; index < (dual ? 6 : 1); ++index) {
        target = &targets[index % 2];
        if (index > 0) {
            field("active_backend", target->backend);
            printf("iteration=%d\n", index);
        }
        // Keep A current while initializing and creating B.
        if (index == 1 &&
            open_display(target, targets[0].display, extensions, get_display,
                         initialize, query_string))
            goto cleanup;
        if (index < 2 && create_pbuffer(target, &api, es_major, es_minor))
            goto cleanup;
        EGL_STEP(eglMakeCurrent, api.make_current(target->display, target->surface,
                                                target->surface, target->context));
        current = target;
        int readback = probe_context(gles, target->backend, colors[index]);
        if (readback) {
            if (dual && readback == 2)
                field("failed", "backend_unverified");
            else
                result = readback;
            goto cleanup;
        }
    }
    result = 0;

cleanup:
    if (dual && result)
        failure_location(target, index);
    if (current) {
        if (dual)
            field("cleanup_backend", current->backend);
        field("stage", "unbind");
        cleanup_status("unbind",
                       api.make_current(current->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                                        EGL_NO_CONTEXT),
                       &result, dual ? current : NULL, 5);
    }
    for (int i = dual; i >= 0; --i) {
        target = &targets[i];
        if (!target->initialized)
            continue;
        const struct target *location = dual ? target : NULL;
        int last_iteration = 4 + i;
        if (dual)
            field("cleanup_backend", target->backend);
        if (target->context != EGL_NO_CONTEXT) {
            field("stage", "eglDestroyContext");
            cleanup_status("eglDestroyContext",
                           api.destroy_context(target->display, target->context),
                           &result, location, last_iteration);
        }
        if (target->surface != EGL_NO_SURFACE) {
            field("stage", "eglDestroySurface");
            cleanup_status("eglDestroySurface",
                           api.destroy_surface(target->display, target->surface),
                           &result, location, last_iteration);
        }
        field("stage", "eglTerminate");
        cleanup_status("eglTerminate", terminate(target->display),
                       &result, location, last_iteration);
    }
    if (debug_enabled) {
        field("stage", "disable_debug");
        EGLint status = debug_control(NULL, NULL);
        printf("debug_disable_status=0x%04X\n", (unsigned int)status);
        egl_status("disable_debug");
    }
    return result;
}

int main(int argc, char **argv)
{
    const char *egl_path = NULL;
    const char *gles_path = NULL;
    const char *backend = "vulkan";
    enum mode mode = INIT_ONLY;
    const char *es = NULL;
    int mode_set = 0;
    int backend_set = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 1; i < argc; ++i) {
        const char *argument = argv[i];
        if (!strcmp(argument, "--egl") && !egl_path && i + 1 < argc) {
            egl_path = argv[++i];
        } else if (!strcmp(argument, "--gles") && !gles_path && i + 1 < argc) {
            gles_path = argv[++i];
        } else if (!strcmp(argument, "--backend") && !backend_set && i + 1 < argc) {
            backend = argv[++i];
            backend_set = 1;
        } else if (!strcmp(argument, "--es") && !es && i + 1 < argc) {
            es = argv[++i];
        } else if ((!strcmp(argument, "--context") || !strcmp(argument, "--init-only") ||
                    !strcmp(argument, "--dual-backend")) && !mode_set) {
            mode = !strcmp(argument, "--dual-backend") ? DUAL_BACKEND :
                   !strcmp(argument, "--context") ? CONTEXT : INIT_ONLY;
            mode_set = 1;
        } else {
            goto usage;
        }
    }
    if (!egl_path || !gles_path || (strcmp(backend, "vulkan") && strcmp(backend, "opengl")))
        goto usage;

    if ((mode == DUAL_BACKEND && backend_set) ||
        (es && (mode == INIT_ONLY || (strcmp(es, "2") && strcmp(es, "3") && strcmp(es, "3.1")))))
        goto usage;

    int es_major = es ? es[0] - '0' : 2;
    int es_minor = es && !strcmp(es, "3.1");
    field("requested_backend", mode == DUAL_BACKEND ? "opengl,vulkan" : backend);
    field("mode", mode == DUAL_BACKEND ? "dual-backend" :
                  mode == CONTEXT ? "context" : "init-only");
    if (mode != INIT_ONLY)
        field("requested_es", es ? es : "2");
    field("stage", "dlopen_gles");
    void *gles = load_library("gles_path", gles_path);
    void *egl = NULL;
    int result = 1;
    if (gles) {
        field("stage", "dlopen_egl");
        egl = load_library("egl_path", egl_path);
    }
    if (egl)
        result = run_probe(egl, gles, backend, mode, es_major, es_minor);
    field("stage", "unload_libraries");
    if (egl && dlclose(egl) != 0) {
        field("dlclose_error", dlerror());
        result = 1;
    }
    if (gles && dlclose(gles) != 0) {
        field("dlclose_error", dlerror());
        result = 1;
    }
    field("result", result == 0 ? (mode == DUAL_BACKEND ? "dual_backend_ok" :
                                   mode == CONTEXT ? "context_ok" : "initialized") :
                    result == 2 ? "backend_unverified" : "failed");
    return result;

usage:
    fputs("usage: angle-probe --egl FILE --gles FILE [--backend vulkan|opengl] "
          "[--init-only|--context [--es 2|3|3.1]]\n"
          "       angle-probe --egl FILE --gles FILE --dual-backend [--es 2|3|3.1]\n",
          stderr);
    return 64;
}
