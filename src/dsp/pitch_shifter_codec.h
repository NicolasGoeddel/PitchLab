/*
 * Copyright 2020 Leo McCormack
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
 * OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

/**
 * @file pitch_shifter_codec.h
 * @brief Plugin-lokaler Codec-Wrapper um die Pitch-Shift-Engine
 *
 * Plugin-lokale Kopie von `pitch_shifter.h`, `pitch_shifter_internal.h`,
 * `pitch_shifter.c` und `pitch_shifter_internal.c`. Die oeffentlichen Namen
 * `pitch_shifter_*` bleiben unveraendert, damit `PluginProcessor.*` und
 * `PluginEditor.*` ohne Anpassung weiterlaufen.
 *
 * Unterschiede zum SAF-Original (kein Reset/Re-Init, Glättung im log2-Bereich):
 *  - `pitch_shifter_setPitchShiftFactor()` setzt nur noch den Zielwert
 *    (`factorTarget`); es gibt keinen Reset und keine Re-Init mehr.
 *  - Neu: Glättung im log2-Bereich (`pitch_shifter_setSmoothingTimeMs`).
 */

#ifndef PITCH_SHIFTER_CODEC_H_INCLUDED
#define PITCH_SHIFTER_CODEC_H_INCLUDED

#include "pl_compat.h"

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/* ========================================================================== */
/*                             Presets + Constants                            */
/* ========================================================================== */

/**
 * Available FFT size options. The higher it is, the more drastic the pitch
 * shifting factor can be, at the cost of increased latency and cpu requirements
 */
typedef enum {
    PITCH_SHIFTER_FFTSIZE_512 = 1,
    PITCH_SHIFTER_FFTSIZE_1024,
    PITCH_SHIFTER_FFTSIZE_2048,
    PITCH_SHIFTER_FFTSIZE_4096,
    PITCH_SHIFTER_FFTSIZE_8192,
    PITCH_SHIFTER_FFTSIZE_16384

}PITCH_SHIFTER_FFTSIZE_OPTIONS;

/** Number of FFT size options */
#define PITCH_SHIFTER_NUM_FFTSIZE_OPTIONS ( 6 )

/**
 * Available oversampling options. The higher it is, the better the signal
 * fidelity, but at the cost of increased latency and cpu requirements
 */
typedef enum {
    PITCH_SHIFTER_OSAMP_2 = 1,
    PITCH_SHIFTER_OSAMP_4,
    PITCH_SHIFTER_OSAMP_8,
    PITCH_SHIFTER_OSAMP_16,
    PITCH_SHIFTER_OSAMP_32

}PITCH_SHIFTER_OSAMP_OPTIONS;

/** Number of over-sampling options */
#define PITCH_SHIFTER_NUM_OSAMP_OPTIONS ( 5 )

/* P5: Faktor-Grenzen auf den Engine-Bereich angehoben (Spezifikation G.2).
 * Vorher 0.5..2.0 (nur eine Oktave); fuer MIDI-Noten sind zwei Oktaven
 * noetig. Die Bin-Mapping-/Phasen-/Smoothing-Logik bleibt unveraendert,
 * es aendert sich ausschliesslich dieser Wertebereich. */
/** Maximum pitch shifting factor (+4 octaves) */
#define PITCH_SHIFTER_MAX_SHIFT_FACTOR ( 16.0f )

/** Minimum pitch shifting factor */
#define PITCH_SHIFTER_MIN_SHIFT_FACTOR ( 0.25f )

/** Default-Zeitkonstante der Pitch-Glaettung, in ms (0 = aus) */
#define PITCH_SHIFTER_DEFAULT_SMOOTHING_MS ( 80.0f )

/** Kleinste wirksame Glättungszeit (ausser 0 = aus), in ms */
#define PITCH_SHIFTER_MIN_SMOOTHING_MS ( 20.0f )

/** Groesste Glättungszeit, in ms */
#define PITCH_SHIFTER_MAX_SMOOTHING_MS ( 300.0f )


/* ========================================================================== */
/*                               Main Functions                               */
/* ========================================================================== */

/**
 * Creates an instance of pitch_shifter
 *
 * @param[in] phPS (&) address of pitch_shifter handle
 */
void pitch_shifter_create(void** const phPS);

/**
 * Destroys an instance of pitch_shifter
 *
 * @param[in] phPS (&) address of pitch_shifter handle
 */
void pitch_shifter_destroy(void** const phPS);

/**
 * Initialises an instance of pitch_shifter with default settings
 *
 * @warning This should not be called while _process() is on-going!
 *
 * @param[in] hPS       pitch_shifter handle
 * @param[in] samplerate Host samplerate.
 */
void pitch_shifter_init(void* const hPS,
                        int samplerate);

