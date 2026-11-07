/*
 * PitchLab - Latenz-Audit: systematische Impulsantwort-Messung (L1)
 *
 * Misst die TATSAECHLICHE Gruppenlaufzeit per Dirac-Impuls (Einsatz des
 * ersten signifikanten Ausgangssamples) und kontrolliert sie mit dem
 * Energie-Schwerpunkt (Kreuzkorrelation Delta->Ausgang).
 *
 * Matrix:
 *   FFT       : 1024 / 2048 / 4096 / 8192
 *   Oversamp. : 4 / 8
 *   Modus     : FREE, MIDI_MONO (Codec-Pfad), MIDI_POLY (Poly-Engine)
 *   Kanaele   : mono / stereo
 *
 * Zusaetzlich wird die unveraenderte SPARTA-Original-Engine (ref_*) ueber
 * einen exakt nachgebauten 128er-Frame-Wrapper (wie im Original-Codec)
 * gemessen, damit gemeldet/tatsaechlich fuer Original und PitchLab
 * gegenuebergestellt werden koennen.
 *
 * L1-Gate: gemeldete Latenz == gemessene Gruppenlaufzeit (±0 Samples) fuer
 * ALLE Kombinationen des jeweils wirksamen Pfads.
 *
 * Reines C, headless, ohne JUCE.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pitch_shifter_codec.h"
#include "pl_poly_engine.h"
#include "pl_midi_delay.h"
#include "pl_latency.h"

#define SR            ( 48000 )
#define FRAME         ( 128 )    /* Codec-/Poly-Frameblock */
#define MEAS_BLOCK    ( 64 )     /* Host-Block fuer die Messung */

/* Anzahl der Matrix-Achsen (ohne Kanal; siehe Dateikopf der Golden-Datei). */
#define N_FFT_OPTS    ( 4 )
#define N_OVS_OPTS    ( 2 )
#define N_MODES       ( 3 )
#define N_CASES       ( N_FFT_OPTS * N_OVS_OPTS * N_MODES )

/* Version der Golden-Datei. Bei Format-/Semantikaenderung erhoehen. */
#define PL_BASELINE_FORMAT_VERSION ( 1 )

/* Pfad der Golden-Datei; im CMake-Build absolut vorgegeben. Der Fallback
 * dient nur einem manuellen Compile ausserhalb von CMake. */
#ifndef PL_LATENCY_BASELINE
#define PL_LATENCY_BASELINE "tests/baseline/latency_matrix.txt"
#endif

static const int         k_ffts[N_FFT_OPTS]   = { 1024, 2048, 4096, 8192 };
static const int         k_osamps[N_OVS_OPTS] = { 4, 8 };
static const char* const k_modenames[N_MODES] = { "FREE", "MIDI_MONO",
                                                  "MIDI_POLY" };

static int g_fail = 0;
static void check(int cond, const char* name, const char* detail);

/* SPARTA-Original-Engine (umbenannte Symbole, siehe tests/CMakeLists.txt). */
extern void ref_sparta_pitchShift_create(void** hSmb, int nCH,
                                         int fftFrameSize, int osamp,
                                         float sampleRate);
extern void ref_sparta_pitchShift_destroy(void** const hSmb);
extern void ref_sparta_pitchShift_apply(void* hSmb, float pitchShift,
                                        int frameSize,
                                        float* inFrame, float* outFrame);
extern void ref_sparta_pitchShift_setSmoothingTimeSec(void* hSmb, double tauSec);
extern void ref_sparta_pitchShift_setBinAxisInterpolation(void* hSmb, int enable);

/* ------------------------------------------------------------------ */
/*                     Hilfsfunktionen                                */
/* ------------------------------------------------------------------ */

static int fft_opt(int fft)
{
    switch (fft) {
        case 1024: return PITCH_SHIFTER_FFTSIZE_1024;
        case 2048: return PITCH_SHIFTER_FFTSIZE_2048;
        case 4096: return PITCH_SHIFTER_FFTSIZE_4096;
        case 8192: return PITCH_SHIFTER_FFTSIZE_8192;
        default:   return PITCH_SHIFTER_FFTSIZE_4096;
    }
}

static int osamp_opt(int osamp)
{
    return (osamp == 8) ? PITCH_SHIFTER_OSAMP_8 : PITCH_SHIFTER_OSAMP_4;
}

