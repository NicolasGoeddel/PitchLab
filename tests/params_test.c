/*
 * PitchLab - Test fuer den Parameter-Deskriptor (WP-20, Teil A).
 *
 * Reines C. Prueft:
 *  - Anzahl = 19 und feste Reihenfolge der IDs,
 *  - Eindeutigkeit der IDs und rundlaufendes pl_params_find/index_of,
 *  - plausible Ranges/Defaults/Steps (min <= def <= max),
 *  - Choice-Indizes 0..n-1 und die Choice-Strings,
 *  - automatable-Flags gegen die bisherige withAutomatable(false)-Nutzung,
 *  - dass die vereinheitlichte fftSize/oversampling-Abbildung fuer alle
 *    Choice-Indizes exakt dieselben Werte liefert wie beide alten Varianten.
 */
#include "pl_params.h"
#include "pl_harmony.h"      /* PL_HARMONY_MAX_CUSTOM_SLOTS (WP-116) */
#include "pl_voice_pool.h"   /* PL_MAX_VOICES */
#include "pl_formant_weights.h"
#include "pl_beatbox_weights.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

static const char* const kExpectedIds[] = {
    "pitchSemitones", "fftSize", "oversampling", "a4", "fixedReferenceNote", "confidenceGate",
    "pitchThreshold", "midiOutEnabled", "bendRange", "pitchSource", "pitchReference", "glideMs",
    "maxVoices", "voiceMix", "dryWet", "spread", "velocityFloor", "velocityCeiling",
    "engineMotor", /* WP-48b, bewusst am Ende */
    "formantShiftRatio", /* WP-62, bewusst am Ende */
    "formantMix", /* WP-70a, bewusst am Ende */
    "pitchMinHz", "pitchMaxHz", /* WP-62-Rest */
    "lpcOrder", "trackingResponsiveness", /* WP-62-Rest */
    "formantMode", /* WP-61, bewusst am Ende */
    "psyncWindowMs", /* Pitch-Sync FFT, bewusst am Ende */
    "pitchWheelRange", "velocityDepth", "modDepthCents", "aftertouchMode", /* Paket M */
    "multiResShortFft", "multiResSplitHz", /* Paket F.1c */
    "beatboxBypass", /* Paket G */
    "formantModel", /* Paket H */
    /* WP-81a: Skalen-Harmonizer, ausschliesslich am Ende. */
    "harmonyKey", "harmonyScale", "harmonyVoicing", "harmonyTrack",
    /* WP-81b: Chord Hold, ausschliesslich am Ende. */
    "harmonyChordHold",
    /* WP-81c: Choir-Register und Snap/Pull, ausschliesslich am Ende. */
    "harmonyPullSec", "harmonyAvoidLead", "harmonySlot1", "harmonySlot2", "harmonySlot3",
    "harmonySlot4",
    /* WP-81d: vier weitere Custom-Choir-Slots, ausschliesslich am Ende. */
    "harmonySlot5", "harmonySlot6", "harmonySlot7", "harmonySlot8",
    /* WP-81e: Choir Motion. */
    "harmonyMotion",
    /* WP-82: Voice-Humanizing, ausschliesslich am Ende. */
    "humanizeAmount", "humanizeTimingMs", "humanizeDetuneCents", "humanizeScoop",
    "humanizeDynamics",
    /* WP-92: Choir Tone und Portamento, ausschliesslich am Ende (gesamt 59). */
    "choirBassDb", "choirAirDb", "portamentoMode",
    /* WP-95: Detection-Profil und Pegelgate, ausschliesslich am Ende. */
    "detectionProfile", "levelGateDb",
    /* WP-96: Detector Sync und Wet Attack Swell, ausschliesslich am Ende. */
    "detectorSyncMs", "wetAttackSwellMs",
    /* WP-96b: Detector-Sync-Betriebsart, ausschliesslich am Ende. */
    "detectorSyncMode",
    /* WP-97: umschaltbares Verfahren + Input-2-(Sidechain-)Konfiguration,
     * ausschliesslich am Ende (gesamt 70). */
    "pitchDetector", "refPitchDetector", "refDetectionProfile", "refPitchMinHz", "refPitchMaxHz",
    "refLevelGateDb",
    /* WP-98: Formant Spread, ausschliesslich am Ende (gesamt 71). */
    "humanizeFormantSpread",
    /* WP-99: Fixed Stack, ausschliesslich am Ende (gesamt 80). */
    "stackSlot1", "stackSlot2", "stackSlot3", "stackSlot4", "stackSlot5", "stackSlot6",
    "stackSlot7", "stackSlot8", "stackFill",
    /* WP-99c: universeller Attack-Retrigger, ausschliesslich am Ende
     * (gesamt 81). */
    "humanizeRetriggerMs",
    /* WP-100: Voice Unison / Voice-Fill, ausschliesslich am Ende (gesamt 82). */
    "voiceUnison",
    /* WP-110: Voice Character, ausschliesslich am Ende (gesamt 83). */
    "voiceCharacter",
    /* WP-111: Formant Lookahead, ausschliesslich am Ende (gesamt 84). */
    "formantLookahead",
    /* WP-114 / WP-114b: Audio Freeze & Voice ADSR, am Ende (gesamt 95). */
    "freezeActive", "freezeMode", "freezePitchFollow", "freezeXfadePct", "freezeAutoLevel",
    "sustainMode", "freezeMidiCc", "envAttackMs", "envDecayMs", "envSustainPct", "envReleaseMs",
    /* WP-116: Custom-Choir-Slots 9..16, am Ende (gesamt 103). */
    "harmonySlot9", "harmonySlot10", "harmonySlot11", "harmonySlot12", "harmonySlot13",
    "harmonySlot14", "harmonySlot15", "harmonySlot16",
    /* WP-87a: MIDI-Out-Modus und MPE-Bend-Range, am Ende (gesamt 105). */
    "midiOutMode", "mpeOutBendRange",
    /* WP-87b: eingehender MPE-/CLAP-Modus, am Ende (gesamt 106). */
    "mpeInMode"};

