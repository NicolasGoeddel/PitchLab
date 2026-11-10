/*
 * PitchLab - deterministischer Nachweis der Analyse-Leerlauf-Einsparung.
 *
 * Reines C11, keine Zeitmessung. Prueft die beiden verhaltensneutralen
 * Performance-Massnahmen (Stille-Kurzschluss im Detektor, Durchsetzung des
 * Router-Plans im Analyseblock) ueber Zaehler:
 *
 *   L1 Stille (Detektor):   200 Bloecke Stille -> frames_total > 0,
 *                           frames_skipped_silence == frames_total,
 *                           frames_expensive == 0.
 *   L2 Signal (Detektor):   Sinus 220 Hz oberhalb des Gates ->
 *                           frames_skipped_silence == 0, frames_expensive > 0
 *                           (der Kurzschluss ist nicht ueberaggressiv).
 *   L3 Plan (Instanz):      FREE/MIDI_MONO/MIDI_POLY -> det2Runs == 0;
 *                           REFERENCE -> det2Runs > 0 und reftRuns > 0.
 *   L4 Verhaltensneutral:   dieselben Szenen durch pl_instance -> Ausgabe
 *                           endlich, keine Spruenge. Zusaetzlich die
 *                           RT-Guard-Pruefung ueber process() (die neuen
 *                           Zaehler duerfen keine Allokation/Locks einfuehren).
 *
 * Die bestehenden Golden-Dateien (instance_render, mono_chain, latency_matrix,
 * offline_render, params_contract) werden von DIESEM Test nicht beruehrt; ihr
 * unveraenderter Stand wird ueber die jeweiligen ctest-Eintraege geprueft.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_rt_guard.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PL_AL_SR      ( 48000 )
#define PL_AL_BLOCK   ( 256 )
#define PL_AL_BLOCKS  ( 200 )

static int g_failures = 0;

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    return ok ? 0 : 1;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* 0 = Stille, 1 = Sinus 220 Hz (Amplitude 0.30), phase stetig ueber Bloecke. */
static void fill_signal(float* buf, int n, long pos, int kind)
{
    int i;
    for (i = 0; i < n; i++) {
        if (kind == 0)
            buf[i] = 0.0f;
        else
            buf[i] = (float)(0.30 * sin(2.0 * M_PI * 220.0
                                         * (double)(pos + i) / (double)PL_AL_SR));
    }
}

/* ------------------------------------------------------------------ */
/* L1/L2: Detektor direkt                                             */
/* ------------------------------------------------------------------ */
static void feed_detector(PL_PitchDetector* d, int kind,
                          PL_PitchDetectStats* out)
{
    float buf[PL_AL_BLOCK];
    long pos = 0;
    int b;

    for (b = 0; b < PL_AL_BLOCKS; b++) {
        fill_signal(buf, PL_AL_BLOCK, pos, kind);
        (void)pl_pitch_detect_process(d, buf, PL_AL_BLOCK, NULL, NULL);
        pos += PL_AL_BLOCK;
    }
    pl_pitch_detect_get_stats(d, out);
}

static int test_silence_shortcut(void)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    PL_PitchDetectStats st;
    char buf[192];
    int f = 0;

    if (d == NULL)
        return report("L1", 0, "Detektor nicht erzeugt");
    pl_pitch_detect_prepare(d, (double)PL_AL_SR);

    feed_detector(d, 0, &st);

    snprintf(buf, sizeof(buf),
             "total=%llu skipped=%llu expensive=%llu",
             st.framesTotal, st.framesSkippedSilence, st.framesExpensive);
    f += report("L1", st.framesTotal > 0
                      && st.framesSkippedSilence == st.framesTotal
                      && st.framesExpensive == 0, buf);
    f += report("L1b", st.framesTotal
                       == st.framesSkippedSilence + st.framesExpensive,
                "Invariante total == skipped + expensive");

    pl_pitch_detect_destroy(&d);
    return f;
}

static int test_signal_expensive(void)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    PL_PitchDetectStats st;
    char buf[192];
    int f = 0;

    if (d == NULL)
        return report("L2", 0, "Detektor nicht erzeugt");
    pl_pitch_detect_prepare(d, (double)PL_AL_SR);

    feed_detector(d, 1, &st);

    snprintf(buf, sizeof(buf),
             "total=%llu skipped=%llu expensive=%llu",
             st.framesTotal, st.framesSkippedSilence, st.framesExpensive);
    f += report("L2", st.framesSkippedSilence == 0 && st.framesExpensive > 0,
                buf);

    pl_pitch_detect_destroy(&d);
    return f;
}

/* ------------------------------------------------------------------ */
/* L3/L4: Instanz (Router-Plan + Verhaltensneutralitaet)              */
/* ------------------------------------------------------------------ */

typedef struct {
    int    mode;
    int    kind;            /* 0 = Stille, 1 = Sinus */
    /* Ergebnis */
    int    finite;          /* alle Ausgangssamples endlich                */
    double peak;            /* max |x|                                    */
    double maxJump;         /* max |x[n] - x[n-1]| ueber den Lauf          */
    unsigned long long det2Runs;
    unsigned long long reftRuns;
} AlCaseResult;