/* Einsatzindex: erstes Sample, dessen Betrag die relative Schwelle
 * (1 % des Peaks) ueberschreitet. Robust gegen das Hann-Fenster, dessen
 * linke Flanke exakt bei 0 beginnt. */
static long first_onset(const float* x, long n)
{
    double pk = 0.0;
    long i;
    for (i = 0; i < n; i++) {
        double a = fabs((double)x[i]);
        if (a > pk) pk = a;
    }
    if (pk <= 0.0)
        return -1;
    for (i = 0; i < n; i++)
        if (fabs((double)x[i]) > 0.01 * pk)
            return i;
    return -1;
}

/* Energie-Schwerpunkt als Kontrollwert (mittlere Verzoegerung). */
static double energy_centroid(const float* x, long n)
{
    double num = 0.0, den = 0.0;
    long i;
    for (i = 0; i < n; i++) {
        double e = (double)x[i] * (double)x[i];
        num += e * (double)i;
        den += e;
    }
    return (den > 1e-30) ? (num / den) : -1.0;
}

/* ------------------------------------------------------------------ */
/*                     Codec-Pfad (FREE / MIDI_MONO)                  */
/* ------------------------------------------------------------------ */

static long codec_onset(int fft, int osamp, int nCh,
                        const float** outL, const float** outR, long* outN,
                        float** allocL, float** allocR)
{
    void* h = NULL;
    long total = (long)fft * 3 + 8192;
    float* L = (float*)calloc((size_t)total, sizeof(float));
    float* R = (float*)calloc((size_t)total, sizeof(float));
    float in0[MEAS_BLOCK], in1[MEAS_BLOCK];
    float o0[MEAS_BLOCK], o1[MEAS_BLOCK];
    long t = 0;
    long onset;

    pitch_shifter_create(&h);
    pitch_shifter_init(h, SR);
    pitch_shifter_setNumChannels(h, nCh);
    pitch_shifter_setFFTSizeOption(h, (PITCH_SHIFTER_FFTSIZE_OPTIONS)fft_opt(fft));
    pitch_shifter_setOSampOption(h, (PITCH_SHIFTER_OSAMP_OPTIONS)osamp_opt(osamp));
    pitch_shifter_initCodec(h);

    while (t < total) {
        int nb = (int)((total - t < MEAS_BLOCK) ? (total - t) : MEAS_BLOCK);
        const float* ins[2];
        float* outs[2];
        int i;

        for (i = 0; i < nb; i++) {
            in0[i] = (t + i == 0) ? 1.0f : 0.0f;
            in1[i] = in0[i];
        }
        ins[0] = in0; ins[1] = in1;
        outs[0] = o0; outs[1] = o1;
        pitch_shifter_process(h, ins, outs, nCh, nCh, nb);

        for (i = 0; i < nb; i++) {
            L[t + i] = o0[i];
            R[t + i] = o1[i];
        }
        t += nb;
    }

    onset = first_onset(L, total);

    pitch_shifter_destroy(&h);

    *outL = L; *outR = R; *outN = total;
    *allocL = L; *allocR = R;
    return onset;
}

static int codec_reported(int fft, int osamp, int nCh)
{
    void* h = NULL;
    int lat;
    pitch_shifter_create(&h);
    pitch_shifter_init(h, SR);
    pitch_shifter_setNumChannels(h, nCh);
    pitch_shifter_setFFTSizeOption(h, (PITCH_SHIFTER_FFTSIZE_OPTIONS)fft_opt(fft));
    pitch_shifter_setOSampOption(h, (PITCH_SHIFTER_OSAMP_OPTIONS)osamp_opt(osamp));
    pitch_shifter_initCodec(h);
    lat = pitch_shifter_getProcessingDelay(h);
    pitch_shifter_destroy(&h);
    return lat;
}

/* ------------------------------------------------------------------ */
/*                     Poly-Pfad (MIDI_POLY)                          */
/* ------------------------------------------------------------------ */

/* Misst den Poly-Pfad. Die EFFEKTIVE FFT der Engine wird explizit gesetzt
 * (PL_POLY_FFT_SIZE/PL_POLY_OSAMP) und die gemeldete Latenz daraus gelesen -
 * nicht geraten. outFft/outReported liefern beides an den Aufrufer. */
