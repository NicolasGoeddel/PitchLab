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
#include <cstdint>
#include <cstring>

#include "pl_instance.h"

class DpfTelemetryBridge
{
public:
    static constexpr uint32_t kRingCapacity = 1u << 16;  /* 65536 samples */

    /* UI -> Audio preview keyboard (clickable piano). Single-producer /
     * single-consumer, allocation-free. */
    static constexpr uint32_t kPreviewCapacity = 64;
    struct PreviewEvent
    {
        int16_t note;
        uint8_t on;
    };

    DpfTelemetryBridge() = default;

    void bind(PL_Instance* inst) noexcept { instPtr.store(inst, std::memory_order_relaxed); }
    PL_Instance* instance() const noexcept { return instPtr.load(std::memory_order_relaxed); }

    void setUiVisible(bool visible) noexcept { uiVisible.store(visible, std::memory_order_relaxed); }
    bool isUiVisible() const noexcept { return uiVisible.load(std::memory_order_relaxed); }

    /* Audio thread: publish peak levels for the current host block. */
    void publishLevels(float peakIn, float peakOut) noexcept
    {
        peakInDb.store(peakIn, std::memory_order_relaxed);
        peakOutDb.store(peakOut, std::memory_order_relaxed);
    }

    float getPeakIn() const noexcept { return peakInDb.load(std::memory_order_relaxed); }
    float getPeakOut() const noexcept { return peakOutDb.load(std::memory_order_relaxed); }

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
     * UI is visible). This is a plain overwrite ring; the UI reads a window
     * that ends well behind the write cursor. */
    void pushAnalysis(const float* in, const float* out, uint32_t n) noexcept
    {
        if (!isUiVisible() || n == 0)
            return;
        uint32_t w = writePos.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < n; ++i)
        {
            ringIn[(w + i) % kRingCapacity]  = (in  != nullptr) ? in[i]  : 0.0f;
            ringOut[(w + i) % kRingCapacity] = (out != nullptr) ? out[i] : 0.0f;
        }
        writePos.store(w + n, std::memory_order_release);
    }

    /* UI thread: current ring write cursor. Used as a dirty flag by the
     * visualization so it can skip FFT work when no new audio arrived. */
    uint32_t writePosition() const noexcept
    {
        return writePos.load(std::memory_order_acquire);
    }

    /* UI thread: copy the most recent n samples ending `margin` samples
     * behind the write cursor. `margin` must exceed one host block. */
    uint32_t copyRecent(float* dstIn, float* dstOut, uint32_t n,
                        uint32_t margin) const noexcept
    {
        const uint32_t w = writePos.load(std::memory_order_acquire);
        if (w < margin + n || n > kRingCapacity)
            return 0;
        const uint32_t end = w - margin;
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t idx = (end - n + i) % kRingCapacity;
            if (dstIn  != nullptr) dstIn[i]  = ringIn[idx];
            if (dstOut != nullptr) dstOut[i] = ringOut[idx];
        }
        return n;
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
    std::atomic<float> peakInDb{0.0f};
    std::atomic<float> peakOutDb{0.0f};
    std::atomic<float> dspLoadPct{0.0f};

    /* Single-producer ring: written only from the audio thread. */
    float ringIn[kRingCapacity]  = {};
    float ringOut[kRingCapacity] = {};
    std::atomic<uint32_t> writePos{0};

    /* UI -> audio preview-note SPSC ring. */
    PreviewEvent previewRing[kPreviewCapacity] = {};
    std::atomic<uint32_t> previewWrite{0};
    std::atomic<uint32_t> previewRead{0};
};

#endif /* PL_DPF_TELEMETRY_BRIDGE_HPP_INCLUDED */