static int is_automatable(const char* id)
{
    return strcmp(id, "pitchSemitones") == 0
        || strcmp(id, "midiOutEnabled") == 0
        || strcmp(id, "glideMs") == 0
        || strcmp(id, "dryWet") == 0
        || strcmp(id, "spread") == 0
        || strcmp(id, "velocityFloor") == 0
        || strcmp(id, "velocityCeiling") == 0
        || strcmp(id, "formantShiftRatio") == 0
        || strcmp(id, "formantMix") == 0
        || strcmp(id, "trackingResponsiveness") == 0
        || strcmp(id, "velocityDepth") == 0
        || strcmp(id, "modDepthCents") == 0
        || strcmp(id, "multiResSplitHz") == 0
        || strcmp(id, "harmonyKey") == 0
        || strcmp(id, "harmonyScale") == 0
        || strcmp(id, "harmonyVoicing") == 0
        || strcmp(id, "harmonyTrack") == 0
        || strcmp(id, "harmonyChordHold") == 0
        || strcmp(id, "harmonyPullSec") == 0
        || strcmp(id, "harmonyAvoidLead") == 0
        || strcmp(id, "harmonySlot1") == 0
        || strcmp(id, "harmonySlot2") == 0
        || strcmp(id, "harmonySlot3") == 0
        || strcmp(id, "harmonySlot4") == 0
        || strcmp(id, "harmonySlot5") == 0
        || strcmp(id, "harmonySlot6") == 0
        || strcmp(id, "harmonySlot7") == 0
        || strcmp(id, "harmonySlot8") == 0
        || strcmp(id, "harmonyMotion") == 0
        || strcmp(id, "humanizeAmount") == 0
        || strcmp(id, "humanizeTimingMs") == 0
        || strcmp(id, "humanizeDetuneCents") == 0
        || strcmp(id, "humanizeScoop") == 0
        || strcmp(id, "humanizeDynamics") == 0
        || strcmp(id, "humanizeFormantSpread") == 0
        || strcmp(id, "humanizeRetriggerMs") == 0
        || strcmp(id, "stackSlot1") == 0
        || strcmp(id, "stackSlot2") == 0
        || strcmp(id, "stackSlot3") == 0
        || strcmp(id, "stackSlot4") == 0
        || strcmp(id, "stackSlot5") == 0
        || strcmp(id, "stackSlot6") == 0
        || strcmp(id, "stackSlot7") == 0
        || strcmp(id, "stackSlot8") == 0
        || strcmp(id, "stackFill") == 0
        || strcmp(id, "choirBassDb") == 0
        || strcmp(id, "choirAirDb") == 0
        || strcmp(id, "levelGateDb") == 0
        || strcmp(id, "wetAttackSwellMs") == 0
        || strcmp(id, "refLevelGateDb") == 0
        || strcmp(id, "voiceUnison") == 0
        || strcmp(id, "voiceCharacter") == 0
        || strcmp(id, "freezeActive") == 0
        || strcmp(id, "freezeXfadePct") == 0
        || strcmp(id, "freezeAutoLevel") == 0
        || strcmp(id, "envAttackMs") == 0
        || strcmp(id, "envDecayMs") == 0
        || strcmp(id, "envSustainPct") == 0
        || strcmp(id, "envReleaseMs") == 0
        || strcmp(id, "harmonySlot9") == 0
        || strcmp(id, "harmonySlot10") == 0
        || strcmp(id, "harmonySlot11") == 0
        || strcmp(id, "harmonySlot12") == 0
        || strcmp(id, "harmonySlot13") == 0
        || strcmp(id, "harmonySlot14") == 0
        || strcmp(id, "harmonySlot15") == 0
        || strcmp(id, "harmonySlot16") == 0;
}

static int strings_equal(const char* const* a, int na,
                         const char* const* b, int nb)
{
    int i;
    if (na != nb)
        return 0;
    for (i = 0; i < na; ++i) {
        if (strcmp(a[i], b[i]) != 0)
            return 0;
    }
    return 1;
}

