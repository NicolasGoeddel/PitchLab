/*
 * PitchLab - WP-87a CLAP native Note Expression translator.
 *
 * Pure, allocation-free, header-only C++17 helper that turns outgoing MIDI
 * events (Note-On/Off, Pitch Bend, Channel Pressure, CC74, panic CCs) into
 * native CLAP_NOTE_DIALECT_CLAP events (CLAP_EVENT_NOTE_ON / NOTE_OFF /
 * NOTE_EXPRESSION for TUNING, PRESSURE and BRIGHTNESS), keyed by note_id.
 *
 * Includes only CLAP's events header; no DPF/UI dependencies. Audio-thread
 * safe: fixed-size state, zero heap, zero locks, zero logging.
 */
#ifndef PL_DPF_CLAP_NOTE_EXPR_TRANSLATOR_HPP_INCLUDED
#define PL_DPF_CLAP_NOTE_EXPR_TRANSLATOR_HPP_INCLUDED

#include "clap/events.h"

#include <cstdint>
#include <cstring>

namespace pldpf {

class ClapNoteExprTranslator
{
  public:
    using EmitFn = bool (*)(void* ctx, const clap_event_header_t* ev);

    ClapNoteExprTranslator() noexcept { reset(); }

    void reset() noexcept
    {
        nextNoteId_ = 1;
        for (int i = 0; i < 128; ++i)
            polyKeyNoteId_[i] = -1;
        for (int i = 0; i < 16; ++i) {
            chan_[i].active = false;
            chan_[i].noteId = -1;
            chan_[i].key = 0;
            chan_[i].hasPendingTune = false;
            chan_[i].pendingTuneSemis = 0.0;
            chan_[i].hasPendingBright = false;
            chan_[i].pendingBright01 = 0.0;
        }
    }

    int activeNoteCount() const noexcept
    {
        int count = 0;
        for (int i = 0; i < 16; ++i)
            if (chan_[i].active) ++count;
        for (int key = 0; key < 128; ++key)
            if (polyKeyNoteId_[key] >= 0) ++count;
        return count;
    }

    /* Translate one outgoing 2- or 3-byte MIDI event into native CLAP note /
     * note-expression events and emit via `emit`.
     *   midiOutMode   : 0 = Pitch Detect, 1 = Voices (MIDI), 2 = Voices (MPE)
     *   monoBendRange : 1..24 st (for mode 0)
     *   mpeBendRange  : 1..96 st (for mode 2)
     * Allocation-free, lock-free, audio-thread safe. */
    void processMidiOut(uint32_t frame, const uint8_t data[3], uint32_t size, int midiOutMode,
                        int monoBendRange, int mpeBendRange, EmitFn emit, void* ctx) noexcept
    {
        if (data == nullptr || size < 1 || emit == nullptr) return;

        const uint8_t status = static_cast<uint8_t>(data[0] & 0xF0);
        const int ch = static_cast<int>(data[0] & 0x0F);

        switch (status) {
        case 0x90: {
            if (size < 3) return;
            const int key = static_cast<int>(data[1] & 0x7F);
            const int vel = static_cast<int>(data[2] & 0x7F);
            if (vel > 0)
                handleNoteOn(frame, key, vel, ch, midiOutMode, emit, ctx);
            else
                handleNoteOff(frame, key, ch, midiOutMode, emit, ctx);
            break;
        }
        case 0x80: {
            if (size < 2) return;
            handleNoteOff(frame, static_cast<int>(data[1] & 0x7F), ch, midiOutMode, emit, ctx);
            break;
        }
        case 0xE0: {
            if (size < 3) return;
            const int bend14 =
                static_cast<int>(data[1] & 0x7F) | (static_cast<int>(data[2] & 0x7F) << 7);
            const int range = (midiOutMode == 2) ? mpeBendRange : monoBendRange;
            const double semis =
                ((static_cast<double>(bend14) - 8192.0) / 8192.0) * static_cast<double>(range);
            if (chan_[ch].active)
                emitExpression(frame, ch, CLAP_NOTE_EXPRESSION_TUNING, semis, emit, ctx);
            else {
                chan_[ch].hasPendingTune = true;
                chan_[ch].pendingTuneSemis = semis;
            }
            break;
        }
        case 0xD0: {
            if (size < 2) return;
            const double press = static_cast<double>(data[1] & 0x7F) / 127.0;
            if (chan_[ch].active)
                emitExpression(frame, ch, CLAP_NOTE_EXPRESSION_PRESSURE, press, emit, ctx);
            break;
        }
        case 0xB0: {
            if (size < 3) return;
            const int cc = static_cast<int>(data[1] & 0x7F);
            const int val = static_cast<int>(data[2] & 0x7F);
            if (cc == 74) {
                const double bright = static_cast<double>(val) / 127.0;
                if (chan_[ch].active)
                    emitExpression(frame, ch, CLAP_NOTE_EXPRESSION_BRIGHTNESS, bright, emit, ctx);
                else {
                    chan_[ch].hasPendingBright = true;
                    chan_[ch].pendingBright01 = bright;
                }
            }
            else if (cc == 120 || cc == 123) {
                if (chan_[ch].active) closeChannel(frame, ch, emit, ctx);
                if (ch == 0) closePolyAll(frame, emit, ctx);
            }
            else if (cc == 101 || cc == 100 || cc == 6 || cc == 38) {
                /* RPN / MCM: suppress cleanly, never leak raw CCs into native
                 * CLAP output. */
            }
            break;
        }
        default:
            break;
        }
    }

