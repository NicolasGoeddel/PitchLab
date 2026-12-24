/*
 * PitchLab - WP-120 T3 (Stage 1): opt-in X11/GLX resize diagnostic probe.
 *
 * Portable interface. The X11 implementation lives exclusively in
 * DpfX11ResizeHelper.cpp under #if defined(__linux__); no X11 header is ever
 * pulled into this header or into any ImGui/DPF translation unit.
 *
 * When PL_DPF_RESIZE_LOG is unset or empty the helper performs zero X11 calls
 * and zero file I/O (all methods return immediately).
 */
#ifndef PL_DPF_X11_RESIZE_HELPER_HPP_INCLUDED
#define PL_DPF_X11_RESIZE_HELPER_HPP_INCLUDED

#include <cstdint>

struct X11WinGeom
{
    bool valid;
    int childW;
    int childH;
    int parentW;
    int parentH;
};

class DpfX11ResizeHelper
{
  public:
    DpfX11ResizeHelper();
    ~DpfX11ResizeHelper();

    DpfX11ResizeHelper(const DpfX11ResizeHelper&) = delete;
    DpfX11ResizeHelper& operator=(const DpfX11ResizeHelper&) = delete;

    bool enabled() const noexcept { return impl_ != nullptr; }

    void logEvent(const char* tag, uintptr_t nativeWin, int dpfW, int dpfH, int vpW, int vpH);

  private:
    struct Impl;
    Impl* impl_ = nullptr;
};

#endif /* PL_DPF_X11_RESIZE_HELPER_HPP_INCLUDED */
