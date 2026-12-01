/*
 * PitchLab - Linux/X11 GLX context-retention wrapper for DPF/Pugl.
 *
 * Pugl's x11_gl.c calls glXMakeCurrent(dpy, None, NULL) after every single
 * frame. Under VirtualGL 3.1.5 EGL (-d egl, VirtualGL#272) + NVIDIA 620.x,
 * detaching invokes eglReleaseThread(), tearing down and cold-reopening
 * /dev/nvidia* on every frame (~40 ms kernel stime/frame).
 *
 * Keeping the thread-local GLX context bound across frames is valid per GLX
 * 1.4: other contexts on the same UI thread atomically switch via their own
 * glXMakeCurrent(), and we still detach cleanly once inside glXDestroyContext.
 *
 * Symbols are hidden so the wrapper stays strictly private to PitchLab's own
 * plugin/standalone binaries and never leaks into the host process.
 */
#if defined(__linux__)

#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stddef.h>
#include <stdlib.h>

extern Bool __real_glXMakeCurrent(Display* dpy, GLXDrawable drawable,
                                  GLXContext ctx);
extern void __real_glXDestroyContext(Display* dpy, GLXContext ctx);

static int pl_dpf_glx_wrap_disabled(void)
{
    static int disabled = -1;
    if (disabled < 0)
    {
        const char* env = getenv("PL_DPF_DISABLE_GLX_WRAP");
        disabled = (env != NULL && env[0] == '1') ? 1 : 0;
    }
    return disabled;
}

__attribute__((visibility("hidden")))
Bool __wrap_glXMakeCurrent(Display* dpy, GLXDrawable drawable, GLXContext ctx)
{
    if (pl_dpf_glx_wrap_disabled())
        return __real_glXMakeCurrent(dpy, drawable, ctx);

    /* Skip per-frame detach (puglX11GlLeave); teardown detaches in Destroy. */
    if (drawable == None && ctx == NULL)
        return True;

    /* Skip redundant re-bind only when display, drawable AND context match.
     * Multi-UI-safe: if another plugin bound a different context on the UI
     * thread in between, glXGetCurrentContext() != ctx triggers a real bind. */
    if (glXGetCurrentContext() == ctx
        && glXGetCurrentDrawable() == drawable
        && glXGetCurrentDisplay() == dpy)
        return True;

    return __real_glXMakeCurrent(dpy, drawable, ctx);
}

__attribute__((visibility("hidden")))
void __wrap_glXDestroyContext(Display* dpy, GLXContext ctx)
{
    if (!pl_dpf_glx_wrap_disabled()
        && ctx != NULL
        && glXGetCurrentContext() == ctx)
    {
        (void)__real_glXMakeCurrent(dpy, None, NULL);
    }
    __real_glXDestroyContext(dpy, ctx);
}

#endif /* __linux__ */
