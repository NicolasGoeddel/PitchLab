/*
 * PitchLab - DPF telemetry bridge (Package I, Step 1).
 *
 * The audio thread publishes cheap, lock-free telemetry (peak meter plus a
 * single-producer/single-consumer analyzer ring) that the DPF UI reads
 * directly through DISTRHO_PLUGIN_WANT_DIRECT_ACCESS. The authoritative live
 * state (f0, note, cents, voices, reference, Freeze telemetry including the
 * 128-bin waveform snapshot guarded by the monotonic waveSeq counter) is read
 * via pl_instance_get_ui(), which is already atomic on the C side - this
 * bridge does not duplicate it.
 *
 * All publishing is allocation-free and lock-free so it is safe from run().
 */
#ifndef PL_DPF_TELEMETRY_BRIDGE_HPP_INCLUDED
#define PL_DPF_TELEMETRY_BRIDGE_HPP_INCLUDED

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

#include "pl_instance.h"

/* TSan modelliert Synchronisation ueber atomare Variablen; eigenstaendige
 * Fences loesen sonst -Wtsan aus. Echte Weak-Memory-Builds behalten sie. */
#if defined(__SANITIZE_THREAD__)
#  define PL_DPF_TSAN_BUILD 1
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define PL_DPF_TSAN_BUILD 1
#  endif
#endif
#ifndef PL_DPF_TSAN_BUILD
#  define PL_DPF_TSAN_BUILD 0
#endif

class DpfTelemetryBridge
{
public:
    static constexpr uint32_t kRingCapacity = 1u << 16;  /* 65536 samples */

    /* WP-120: shared monotonic clock for plugin, UI and tests. */
    static int64_t steadyNowNs() noexcept
    {
        using namespace std::chrono;
        return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    }

    /* WP-120: offline-bounce status with a UI-side stale timeout so the
     * overlay clears automatically when the host stops calling run(). */
    static constexpr int64_t kOfflineStaleTimeoutNs = 350000000LL; /* 350 ms */

    void publishOfflineBounce(bool active, int64_t nowNs) noexcept
    {
        if (active) offlineLastBlockNs.store(nowNs, std::memory_order_relaxed);
        offlineBounce.store(active, std::memory_order_release);
    }

    bool isOfflineBounce(int64_t nowNs = steadyNowNs()) const noexcept
    {
        if (!offlineBounce.load(std::memory_order_acquire)) return false;
        const int64_t lastNs = offlineLastBlockNs.load(std::memory_order_relaxed);
        const int64_t ageNs = nowNs - lastNs;
        return (ageNs >= 0 && ageNs <= kOfflineStaleTimeoutNs);
    }

    /* UI -> Audio preview keyboard (clickable piano). Single-producer /
     * single-consumer, allocation-free. */
    static constexpr uint32_t kPreviewCapacity = 64;
    struct PreviewEvent
    {
        int16_t note;
        uint8_t on;
    };

    DpfTelemetryBridge() noexcept
    {
        for (uint32_t i = 0; i < kRingCapacity; ++i)
        {
            ringIn[i].store(0.0f, std::memory_order_relaxed);
            ringOut[i].store(0.0f, std::memory_order_relaxed);
        }
    }

    void bind(PL_Instance* inst) noexcept { instPtr.store(inst, std::memory_order_release); }
    PL_Instance* instance() const noexcept { return instPtr.load(std::memory_order_acquire); }

    void setUiVisible(bool visible) noexcept { uiVisible.store(visible, std::memory_order_relaxed); }
    bool isUiVisible() const noexcept { return uiVisible.load(std::memory_order_relaxed); }

    /* Audio thread: publish peak levels for the current host block. The
     * stereo overloads keep the old mono callers working (L == R). */
    void publishLevels(float peakIn, float peakOutL, float peakOutR) noexcept
    {
        peakInDb.store(peakIn, std::memory_order_relaxed);
        peakOutLDb.store(peakOutL, std::memory_order_relaxed);
        peakOutRDb.store(peakOutR, std::memory_order_relaxed);
    }
    void publishLevels(float peakIn, float peakOut) noexcept
    {
        publishLevels(peakIn, peakOut, peakOut);
    }

    float getPeakIn() const noexcept { return peakInDb.load(std::memory_order_relaxed); }
    float getPeakOutL() const noexcept { return peakOutLDb.load(std::memory_order_relaxed); }
    float getPeakOutR() const noexcept { return peakOutRDb.load(std::memory_order_relaxed); }
    float getPeakOut() const noexcept
    {
        const float l = peakOutLDb.load(std::memory_order_relaxed);
        const float r = peakOutRDb.load(std::memory_order_relaxed);
        return (r > l) ? r : l;
    }

    /* Audio thread: publish the measured DSP load (percent of the host block
     * budget). A single relaxed atomic store, allocation- and lock-free. */
    void publishDspLoad(float pct) noexcept
    {
        dspLoadPct.store(pct, std::memory_order_relaxed);
    }
    float getDspLoad() const noexcept
    {
        return dspLoadPct.load(std::memory_order_relaxed);
    }