static long poly_onset(int nCh, const float** outL, long* outN, float** allocL,
                       int* outFft, int* outReported)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    long total = (long)PL_POLY_FFT_SIZE * 3 + 8192;
    float* L = (float*)calloc((size_t)total, sizeof(float));
    float* R = (float*)calloc((size_t)total, sizeof(float));
    float in0[MEAS_BLOCK], in1[MEAS_BLOCK];
    float o0[MEAS_BLOCK], o1[MEAS_BLOCK];
    long t = 0;
    long onset;

    /* Effektive Poly-Konfiguration explizit benennen und setzen. */
    pl_poly_engine_set_fft_size(e, PL_POLY_FFT_SIZE, PL_POLY_OSAMP);
    pl_poly_engine_prepare(e, SR, nCh, 512);
    pl_poly_engine_set_dry_wet(e, 1.0f);       /* wet-only */
    pl_poly_engine_set_max_voices(e, 1);       /* eine Note, deterministisch */
    /* Ohne Carrier-Stimme muss eine Note klingen, damit ein Impuls den
       Wet-Pfad durchlaeuft. Kein Detektor -> Faktor 1.0 -> Einsatz = Latenz. */
    pl_poly_engine_note_on(e, 57, 100);
    *outFft      = PL_POLY_FFT_SIZE;
    *outReported = pl_poly_engine_get_latency(e);

    while (t < total) {
        int nb = (int)((total - t < MEAS_BLOCK) ? (total - t) : MEAS_BLOCK);
        const float* ins[2];
        float* outs[2];
        int i;

        for (i = 0; i < nb; i++) {
            in0[i] = (t + i == 0) ? 1.0f : 0.0f;
            in1[i] = in0[i];
        }
        ins[0] = in0; ins[1] = in1;
        outs[0] = o0; outs[1] = o1;
        pl_poly_engine_process(e, ins, outs, nCh, nb);

        for (i = 0; i < nb; i++) {
            L[t + i] = o0[i];
            R[t + i] = o1[i];
        }
        t += nb;
    }

    onset = first_onset(L, total);
    pl_poly_engine_destroy(&e);

    /* R wird nicht zurueckgegeben und hier freigegeben (kein Leak unter ASan). */
    free(R);
    *outL = L; *outN = total; *allocL = L;
    return onset;
}

/* ------------------------------------------------------------------ */
/*        Original-SPARTA-Engine mit 128er-Frame-Wrapper              */
/* ------------------------------------------------------------------ */

/* Baut exakt den Original-Codec-Wrapper (128-FIFO) um die unveraenderte
 * SPARTA-Engine nach und misst den Einsatz. */
static long ref_onset(int fft, int osamp, int nCh)
{
    void* h = NULL;
    long total = (long)fft * 3 + 8192;
    float* L = (float*)calloc((size_t)total, sizeof(float));
    float inF[2][FRAME];
    float outF[2][FRAME];
    float inputFrame[2][FRAME];
    float outputFrame[2][FRAME];
    int idx = 0;
    long t;
    long onset;
    int ch;

    ref_sparta_pitchShift_create(&h, nCh, fft, osamp, (float)SR);
    ref_sparta_pitchShift_setSmoothingTimeSec(h, 0.0);
    ref_sparta_pitchShift_setBinAxisInterpolation(h, 1);

    memset(inF, 0, sizeof(inF));
    memset(outF, 0, sizeof(outF));

    for (t = 0; t < total; t++) {
        float x = (t == 0) ? 1.0f : 0.0f;
        for (ch = 0; ch < nCh; ch++)
            inF[ch][idx] = x;
        L[t] = outF[0][idx];
        idx++;
        if (idx >= FRAME) {
            idx = 0;
            for (ch = 0; ch < nCh; ch++)
                memcpy(inputFrame[ch], inF[ch], FRAME * sizeof(float));
            ref_sparta_pitchShift_apply(h, 1.0f, FRAME,
                                        (float*)inputFrame, (float*)outputFrame);
            for (ch = 0; ch < nCh; ch++)
                memcpy(outF[ch], outputFrame[ch], FRAME * sizeof(float));
        }
    }

    onset = first_onset(L, total);
    ref_sparta_pitchShift_destroy(&h);
    free(L);
    return onset;
}

