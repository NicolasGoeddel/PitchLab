/*
 * PitchLab - WP-75: strikt minimaler WAV-Leser fuer den Dataset-Generator.
 *
 * Reines C11, keine externe Abhaengigkeit (kein libsndfile, kein dr_wav).
 * Unterstuetzt ausschliesslich:
 *   - RIFF/WAVE, PCM 16- oder 24-Bit Integer (WAVE_FORMAT_PCM = 1)
 *   - IEEE-Float 32-Bit (WAVE_FORMAT_IEEE_FLOAT = 3)
 *   - WAVE_FORMAT_EXTENSIBLE (0xFFFE), wenn die SubFormat-GUID auf eines der
 *     obigen Formate zeigt.
 * Alles andere wird mit einem Grundcode ABGEWIESEN, nicht geraten.
 *
 * Ergebnis ist immer mono (0,5*(L+R)), float, mit der erwarteten Samplerate.
 * Das Tool ist offline; Realtime-Regeln (Allokationsfreiheit) gelten hier
 * nicht. Eine Datei wird genau einmal in den Speicher gelesen.
 */
#ifndef PL_WAV_H_INCLUDED
#define PL_WAV_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PL_WAV_OK = 0,
    PL_WAV_ERR_OPEN,        /* Datei nicht lesbar / nicht vorhanden         */
    PL_WAV_ERR_NOT_RIFF,    /* kein RIFF/WAVE-Container                     */
    PL_WAV_ERR_NOT_PCM,     /* Kompression/Format nicht unterstuetzt        */
    PL_WAV_ERR_SR_MISMATCH, /* Samplerate entspricht nicht der erwarteten   */
    PL_WAV_ERR_CHANNELS,    /* 0 oder mehr als 2 Kanaele                    */
    PL_WAV_ERR_TRUNCATED,   /* Datei kuerzer als der Header behauptet       */
    PL_WAV_ERR_EMPTY,       /* keine Samples                                */
    PL_WAV_ERR_BAD_FORMAT   /* sonstiger struktureller Fehler               */
} PlWavStatus;

typedef struct {
    float*    samples;      /* mono, 0.5*(L+R), frames Werte               */
    long long frames;       /* Anzahl Mono-Samples                          */
    int       channels;     /* 1 oder 2 (Quelle)                            */
    int       sampleRate;
    int       bitsPerSample;/* 16, 24 oder 32                               */
    int       isFloat;      /* 1 = IEEE-Float 32, 0 = Integer               */
} PlWav;

/* Stabiler Grundcode (maschinenlesbar, z. B. fuer die CSV-Spalte status). */
const char* pl_wav_status_code(PlWavStatus st);
/* Kurzer Klartext zum Grundcode. */
const char* pl_wav_status_text(PlWavStatus st);

/*
 * Laedt `path` als mono float. `expectedRate` muss > 0 sein; jede andere
 * Samplerate fuehrt zu PL_WAV_ERR_SR_MISMATCH. Bei Erfolg (PL_WAV_OK) ist
 * `out` gefuellt und muss mit pl_wav_free() freigegeben werden. Bei jedem
 * anderen Status bleibt `out` unangetastet.
 */
PlWavStatus pl_wav_load_mono(const char* path, int expectedRate, PlWav* out);

/*
 * Diagnose: liest NUR die Samplerate aus dem fmt-Chunk, ohne die Datei zu
 * laden oder zu akzeptieren. Gedacht fuer die Fehlermeldung bei
 * PL_WAV_ERR_SR_MISMATCH ("Datei hat 44100 Hz, erwartet 48000"). Es wird
 * KEINE abweichende Rate akzeptiert. Rueckgabe 1 = gelesen, 0 = nicht
 * ermittelbar (keine RIFF/WAVE-Datei, fmt fehlt, Datei zu kurz).
 */
int pl_wav_peek_sample_rate(const char* path, int* outRate);

/* Gibt den Sample-Puffer frei und nullt das Struct. */
void pl_wav_free(PlWav* w);

#ifdef __cplusplus
}
#endif

#endif /* PL_WAV_H_INCLUDED */