  private:
    struct ChanSlot
    {
        bool active;
        int32_t noteId;
        int16_t key;
        bool hasPendingTune;
        double pendingTuneSemis;
        bool hasPendingBright;
        double pendingBright01;
    };

    int32_t allocNoteId() noexcept
    {
        const int32_t id = nextNoteId_;
        nextNoteId_ = (nextNoteId_ >= 0x7FFFFFFE) ? 1 : (nextNoteId_ + 1);
        return id;
    }

    void handleNoteOn(uint32_t frame, int key, int vel, int ch, int midiOutMode, EmitFn emit,
                      void* ctx) noexcept
    {
        const double velocity = static_cast<double>(vel) / 127.0;
        if (midiOutMode == 1) {
            if (polyKeyNoteId_[key] >= 0) {
                emitNoteEvent(frame, CLAP_EVENT_NOTE_OFF, polyKeyNoteId_[key], 0, key, 0.0, emit,
                              ctx);
                polyKeyNoteId_[key] = -1;
            }
            const int32_t nid = allocNoteId();
            polyKeyNoteId_[key] = nid;
            emitNoteEvent(frame, CLAP_EVENT_NOTE_ON, nid, 0, key, velocity, emit, ctx);
            return;
        }

        if (chan_[ch].active) {
            emitNoteEvent(frame, CLAP_EVENT_NOTE_OFF, chan_[ch].noteId, ch, chan_[ch].key, 0.0,
                          emit, ctx);
            chan_[ch].active = false;
            chan_[ch].noteId = -1;
        }
        const int32_t nid = allocNoteId();
        emitNoteEvent(frame, CLAP_EVENT_NOTE_ON, nid, ch, key, velocity, emit, ctx);
        chan_[ch].active = true;
        chan_[ch].noteId = nid;
        chan_[ch].key = static_cast<int16_t>(key);
        /* CRITICAL CLAP ORDERING: pending expressions arrived right before
         * Note-On must be flushed immediately AFTER CLAP_EVENT_NOTE_ON at the
         * exact same frame (TUNING first, then BRIGHTNESS). */
        if (chan_[ch].hasPendingTune) {
            emitNoteExpression(frame, nid, ch, static_cast<int16_t>(key),
                               CLAP_NOTE_EXPRESSION_TUNING, chan_[ch].pendingTuneSemis, emit, ctx);
            chan_[ch].hasPendingTune = false;
        }
        if (chan_[ch].hasPendingBright) {
            emitNoteExpression(frame, nid, ch, static_cast<int16_t>(key),
                               CLAP_NOTE_EXPRESSION_BRIGHTNESS, chan_[ch].pendingBright01, emit,
                               ctx);
            chan_[ch].hasPendingBright = false;
        }
    }