/* ------------------------------------------------------------------ */
/*                     Poly-Helfer fuer L2/L3                         */
/* ------------------------------------------------------------------ */

static float gen_imp(long t) { return (t == 0) ? 1.0f : 0.0f; }
static float gen_sine(long t)
{
    return 0.3f * (float)sin(2.0 * 3.14159265358979323846 * 220.0
                            * (double)t / (double)SR);
}

static void poly_render(PL_PolyEngine* e, float (*gen)(long), long n, float* out)
{
    long t = 0;
    float in0[MEAS_BLOCK], in1[MEAS_BLOCK];
    float o0[MEAS_BLOCK], o1[MEAS_BLOCK];
    while (t < n) {
        int nb = (int)((n - t < MEAS_BLOCK) ? (n - t) : MEAS_BLOCK);
        const float* ins[2];
        float* outs[2];
        int i;
        for (i = 0; i < nb; i++) { in0[i] = gen(t + i); in1[i] = in0[i]; }
        ins[0] = in0; ins[1] = in1;
        outs[0] = o0; outs[1] = o1;
        pl_poly_engine_process(e, ins, outs, 1, nb);
        for (i = 0; i < nb; i++) out[t + i] = o0[i];
        t += nb;
    }
}

static double rms_range(const float* x, long s, long n)
{
    double e = 0.0;
    long i, cnt = 0;
    for (i = s; i < n; i++) { e += (double)x[i] * (double)x[i]; cnt++; }
    return (cnt > 0) ? sqrt(e / (double)cnt) : 0.0;
}

/* L2: Dry/Wet 50/50 phasenrichtig (kein Kammfilter) fuer zwei FFT-Groessen. */
static void test_l2(void)
{
    static const int ffts[2] = { 2048, 4096 };
    int k;
    for (k = 0; k < 2; k++) {
        int fft = ffts[k];
        PL_PolyEngine* e = pl_poly_engine_create();
        long N = 2L * SR;
        float* out = (float*)calloc((size_t)N, sizeof(float));
        long lagDry, lagWet;
        int reported;
        double ri, ro, db;
        char name[96], det[160];

        pl_poly_engine_set_fft_size(e, fft, 4);
        pl_poly_engine_prepare(e, SR, 1, 512);
        pl_poly_engine_set_max_voices(e, 1);
        reported = pl_poly_engine_get_latency(e);

        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_note_on(e, 57, 100);   /* Note fuellt den Wet-Pfad */
        poly_render(e, gen_imp, 4L * fft, out);
        lagWet = first_onset(out, 4L * fft);

        pl_poly_engine_reset(e);
        pl_poly_engine_set_dry_wet(e, 0.0f);
        poly_render(e, gen_imp, 4L * fft, out);
        lagDry = first_onset(out, 4L * fft);

        /* Frischer Engine-Zustand fuer die Pegelmessung (kein Impuls-Rest). */
        pl_poly_engine_destroy(&e);
        e = pl_poly_engine_create();
        pl_poly_engine_set_fft_size(e, fft, 4);
        pl_poly_engine_prepare(e, SR, 1, 512);
        pl_poly_engine_set_max_voices(e, 1);
        pl_poly_engine_set_dry_wet(e, 0.5f);
        pl_poly_engine_note_on(e, 57, 100);   /* klingende Note -> Wet aktiv */
        poly_render(e, gen_sine, N, out);
        ri = 0.3 / sqrt(2.0);
        ro = rms_range(out, (long)reported + 8000, N);
        db = 20.0 * log10((ro + 1e-12) / (ri + 1e-12));

        snprintf(name, sizeof(name), "L2 PDC Dry/Wet 50/50 FFT=%d", fft);
        snprintf(det, sizeof(det),
                 "lagDry=%ld lagWet=%ld reported=%d, Pegel=%.3f dB",
                 lagDry, lagWet, reported, db);
        check(lagDry == reported && lagWet == reported && fabs(db) <= 0.1,
              name, det);

        pl_poly_engine_destroy(&e);
        free(out);
    }
}

/* L3: Re-Init im Betrieb -> Latenz sofort korrekt, Dry-Ring phasenrichtig,
 * MIDI-Ring ohne Verlust nach Latenzwechsel. */
