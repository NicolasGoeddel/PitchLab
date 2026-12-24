/*
 * PitchLab - WP-120: format-independent offline-bounce detector.
 *
 * DPF does not forward CLAP_EXT_RENDER or VST3 kOffline hints to plugins, so
 * faster-than-realtime host bounces are inferred from the sustained ratio of
 * audio time to wall-clock time over debounced windows. The helper is pure
 * C++17, allocation-free and lock-free (audio-thread owned) and takes an
 * injectable monotonic timestamp so unit tests stay deterministic.
 */
#ifndef PL_DPF_OFFLINE_DETECTOR_HPP_INCLUDED
#define PL_DPF_OFFLINE_DETECTOR_HPP_INCLUDED

#include <cstdint>

class DpfOfflineDetector
{
  public:
    static constexpr double kWindowAudioSec = 0.080; /* 80 ms audio/window */
    static constexpr int kMinWindowBlocks = 4; /* >= 4 callbacks/window */
    static constexpr double kEnterRatio = 2.0; /* audioSec/wallSec */
    static constexpr int kEnterWindows = 2; /* consecutive windows */
    static constexpr double kExitRatio = 1.5; /* hysteresis exit */
    static constexpr double kGapResetSec = 0.500; /* transport pause */
    static constexpr double kOfflineGapExitSec = 0.150; /* bounce ended */

    bool onBlock(uint32_t frames, double sampleRate, int64_t nowNs) noexcept
    {
        if (frames == 0u || !(sampleRate > 0.0)) return offline_;

        if (!hasPrev_) {
            prevNowNs_ = nowNs;
            prevAudioSec_ = static_cast<double>(frames) / sampleRate;
            hasPrev_ = true;
            return offline_;
        }

        const double dtWallSec =
            (nowNs > prevNowNs_) ? static_cast<double>(nowNs - prevNowNs_) * 1.0e-9 : 0.0;
        const double stepAudioSec = prevAudioSec_;
        prevNowNs_ = nowNs;
        prevAudioSec_ = static_cast<double>(frames) / sampleRate;

        if (dtWallSec > kGapResetSec || (offline_ && dtWallSec > kOfflineGapExitSec)) {
            windowAudioSec_ = 0.0;
            windowWallSec_ = 0.0;
            windowBlocks_ = 0;
            enterStreak_ = 0;
            offline_ = false;
            return false;
        }

        windowAudioSec_ += stepAudioSec;
        windowWallSec_ += dtWallSec;
        ++windowBlocks_;

        if (windowAudioSec_ >= kWindowAudioSec && windowBlocks_ >= kMinWindowBlocks) {
            const double denom = (windowWallSec_ > 1.0e-6) ? windowWallSec_ : 1.0e-6;
            const double ratio = windowAudioSec_ / denom;
            if (!offline_) {
                if (ratio >= kEnterRatio) {
                    if (++enterStreak_ >= kEnterWindows) offline_ = true;
                }
                else {
                    enterStreak_ = 0;
                }
            }
            else if (ratio < kExitRatio) {
                offline_ = false;
                enterStreak_ = 0;
            }
            windowAudioSec_ = 0.0;
            windowWallSec_ = 0.0;
            windowBlocks_ = 0;
        }
        return offline_;
    }

    bool offline() const noexcept { return offline_; }

    void reset() noexcept
    {
        hasPrev_ = false;
        offline_ = false;
        prevNowNs_ = 0;
        prevAudioSec_ = 0.0;
        windowAudioSec_ = 0.0;
        windowWallSec_ = 0.0;
        windowBlocks_ = 0;
        enterStreak_ = 0;
    }

  private:
    bool hasPrev_ = false;
    bool offline_ = false;
    int64_t prevNowNs_ = 0;
    double prevAudioSec_ = 0.0;
    double windowAudioSec_ = 0.0;
    double windowWallSec_ = 0.0;
    int windowBlocks_ = 0;
    int enterStreak_ = 0;
};

#endif /* PL_DPF_OFFLINE_DETECTOR_HPP_INCLUDED */
