// SPDX-License-Identifier: MIT
// Read-only host X server contract test of ANGLE's Vulkan/XCB visual lookup.
// This tests the wire-format lookup, not a compiled patched ANGLE library.
#include <EGL/egl.h>
#include <xcb/xcb.h>
#include <cstdio>
#include <cstdlib>

static EGLint GetXcbVisualType(xcb_screen_t *screen, xcb_visualid_t requestedVisual)
{
    for (xcb_depth_iterator_t depth_iter = xcb_screen_allowed_depths_iterator(screen);
         depth_iter.rem; xcb_depth_next(&depth_iter))
    {
        for (xcb_visualtype_iterator_t visual_iter = xcb_depth_visuals_iterator(depth_iter.data);
             visual_iter.rem; xcb_visualtype_next(&visual_iter))
        {
            if (requestedVisual == visual_iter.data->visual_id)
            {
                return visual_iter.data->_class;
            }
        }
    }
    return EGL_NONE;
}

// Model the patch's visual-selection contract with the X server's real
// visual table. This is not a substitute for compiling patched ANGLE.
static EGLint SelectVisual(xcb_screen_t *screen, bool hintPresent, EGLint hintValue,
                          xcb_visualid_t *selected)
{
    if (hintPresent && hintValue <= 0)
        return EGL_NONE;
    *selected = hintPresent ? static_cast<xcb_visualid_t>(hintValue) : screen->root_visual;
    return GetXcbVisualType(screen, *selected);
}

int main()
{
    int screen_id = 0;
    xcb_connection_t *connection = xcb_connect(nullptr, &screen_id);
    if (!connection || xcb_connection_has_error(connection))
    {
        puts("SKIP no accessible X11 display");
        if (connection)
            xcb_disconnect(connection);
        return 77;
    }

    xcb_screen_iterator_t iter = xcb_setup_roots_iterator(xcb_get_setup(connection));
    while (screen_id-- > 0 && iter.rem)
        xcb_screen_next(&iter);
    if (!iter.rem)
    {
        fputs("FAIL invalid X11 screen index\n", stderr);
        xcb_disconnect(connection);
        return 1;
    }
    xcb_screen_t *screen = iter.data;
    EGLint rootType = GetXcbVisualType(screen, screen->root_visual);
    if (rootType == EGL_NONE)
    {
        fputs("FAIL root visual not found\n", stderr);
        xcb_disconnect(connection);
        return 1;
    }
    // The explicit visual hint must select the requested ARGB32 visual if
    // present. Verify it is never silently rewritten back to root_visual.
    xcb_visualid_t argbVisual = 0;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen);
         d.rem; xcb_depth_next(&d))
    {
        if (d.data->depth != 32)
            continue;
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data);
             v.rem; xcb_visualtype_next(&v))
        {
            if (v.data->red_mask == 0xff0000 &&
                v.data->green_mask == 0x00ff00 &&
                v.data->blue_mask == 0x0000ff)
            {
                argbVisual = v.data->visual_id;
                break;
            }
        }
        if (argbVisual)
            break;
    }
    if (argbVisual && GetXcbVisualType(screen, argbVisual) == EGL_NONE)
    {
        fputs("FAIL ARGB32 visual missing from lookup\n", stderr);
        xcb_disconnect(connection);
        return 1;
    }
    // Absent hint always selects the root visual. Any explicit invalid
    // value, including the negative IDs accepted by ANGLE's platform
    // attribute validation, must disable window-config support.
    xcb_visualid_t selected = XCB_NONE;
    const bool fallbackOK =
        SelectVisual(screen, false, -1, &selected) == rootType &&
        selected == screen->root_visual;
    const bool validARGB =
        !argbVisual ||
        (SelectVisual(screen, true, static_cast<EGLint>(argbVisual), &selected) != EGL_NONE &&
         selected == argbVisual);
    const bool invalidHintsRejected =
        SelectVisual(screen, true, -2, &selected) == EGL_NONE &&
        SelectVisual(screen, true, -1, &selected) == EGL_NONE &&
        SelectVisual(screen, true, 0, &selected) == EGL_NONE &&
        GetXcbVisualType(screen, XCB_NONE) == EGL_NONE;
    if (!fallbackOK || !validARGB || !invalidHintsRejected)
    {
        fputs("FAIL visual hint absence/presence/invalid contract\n", stderr);
        xcb_disconnect(connection);
        return 1;
    }
    printf("PASS root_visual=0x%x type=%d argb32_visual=0x%x type=%d invalid=EGL_NONE\n",
           screen->root_visual, rootType, argbVisual,
           argbVisual ? GetXcbVisualType(screen, argbVisual) : EGL_NONE);
    xcb_disconnect(connection);
    return 0;
}