    /* Audio thread: append mono samples to the analyzer ring (only when the
     * UI is visible). Split into input/output so an in-place host buffer
     * (inputs[0] == outputs[0]) cannot overwrite the input after processing:
     * pushAnalysisIn runs before process(), pushAnalysisOut after it and is
     * the single point that publishes the new write cursor. */
    void pushAnalysisIn(const float* in, uint32_t n) noexcept
    {
        if (!isUiVisible() || n == 0)
            return;
        const uint64_t w = writePos.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < n; ++i)
            ringIn[(w + i) & (kRingCapacity - 1u)].store(
                (in != nullptr) ? in[i] : 0.0f, std::memory_order_relaxed);
    }

    void pushAnalysisOut(const float* out, uint32_t n) noexcept
    {
        if (!isUiVisible() || n == 0)
            return;
        const uint64_t w = writePos.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < n; ++i)
            ringOut[(w + i) & (kRingCapacity - 1u)].store(
                (out != nullptr) ? out[i] : 0.0f, std::memory_order_relaxed);
        writePos.store(w + n, std::memory_order_release);
    }

    /* Backwards-compatible wrapper used by existing callers/tests. */
    void pushAnalysis(const float* in, const float* out, uint32_t n) noexcept
    {
        pushAnalysisIn(in, n);
        pushAnalysisOut(out, n);
    }

    /* UI thread: current ring write cursor. Used as a dirty flag by the
     * visualization so it can skip FFT work when no new audio arrived. */
    uint64_t writePosition() const noexcept
    {
        return writePos.load(std::memory_order_acquire);
    }

    /* UI thread: copy the most recent n samples ending `margin` samples
     * behind the write cursor. `margin` must exceed one host block.
     * A writer-overrun check (cursor again after the copy) retries up to 4
     * times so a torn window is never returned. */
    uint32_t copyRecent(float* dstIn, float* dstOut, uint32_t n,
                        uint32_t margin) const noexcept
    {
        if (n > kRingCapacity || (uint64_t)margin + n > kRingCapacity)
            return 0;
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            const uint64_t w1 = writePos.load(std::memory_order_acquire);
            if (w1 < (uint64_t)margin + (uint64_t)n)
                return 0;
            const uint64_t end = w1 - (uint64_t)margin;
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint64_t idx = (end - n + i) & (kRingCapacity - 1u);
                if (dstIn  != nullptr)
                    dstIn[i]  = ringIn[idx].load(std::memory_order_relaxed);
                if (dstOut != nullptr)
                    dstOut[i] = ringOut[idx].load(std::memory_order_relaxed);
            }
#if !PL_DPF_TSAN_BUILD
            std::atomic_thread_fence(std::memory_order_acquire);
#endif
            const uint64_t w2 = writePos.load(std::memory_order_acquire);
            if ((w2 - w1) < (uint64_t)(kRingCapacity - margin - n))
                return n;
        }
        return 0;
    }

    /* UI thread: authoritative live state from the C core (atomic). */
    bool getUi(PL_UiState& out) const noexcept
    {
        PL_Instance* inst = instPtr.load(std::memory_order_relaxed);
        if (inst == nullptr)
            return false;
        pl_instance_get_ui(inst, &out);
        return true;
    }

    int getLatencySamples() const noexcept
    {
        PL_Instance* inst = instPtr.load(std::memory_order_relaxed);
        return (inst != nullptr) ? pl_instance_latency(inst) : 0;
    }

    /* UI thread: formant envelopes of the active poly engine. */
    int getFormantDiag(float* srcK, float* nnK, int maxK,
                       float* factorOut) const noexcept
    {
        PL_Instance* inst = instPtr.load(std::memory_order_relaxed);
        return (inst != nullptr)
            ? pl_instance_get_formant_diag(inst, srcK, nnK, maxK, factorOut)
            : 0;
    }

    /* UI thread: enqueue a preview Note-On/Off. */
    bool pushPreviewNote(int note, bool on) noexcept
    {
        if (note < 0 || note > 127)
            return false;
        const uint32_t w = previewWrite.load(std::memory_order_relaxed);
        const uint32_t r = previewRead.load(std::memory_order_acquire);
        if (w - r >= kPreviewCapacity)
            return false;
        PreviewEvent& e = previewRing[w % kPreviewCapacity];
        e.note = static_cast<int16_t>(note);
        e.on   = on ? 1u : 0u;
        previewWrite.store(w + 1u, std::memory_order_release);
        return true;
    }

    /* Audio thread: drain pending preview notes (oldest first). */
    uint32_t popPreviewNotes(PreviewEvent* out, uint32_t max) noexcept
    {
        if (out == nullptr || max == 0u)
            return 0u;
        const uint32_t r = previewRead.load(std::memory_order_relaxed);
        const uint32_t w = previewWrite.load(std::memory_order_acquire);
        uint32_t n = 0u;
        while (r + n < w && n < max)
        {
            out[n] = previewRing[(r + n) % kPreviewCapacity];
            ++n;
        }
        if (n > 0u)
            previewRead.store(r + n, std::memory_order_release);
        return n;
    }

private:
    std::atomic<PL_Instance*> instPtr{nullptr};
    std::atomic<bool> uiVisible{false};
    std::atomic<bool> offlineBounce{false};
    std::atomic<int64_t> offlineLastBlockNs{0};
    std::atomic<float> peakInDb{0.0f};
    std::atomic<float> peakOutLDb{0.0f};
    std::atomic<float> peakOutRDb{0.0f};
    std::atomic<float> dspLoadPct{0.0f};

    /* Single-producer ring: written only from the audio thread. Relaxed
     * atomic element accesses plus the cursor overrun check keep TSan clean. */
    std::atomic<float> ringIn[kRingCapacity];
    std::atomic<float> ringOut[kRingCapacity];
    std::atomic<uint64_t> writePos{0};

    /* UI -> audio preview-note SPSC ring. */
    PreviewEvent previewRing[kPreviewCapacity] = {};
    std::atomic<uint32_t> previewWrite{0};
    std::atomic<uint32_t> previewRead{0};
};

#endif /* PL_DPF_TELEMETRY_BRIDGE_HPP_INCLUDED */