static void test_l3(void)
{
    {
        void* h = NULL;
        int ok = 1;
        pitch_shifter_create(&h);
        pitch_shifter_init(h, SR);
        pitch_shifter_setNumChannels(h, 1);
        pitch_shifter_setFFTSizeOption(h, PITCH_SHIFTER_FFTSIZE_4096);
        pitch_shifter_setOSampOption(h, PITCH_SHIFTER_OSAMP_4);
        pitch_shifter_initCodec(h);
        if (pitch_shifter_getProcessingDelay(h) != 4224) ok = 0;

        pitch_shifter_setFFTSizeOption(h, PITCH_SHIFTER_FFTSIZE_1024);
        if (pitch_shifter_getProcessingDelay(h) != 1152) ok = 0;
        pitch_shifter_initCodec(h);
        if (pitch_shifter_getProcessingDelay(h) != 1152) ok = 0;

        pitch_shifter_setFFTSizeOption(h, PITCH_SHIFTER_FFTSIZE_8192);
        if (pitch_shifter_getProcessingDelay(h) != 8320) ok = 0;
        pitch_shifter_destroy(&h);
        check(ok, "L3 Codec-Re-Init Latenz sofort korrekt",
              "4096->4224, 1024->1152, 8192->8320");
    }

    {
        PL_PolyEngine* e = pl_poly_engine_create();
        long N = 30000;
        float* out = (float*)calloc((size_t)N, sizeof(float));
        long lag;
        int ok = 1;

        pl_poly_engine_set_fft_size(e, 4096, 4);
        pl_poly_engine_prepare(e, SR, 1, 512);
        if (pl_poly_engine_get_latency(e) != 4224) ok = 0;
        pl_poly_engine_set_dry_wet(e, 0.0f);
        poly_render(e, gen_imp, N, out);
        lag = first_onset(out, N);
        if (lag != 4224) ok = 0;

        pl_poly_engine_set_fft_size(e, 2048, 4);
        pl_poly_engine_prepare(e, SR, 1, 512);
        if (pl_poly_engine_get_latency(e) != 2176) ok = 0;
        pl_poly_engine_set_dry_wet(e, 0.0f);
        poly_render(e, gen_imp, N, out);
        lag = first_onset(out, N);
        if (lag != 2176) ok = 0;

        pl_poly_engine_destroy(&e);
        free(out);
        check(ok, "L3 Poly-Re-Init Dry-Ring phasenrichtig",
              "4096->lag 4224, 2048->lag 2176");
    }

    {
        PL_MidiDelay* md = pl_midi_delay_create(32);
        PL_MidiEvent ev, out[8];
        int offs[8];
        int n, ok = 1;

        memset(&ev, 0, sizeof ev);
        ev.type = PL_MIDI_NOTE_ON; ev.channel = 1; ev.note = 69; ev.velocity = 100;
        pl_midi_delay_set_delay(md, 4224);
        pl_midi_delay_push(md, 0, &ev);

        pl_midi_delay_set_delay(md, 2176);
        n = pl_midi_delay_pop(md, 0, 10000, out, offs, 8);
        if (n != 1 || out[0].type != PL_MIDI_NOTE_ON || offs[0] != 2176) ok = 0;

        ev.type = PL_MIDI_NOTE_OFF;
        pl_midi_delay_push(md, 10000, &ev);
        n = pl_midi_delay_pop(md, 10000, 5000, out, offs, 8);
        if (n != 1 || out[0].type != PL_MIDI_NOTE_OFF) ok = 0;

        pl_midi_delay_destroy(&md);
        check(ok, "L3 MIDI-Remap nach Latenzwechsel",
              "NOTE_ON@2176, NOTE_OFF geliefert");
    }
}

/* ------------------------------------------------------------------ */
/*                              main                                  */
/* ------------------------------------------------------------------ */

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

/* ------------------------------------------------------------------ */
/*         Golden-Baseline der gemeldeten Latenz (WP-01)              */
/* ------------------------------------------------------------------ */

static int case_index(int fi, int oi, int mi)
{
    return (fi * N_OVS_OPTS + oi) * N_MODES + mi;
}

static int mode_index(const char* name)
{
    int i;
    for (i = 0; i < N_MODES; i++)
        if (strcmp(name, k_modenames[i]) == 0)
            return i;
    return -1;
}