/**
 * Intialises the codec variables, based on current global/user parameters
 *
 * @note This function does nothing if no re-initialisations are required.
 * @note Muss aus einem NICHT-Audio-Thread aufgerufen werden (Message-Thread,
 *       Timer oder `prepareToPlay`). Die teure Allocation laeuft ausserhalb der
 *       Zustands-Sperre; der Audio-Thread blockiert dabei nicht (try_lock).
 *       Die neue Engine wird nicht sofort aktiv, sondern per kurzem Crossfade
 *       (Fade-out der alten, Fade-in der neuen) im Audio-Pfad umgeschaltet.
 *
 * @param[in] hPS pitch_shifter handle
 * @return 1, wenn eine Re-Init durchgefuehrt (Engine gebaut) wurde; sonst 0.
 */
int pitch_shifter_initCodec(void* const hPS);

/**
 * Gibt an, ob eine Re-Init angefordert wurde (atomar, jederzeit aufrufbar).
 *
 * @param[in] hPS pitch_shifter handle
 * @return 1: Re-Init ausstehend; 0: keine Re-Init noetig.
 */
int pitch_shifter_needsInit(void* const hPS);

/**
 * Pitch shifts the input signals
 *
 * @param[in] hPS      pitch_shifter handle
 * @param[in] inputs   Input channel buffers; 2-D array: nInputs x nSamples
 * @param[in] outputs  Output channel buffers; 2-D array: nOutputs x nSamples
 * @param[in] nInputs  Number of input channels
 * @param[in] nOutputs Number of output channels
 * @param[in] nSamples Number of samples in 'inputs'/'output' matrices
 */
void pitch_shifter_process(void* const hPS,
                           const float *const * inputs,
                           float* const* const outputs,
                           int nInputs,
                           int nOutputs,
                           int nSamples);


/* ========================================================================== */
/*                                Set Functions                               */
/* ========================================================================== */

/**
 * Sets all intialisation flags to 1; re-initialising all settings/variables
 * as pitch_shifter is currently configured, at next available opportunity.
 *
 * @param[in] hPS pitch_shifter handle
 */
void pitch_shifter_refreshParams(void* const hPS);

/**
 * Sets the (target) pitch shift factor, 1: no change, 2: up one octave,
 * 0.5: down one octave.
 *
 * @note Der Wert wird nur als Zielwert gespeichert. Die Engine glaettet ihn
 *       intern im log2-Bereich; es gibt keinen Zustands-Reset mehr.
 */
void pitch_shifter_setPitchShiftFactor(void* const hPS, float newValue);

/**
 * Setzt Ziel-Faktor UND Glaettungszustand sprungfrei (Snap, keine Glide).
 *
 * Duenner Durchreicher auf die bestehende Engine-API
 * `sparta_pitchShift_resetFactor()`. Wird im Monopfad beim Note-On benutzt,
 * damit ein neuer Ton sofort auf seiner Zieltonhoehe steht (wie im Polypfad).
 * Die Vocoder-Algorithmik selbst bleibt unangetastet.
 *
 * @note Audio-thread-tauglich: nutzt try_lock; kann die Sperre kurzfristig
 *       belegt sein, wird der Reset ohne Blockieren auf den naechsten
 *       Audio-Frame verschoben.
 */
void pitch_shifter_resetPitchShiftFactor(void* const hPS, float newValue);

/** Sets the number channels to pitch shift */
void pitch_shifter_setNumChannels(void* const hPS, int newValue);

/**
 * Sets the FFT size used by the algorithm (see #PITCH_SHIFTER_FFTSIZE_OPTIONS
 * enum)
 */
void pitch_shifter_setFFTSizeOption(void* const hPS,
                                    PITCH_SHIFTER_FFTSIZE_OPTIONS newOption);

/**
 * Sets the oversampling factor used by the algorithm (see
 * #PITCH_SHIFTER_OSAMP_OPTIONS enum)
 */
void pitch_shifter_setOSampOption(void* const hPS,
                                  PITCH_SHIFTER_OSAMP_OPTIONS newOption);

/**
 * Setzt die Zeitkonstante der Pitch-Glaettung.
 *
 * @param[in] hPS pitch_shifter handle
 * @param[in] ms  Zeitkonstante in ms; 0 = Glaettung aus.
 *                Werte > 0 werden auf [20, 300] ms begrenzt.
 */
void pitch_shifter_setSmoothingTimeMs(void* const hPS, float ms);

/**
 * Aktiviert/deaktiviert die Faktor-Interpolation ueber die Bin-Achse
 * (Default: an).
 */
void pitch_shifter_setBinAxisInterpolation(void* const hPS, int enable);

/**
 * Setzt die Betriebsart des Identity Phase Locking (WP-45, experimentell).
 *
 * Reiner Durchreicher auf `sparta_pitchShift_setPhaseLockMode()`; der Zustand
 * wird zusaetzlich als Spiegel gehalten, damit eine spaeter gebaute (pending)
 * Engine ihn beim Aufbau erbt. Aendert KEINE Algorithmik, nur den Modus.
 *
 * @param[in] hPS  pitch_shifter handle
 * @param[in] mode 0 = Aus, 1 = Voll, 2 = Schmal, 3 = Traege, 4 = Gebiet;
 *                 ausserhalb 0..5 wird begrenzt
 *                 (Default = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT)
 *
 * @note Nur fuer den Nicht-Audio-Pfad gedacht (Control-/Message-Thread).
 */