static void run_instance_case(AlCaseResult* r, int mode, int kind, int useGuard)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in0[PL_AL_BLOCK];
    float in1[PL_AL_BLOCK];
    float out0[PL_AL_BLOCK];
    float out1[PL_AL_BLOCK];
    const float* pin[2];
    float* pout[2];
    long pos = 0;
    int b, i;
    int guardOK = 1;

    memset(r, 0, sizeof(*r));
    r->mode = mode;
    r->kind = kind;
    r->finite = 1;

    block_defaults(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)mode;
    pb.value[PL_PARAM_DRY_WET]      = 100.0f;

    inst = pl_instance_create();
    if (inst == NULL) {
        r->finite = 0;
        return;
    }
    if (pl_instance_prepare(inst, (double)PL_AL_SR, PL_AL_BLOCK, 2, 2, &pb)
        != 0) {
        pl_instance_destroy(&inst);
        r->finite = 0;
        return;
    }

    pin[0] = in0;
    pin[1] = in1;
    pout[0] = out0;
    pout[1] = out1;

    if (useGuard) {
        pl_rt_guard_reset();
        pl_rt_guard_enter("analysis_load instanz process");
    }

    for (b = 0; b < PL_AL_BLOCKS; b++) {
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        float prev = 0.0f;

        fill_signal(in0, PL_AL_BLOCK, pos, kind);
        memcpy(in1, in0, sizeof(in1));

        pb.generation++;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, (const float* const*)pin, pout, 2, 2,
                            PL_AL_BLOCK, NULL, 0, oev,
                            PL_INSTANCE_MAX_OUT_EVENTS, &no);

        for (i = 0; i < PL_AL_BLOCK; i++) {
            const float x = out0[i];
            double ax, jump;
            if (!isfinite(x)) {
                r->finite = 0;
                continue;
            }
            ax = fabs((double)x);
            if (ax > r->peak)
                r->peak = ax;
            jump = fabs((double)x - (double)prev);
            if (jump > r->maxJump)
                r->maxJump = jump;
            prev = x;
        }
        pos += PL_AL_BLOCK;
    }

    if (useGuard) {
        pl_rt_guard_exit();
        guardOK = (pl_rt_guard_violation_count() == 0);
    }

    {
        PL_InstanceAnalysisStats ast;
        pl_instance_analysis_stats(inst, &ast);
        r->det2Runs = ast.det2Runs;
        r->reftRuns = ast.reftRuns;
    }

    pl_instance_destroy(&inst);

    if (!guardOK) {
        /* ueber maxJump-Sentinel nach aussen tragen */
        r->finite = 0;
    }
}

static int test_plan_enforced(void)
{
    static const int modes[4] = {
        PL_SRC_FREE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY, PL_SRC_REFERENCE
    };
    static const char* names[4] = {
        "FREE", "MIDI_MONO", "MIDI_POLY", "REFERENCE"
    };
    int f = 0;
    int m;

    for (m = 0; m < 4; m++) {
        AlCaseResult r;
        char buf[192];
        int expectDet2;

        run_instance_case(&r, modes[m], 0, 0);
        expectDet2 = (modes[m] == PL_SRC_REFERENCE);

        snprintf(buf, sizeof(buf),
                 "%s: det2Runs=%llu reftRuns=%llu (erwartet %s)",
                 names[m], r.det2Runs, r.reftRuns,
                 expectDet2 ? "> 0" : "== 0");

        if (expectDet2)
            f += report("L3", r.det2Runs > 0 && r.reftRuns > 0, buf);
        else
            f += report("L3", r.det2Runs == 0 && r.reftRuns == 0, buf);
    }
    return f;
}

static int test_neutral_instance(void)
{
    static const int modes[4] = {
        PL_SRC_FREE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY, PL_SRC_REFERENCE
    };
    static const char* names[4] = {
        "FREE", "MIDI_MONO", "MIDI_POLY", "REFERENCE"
    };
    int f = 0;
    int m, k;

    for (m = 0; m < 4; m++) {
        for (k = 0; k < 2; k++) {
            AlCaseResult r;
            char buf[192];
            int ok;

            run_instance_case(&r, modes[m], k, k == 0);
            ok = r.finite
                 && r.peak <= 8.0
                 && r.maxJump <= 4.0;
            snprintf(buf, sizeof(buf),
                     "%s/%s: finit=%d peak=%.4f maxJump=%.4f%s",
                     names[m], (k == 0) ? "still" : "sine",
                     r.finite, r.peak, r.maxJump,
                     (k == 0) ? " (inkl. RT-Guard)" : "");
            f += report("L4", ok, buf);
        }
    }
    return f;
}

int main(void)
{
    printf("analysis_load: Stille-Kurzschluss + Router-Plan (deterministisch)\n");
    printf("  RT-Guard-Mechanismus: %s (verfuegbar=%d)\n",
           pl_rt_guard_mechanism_name(), pl_rt_guard_mechanism_available());

    g_failures += test_silence_shortcut();
    g_failures += test_signal_expensive();
    g_failures += test_plan_enforced();
    g_failures += test_neutral_instance();

    printf("analysis_load: %s (%d Fehler)\n",
           g_failures == 0 ? "OK" : "FEHLER", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
