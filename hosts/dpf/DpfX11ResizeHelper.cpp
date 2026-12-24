/*
 * PitchLab - WP-120 T3 (Stage 2): live embedded X11 child-to-parent resize sync.
 *
 * Linux-only implementation; all X11 includes and calls are guarded by
 * #if defined(__linux__). On other platforms syncEmbeddedChildToParent() is an
 * empty no-op stub so Windows/macOS builds stay clean.
 */
#include "DpfX11ResizeHelper.hpp"

#include <chrono>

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

/* Fast host idle loops must never flood X11; one observation per ~16 ms. */
constexpr int64_t kPollIntervalNs = 16'000'000LL;

#if defined(__linux__)
int ignoreX11Error(Display*, XErrorEvent*)
{
    return 0;
}

/* A destroyed window (e.g. host closing the editor) must never abort the
 * process: swallow X errors for the round trips and restore the previous
 * handler on every exit path. */
struct ScopedX11ErrorHandler
{
    XErrorHandler prev;

    ScopedX11ErrorHandler() : prev(XSetErrorHandler(ignoreX11Error)) {}

    ~ScopedX11ErrorHandler() { XSetErrorHandler(prev); }

    ScopedX11ErrorHandler(const ScopedX11ErrorHandler&) = delete;
    ScopedX11ErrorHandler& operator=(const ScopedX11ErrorHandler&) = delete;
};
#endif

} // namespace

struct DpfX11ResizeHelper::Impl
{
    DpfX11ResizePolicy policy;
    bool hasLastPoll = false;
    int64_t lastPollNs = 0;

#if defined(__linux__)
    Display* dpy = nullptr;
    bool displayTried = false;

    ~Impl()
    {
        if (dpy != nullptr) XCloseDisplay(dpy);
        dpy = nullptr;
    }
#endif
};

DpfX11ResizeHelper::DpfX11ResizeHelper()
{
    impl_ = new Impl();
}

DpfX11ResizeHelper::~DpfX11ResizeHelper()
{
    delete impl_;
    impl_ = nullptr;
}

bool DpfX11ResizeHelper::syncEmbeddedChildToParent(uintptr_t nativeWin, bool restorePending)
{
    if (impl_ == nullptr || nativeWin == 0u) return false;

    const int64_t nowNs = steadyNs();
    if (impl_->hasLastPoll && nowNs - impl_->lastPollNs < kPollIntervalNs) return false;
    impl_->hasLastPoll = true;
    impl_->lastPollNs = nowNs;

#if defined(__linux__)
    if (!impl_->displayTried) {
        impl_->displayTried = true;
        impl_->dpy = XOpenDisplay(nullptr);
    }
    Display* const dpy = impl_->dpy;
    if (dpy == nullptr) return false;

    X11WinGeom g{};
    {
        ScopedX11ErrorHandler guard;

        const Window win = static_cast<Window>(nativeWin);
        Window root = 0;
        int x = 0;
        int y = 0;
        unsigned int w = 0;
        unsigned int h = 0;
        unsigned int border = 0;
        unsigned int depth = 0;
        if (XGetGeometry(dpy, win, &root, &x, &y, &w, &h, &border, &depth) == 0) return false;

        g.childX = x;
        g.childY = y;
        g.childW = static_cast<int>(w);
        g.childH = static_cast<int>(h);

        Window rootRet = 0;
        Window parent = 0;
        Window* children = nullptr;
        unsigned int nchildren = 0;
        if (XQueryTree(dpy, win, &rootRet, &parent, &children, &nchildren) == 0) return false;
        if (children != nullptr) XFree(children);

        g.parentIsRoot = (parent == 0 || parent == rootRet);
        if (!g.parentIsRoot) {
            Window pRoot = 0;
            int px = 0;
            int py = 0;
            unsigned int pw = 0;
            unsigned int ph = 0;
            unsigned int pBorder = 0;
            unsigned int pDepth = 0;
            if (XGetGeometry(dpy, parent, &pRoot, &px, &py, &pw, &ph, &pBorder, &pDepth) == 0)
                return false;
            g.parentW = static_cast<int>(pw);
            g.parentH = static_cast<int>(ph);
            g.valid = true;
        }
    }

    const X11ResizeDecision dec = impl_->policy.evaluate(g, restorePending);
    if (!dec.shouldResize) return false;

    {
        ScopedX11ErrorHandler guard;
        XResizeWindow(dpy, static_cast<Window>(nativeWin), static_cast<unsigned int>(dec.targetW),
                      static_cast<unsigned int>(dec.targetH));
        XFlush(dpy);
    }
    return true;
#else
    (void)restorePending;
    return false;
#endif
}
