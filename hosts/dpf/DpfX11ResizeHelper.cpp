/*
 * PitchLab - WP-120 T3 (Stage 1): opt-in X11/GLX resize diagnostic probe.
 *
 * Linux-only implementation; all X11 includes and calls are guarded by
 * #if defined(__linux__). On other platforms queryGeometry() is an empty
 * stub so Windows/macOS builds stay clean.
 */
#include "DpfX11ResizeHelper.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__linux__)
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#endif

namespace {

int64_t steadyNs() noexcept
{
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

#if defined(__linux__)
int ignoreX11Error(Display*, XErrorEvent*)
{
    return 0;
}
#endif

} // namespace

struct DpfX11ResizeHelper::Impl
{
    FILE* file = nullptr;
    int64_t startNs = 0;
    bool hasLast = false;
    int lastDpfW = 0;
    int lastDpfH = 0;
    int lastChildW = 0;
    int lastChildH = 0;
    int lastParentW = 0;
    int lastParentH = 0;
    int lastVpW = 0;
    int lastVpH = 0;
    int glxWrap = 0;

#if defined(__linux__)
    Display* dpy = nullptr;
#endif

    Impl()
    {
        startNs = steadyNs();
#if defined(__linux__)
        const char* const dis = std::getenv("PL_DPF_DISABLE_GLX_WRAP");
        glxWrap = (dis != nullptr && dis[0] == '1') ? 0 : 1;
        dpy = XOpenDisplay(nullptr);
#endif
    }

    ~Impl()
    {
#if defined(__linux__)
        if (dpy != nullptr) XCloseDisplay(dpy);
#endif
        if (file != nullptr) std::fclose(file);
        file = nullptr;
    }

    void queryGeometry(uintptr_t nativeWin, X11WinGeom& g) noexcept
    {
        g.valid = false;
        g.childW = 0;
        g.childH = 0;
        g.parentW = 0;
        g.parentH = 0;

#if defined(__linux__)
        if (dpy == nullptr || nativeWin == 0u) return;

        /* A destroyed window (e.g. host closing the editor) must never abort
         * the process: temporarily swallow X errors for the round trips. */
        XErrorHandler prevHandler = XSetErrorHandler(ignoreX11Error);

        const Window win = static_cast<Window>(nativeWin);
        Window root = 0;
        int x = 0;
        int y = 0;
        unsigned int w = 0;
        unsigned int h = 0;
        unsigned int border = 0;
        unsigned int depth = 0;
        if (XGetGeometry(dpy, win, &root, &x, &y, &w, &h, &border, &depth) != 0) {
            g.valid = true;
            g.childW = static_cast<int>(w);
            g.childH = static_cast<int>(h);

            Window rootRet = 0;
            Window parent = 0;
            Window* children = nullptr;
            unsigned int nchildren = 0;
            if (XQueryTree(dpy, win, &rootRet, &parent, &children, &nchildren) != 0) {
                if (children != nullptr) XFree(children);
                if (parent != 0) {
                    Window pRoot = 0;
                    int px = 0;
                    int py = 0;
                    unsigned int pw = 0;
                    unsigned int ph = 0;
                    unsigned int pBorder = 0;
                    unsigned int pDepth = 0;
                    if (XGetGeometry(dpy, parent, &pRoot, &px, &py, &pw, &ph, &pBorder, &pDepth) !=
                        0)
                    {
                        g.parentW = static_cast<int>(pw);
                        g.parentH = static_cast<int>(ph);
                    }
                }
            }
        }

        XSetErrorHandler(prevHandler);
#else
        (void)nativeWin;
#endif
    }
};

DpfX11ResizeHelper::DpfX11ResizeHelper()
{
    const char* const path = std::getenv("PL_DPF_RESIZE_LOG");
    if (path == nullptr || path[0] == '\0') return;

    Impl* const impl = new Impl();
    impl->file = std::fopen(path, "a");
    if (impl->file == nullptr) {
        delete impl;
        return;
    }
    impl_ = impl;
}

DpfX11ResizeHelper::~DpfX11ResizeHelper()
{
    delete impl_;
    impl_ = nullptr;
}

void DpfX11ResizeHelper::logEvent(const char* tag, uintptr_t nativeWin, int dpfW, int dpfH, int vpW,
                                  int vpH)
{
    if (impl_ == nullptr || tag == nullptr) return;

    X11WinGeom g{};
    impl_->queryGeometry(nativeWin, g);

    const bool isResize = (std::strcmp(tag, "onResize") == 0);
    const bool changed = !impl_->hasLast || impl_->lastDpfW != dpfW || impl_->lastDpfH != dpfH ||
                         impl_->lastChildW != g.childW || impl_->lastChildH != g.childH ||
                         impl_->lastParentW != g.parentW || impl_->lastParentH != g.parentH ||
                         impl_->lastVpW != vpW || impl_->lastVpH != vpH;
    if (!isResize && !changed) return;

    impl_->hasLast = true;
    impl_->lastDpfW = dpfW;
    impl_->lastDpfH = dpfH;
    impl_->lastChildW = g.childW;
    impl_->lastChildH = g.childH;
    impl_->lastParentW = g.parentW;
    impl_->lastParentH = g.parentH;
    impl_->lastVpW = vpW;
    impl_->lastVpH = vpH;

    const double tMs = static_cast<double>(steadyNs() - impl_->startNs) * 1.0e-6;
    std::fprintf(impl_->file,
                 "t_ms=%.1f ev=%s dpf=%dx%d x11_child=%dx%d "
                 "x11_parent=%dx%d gl_vp=%dx%d glx_wrap=%d\n",
                 tMs, tag, dpfW, dpfH, g.childW, g.childH, g.parentW, g.parentH, vpW, vpH,
                 impl_->glxWrap);
    std::fflush(impl_->file);
}
