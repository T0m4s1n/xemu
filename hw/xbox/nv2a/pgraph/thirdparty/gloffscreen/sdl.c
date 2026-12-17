/*
 *  Offscreen OpenGL abstraction layer -- SDL based
 *
 *  Copyright (c) 2018-2024 Matt Borgerson
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

#include "gloffscreen.h"

#include <SDL3/SDL.h>

/*
 * Surfaceless offscreen contexts (Linux, opt-in with XEMU_GL_SURFACELESS=1).
 *
 * By default every offscreen context gets its own hidden SDL window. When GL
 * is layered on Vulkan (Mesa Zink), each of those windows becomes a Vulkan
 * swapchain, and Vulkan layers that wrap every swapchain of the process (for
 * example lsfg-vk frame generation) end up wrapping swapchains that are never
 * presented, which crashes. With SDL on EGL (SDL_VIDEO_FORCE_EGL=1) and
 * EGL_KHR_surfaceless_context, the offscreen contexts are instead created with
 * eglCreateContext and made current without any surface, so the visible window
 * is the only swapchain. If anything is unavailable, the hidden-window path is
 * used as before.
 */
#if defined(__linux__)
#include <epoxy/egl.h>
#define GLO_HAVE_EGL 1
#endif

struct _GloContext {
    SDL_Window    *window;
    SDL_GLContext gl_context;
#ifdef GLO_HAVE_EGL
    EGLDisplay    egl_display;
    EGLContext    egl_context;
#endif
};

#ifdef GLO_HAVE_EGL
static EGLDisplay glo_egl_display = EGL_NO_DISPLAY;

static bool glo_surfaceless_requested(void)
{
    const char *v = getenv("XEMU_GL_SURFACELESS");
    return v && *v && strcmp(v, "0") != 0;
}

static bool glo_try_create_surfaceless(GloContext *context)
{
    EGLDisplay dpy = (EGLDisplay)SDL_EGL_GetCurrentDisplay();
    if (!dpy || dpy == EGL_NO_DISPLAY) {
        return false; /* SDL is not using EGL (e.g. GLX) */
    }
    if (!epoxy_has_egl_extension(dpy, "EGL_KHR_surfaceless_context")) {
        return false;
    }
    EGLContext share = eglGetCurrentContext();
    if (share == EGL_NO_CONTEXT) {
        return false;
    }
    EGLConfig config = (EGLConfig)SDL_EGL_GetCurrentConfig();
    if (!config) {
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        return false;
    }
    const EGLint attribs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4,
        EGL_CONTEXT_MINOR_VERSION, 0,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE,
    };
    EGLContext ctx = eglCreateContext(dpy, config, share, attribs);
    if (ctx == EGL_NO_CONTEXT) {
        return false;
    }
    context->window = NULL;
    context->gl_context = NULL;
    context->egl_display = dpy;
    context->egl_context = ctx;
    glo_egl_display = dpy;
    return true;
}
#endif

/* Create an OpenGL context */
GloContext *glo_context_create(void)
{
    GloContext *context = (GloContext *)calloc(1, sizeof(GloContext));
    assert(context != NULL);

#ifdef GLO_HAVE_EGL
    if (glo_surfaceless_requested()) {
        if (glo_try_create_surfaceless(context)) {
            static bool logged;
            if (!logged) {
                fprintf(stderr, "gloffscreen: using surfaceless EGL contexts\n");
                logged = true;
            }
            glo_set_current(context);
            return context;
        }
        fprintf(stderr, "gloffscreen: surfaceless EGL unavailable, "
                        "falling back to hidden windows\n");
    }
#endif

    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    // Initialize rendering context
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(
        SDL_GL_CONTEXT_PROFILE_MASK,
        SDL_GL_CONTEXT_PROFILE_CORE);

    // Create main window
    context->window = SDL_CreateWindow(
        "SDL Offscreen Window",
        640, 480,
        SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (context->window == NULL) {
        fprintf(stderr, "%s: Failed to create window\n", __func__);
        SDL_Quit();
        exit(1);
    }

    context->gl_context = SDL_GL_CreateContext(context->window);
    if (context->gl_context == NULL) {
        fprintf(stderr, "%s: Failed to create GL context\n", __func__);
        SDL_DestroyWindow(context->window);
        SDL_Quit();
        exit(1);
    }

    glo_set_current(context);

    return context;
}

/* Set current context */
void glo_set_current(GloContext *context)
{
#ifdef GLO_HAVE_EGL
    if (context && context->egl_context) {
        /* Drop SDL's notion of the current context first, so a later
         * SDL_GL_MakeCurrent() on this thread is never skipped as redundant. */
        SDL_GL_MakeCurrent(NULL, NULL);
        eglMakeCurrent(context->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       context->egl_context);
        return;
    }
#endif
    if (context == NULL) {
        SDL_GL_MakeCurrent(NULL, NULL);
#ifdef GLO_HAVE_EGL
        if (glo_egl_display != EGL_NO_DISPLAY &&
            eglGetCurrentContext() != EGL_NO_CONTEXT) {
            eglMakeCurrent(glo_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                           EGL_NO_CONTEXT);
        }
#endif
    } else {
        SDL_GL_MakeCurrent(context->window, context->gl_context);
    }
}

/* Destroy a previously created OpenGL context */
void glo_context_destroy(GloContext *context)
{
    if (!context) return;
    glo_set_current(NULL);
#ifdef GLO_HAVE_EGL
    if (context->egl_context) {
        eglDestroyContext(context->egl_display, context->egl_context);
    }
#endif
    free(context);
}