/* Datei kann per Umgebungsvariable ueberschrieben werden (z. B. fuer einen
 * Vergleichslauf in ein temporaeres Verzeichnis). */
static const char* baseline_path(void)
{
    const char* env = getenv("PL_LATENCY_BASELINE");
    return (env != NULL && env[0] != '\0') ? env : PL_LATENCY_BASELINE;
}

/* Schreibt die Golden-Datei. Nur ueber PL_UPDATE_BASELINES=1 aufrufen. */
static int write_baseline(const char* path, const int* reported)
{
    FILE* f = fopen(path, "w");
    int fi, oi, mi;
    int ok;

    if (f == NULL) {
        printf("[FAIL] L1-Baseline: kann nicht schreiben: %s\n", path);
        return 1;
    }

    fprintf(f, "# PitchLab Latenz-Baseline (Golden) - gemeldete Latenz in Samples\n");
    fprintf(f, "# Formatversion: %d\n", PL_BASELINE_FORMAT_VERSION);
    fprintf(f, "# Erzeugt von tests/latency_matrix_test.c, SR=%d, Frame=%d.\n",
            SR, FRAME);
    fprintf(f, "# Regenerieren (explizit): PL_UPDATE_BASELINES=1 ./pl_latency_matrix_test\n");
    fprintf(f, "# Format: eine Zeile je Fall: fft=<n> ovs=<n> mode=<NAME> latency=<samples>\n");
    fprintf(f, "#\n");
    fprintf(f, "# Nicht enthalten: die Kanalvariante (mono/stereo). Grund: die\n");
    fprintf(f, "# gemeldete Latenz ist kanalunabhaengig (identisch fuer 1 und 2\n");
    fprintf(f, "# Kanaele); eine Kanal-Dimension waere nur eine Duplizierung.\n");
    fprintf(f, "#\n");
    fprintf(f, "# Hinweis MIDI_POLY: fft/ovs wirken im Poly-Pfad nicht auf die\n");
    fprintf(f, "# gemeldete Latenz (Engine fest 4096/4); die Zeilen sind daher\n");
    fprintf(f, "# identisch, bleiben aber aufgenommen, weil der Test diese\n");
    fprintf(f, "# Kombinationen ausweist.\n");
    fprintf(f, "#\n");
    fprintf(f, "# Quelle der Werte: pitch_shifter_getProcessingDelay (FREE/MIDI_MONO)\n");
    fprintf(f, "# bzw. pl_poly_engine_get_latency (MIDI_POLY) - exakt wie im Test.\n");

    for (fi = 0; fi < N_FFT_OPTS; fi++)
        for (oi = 0; oi < N_OVS_OPTS; oi++)
            for (mi = 0; mi < N_MODES; mi++)
                fprintf(f, "fft=%d ovs=%d mode=%s latency=%d\n",
                        k_ffts[fi], k_osamps[oi], k_modenames[mi],
                        reported[case_index(fi, oi, mi)]);

    ok = (fclose(f) == 0);
    printf("[INFO] L1-Baseline neu geschrieben: %s (%d Faelle)\n",
           path, N_CASES);
    return ok ? 0 : 1;
}

typedef struct {
    int fft;
    int ovs;
    int mode;
    int latency;
    int used;
} BaselineEntry;

/* Liest die Golden-Datei. Rueckgabe: Anzahl Eintraege oder -1 bei Fehler. */
static int load_baseline(const char* path, BaselineEntry* entries, int max)
{
    FILE* f = fopen(path, "r");
    char line[256];
    int n = 0;

    if (f == NULL)
        return -1;

    while (fgets(line, sizeof(line), f) != NULL) {
        int fft, ovs, lat;
        char mode[32];

        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;
        if (sscanf(line, "fft=%d ovs=%d mode=%31s latency=%d",
                   &fft, &ovs, mode, &lat) == 4) {
            if (n < max) {
                entries[n].fft = fft;
                entries[n].ovs = ovs;
                entries[n].mode = mode_index(mode);
                entries[n].latency = lat;
                entries[n].used = 0;
                n++;
            }
        }
    }
    fclose(f);
    return n;
}