int main(void)
{
    static const char* const fftChoices[] =
        { "1024", "2048", "4096", "8192" };
    static const char* const osampChoices[] = { "4x", "8x" };
    static const char* const sourceChoices[] =
        { "Free", "Sidechain", "MIDI Mono", "MIDI Poly", "Scale", "MIDI Chord",
          "Fixed Stack" };
    static const char* const refChoices[] =
        { "Target Note", "Fixed Root" };
    static const char* const mixChoices[] =
        { "1/N", "1/sqrt(N)", "Auto AGC" };
    static const char* const motorChoices[] =
        { "Phase Vocoder", "PSOLA", "Pitch-Sync FFT", "WSOLA", "Multi-Res FFT" };
    /* Paket H: NN-Variante entfernt; Modellwahl ist das neue `formantModel`. */
    static const char* const formantModeChoices[] =
        { "Off", "Preserve", "Flatten" };
    static const char* const aftertouchModeChoices[] =
        { "Off", "Gain", "Vibrato" };
    static const char* const multiResShortFftChoices[] =
        { "Auto", "512", "1024", "2048" };

    const int expectedCount = (int)(sizeof(kExpectedIds) / sizeof(kExpectedIds[0]));
    int i, j;

    printf("params_descriptor: Start\n");

    /* --- Anzahl und Reihenfolge --------------------------------------- */
    CHECK(expectedCount == 106); /* WP-81a..WP-116 + WP-87a/b */
    CHECK(pl_params_count() == 106);
    CHECK(pl_params_count() == expectedCount);

    /* WP-87a: MIDI-Out-Modus und MPE-Bend-Range (Indizes 103/104). */
    {
        static const char* const modeChoices[] =
            { "Pitch Detect", "Voices (MIDI)", "Voices (MPE)" };
        const PL_ParamDesc* d = pl_params_find("midiOutMode");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->min == 0.0 && d->max == 2.0 && d->def == 0.0);
        CHECK(d && d->step == 1.0 && d->automatable == 0);
        CHECK(d && strcmp(d->label, "MIDI Out Mode") == 0);
        CHECK(d && strcmp(d->uiGroup, "MIDI") == 0);
        CHECK(d && d->doc != NULL && d->doc[0] != '\0');
        if (d && d->doc != NULL) {
            CHECK(strstr(d->doc, "Voices (MPE)") != NULL);
        }
        CHECK(d && strings_equal(d->choices, d->nChoices, modeChoices, 3));
        CHECK(strcmp(pl_params_choice_label(PL_PARAM_MIDI_OUT_MODE, 2),
                     "Voices (MPE)") == 0);
        CHECK(pl_params_index_of("midiOutMode") == 103);
        CHECK(pl_params_index_of("midiOutMode") == PL_PARAM_MIDI_OUT_MODE);
        CHECK(pl_params_target(PL_PARAM_MIDI_OUT_MODE) == PL_TARGET_MIDI_OUT);

        d = pl_params_find("mpeOutBendRange");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_INT);
        CHECK(d && d->min == 1.0 && d->max == 96.0 && d->def == 48.0);
        CHECK(d && d->step == 1.0 && d->automatable == 0);
        CHECK(d && strcmp(d->label, "MPE Out Bend") == 0);
        CHECK(d && strcmp(d->unit, "st") == 0);
        CHECK(d && strcmp(d->uiGroup, "MIDI") == 0);
        CHECK(d && d->choices == NULL && d->nChoices == 0);
        CHECK(pl_params_index_of("mpeOutBendRange") == 104);
        CHECK(pl_params_index_of("mpeOutBendRange")
              == PL_PARAM_MPE_OUT_BEND_RANGE);
        CHECK(pl_params_target(PL_PARAM_MPE_OUT_BEND_RANGE)
              == PL_TARGET_MIDI_OUT);
    }

    /* WP-87b: MPE In mode (index 105, choices Auto / MPE 48 / 24 / 12 st). */
    {
        static const char* const inModeChoices[] = {"Auto", "MPE 48 st", "MPE 24 st", "MPE 12 st"};
        const PL_ParamDesc* d = pl_params_find("mpeInMode");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->min == 0.0 && d->max == 3.0 && d->def == 0.0);
        CHECK(d && d->step == 1.0 && d->automatable == 0);
        CHECK(d && strcmp(d->label, "MPE In") == 0);
        CHECK(d && strcmp(d->uiGroup, "MIDI") == 0);
        CHECK(d && d->choices != NULL && d->nChoices == 4);
        CHECK(d && strings_equal(d->choices, d->nChoices, inModeChoices, 4));
        CHECK(pl_params_choice_label(PL_PARAM_MPE_IN_MODE, 0) != NULL &&
              strcmp(pl_params_choice_label(PL_PARAM_MPE_IN_MODE, 0), "Auto") == 0);
        CHECK(pl_params_index_of("mpeInMode") == 105);
        CHECK(pl_params_index_of("mpeInMode") == PL_PARAM_MPE_IN_MODE);
        CHECK(pl_params_target(PL_PARAM_MPE_IN_MODE) == PL_TARGET_POLY_ENGINE);
    }

    /* WP-98/WP-99c: Metadaten des Formant-Spread-Parameters (0..50 %). */
    {
        const PL_ParamDesc* d = pl_params_find("humanizeFormantSpread");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 50.0 && d->def == 0.0);
        CHECK(d && d->step == 0.5);
        CHECK(d && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Formant Spread") == 0);
        CHECK(pl_params_target(PL_PARAM_HUMANIZE_FORMANT_SPREAD)
              == PL_TARGET_POLY_ENGINE);
    }

    /* WP-100: Voice Unison (Index 81, Default Off 1x = bit-identisch). */
    {
        static const char* const uniChoices[] =
            { "Off (1x)", "2x", "3x", "4x", "Fill" };
        const PL_ParamDesc* d = pl_params_find("voiceUnison");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->min == 0.0 && d->max == 4.0 && d->def == 0.0);
        CHECK(d && d->step == 1.0 && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Voice Unison") == 0);
        CHECK(d && strcmp(d->uiGroup, "Mix") == 0);
        CHECK(d && strings_equal(d->choices, d->nChoices, uniChoices, 5));
        CHECK(pl_params_index_of("voiceUnison") == 81);
        CHECK(pl_params_choice_label(PL_PARAM_VOICE_UNISON, 4) != NULL
              && strcmp(pl_params_choice_label(PL_PARAM_VOICE_UNISON, 4),
                        "Fill") == 0);
        CHECK(pl_params_target(PL_PARAM_VOICE_UNISON) == PL_TARGET_POLY_ENGINE);
    }

    /* WP-110b: Voice Character (Index 82, Default 0 % = bit-identisch). */
    {
        const PL_ParamDesc* d = pl_params_find("voiceCharacter");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 100.0 && d->def == 0.0);
        CHECK(d && d->step == 1.0 && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Voice Character") == 0);
        CHECK(d && strcmp(d->unit, "%") == 0);
        CHECK(d && strcmp(d->uiGroup, "Humanize") == 0);
        CHECK(d && d->choices == NULL && d->nChoices == 0);
        CHECK(pl_params_index_of("voiceCharacter") == 82);
        CHECK(pl_params_target(PL_PARAM_VOICE_CHARACTER)
              == PL_TARGET_POLY_ENGINE);
    }

    /* WP-111: Formant Lookahead (Index 83, Bool, Default Off, nicht autom.). */
    {
        const PL_ParamDesc* d = pl_params_find("formantLookahead");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_BOOL);
        CHECK(d && d->min == 0.0 && d->max == 1.0 && d->def == 0.0);
        CHECK(d && d->step == 1.0 && d->automatable == 0);
        CHECK(d && strcmp(d->label, "Formant Lookahead") == 0);
        CHECK(d && strcmp(d->uiGroup, "Formant") == 0);
        CHECK(d && d->choices == NULL && d->nChoices == 0);
        CHECK(pl_params_index_of("formantLookahead") == 83);
        CHECK(pl_params_target(PL_PARAM_FORMANT_LOOKAHEAD)
              == PL_TARGET_POLY_ENGINE);
    }

    /* WP-114 / WP-114b: Audio Freeze & Voice ADSR (Indizes 84..94). */
    {
        static const char* const freezeModeChoices[] =
            { "Smooth Pad", "Phase Loop", "Ping-Pong" };
        static const char* const freezePitchFollowChoices[] =
            { "Frozen", "Live Input" };
        static const char* const sustainModeChoices[] =
            { "Hold Notes", "Freeze" };
        const PL_ParamDesc* d = pl_params_find("freezeActive");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_BOOL && d->def == 0.0);
        CHECK(d && d->automatable == 1);
        CHECK(pl_params_index_of("freezeActive") == 84);
        CHECK(pl_params_target(PL_PARAM_FREEZE_ACTIVE)
              == PL_TARGET_POLY_ENGINE);

        d = pl_params_find("freezeMode");
        CHECK(d != NULL && d->type == PL_PARAM_CHOICE && d->def == 0.0);
        CHECK(d && d->min == 0.0 && d->max == 2.0);
        CHECK(d && d->automatable == 0);
        CHECK(d && strings_equal(d->choices, d->nChoices,
                                 freezeModeChoices, 3));

        d = pl_params_find("freezePitchFollow");
        CHECK(d != NULL && d->type == PL_PARAM_CHOICE && d->def == 0.0);
        CHECK(d && d->min == 0.0 && d->max == 1.0);
        CHECK(d && d->automatable == 0);
        CHECK(d && strings_equal(d->choices, d->nChoices,
                                 freezePitchFollowChoices, 2));
        CHECK(pl_params_index_of("freezePitchFollow") == 86);
        CHECK(pl_params_target(PL_PARAM_FREEZE_PITCH_FOLLOW)
              == PL_TARGET_FACTOR_RESOLVER);

        d = pl_params_find("freezeXfadePct");
        CHECK(d != NULL && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 2.0 && d->max == 50.0 && d->def == 30.0);
        CHECK(d && d->step == 1.0 && d->automatable == 1);
        CHECK(d && strcmp(d->unit, "%") == 0);
        CHECK(pl_params_index_of("freezeXfadePct") == 87);
        CHECK(pl_params_target(PL_PARAM_FREEZE_XFADE_PCT)
              == PL_TARGET_POLY_ENGINE);

        d = pl_params_find("sustainMode");
        CHECK(d != NULL && d->type == PL_PARAM_CHOICE && d->def == 0.0);
        CHECK(d && d->min == 0.0 && d->max == 1.0);
        CHECK(d && d->automatable == 0);
        CHECK(d && strings_equal(d->choices, d->nChoices,
                                 sustainModeChoices, 2));
        CHECK(pl_params_target(PL_PARAM_SUSTAIN_MODE)
              == PL_TARGET_FACTOR_RESOLVER);

        d = pl_params_find("freezeMidiCc");
        CHECK(d != NULL && d->type == PL_PARAM_INT);
        CHECK(d && d->min == 0.0 && d->max == 119.0 && d->def == 0.0);
        CHECK(d && d->automatable == 0);

        d = pl_params_find("envReleaseMs");
        CHECK(d != NULL && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 20.0 && d->max == 4000.0 && d->def == 20.0);
        CHECK(d && d->automatable == 1);
        CHECK(pl_params_index_of("envReleaseMs") == 94);
    }

    /* WP-99c: universeller Attack-Retrigger (Index 80). */
    {
        const PL_ParamDesc* d = pl_params_find("humanizeRetriggerMs");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 200.0 && d->def == 0.0);
        CHECK(d && d->step == 5.0);
        CHECK(d && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Attack Retrigger") == 0);
        CHECK(d && strcmp(d->unit, "ms") == 0);
        CHECK(d && strcmp(d->uiGroup, "Humanize") == 0);
        CHECK(pl_params_index_of("humanizeRetriggerMs") == 80);
        CHECK(pl_params_target(PL_PARAM_HUMANIZE_RETRIGGER_MS)
              == PL_TARGET_POLY_ENGINE);
    }

    /* WP-99: Metadaten der acht Slot-Offsets und des Fill-Schalters. */
    {
        const PL_ParamDesc* d = pl_params_find("stackSlot1");
        int k;
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_INT);
        CHECK(d && d->min == -25.0 && d->max == 24.0 && d->def == 0.0);
        CHECK(d && d->step == 1.0 && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Stack 1") == 0);
        CHECK(d && strcmp(d->unit, "st") == 0);
        CHECK(pl_params_target(PL_PARAM_STACK_SLOT_1)
              == PL_TARGET_POLY_ENGINE);
        for (k = 2; k <= 8; ++k) {
            const PL_ParamDesc* s = pl_params_at(PL_PARAM_STACK_SLOT_1 + k - 1);
            char id[32];
            snprintf(id, sizeof(id), "stackSlot%d", k);
            CHECK(s != NULL);
            CHECK(s && strcmp(s->id, id) == 0);
            CHECK(s && s->def == -25.0);
        }
        d = pl_params_find("stackFill");
        CHECK(d != NULL);
        CHECK(d && d->type == PL_PARAM_BOOL);
        CHECK(d && d->min == 0.0 && d->max == 1.0 && d->def == 1.0);
        CHECK(d && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Fill to Max Voices") == 0);
        CHECK(pl_params_target(PL_PARAM_STACK_FILL) == PL_TARGET_POLY_ENGINE);
    }

    for (i = 0; i < expectedCount; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        CHECK(d != NULL);
        if (d == NULL)
            continue;
        CHECK(strcmp(d->id, kExpectedIds[i]) == 0);
        CHECK(d->label != NULL && d->label[0] != '\0');
        CHECK(d->unit != NULL);
        CHECK(d->doc != NULL);
        CHECK(d->uiGroup != NULL);

        /* find / index_of Rundlauf */
        CHECK(pl_params_find(d->id) == d);
        CHECK(pl_params_index_of(d->id) == i);
    }

    /* --- WP-20 Teil B: Enum-IDs und primaere Zielmodule --------------- */
    CHECK((int)PL_PARAM_COUNT == 106);
    CHECK(pl_params_id_at(-1) == PL_PARAM_COUNT);
    CHECK(pl_params_id_at(pl_params_count()) == PL_PARAM_COUNT);
    for (i = 0; i < pl_params_count(); ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        /* Enum-Reihenfolge deckungsgleich zur Tabellenreihenfolge. */
        CHECK((int)pl_params_id_at(i) == i);
        CHECK(strcmp(pl_params_at((int)pl_params_id_at(i))->id, d->id) == 0);
        /* Jeder Parameter hat ein Ziel != UNKNOWN. */
        CHECK(pl_params_target((PL_ParamId)i) != PL_TARGET_UNKNOWN);
    }
    /* Gueltigkeitsgrenzen des Ziel-Lookups. */
    CHECK(pl_params_target(PL_PARAM_COUNT) == PL_TARGET_UNKNOWN);
    CHECK(pl_params_target((PL_ParamId)(-1)) == PL_TARGET_UNKNOWN);

    /* out-of-range */
    CHECK(pl_params_at(-1) == NULL);
    CHECK(pl_params_at(pl_params_count()) == NULL);
    CHECK(pl_params_find("gibtsNicht") == NULL);
    CHECK(pl_params_index_of("gibtsNicht") == -1);
    CHECK(pl_params_find(NULL) == NULL);

    /* --- Eindeutigkeit der IDs ---------------------------------------- */
    for (i = 0; i < pl_params_count(); ++i) {
        for (j = i + 1; j < pl_params_count(); ++j)
            CHECK(strcmp(pl_params_at(i)->id, pl_params_at(j)->id) != 0);
    }

    /* --- Ranges/Defaults/Steps + Automatisierbarkeit ------------------ */
    for (i = 0; i < pl_params_count(); ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        CHECK(d->automatable == (is_automatable(d->id) ? 1 : 0));

        if (d->type == PL_PARAM_CHOICE) {
            CHECK(d->nChoices > 0);
            CHECK(d->choices != NULL);
            CHECK(d->def >= 0.0 && d->def <= (double)(d->nChoices - 1));
            CHECK(d->min == 0.0);
            CHECK(d->max == (double)(d->nChoices - 1));
        } else if (d->type == PL_PARAM_BOOL) {
            CHECK(d->def == 0.0 || d->def == 1.0);
            CHECK(d->nChoices == 0 && d->choices == NULL);
        } else {
            CHECK(d->min <= d->def);
            CHECK(d->def <= d->max);
            CHECK(d->step > 0.0);
        }
    }

    /* --- Choice-Strings (Reihenfolge) --------------------------------- */
    {
        const PL_ParamDesc* d = pl_params_find("fftSize");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && strings_equal(d->choices, d->nChoices, fftChoices, 4));
        CHECK(d && d->def == 2.0);   /* Default 4096 */

        d = pl_params_find("oversampling");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && strings_equal(d->choices, d->nChoices, osampChoices, 2));
        CHECK(d && d->def == 0.0);   /* Default 4 */

        d = pl_params_find("pitchSource");
        CHECK(d && strings_equal(d->choices, d->nChoices, sourceChoices, 7));
        CHECK(d && d->def == 0.0);
        CHECK(d && d->max == 6.0);
        CHECK(d && strcmp(d->choices[6], "Fixed Stack") == 0);

        d = pl_params_find("pitchReference");
        CHECK(d && strings_equal(d->choices, d->nChoices, refChoices, 2));
        CHECK(d && d->def == 0.0);
        CHECK(d && d->max == 1.0);

        d = pl_params_find("voiceMix");
        CHECK(d && strings_equal(d->choices, d->nChoices, mixChoices, 3));
        CHECK(d && d->def == 2.0);

        /* WP-48b / Paket D / Paket F: Motor-Choice; Default 1 = PSOLA.
         * Indizes 0..3 bleiben stabil; Index 4 = Multi-Res FFT. */
        d = pl_params_find("engineMotor");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && strings_equal(d->choices, d->nChoices, motorChoices, 5));
        CHECK(d && d->def == 1.0);
        CHECK(d && d->automatable == 0);
        CHECK(pl_params_index_of("engineMotor") == PL_PARAM_ENGINE_MOTOR);

        /* Pitch-Sync FFT: Fensterobergrenze, Default 40 ms, nicht automatisierbar. */
        d = pl_params_find("psyncWindowMs");
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 5.0 && d->max == 200.0);
        CHECK(d && d->def == 40.0);
        CHECK(d && d->automatable == 0);
        CHECK(pl_params_index_of("psyncWindowMs") == PL_PARAM_PSYNC_WINDOW_MS);

        /* WP-61: Formant-Modus; Default 1 = Preserve, Indizes fest. */
        d = pl_params_find("formantMode");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && strings_equal(d->choices, d->nChoices,
                                 formantModeChoices, 3));
        CHECK(d && d->def == 1.0);
        CHECK(d && d->automatable == 0);
        CHECK(pl_params_index_of("formantMode") == PL_PARAM_FORMANT_MODE);
        CHECK(strcmp(pl_params_choice_label(PL_PARAM_FORMANT_MODE, 1),
                     "Preserve") == 0);
        CHECK(strcmp(pl_params_choice_label(PL_PARAM_FORMANT_MODE, 2),
                     "Flatten") == 0);
        CHECK(pl_params_choice_label(PL_PARAM_FORMANT_MODE, 3) == NULL);

        /* Paket M: Pitch-Wheel Range, Velocity Depth, Mod Depth, Aftertouch. */
        d = pl_params_find("pitchWheelRange");
        CHECK(d && d->type == PL_PARAM_INT);
        CHECK(d && d->min == 0.0 && d->max == 24.0 && d->def == 2.0);
        CHECK(d && d->automatable == 0);
        CHECK(pl_params_index_of("pitchWheelRange") == PL_PARAM_PITCH_WHEEL_RANGE);

        d = pl_params_find("velocityDepth");
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 100.0 && d->def == 0.0);
        CHECK(d && d->automatable == 1);
        CHECK(pl_params_index_of("velocityDepth") == PL_PARAM_VELOCITY_DEPTH);

        d = pl_params_find("modDepthCents");
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 200.0 && d->def == 50.0);
        CHECK(d && d->automatable == 1);
        CHECK(pl_params_index_of("modDepthCents") == PL_PARAM_MOD_DEPTH_CENTS);

        d = pl_params_find("aftertouchMode");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && strings_equal(d->choices, d->nChoices,
                                 aftertouchModeChoices, 3));
        CHECK(d && d->def == 0.0 && d->automatable == 0);
        CHECK(pl_params_index_of("aftertouchMode") == PL_PARAM_AFTERTOUCH_MODE);

        /* Paket F.1c: Multi-Res Short-FFT & Split-Hz */
        d = pl_params_find("multiResShortFft");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && strings_equal(d->choices, d->nChoices,
                                 multiResShortFftChoices, 4));
        CHECK(d && d->def == 0.0 && d->automatable == 0);
        CHECK(pl_params_index_of("multiResShortFft") == PL_PARAM_MULTIRES_SHORT_FFT);

        d = pl_params_find("multiResSplitHz");
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 400.0 && d->max == 4000.0 && d->def == 1400.0);
        CHECK(d && d->automatable == 1);
        CHECK(pl_params_index_of("multiResSplitHz") == PL_PARAM_MULTIRES_SPLIT_HZ);

        /* Paket G/H: Beatbox-Auswahl = Aus, Nativ, alle NN-Modelle. */
        d = pl_params_find("beatboxBypass");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->nChoices == 2 + PL_BBNN_MODEL_COUNT);
        CHECK(d && strcmp(d->choices[0], "Off") == 0);
        CHECK(d && strcmp(d->choices[1], "DSP") == 0);
        if (PL_BBNN_MODEL_COUNT > 0)
            CHECK(d && strcmp(d->choices[2], PL_BBNN_MODEL_NAMES[0]) == 0);
        CHECK(d && d->def == 0.0 && d->automatable == 0);
        CHECK(pl_params_index_of("beatboxBypass") == PL_PARAM_BEATBOX_BYPASS);

        /* Paket H / WP-103: Formant-Modellauswahl = Classic LPC, alle NN-Modelle,
         * Cepstrum LPC. */
        d = pl_params_find("formantModel");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->nChoices == 2 + PL_FNN_MODEL_COUNT);
        CHECK(d && strcmp(d->choices[0], "Classic LPC") == 0);
        if (PL_FNN_MODEL_COUNT > 0)
            CHECK(d && strcmp(d->choices[1], PL_FNN_MODEL_NAMES[0]) == 0);
        CHECK(d && strcmp(d->choices[1 + PL_FNN_MODEL_COUNT], "Cepstrum LPC") == 0);
        CHECK(d && d->def == (double)(PL_FNN_MODEL_COUNT + 1) && d->automatable == 0);
        CHECK(pl_params_index_of("formantModel") == PL_PARAM_FORMANT_MODEL);

        /* WP-95: Detection-Profil (Choice Vocal/Bass) und Pegelgate. */
        d = pl_params_find("detectionProfile");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->nChoices == 2 && d->def == 0.0 && d->automatable == 0);
        CHECK(d && strcmp(d->choices[0], "Vocal") == 0);
        CHECK(d && strcmp(d->choices[1], "Bass") == 0);
        CHECK(d && strcmp(d->label, "Detection Profile") == 0);
        CHECK(pl_params_index_of("detectionProfile") == PL_PARAM_DETECTION_PROFILE);
        CHECK(pl_params_target(PL_PARAM_DETECTION_PROFILE) == PL_TARGET_DETECTOR);

        d = pl_params_find("levelGateDb");
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == -66.0 && d->max == -20.0 && d->def == -66.0);
        CHECK(d && d->step == 0.5 && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Level Gate") == 0);
        CHECK(pl_params_index_of("levelGateDb") == PL_PARAM_LEVEL_GATE_DB);
        CHECK(pl_params_target(PL_PARAM_LEVEL_GATE_DB) == PL_TARGET_DETECTOR);

        /* WP-100c: Portamento ist jetzt ein stetiger INT-Slider -1..501 mit
         * Default -1 (Off); kein Choice mehr. */
        d = pl_params_find("portamentoMode");
        CHECK(d && d->type == PL_PARAM_INT);
        CHECK(d && d->min == -1.0 && d->max == 501.0 && d->def == -1.0);
        CHECK(d && d->step == 1.0 && d->automatable == 0);
        CHECK(d && d->nChoices == 0 && d->choices == NULL);
        CHECK(pl_params_index_of("portamentoMode") == PL_PARAM_PORTAMENTO_MODE);

        /* WP-97: umschaltbares Verfahren und getrennte Input-2-Parameter. */
        {
            static const char* const detIds[2] = {
                "pitchDetector", "refPitchDetector"
            };
            int k;
            for (k = 0; k < 2; ++k) {
                d = pl_params_find(detIds[k]);
                CHECK(d && d->type == PL_PARAM_CHOICE);
                CHECK(d && d->nChoices == 3 && d->def == (k == 0 ? 1.0 : 0.0));
                CHECK(d && d->max == 2.0);
                CHECK(d && d->automatable == 0);
                CHECK(d && strcmp(d->choices[0], "YIN") == 0);
                CHECK(d && strcmp(d->choices[1], "YIN Fast") == 0);
                CHECK(d && strcmp(d->choices[2], "MPM") == 0);
                CHECK(pl_params_index_of(detIds[k])
                      == (k == 0 ? PL_PARAM_PITCH_DETECTOR
                                 : PL_PARAM_REF_PITCH_DETECTOR));
            }
            d = pl_params_find("refDetectionProfile");
            CHECK(d && d->type == PL_PARAM_CHOICE);
            CHECK(d && d->nChoices == 2 && d->def == 0.0 && d->automatable == 0);
            CHECK(d && strcmp(d->choices[0], "Vocal") == 0);
            CHECK(d && strcmp(d->choices[1], "Bass") == 0);
            CHECK(pl_params_index_of("refDetectionProfile")
                  == PL_PARAM_REF_DETECTION_PROFILE);

            d = pl_params_find("refPitchMinHz");
            CHECK(d && d->type == PL_PARAM_FLOAT);
            CHECK(d && d->min == 20.0 && d->max == 500.0 && d->def == 25.0);
            CHECK(d && d->automatable == 0);
            CHECK(pl_params_index_of("refPitchMinHz") == PL_PARAM_REF_PITCH_MIN_HZ);

            d = pl_params_find("refPitchMaxHz");
            CHECK(d && d->type == PL_PARAM_FLOAT);
            CHECK(d && d->min == 500.0 && d->max == 4000.0 && d->def == 1200.0);
            CHECK(d && d->automatable == 0);
            CHECK(pl_params_index_of("refPitchMaxHz") == PL_PARAM_REF_PITCH_MAX_HZ);

            d = pl_params_find("refLevelGateDb");
            CHECK(d && d->type == PL_PARAM_FLOAT);
            CHECK(d && d->min == -66.0 && d->max == -20.0 && d->def == -66.0);
            CHECK(d && d->step == 0.5 && d->automatable == 1);
            CHECK(pl_params_index_of("refLevelGateDb") == PL_PARAM_REF_LEVEL_GATE_DB);
            CHECK(pl_params_target(PL_PARAM_REF_LEVEL_GATE_DB) == PL_TARGET_DETECTOR);
        }

        /* WP-81a: Skalen-Harmonizer (4 Choice-Parameter, alle automatisierbar). */
        d = pl_params_find("harmonyKey");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->nChoices == 12 && d->def == 0.0 && d->automatable == 1);
        CHECK(d && strcmp(d->choices[0], "C") == 0);
        CHECK(d && strcmp(d->choices[11], "B") == 0);
        CHECK(pl_params_index_of("harmonyKey") == PL_PARAM_HARMONY_KEY);

        d = pl_params_find("harmonyScale");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        CHECK(d && d->nChoices == 12 && d->def == 0.0 && d->automatable == 1);
        CHECK(d && strcmp(d->choices[0], "Major") == 0);
        CHECK(d && strcmp(d->choices[11], "Blues") == 0);
        CHECK(pl_params_index_of("harmonyScale") == PL_PARAM_HARMONY_SCALE);

        d = pl_params_find("harmonyVoicing");
        CHECK(d && d->type == PL_PARAM_CHOICE);
        /* WP-81c/81d: Indizes 0..9 unveraendert, 10..16 sind Choir-Voicings. */
        CHECK(d && d->nChoices == 17 && d->def == 5.0 && d->automatable == 1);
        CHECK(d && strcmp(d->choices[5], "Triad Close") == 0);
        CHECK(d && strcmp(d->choices[10], "SATB Choir") == 0);
        CHECK(d && strcmp(d->choices[15], "Custom Choir") == 0);
        CHECK(d && strcmp(d->choices[16], "Big Choir (8v)") == 0);
        CHECK(pl_params_index_of("harmonyVoicing") == PL_PARAM_HARMONY_VOICING);

        d = pl_params_find("harmonyTrack");
        /* WP-81c: stufenloser Pitch Snap; 100 % entspricht dem alten
         * "Snap to Note"-Default. */
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 100.0 && d->def == 100.0);
        CHECK(d && d->step == 1.0 && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Pitch Snap") == 0);
        CHECK(pl_params_index_of("harmonyTrack") == PL_PARAM_HARMONY_TRACK);

        d = pl_params_find("harmonyPullSec");
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 4.0 && d->def == 0.0);
        CHECK(d && d->step == 0.05 && d->automatable == 1);
        CHECK(pl_params_index_of("harmonyPullSec") == PL_PARAM_HARMONY_PULL_SEC);

        d = pl_params_find("harmonyAvoidLead");
        CHECK(d && d->type == PL_PARAM_BOOL);
        CHECK(d && d->def == 0.0 && d->automatable == 1);
        CHECK(pl_params_index_of("harmonyAvoidLead") == PL_PARAM_HARMONY_AVOID_LEAD);

        d = pl_params_find("harmonyMotion");
        CHECK(d && d->type == PL_PARAM_FLOAT);
        CHECK(d && d->min == 0.0 && d->max == 100.0 && d->def == 50.0);
        CHECK(d && d->step == 1.0 && d->automatable == 1);
        CHECK(d && strcmp(d->label, "Choir Motion") == 0);
        CHECK(pl_params_index_of("harmonyMotion") == PL_PARAM_HARMONY_MOTION);
        CHECK(pl_params_target(PL_PARAM_HARMONY_MOTION) == PL_TARGET_POLY_ENGINE);

        {
            static const char* const slotIds[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
                "harmonySlot1", "harmonySlot2", "harmonySlot3", "harmonySlot4",
                "harmonySlot5", "harmonySlot6", "harmonySlot7", "harmonySlot8",
                "harmonySlot9", "harmonySlot10", "harmonySlot11",
                "harmonySlot12", "harmonySlot13", "harmonySlot14",
                "harmonySlot15", "harmonySlot16"
            };
            static const double slotDefs[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
                1.0, 3.0, 4.0, 5.0, 0.0, 0.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
            };
            int k;
            for (k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k) {
                d = pl_params_find(slotIds[k]);
                CHECK(d && d->type == PL_PARAM_CHOICE);
                CHECK(d && d->nChoices == 9 && d->def == slotDefs[k]);
                CHECK(d && d->automatable == 1);
                CHECK(d && strcmp(d->choices[0], "Off") == 0);
                CHECK(d && strcmp(d->choices[1], "Bass") == 0);
                CHECK(d && strcmp(d->choices[8], "Follow +5th") == 0);
                CHECK(pl_params_index_of(slotIds[k])
                      == (int)pl_params_harmony_slot_id(k));
            }
        }
    }

    /* --- maxVoices an PL_MAX_VOICES gebunden -------------------------- */
    {
        const PL_ParamDesc* d = pl_params_find("maxVoices");
        CHECK(d && d->type == PL_PARAM_INT);
        CHECK(d && PL_MAX_VOICES == 16);
        CHECK(d && (int)d->max == PL_MAX_VOICES);
        CHECK(d && (int)d->min == 1);
    }

    /* --- fftSize: neue Abbildung == beide alten Varianten ------------- */
    {
        static const int kOpts[4] = { 1024, 2048, 4096, 8192 };
        const PL_ParamDesc* d = pl_params_find("fftSize");
        for (i = 0; i < 4; ++i) {
            /* Alt A (parameterChanged/pushParameters): (int)(i+0.5)+2,
               jlimit(2,5). */
            int oldA = (int)((double)i + 0.5) + 2;
            if (oldA < 2) oldA = 2;
            if (oldA > 5) oldA = 5;
            /* Alt B (currentFftSize): kOpts[i]. */
            int oldB = kOpts[i];

            CHECK(pl_params_fft_option_from_index(i) == oldA);
            CHECK(pl_params_fft_size_from_index(i) == oldB);
            CHECK(pl_params_choice_value(d, i) == oldB);
        }
    }

    /* --- oversampling: neue Abbildung == beide alten Varianten --------- */
    {
        const PL_ParamDesc* d = pl_params_find("oversampling");
        for (i = 0; i < 2; ++i) {
            int oldA = (int)((double)i + 0.5) + 2;  /* 2, 3 */
            if (oldA < 2) oldA = 2;
            if (oldA > 3) oldA = 3;
            int oldB = (i == 0) ? 4 : 8;

            CHECK(pl_params_oversampling_option_from_index(i) == oldA);
            CHECK(pl_params_oversampling_from_index(i) == oldB);
            CHECK(pl_params_choice_value(d, i) == oldB);
        }
    }

    /* --- Nicht-FFT-Choice: choice_value = (geklemmter) Index ----------- */
    {
        const PL_ParamDesc* d = pl_params_find("pitchSource");
        for (i = 0; i < 7; ++i)
            CHECK(pl_params_choice_value(d, i) == i);
        CHECK(pl_params_choice_value(NULL, 0) == -1);
    }

    /* --- WP-21: Label-API --------------------------------------------- */
    for (i = 0; i < pl_params_count(); ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        const char* label = pl_params_label((PL_ParamId)i);

        CHECK(label != NULL);
        CHECK(label != NULL && strcmp(label, d->label) == 0);
        CHECK(label != NULL && label[0] != '\0');
    }
    CHECK(pl_params_label(PL_PARAM_COUNT) == NULL);
    CHECK(pl_params_label((PL_ParamId)(-1)) == NULL);

    /* --- WP-21: Choice-Label-API (Enum + ID-String) ------------------- */
    for (i = 0; i < pl_params_count(); ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        int k;

        if (d->type == PL_PARAM_CHOICE) {
            CHECK(d->nChoices > 0);
            for (k = 0; k < d->nChoices; ++k) {
                const char* byEnum = pl_params_choice_label((PL_ParamId)i, k);
                const char* byId = pl_params_choice_label_by_id(d->id, k);

                CHECK(byEnum != NULL);
                CHECK(byEnum != NULL && byEnum[0] != '\0');
                CHECK(byEnum != NULL && strcmp(byEnum, d->choices[k]) == 0);
                /* by_id liefert dasselbe wie per Enum. */
                CHECK(byEnum != NULL && byId != NULL
                      && strcmp(byEnum, byId) == 0);
            }
            /* Index ausserhalb 0..n-1 -> NULL (beide Varianten). */
            CHECK(pl_params_choice_label((PL_ParamId)i, -1) == NULL);
            CHECK(pl_params_choice_label((PL_ParamId)i, d->nChoices) == NULL);
            CHECK(pl_params_choice_label_by_id(d->id, -1) == NULL);
            CHECK(pl_params_choice_label_by_id(d->id, d->nChoices) == NULL);
        } else {
            /* Nicht-Choice-Parameter haben keine Choice-Strings. */
            CHECK(pl_params_choice_label((PL_ParamId)i, 0) == NULL);
            CHECK(pl_params_choice_label_by_id(d->id, 0) == NULL);
        }
    }
    CHECK(pl_params_choice_label(PL_PARAM_COUNT, 0) == NULL);
    CHECK(pl_params_choice_label_by_id("gibtsNicht", 0) == NULL);
    CHECK(pl_params_choice_label_by_id(NULL, 0) == NULL);

    /* Konkrete Strings (Reihenfolge = Choice-Index, unveraendert).
     * WP-118: pitchReference ist eine 2-Wege-Wahl (Target Note / Fixed Root). */
    CHECK(strcmp(pl_params_choice_label(PL_PARAM_PITCH_SOURCE, 1), "Sidechain") == 0);
    {
        const PL_ParamDesc* refD = pl_params_at(PL_PARAM_PITCH_REFERENCE);
        CHECK(refD != NULL);
        if (refD != NULL) {
            CHECK(refD->max == 1.0);
            CHECK(refD->nChoices == 2);
        }
        CHECK(strcmp(pl_params_choice_label(PL_PARAM_PITCH_REFERENCE, 0),
                     "Target Note") == 0);
        CHECK(strcmp(pl_params_choice_label(PL_PARAM_PITCH_REFERENCE, 1),
                     "Fixed Root") == 0);
        CHECK(pl_params_choice_label(PL_PARAM_PITCH_REFERENCE, 2) == NULL);
    }
    CHECK(strcmp(pl_params_choice_label(PL_PARAM_VOICE_MIX, 1), "1/sqrt(N)") == 0);
    CHECK(strcmp(pl_params_choice_label(PL_PARAM_FFT_SIZE, 3), "8192") == 0);
    CHECK(strcmp(pl_params_choice_label(PL_PARAM_OVERSAMPLING, 1), "8x") == 0);
    CHECK(strcmp(pl_params_choice_label_by_id("pitchSource", 1), "Sidechain") == 0);

    /* --- Audit E / P1.8b: structural-Flags und Helper ------------------ */
    {
        static const PL_ParamId kYes[] = {
            PL_PARAM_ENGINE_MOTOR, PL_PARAM_FFT_SIZE, PL_PARAM_OVERSAMPLING,
            PL_PARAM_PSYNC_WINDOW_MS, PL_PARAM_MULTIRES_SHORT_FFT,
            PL_PARAM_BEATBOX_BYPASS, PL_PARAM_FORMANT_LOOKAHEAD,
            PL_PARAM_DETECTOR_SYNC_MODE
        };
        const int nYes = (int)(sizeof(kYes) / sizeof(kYes[0]));
        int j2;
        for (i = 0; i < pl_params_count(); ++i) {
            const PL_ParamDesc* d = pl_params_at(i);
            int want = PL_PARAM_STRUCTURAL_NO;
            int isYes = 0;
            for (j2 = 0; j2 < nYes; ++j2)
                if ((int)kYes[j2] == i)
                    isYes = 1;
            if (isYes)
                want = PL_PARAM_STRUCTURAL_YES;
            else if (i == (int)PL_PARAM_DETECTOR_SYNC_MS)
                want = PL_PARAM_STRUCTURAL_CONDITIONAL;
            CHECK(d != NULL && d->structural == want);
            if (isYes) {
                CHECK(pl_params_is_structural((PL_ParamId)i, 0) == 1);
                CHECK(pl_params_is_structural((PL_ParamId)i, 2) == 1);
            } else if (i == (int)PL_PARAM_DETECTOR_SYNC_MS) {
                CHECK(pl_params_is_structural(PL_PARAM_DETECTOR_SYNC_MS, 0) == 0);
                CHECK(pl_params_is_structural(PL_PARAM_DETECTOR_SYNC_MS, 1) == 0);
                CHECK(pl_params_is_structural(PL_PARAM_DETECTOR_SYNC_MS, 2) == 1);
            } else {
                CHECK(pl_params_is_structural((PL_ParamId)i, 2) == 0);
            }
        }
        /* WP-111 Regression: Lookahead wurde in der alten UI-Liste vergessen. */
        {
            const PL_ParamDesc* d = pl_params_find("formantLookahead");
            CHECK(d != NULL && d->structural == PL_PARAM_STRUCTURAL_YES);
            CHECK(pl_params_is_structural(PL_PARAM_FORMANT_LOOKAHEAD, 0) == 1);
        }
        CHECK(pl_params_is_structural(PL_PARAM_COUNT, 2) == 0);
        CHECK(pl_params_is_structural((PL_ParamId)(-1), 2) == 0);
    }

    if (g_failures == 0) {
        printf("params_descriptor: PASS (%d Parameter)\n", pl_params_count());
        return 0;
    }

    printf("params_descriptor: FAIL (%d Befund(e))\n", g_failures);
    return 1;
}