void pitch_shifter_setPhaseLockMode(void* const hPS, int mode);

/**
 * Setzt die Betriebsart der Formant-Stufe (WP-60, experimentell).
 *
 * Reiner Durchreicher auf `sparta_pitchShift_setFormantMode()`; der Zustand
 * wird zusaetzlich als Spiegel gehalten, damit eine spaeter gebaute (pending)
 * Engine ihn beim Aufbau erbt. Aendert KEINE Algorithmik, nur den Modus.
 *
 * @param[in] hPS  pitch_shifter handle
 * @param[in] mode 0 = Ignore (Default), 1 = Preserve, 2 = Remove;
 *                 Werte ausserhalb werden begrenzt
 *
 * @note Nur fuer den Nicht-Audio-Pfad gedacht (Control-/Message-Thread).
 */
void pitch_shifter_setFormantMode(void* const hPS, int mode);

/**
 * Setzt einen Ausgangstrimm in dB (Default 0 dB). Die COLA-Normalisierung
 * liefert bereits Einheitsverstaerkung; dieser Trimm ist rein optional.
 */
void pitch_shifter_setOutputTrimDb(void* const hPS, float trimDb);


/* ========================================================================== */
/*                                Get Functions                               */
/* ========================================================================== */

/**
 * Returns the processing framesize (i.e., number of samples processed with
 * every _process() call )
 */
int pitch_shifter_getFrameSize(void);

/** Returns current codec status (see #CODEC_STATUS enum) */
CODEC_STATUS pitch_shifter_getCodecStatus(void* const hPS);

/**
 * (Optional) Returns current intialisation/processing progress, between 0..1
 *  - 0: intialisation/processing has started
 *  - 1: intialisation/processing has ended
 */
float pitch_shifter_getProgressBar0_1(void* const hPS);

/**
 * (Optional) Returns current intialisation/processing progress text
 *
 * @note "text" string should be (at least) of length:
 *       #PROGRESSBARTEXT_CHAR_LENGTH
 */
void pitch_shifter_getProgressBarText(void* const hPS, char* text);

/**
 * Returns the (target) pitch shift factor, 1: no change, 2: up one octave,
 * 0.5: down one octave
 */
float pitch_shifter_getPitchShiftFactor(void* const hPS);

/**
 * Returns the aktuell geglaettete Pitch-Faktor (nur lesend, z.B. fuer die GUI).
 */
float pitch_shifter_getSmoothedPitchShiftFactor(void* const hPS);

/**
 * Returns the FFT size used by the algorithm (see
 * #PITCH_SHIFTER_FFTSIZE_OPTIONS enum)
 */
PITCH_SHIFTER_FFTSIZE_OPTIONS pitch_shifter_getFFTSizeOption(void* const hPS);

/**
 * Returns the oversampling factor used by the algorithm (see
 * #PITCH_SHIFTER_OSAMP_OPTIONS enum)
 */
PITCH_SHIFTER_OSAMP_OPTIONS pitch_shifter_getOSampOption(void* const hPS);

/** Returns the number of channels required by the current configuration */
int pitch_shifter_getNCHrequired(void* const hPS);

/**
 * Returns the processing delay in samples (may be used for delay compensation
 * features)
 */
int pitch_shifter_getProcessingDelay(void* const hPS);

/**
 * Returns the FFT size of the AKTIVEN (bereits umgeschalteten) Engine.
 * Wechselt erst mit `pitch_shifter_performSwap()` im Audio-Pfad, nicht schon
 * beim Build der pending-Engine. Fuer die latenzrichtige Dry-Tap-Umstellung
 * des Aufrufers (Message-Thread). 0, wenn noch keine Engine aktiv ist.
 */
int pitch_shifter_getActiveFFTSize(void* const hPS);

/**
 * Returns die Kanalzahl der AKTIVEN (bereits umgeschalteten) Engine.
 * Wechselt erst mit `pitch_shifter_performSwap()` im Audio-Pfad, nicht schon
 * beim Build der pending-Engine. Bewusst NICHT `pitch_shifter_getNCHrequired()`
 * (das ist der Wunsch `new_nChannels`): damit laesst sich "Umschaltung laeuft"
 * von "schon aktiv" unterscheiden (WP-33).
 *
 * @note Nur fuer den Nicht-Audio-Pfad (Message-/UI-Thread); liest unter Lock.
 * @return aktive Kanalzahl, 0 wenn noch keine Engine aktiv ist.
 */
int pitch_shifter_getActiveNChannels(void* const hPS);


#ifdef __cplusplus
} /* extern "C" { */
#endif /* __cplusplus */

#endif /* PITCH_SHIFTER_CODEC_H_INCLUDED */