/* Vergleicht die im Lauf ermittelten Werte mit der Golden-Datei. */
static void verify_baseline(const char* path, const int* reported)
{
    BaselineEntry exp[N_CASES];
    const int n = load_baseline(path, exp, N_CASES);
    int fails = 0;
    int i, j;

    if (n < 0) {
        char det[256];
        snprintf(det, sizeof(det),
                 "Golden-Datei nicht lesbar: %s (Regenerieren mit "
                 "PL_UPDATE_BASELINES=1)", path);
        check(0, "L1-Baseline vorhanden", det);
        return;
    }

    for (i = 0; i < N_CASES; i++) {
        const int fi = i / (N_OVS_OPTS * N_MODES);
        const int rem = i % (N_OVS_OPTS * N_MODES);
        const int oi = rem / N_MODES;
        const int mi = rem % N_MODES;
        char label[96];
        int found = -1;

        snprintf(label, sizeof(label), "fft=%d ovs=%d mode=%s",
                 k_ffts[fi], k_osamps[oi], k_modenames[mi]);

        for (j = 0; j < n; j++) {
            if (!exp[j].used && exp[j].fft == k_ffts[fi]
                && exp[j].ovs == k_osamps[oi] && exp[j].mode == mi) {
                found = j;
                break;
            }
        }

        if (found < 0) {
            char det[192];
            snprintf(det, sizeof(det),
                     "Fall %s fehlt in %s", label, path);
            check(0, "L1-Baseline Latenz", det);
            fails++;
        } else {
            exp[found].used = 1;
            if (exp[found].latency != reported[i]) {
                char det[192];
                snprintf(det, sizeof(det),
                         "Fall %s: erwartet %d, gefunden %d",
                         label, exp[found].latency, reported[i]);
                check(0, "L1-Baseline Latenz", det);
                fails++;
            }
        }
    }

    for (j = 0; j < n; j++) {
        if (!exp[j].used) {
            char det[192];
            snprintf(det, sizeof(det),
                     "Baseline-Eintrag fft=%d ovs=%d mode=%s hat keinen Testfall",
                     exp[j].fft, exp[j].ovs,
                     (exp[j].mode >= 0) ? k_modenames[exp[j].mode] : "?");
            check(0, "L1-Baseline Latenz", det);
            fails++;
        }
    }

    if (fails == 0)
        check(1, "L1-Baseline Latenz", "alle Faelle wie Golden");
}

