/*
 * PitchLab - WP-120 T3 (Stage 2): live embedded X11 child-to-parent resize sync.
 *
 * Portable interface + pure policy. Zero X11 includes live here: the X11
 * implementation is isolated in DpfX11ResizeHelper.cpp under
 * #if defined(__linux__) and degrades to a no-op stub on Windows/macOS.
 */
#ifndef PL_DPF_X11_RESIZE_HELPER_HPP_INCLUDED
#define PL_DPF_X11_RESIZE_HELPER_HPP_INCLUDED

#include <cstdint>

struct X11WinGeom
{
    bool valid = false;
    bool parentIsRoot = false;
    int childX = 0;
    int childY = 0;
    int childW = 0;
    int childH = 0;
    int parentW = 0;
    int parentH = 0;
};

struct X11ResizeDecision
{
    bool shouldResize = false;
    int targetW = 0;
    int targetH = 0;
};

class DpfX11ResizePolicy
{
  public:
    static constexpr int kMinW = 760;
    static constexpr int kMaxW = 3840;
    static constexpr int kMinH = 640;
    static constexpr int kMaxH = 2160;

    void reset() noexcept
    {
        embeddedConfirmed_ = false;
        hasLastParent_ = false;
        lastParentW_ = 0;
        lastParentH_ = 0;
    }

    bool embeddedConfirmed() const noexcept { return embeddedConfirmed_; }

    /* Evaluates one X11 parent/child geometry observation.
     *
     * Safety guards:
     * 1. Rejects invalid geometry, root parents (tiling WMs / unreparented
     *    standalone), and non-zero child offsets (reparented WM titlebars).
     * 2. Confirms an embedded 1:1 host container only once child == parent
     *    at (0, 0) (guaranteed in Bitwig/embedded DAWs, never in Standalone).
     * 3. While restorePending is true (applyingHostState_ or startup
     *    pendingWindowRestoreTicks_ > 0), never emits a resize (still allows
     *    initial 1:1 confirmation so startup restore is never fought).
     * 4. Emits a resize ONLY when parent actually changed since the last
     *    accepted parent size AND the clamped target differs from child. */
    X11ResizeDecision evaluate(const X11WinGeom& g, bool restorePending) noexcept
    {
        X11ResizeDecision d{};
        if (!g.valid || g.parentIsRoot || g.childX != 0 || g.childY != 0 || g.childW <= 0 ||
            g.childH <= 0 || g.parentW <= 0 || g.parentH <= 0)
            return d;

        if (!embeddedConfirmed_) {
            if (g.childW == g.parentW && g.childH == g.parentH) {
                embeddedConfirmed_ = true;
                hasLastParent_ = true;
                lastParentW_ = g.parentW;
                lastParentH_ = g.parentH;
            }
            return d;
        }

        if (restorePending) return d;

        const bool parentChanged =
            !hasLastParent_ || g.parentW != lastParentW_ || g.parentH != lastParentH_;
        if (!parentChanged) return d;

        hasLastParent_ = true;
        lastParentW_ = g.parentW;
        lastParentH_ = g.parentH;

        const int tw = clampDim(g.parentW, kMinW, kMaxW);
        const int th = clampDim(g.parentH, kMinH, kMaxH);
        if (tw != g.childW || th != g.childH) {
            d.shouldResize = true;
            d.targetW = tw;
            d.targetH = th;
        }
        return d;
    }

  private:
    static int clampDim(int v, int lo, int hi) noexcept
    {
        return (v < lo) ? lo : ((v > hi) ? hi : v);
    }

    bool embeddedConfirmed_ = false;
    bool hasLastParent_ = false;
    int lastParentW_ = 0;
    int lastParentH_ = 0;
};

class DpfX11ResizeHelper
{
  public:
    DpfX11ResizeHelper();
    ~DpfX11ResizeHelper();

    DpfX11ResizeHelper(const DpfX11ResizeHelper&) = delete;
    DpfX11ResizeHelper& operator=(const DpfX11ResizeHelper&) = delete;

    /* Syncs the embedded X11 child window to its host parent window, throttled
     * to one query per ~16 ms. Returns true when the child window was resized
     * (caller repaints). Empty no-op stub (always false) on non-Linux. */
    bool syncEmbeddedChildToParent(uintptr_t nativeWin, bool restorePending);

  private:
    struct Impl;
    Impl* impl_ = nullptr;
};

#endif /* PL_DPF_X11_RESIZE_HELPER_HPP_INCLUDED */