    void handleNoteOff(uint32_t frame, int key, int ch, int midiOutMode, EmitFn emit,
                       void* ctx) noexcept
    {
        if (midiOutMode == 1 || polyKeyNoteId_[key] >= 0) {
            if (polyKeyNoteId_[key] >= 0) {
                emitNoteEvent(frame, CLAP_EVENT_NOTE_OFF, polyKeyNoteId_[key], 0, key, 0.0, emit,
                              ctx);
                polyKeyNoteId_[key] = -1;
            }
            if (midiOutMode == 1) return;
        }
        if (chan_[ch].active) {
            emitNoteEvent(frame, CLAP_EVENT_NOTE_OFF, chan_[ch].noteId, ch, chan_[ch].key, 0.0,
                          emit, ctx);
            chan_[ch].active = false;
            chan_[ch].noteId = -1;
            chan_[ch].hasPendingTune = false;
            chan_[ch].hasPendingBright = false;
        }
    }

    void closeChannel(uint32_t frame, int ch, EmitFn emit, void* ctx) noexcept
    {
        if (!chan_[ch].active) return;
        emitNoteEvent(frame, CLAP_EVENT_NOTE_OFF, chan_[ch].noteId, ch, chan_[ch].key, 0.0, emit,
                      ctx);
        chan_[ch].active = false;
        chan_[ch].noteId = -1;
        chan_[ch].hasPendingTune = false;
        chan_[ch].hasPendingBright = false;
    }

    void closePolyAll(uint32_t frame, EmitFn emit, void* ctx) noexcept
    {
        for (int key = 0; key < 128; ++key) {
            if (polyKeyNoteId_[key] < 0) continue;
            emitNoteEvent(frame, CLAP_EVENT_NOTE_OFF, polyKeyNoteId_[key], 0, key, 0.0, emit, ctx);
            polyKeyNoteId_[key] = -1;
        }
    }

    void emitExpression(uint32_t frame, int ch, clap_note_expression exprId, double value,
                        EmitFn emit, void* ctx) noexcept
    {
        emitNoteExpression(frame, chan_[ch].noteId, ch, chan_[ch].key, exprId, value, emit, ctx);
    }

    static void initHeader(clap_event_header_t& h, uint32_t size, uint32_t frame,
                           uint16_t type) noexcept
    {
        h.size = size;
        h.time = frame;
        h.space_id = CLAP_CORE_EVENT_SPACE_ID;
        h.type = type;
        h.flags = CLAP_EVENT_IS_LIVE;
    }

    static void emitNoteEvent(uint32_t frame, int type, int32_t noteId, int ch, int key,
                              double velocity, EmitFn emit, void* ctx) noexcept
    {
        clap_event_note_t ev;
        std::memset(&ev, 0, sizeof(ev));
        initHeader(ev.header, static_cast<uint32_t>(sizeof(clap_event_note_t)), frame,
                   static_cast<uint16_t>(type));
        ev.note_id = noteId;
        ev.port_index = 0;
        ev.channel = static_cast<int16_t>(ch);
        ev.key = static_cast<int16_t>(key);
        ev.velocity = velocity;
        emit(ctx, &ev.header);
    }

    static void emitNoteExpression(uint32_t frame, int32_t noteId, int ch, int16_t key,
                                   clap_note_expression exprId, double value, EmitFn emit,
                                   void* ctx) noexcept
    {
        clap_event_note_expression_t ev;
        std::memset(&ev, 0, sizeof(ev));
        initHeader(ev.header, static_cast<uint32_t>(sizeof(clap_event_note_expression_t)), frame,
                   static_cast<uint16_t>(CLAP_EVENT_NOTE_EXPRESSION));
        ev.expression_id = exprId;
        ev.note_id = noteId;
        ev.port_index = 0;
        ev.channel = static_cast<int16_t>(ch);
        ev.key = key;
        ev.value = value;
        emit(ctx, &ev.header);
    }

    int32_t nextNoteId_ = 1;
    int32_t polyKeyNoteId_[128];
    ChanSlot chan_[16];
};

} // namespace pldpf

#endif /* PL_DPF_CLAP_NOTE_EXPR_TRANSLATOR_HPP_INCLUDED */