int main(void)
{
    int fi, oi, mi, ch;
    int l1_fail = 0;
    int l1_formula_fail = 0;
    /* Gemeldete Latenz je Fall (Golden-Referenz), einmal pro (fft,ovs,mode). */
    int reported_cases[N_CASES];
    int i;

    for (i = 0; i < N_CASES; i++)
        reported_cases[i] = -1;

    printf("PitchLab Latenz-Matrix (L1), SR=%d, Frame=%d\n", SR, FRAME);
    printf("%-9s %-3s %-5s %-4s | %10s %10s %8s | %s\n",
           "FFT", "os", "mode", "ch", "reported", "actual", "diff", "centroid");
    printf("------------------------------------------------------------------------------------\n");

    for (fi = 0; fi < N_FFT_OPTS; fi++) {
        for (oi = 0; oi < N_OVS_OPTS; oi++) {
            for (mi = 0; mi < N_MODES; mi++) {
                for (ch = 1; ch <= 2; ch++) {
                    int fft = k_ffts[fi];
                    int osamp = k_osamps[oi];
                    long actual;
                    int reported;
                    char label[96];

                    if (mi == 2) {
                        /* Poly-Engine: effektive FFT wird aus der tatsaechlich
                         * konfigurierten Engine gelesen (PL_POLY_FFT_SIZE).
                         * Die Matrix-Zeile wird fuer jede FFT-Option
                         * ausgewiesen, obwohl die Engine aktuell fest mit
                         * PL_POLY_FFT_SIZE laeuft (Anbindung der User-FFT:
                         * WP-26). Die gemeldete Latenz MUSS daher aus der
                         * effektiven Poly-FFT folgen, nicht aus dem
                         * Matrix-fft. */
                        const float* tmpL;
                        long n;
                        float* aL;
                        double centroid;
                        int polyFft = 0;
                        int polyReported = 0;
                        actual = poly_onset(ch, &tmpL, &n, &aL, &polyFft,
                                            &polyReported);
                        reported = polyReported;
                        centroid = energy_centroid(tmpL, n);
                        free(aL);
                        snprintf(label, sizeof(label),
                                 "%-9d %-3d %-9s %-2d | %10d %10ld %8ld | %8.1f",
                                 fft, osamp, k_modenames[mi], ch, reported, actual,
                                 (long)reported - actual, centroid);
                        printf("%s\n", label);
                        if (ch == 1)
                            reported_cases[case_index(fi, oi, mi)] = reported;
                        if (reported != actual) l1_fail++;
                        /* Poly-Meldung == zentrale Formel fuer die effektive
                         * Poly-FFT (kein fixer Zahlenwert). */
                        if (reported != pl_latency_samples(polyFft))
                            l1_formula_fail++;
                    } else {
                        const float* oL;
                        const float* oR;
                        long n;
                        float *aL, *aR;
                        double centroid;
                        actual = codec_onset(fft, osamp, ch, &oL, &oR, &n, &aL, &aR);
                        reported = codec_reported(fft, osamp, ch);
                        centroid = energy_centroid(oL, n);
                        free(aL); free(aR);
                        snprintf(label, sizeof(label),
                                 "%-9d %-3d %-9s %-2d | %10d %10ld %8ld | %8.1f",
                                 fft, osamp, k_modenames[mi], ch, reported, actual,
                                 (long)reported - actual, centroid);
                        printf("%s\n", label);
                        if (ch == 1)
                            reported_cases[case_index(fi, oi, mi)] = reported;
                        if (reported != actual) l1_fail++;
                        /* Mono-Meldung == zentrale Formel fuer diese FFT. */
                        if (reported != pl_latency_samples(fft))
                            l1_formula_fail++;
                    }
                }
            }
        }
    }

    printf("------------------------------------------------------------------------------------\n");

    /* Golden-Vergleich der gemeldeten Latenz (Ergaenzung, kein Ersatz der
       bestehenden L1-Assertion). Regenerierung nur explizit ueber
       PL_UPDATE_BASELINES=1; im ctest-Lauf ist die Variable nicht gesetzt. */
    {
        const char* path = baseline_path();
        const char* upd = getenv("PL_UPDATE_BASELINES");
        if (upd != NULL && strcmp(upd, "1") == 0) {
            if (write_baseline(path, reported_cases) != 0)
                check(0, "L1-Baseline Regenerierung",
                      "Datei konnte nicht geschrieben werden");
        } else {
            verify_baseline(path, reported_cases);
        }
    }

    /* Original-SPARTA-Engine: gemeldet (Original-Formel) vs. tatsaechlich. */
    printf("\nOriginal-SPARTA-Engine (gemeldet = %d+FFT-FFT/osamp, tatsaechlich gemessen):\n", FRAME);
    printf("%-9s %-3s | %10s %10s %8s\n", "FFT", "os", "reported", "actual", "diff");
    for (fi = 0; fi < N_FFT_OPTS; fi++) {
        for (oi = 0; oi < N_OVS_OPTS; oi++) {
            int fft = k_ffts[fi];
            int osamp = k_osamps[oi];
            int rep = FRAME + fft - fft / osamp;
            long act = ref_onset(fft, osamp, 1);
            printf("%-9d %-3d | %10d %10ld %8ld\n",
                   fft, osamp, rep, act, (long)rep - act);
        }
    }

    check(l1_fail == 0, "L1 gemeldet == tatsaechlich (alle Kombinationen)",
          l1_fail == 0 ? "alle Zeilen deckungsgleich"
                       : "mindestens eine Zeile weicht ab");
    check(l1_formula_fail == 0,
          "L1 gemeldet == pl_latency_samples(FFT) (Mono+Poly)",
          l1_formula_fail == 0
              ? "Mono gegen Matrix-FFT, Poly gegen effektive Poly-FFT"
              : "mindestens eine Meldung folgt nicht der zentralen Formel");

    /* L2: PDC-Konsistenz (Dry/Wet 50/50) fuer zwei FFT-Groessen. */
    test_l2();

    /* L3: Re-Init im Betrieb (sofortige Latenz, Dry-Ring, MIDI-Remap). */
    test_l3();

    printf("\n%s (%d Fehler)\n", (g_fail == 0) ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
