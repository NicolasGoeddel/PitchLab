/*
 * PitchLab - WP-94 DPF preset storage tests (P1..P6).
 *
 * Headless C++17 test for hosts/dpf/DpfPresets.{hpp,cpp}. Uses an isolated
 * directory under tmp/, never the user's real XDG_DATA_HOME.
 */
#include <cmath>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "DpfPresets.hpp"
#include "pl_lpc.h"
#include "pl_params.h"
#include "pl_poly_engine.h"

namespace {

int g_failures = 0;

void check(bool ok, const char* what)
{
    if (ok)
        std::printf("  PASS: %s\n", what);
    else
    {
        std::printf("  FAIL: %s\n", what);
        ++g_failures;
    }
}

bool near(double a, double b, double eps = 1.0e-6)
{
    return std::fabs(a - b) <= eps;
}

void defaults(float* values)
{
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        values[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
    }
}

void setP(float* values, PL_ParamId id, float value)
{
    values[static_cast<int>(id)] = value;
}

pldpf::DpfPresetMeta makeMeta()
{
    pldpf::DpfPresetMeta meta;
    meta.modifiedUtc = "2026-12-05T17:15:00Z";
    meta.latencySamples = 4224u;
    meta.latencyMs = 88.0;
    meta.sampleRate = 48000.0;
    return meta;
}

void testP1FactorySeedingRecovery(const std::string& root)
{
    std::printf("P1 - Factory-Seeding & Wiederherstellung\n");

    {
        pldpf::DpfPresetManager mgr(root);
        check(mgr.init(), "P1 init() legt Verzeichnis und Presets an");

        std::vector<std::string> names;
        for (const pldpf::DpfPreset& p : mgr.presets())
            names.push_back(p.name);

        const std::vector<std::string> expected = {
            "Init",
            "MIDI Chord Big Choir",
            "MIDI Poly Synth",
            "Scale SATB & Beatbox",
            "Sidechain E-Bass +24st",
            "Simple Mono Pitcher",
            "Unison Vocal Chorus",
        };
        check(names == expected,
              "P1 sieben Factory-Presets, case-insensitiv alphabetisch sortiert");

        /* WP-99d: Unison Vocal Chorus nutzt 1/N-Voice-Mix (0.0), damit
         * 6..16 kohaerente Stimmen pegelneutral bleiben. */
        const pldpf::DpfPreset* const unison =
            mgr.findByName("Unison Vocal Chorus");
        check(unison != nullptr
                  && near(unison->params[PL_PARAM_VOICE_MIX], 0.0),
              "P1 Unison Vocal Chorus: Voice Mix == 1/N (0.0)");

        bool filesOk = true;
        for (const pldpf::DpfPreset& p : mgr.presets())
            if (p.filePath.empty() || !std::filesystem::exists(p.filePath))
                filesOk = false;
        check(filesOk, "P1 Factory-Presets liegen als .json auf der Platte");

        float values[PL_PARAM_COUNT];
        defaults(values);
        setP(values, PL_PARAM_PITCH_SEMITONES, 12.0f);
        check(mgr.saveOverwrite("Init", values, 1, makeMeta()),
              "P1 Nutzeraenderung an Init speichern");

        check(mgr.renamePreset("Simple Mono Pitcher", "Pitcher Custom"),
              "P1 Factory-Preset umbenennen");
    }

    {
        pldpf::DpfPresetManager mgr(root);
        check(mgr.init(), "P1 zweiter init() auf demselben Verzeichnis");
        check(mgr.presets().size() == 8,
              "P1 7 Factory + 1 umbenannte Kopie nach dem Neustart");

        const pldpf::DpfPreset* const init = mgr.findByName("Init");
        check(init != nullptr
                  && near(init->params[PL_PARAM_PITCH_SEMITONES], 12.0),
              "P1 Nutzeraenderung an Init bleibt erhalten");

        check(mgr.findByName("Simple Mono Pitcher") != nullptr,
              "P1 geloeschtes/umbenanntes Factory-Preset wird neu erzeugt");
        check(mgr.findByName("Pitcher Custom") != nullptr,
              "P1 umbenannte Kopie bleibt erhalten");
    }
}

void testP2Roundtrip(const std::string& root)
{
    std::printf("P2 - 82 Parameter + phaseLockMode + Meta Roundtrip\n");

    float values[PL_PARAM_COUNT];
    defaults(values);
    setP(values, PL_PARAM_FFT_SIZE, 3.0f);
    setP(values, PL_PARAM_OVERSAMPLING, 1.0f);
    setP(values, PL_PARAM_FORMANT_MODE, 2.0f);
    setP(values, PL_PARAM_LPC_ORDER, 12.0f);
    setP(values, PL_PARAM_PSYNC_WINDOW_MS, 77.5f);
    setP(values, PL_PARAM_PITCH_MIN_HZ, 35.5f);
    setP(values, PL_PARAM_PITCH_MAX_HZ, 2345.0f);
    setP(values, PL_PARAM_PITCH_SEMITONES, -7.25f);
    setP(values, PL_PARAM_PITCH_THRESHOLD, 0.123f);
    setP(values, PL_PARAM_DRY_WET, 42.5f);
    /* WP-95: die zwei neuen, ans Ende angehaengten Parameter mitroundtrip. */
    setP(values, PL_PARAM_DETECTION_PROFILE, 1.0f);
    setP(values, PL_PARAM_LEVEL_GATE_DB, -30.0f);
    /* WP-96/96b: Detector Sync, Wet Attack Swell und Betriebsart mitroundtrip. */
    setP(values, PL_PARAM_DETECTOR_SYNC_MS, 50.0f);
    setP(values, PL_PARAM_WET_ATTACK_SWELL_MS, 20.0f);
    setP(values, PL_PARAM_DETECTOR_SYNC_MODE, 2.0f);
    /* WP-97: Detektor-Verfahren und getrennte Sidechain-Erkennung. */
    setP(values, PL_PARAM_PITCH_DETECTOR, 2.0f);
    setP(values, PL_PARAM_REF_PITCH_DETECTOR, 1.0f);
    setP(values, PL_PARAM_REF_DETECTION_PROFILE, 1.0f);
    setP(values, PL_PARAM_REF_PITCH_MIN_HZ, 35.0f);
    setP(values, PL_PARAM_REF_PITCH_MAX_HZ, 600.0f);
    setP(values, PL_PARAM_REF_LEVEL_GATE_DB, -40.0f);
    /* WP-98/WP-99c: Formant Spread und Attack Retrigger roundtrip. */
    setP(values, PL_PARAM_HUMANIZE_FORMANT_SPREAD, 5.5f);
    setP(values, PL_PARAM_HUMANIZE_RETRIGGER_MS, 55.0f);
    /* WP-100: Voice Unison roundtrip. */
    setP(values, PL_PARAM_VOICE_UNISON, 4.0f);

    const pldpf::DpfPresetMeta meta = makeMeta();

    {
        pldpf::DpfPresetManager mgr(root);
        mgr.init();
        check(mgr.saveAs("Roundtrip Test", values, 2, meta),
              "P2 saveAs() schreibt alle Parameter und phaseLockMode 2");
    }

    pldpf::DpfPresetManager fresh(root);
    fresh.init();
    const pldpf::DpfPreset* const p = fresh.findByName("Roundtrip Test");
    check(p != nullptr, "P2 frischer Manager findet das Preset wieder");
    if (p == nullptr)
        return;

    bool paramsOk = true;
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        if (!near(p->params[i], values[i]))
        {
            std::printf("  INFO: param %d (%s) %.9f != %.9f\n", i,
                        pl_params_at(i)->id, p->params[i], values[i]);
            paramsOk = false;
        }
    check(paramsOk, "P2 alle 82 Parameter exakt zurueckgelesen");
    check(near(p->params[PL_PARAM_VOICE_UNISON], 4.0),
          "P2 voiceUnison == Fill zurueckgelesen");
    check(near(p->params[PL_PARAM_HUMANIZE_FORMANT_SPREAD], 5.5),
          "P2 humanizeFormantSpread == 5.5 % zurueckgelesen");
    check(near(p->params[PL_PARAM_HUMANIZE_RETRIGGER_MS], 55.0),
          "P2 humanizeRetriggerMs == 55 ms zurueckgelesen");
    check(near(p->params[PL_PARAM_PITCH_DETECTOR], 2.0),
          "P2 pitchDetector == MPM zurueckgelesen");
    check(near(p->params[PL_PARAM_REF_PITCH_DETECTOR], 1.0),
          "P2 refPitchDetector == YIN Fast zurueckgelesen");
    check(near(p->params[PL_PARAM_REF_DETECTION_PROFILE], 1.0),
          "P2 refDetectionProfile == Bass zurueckgelesen");
    check(near(p->params[PL_PARAM_REF_PITCH_MIN_HZ], 35.0),
          "P2 refPitchMinHz == 35 Hz zurueckgelesen");
    check(near(p->params[PL_PARAM_REF_PITCH_MAX_HZ], 600.0),
          "P2 refPitchMaxHz == 600 Hz zurueckgelesen");
    check(near(p->params[PL_PARAM_REF_LEVEL_GATE_DB], -40.0),
          "P2 refLevelGateDb == -40 dBFS zurueckgelesen");
    check(near(p->params[PL_PARAM_DETECTION_PROFILE], 1.0),
          "P2 detectionProfile == Bass zurueckgelesen");
    check(near(p->params[PL_PARAM_LEVEL_GATE_DB], -30.0),
          "P2 levelGateDb == -30 dBFS zurueckgelesen");
    check(near(p->params[PL_PARAM_DETECTOR_SYNC_MS], 50.0),
          "P2 detectorSyncMs == 50 ms zurueckgelesen");
    check(near(p->params[PL_PARAM_WET_ATTACK_SWELL_MS], 20.0),
          "P2 wetAttackSwellMs == 20 ms zurueckgelesen");
    check(near(p->params[PL_PARAM_DETECTOR_SYNC_MODE], 2.0),
          "P2 detectorSyncMode == Manual zurueckgelesen");
    check(p->phaseLockMode == 2, "P2 phaseLockMode == 2");

    check(p->meta.modifiedUtc == meta.modifiedUtc,
          "P2 modifiedUtc erhalten");
    check(p->meta.latencySamples == meta.latencySamples,
          "P2 latencySamples erhalten");
    check(near(p->meta.latencyMs, meta.latencyMs),
          "P2 latencyMs erhalten");
    check(near(p->meta.sampleRate, meta.sampleRate),
          "P2 sampleRate erhalten");
}

void testP3Locale(const std::string& root)
{
    std::printf("P3 - Locale-Unabhaengigkeit (Dezimalpunkt)\n");

    const char* const oldLocale = std::setlocale(LC_NUMERIC, nullptr);
    const std::string savedLocale = (oldLocale != nullptr) ? oldLocale : "C";
    const char* const de = std::setlocale(LC_NUMERIC, "de_DE.UTF-8");
    if (de == nullptr)
        std::printf("  SKIP: de_DE.UTF-8 nicht installiert, teste trotzdem "
                    "den Dezimalpunkt\n");

    float values[PL_PARAM_COUNT];
    defaults(values);
    setP(values, PL_PARAM_DRY_WET, 42.5f);
    setP(values, PL_PARAM_PITCH_THRESHOLD, 0.123f);

    {
        pldpf::DpfPresetManager mgr(root);
        mgr.init();
        check(mgr.saveAs("Locale Dots", values, 1, makeMeta()),
              "P3 saveAs() unter gesetzter LC_NUMERIC");
    }

    std::string path;
    {
        pldpf::DpfPresetManager mgr(root);
        mgr.init();
        if (const pldpf::DpfPreset* const written = mgr.findByName("Locale Dots"))
            path = written->filePath;
    }

    check(!path.empty(), "P3 Locale-Preset auf der Platte");
    if (!path.empty())
    {
        std::ifstream in(path.c_str(), std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        check(text.find("42.5") != std::string::npos,
              "P3 JSON enthaelt 42.5 (Dezimalpunkt)");
        check(text.find("42,5") == std::string::npos,
              "P3 JSON enthaelt kein 42,5 (Komma)");
    }

    pldpf::DpfPresetManager fresh(root);
    fresh.init();
    const pldpf::DpfPreset* const p = fresh.findByName("Locale Dots");
    check(p != nullptr && near(p->params[PL_PARAM_DRY_WET], 42.5f)
              && near(p->params[PL_PARAM_PITCH_THRESHOLD], 0.123f),
          "P3 Werte werden unter gesetzter Locale korrekt gelesen");

    std::setlocale(LC_NUMERIC, savedLocale.c_str());
}

void testP4DuplicateNumbering(const std::string& root)
{
    std::printf("P4 - Duplicate-Nummerierung\n");

    float values[PL_PARAM_COUNT];
    defaults(values);

    pldpf::DpfPresetManager mgr(root);
    mgr.init();
    check(mgr.saveAs("Foo", values, 1, makeMeta()),
          "P4 Basis-Preset Foo angelegt");

    std::string n1;
    check(mgr.duplicatePreset("Foo", &n1) && n1 == "Foo (1)",
          "P4 Foo -> Foo (1)");
    std::string n2;
    check(mgr.duplicatePreset("Foo (1)", &n2) && n2 == "Foo (2)",
          "P4 Foo (1) -> Foo (2)");
    std::string n3;
    check(mgr.duplicatePreset("Foo (2)", &n3) && n3 == "Foo (3)",
          "P4 Foo (2) -> Foo (3)");
    std::string n4;
    check(mgr.duplicatePreset("Foo (1)", &n4) && n4 == "Foo (4)",
          "P4 belegte Nummern werden uebersprungen (Foo (4))");
}

void testP5RenameCollision(const std::string& root)
{
    std::printf("P5 - Rename-Kollision & Aufraeumen\n");

    float values[PL_PARAM_COUNT];
    defaults(values);

    pldpf::DpfPresetManager mgr(root);
    mgr.init();
    check(mgr.saveAs("Alpha", values, 1, makeMeta()),
          "P5 Alpha angelegt");
    check(mgr.saveAs("Beta", values, 1, makeMeta()),
          "P5 Beta angelegt");

    check(!mgr.renamePreset("Alpha", "beta"),
          "P5 Rename auf existierenden Namen (andere Gross-/Kleinschreibung) "
          "schlaegt fehl");
    check(mgr.findByName("Alpha") != nullptr && mgr.findByName("Beta") != nullptr,
          "P5 Kein Preset wurde dabei ueberschrieben");

    std::string oldPath;
    if (const pldpf::DpfPreset* const alpha = mgr.findByName("Alpha"))
        oldPath = alpha->filePath;

    check(mgr.renamePreset("Alpha", "Gamma"),
          "P5 Rename auf freien Namen gelingt");
    check(mgr.findByName("Alpha") == nullptr
              && mgr.findByName("Gamma") != nullptr,
          "P5 Anzeigename ist umgezogen");
    check(!oldPath.empty() && !std::filesystem::exists(oldPath),
          "P5 alte .json wurde entfernt");
    const pldpf::DpfPreset* const gamma = mgr.findByName("Gamma");
    check(gamma != nullptr && std::filesystem::exists(gamma->filePath),
          "P5 neue .json existiert");

    check(!mgr.renamePreset("Gamma", "   "),
          "P5 Rename auf leeren Namen schlaegt fehl");
}

void testP6DeleteAndForwardCompat(const std::string& root)
{
    std::printf("P6 - Delete & Vorwaertskompatibilitaet\n");

    std::string gammaPath;
    {
        pldpf::DpfPresetManager mgr(root);
        mgr.init();
        if (const pldpf::DpfPreset* const gamma = mgr.findByName("Gamma"))
            gammaPath = gamma->filePath;
        check(!gammaPath.empty(), "P6 Gamma vor dem Loeschen vorhanden");
        check(mgr.deletePreset("Gamma"), "P6 deletePreset() gelingt");
        check(mgr.findByName("Gamma") == nullptr,
              "P6 Preset ist aus der Liste verschwunden");
        check(!gammaPath.empty() && !std::filesystem::exists(gammaPath),
              "P6 .json wurde entfernt");
    }

    const std::string sparsePath = root + "/Sparse.json";
    {
        std::ofstream out(sparsePath.c_str(), std::ios::binary);
        out << "{\n"
               "  \"schemaVersion\": 1,\n"
               "  \"name\": \"Sparse\",\n"
               "  \"meta\": { \"modifiedUtc\": \"2026-12-05T17:15:00Z\","
               " \"latencySamples\": 4224, \"latencyMs\": 88.0,"
               " \"sampleRate\": 48000.0 },\n"
               "  \"phaseLockMode\": 2,\n"
               "  \"params\": { \"pitchSemitones\": 7.0,"
               " \"fftSize\": 3, \"unknownFutureKey\": 123 }\n"
               "}\n";
    }

    const std::string fallbackPath = root + "/Fallback.json";
    {
        std::ofstream out(fallbackPath.c_str(), std::ios::binary);
        out << "{\n"
               "  \"schemaVersion\": 999,\n"
               "  \"params\": { \"pitchSemitones\": -3.0,"
               " \"dryWet\": 55.0 }\n"
               "}\n";
    }

    const std::string brokenPath = root + "/Broken.json";
    {
        std::ofstream out(brokenPath.c_str(), std::ios::binary);
        out << "{ this is not valid json";
    }

    pldpf::DpfPresetManager mgr(root);
    check(mgr.init(), "P6 init() ignoriert korrupte Dateien ohne Absturz");

    const pldpf::DpfPreset* const sparse = mgr.findByName("Sparse");
    check(sparse != nullptr, "P6 Sparse-JSON wird geladen");
    if (sparse != nullptr)
    {
        check(near(sparse->params[PL_PARAM_PITCH_SEMITONES], 7.0),
              "P6 bekannter Parameter aus Sparse-JSON");
        check(near(sparse->params[PL_PARAM_FFT_SIZE], 3.0),
              "P6 fftSize 3 aus Sparse-JSON");
        check(near(sparse->params[PL_PARAM_DRY_WET],
                   static_cast<float>(pl_params_at(PL_PARAM_DRY_WET)->def)),
              "P6 fehlender Parameter nutzt Deskriptor-Default");
        /* WP-95: altes Preset ohne die 2 neuen Schluessel faellt sauber auf
         * Vocal (-66 dBFS) zurueck. */
        check(near(sparse->params[PL_PARAM_DETECTION_PROFILE],
                   static_cast<float>(pl_params_at(PL_PARAM_DETECTION_PROFILE)->def)),
              "P6 fehlendes detectionProfile nutzt Default (Vocal)");
        check(near(sparse->params[PL_PARAM_LEVEL_GATE_DB],
                   static_cast<float>(pl_params_at(PL_PARAM_LEVEL_GATE_DB)->def)),
              "P6 fehlendes levelGateDb nutzt Default (-66 dBFS)");
        /* WP-96/96b: altes Preset ohne die neuen Schluessel faellt sauber auf
         * 54 ms (unbenutzt) und Off zurueck. */
        check(near(sparse->params[PL_PARAM_DETECTOR_SYNC_MS],
                   static_cast<float>(pl_params_at(PL_PARAM_DETECTOR_SYNC_MS)->def)),
              "P6 fehlendes detectorSyncMs nutzt Default (54 ms)");
        check(near(sparse->params[PL_PARAM_WET_ATTACK_SWELL_MS],
                   static_cast<float>(pl_params_at(PL_PARAM_WET_ATTACK_SWELL_MS)->def)),
              "P6 fehlendes wetAttackSwellMs nutzt Default (0 ms)");
        check(near(sparse->params[PL_PARAM_DETECTOR_SYNC_MODE],
                   static_cast<float>(pl_params_at(PL_PARAM_DETECTOR_SYNC_MODE)->def)),
              "P6 fehlendes detectorSyncMode nutzt Default (Off)");
        /* WP-97: 64-Parameter-Altpresets fallen auf YIN/YIN/Vocal/25/1200/-66
         * zurueck. */
        check(near(sparse->params[PL_PARAM_PITCH_DETECTOR],
                   static_cast<float>(pl_params_at(PL_PARAM_PITCH_DETECTOR)->def))
              && near(sparse->params[PL_PARAM_REF_PITCH_DETECTOR],
                   static_cast<float>(pl_params_at(PL_PARAM_REF_PITCH_DETECTOR)->def)),
              "P6 fehlende Detektoren nutzen Default (YIN)");
        check(near(sparse->params[PL_PARAM_REF_DETECTION_PROFILE],
                   static_cast<float>(pl_params_at(PL_PARAM_REF_DETECTION_PROFILE)->def))
              && near(sparse->params[PL_PARAM_REF_PITCH_MIN_HZ],
                   static_cast<float>(pl_params_at(PL_PARAM_REF_PITCH_MIN_HZ)->def))
              && near(sparse->params[PL_PARAM_REF_PITCH_MAX_HZ],
                   static_cast<float>(pl_params_at(PL_PARAM_REF_PITCH_MAX_HZ)->def))
              && near(sparse->params[PL_PARAM_REF_LEVEL_GATE_DB],
                   static_cast<float>(pl_params_at(PL_PARAM_REF_LEVEL_GATE_DB)->def)),
              "P6 fehlende Sidechain-Parameter nutzen Deskriptor-Defaults");
        /* WP-99: altes 71-Parameter-Preset ohne Fixed-Stack-Schluessel faellt
         * auf Slot 1 = 0 st, Slots 2..8 = Off und Fill = On zurueck. */
        check(near(sparse->params[PL_PARAM_STACK_SLOT_1], 0.0),
              "P6 fehlender stackSlot1 nutzt Default (0 st)");
        check(near(sparse->params[PL_PARAM_STACK_SLOT_2], -25.0)
                  && near(sparse->params[PL_PARAM_STACK_SLOT_8], -25.0),
              "P6 fehlende stackSlot2..8 nutzen Default (Off)");
        check(near(sparse->params[PL_PARAM_STACK_FILL], 1.0),
              "P6 fehlender stackFill nutzt Default (On)");
        /* WP-99c: altes Preset ohne Retrigger faellt auf 0 ms = Off zurueck. */
        check(near(sparse->params[PL_PARAM_HUMANIZE_RETRIGGER_MS], 0.0),
              "P6 fehlender humanizeRetriggerMs nutzt Default (Off)");
        /* WP-100: 81-Parameter-Altpreset ohne voiceUnison faellt auf Off 1x. */
        check(near(sparse->params[PL_PARAM_VOICE_UNISON], 0.0),
              "P6 fehlendes voiceUnison nutzt Default (Off 1x)");
        check(sparse->phaseLockMode == 2, "P6 phaseLockMode aus Sparse-JSON");
        check(sparse->meta.latencySamples == 4224u,
              "P6 Metadaten aus Sparse-JSON");
    }

    const pldpf::DpfPreset* const fallback = mgr.findByName("Fallback");
    check(fallback != nullptr,
          "P6 fehlender Name faellt auf den Dateinamen zurueck");
    if (fallback != nullptr)
    {
        check(near(fallback->params[PL_PARAM_PITCH_SEMITONES], -3.0)
                  && near(fallback->params[PL_PARAM_DRY_WET], 55.0),
              "P6 unbekannte schemaVersion + Teil-Parameter laden sauber");
    }

    check(mgr.findByName("Broken") == nullptr,
          "P6 korrupte JSON wird uebersprungen");
}

/* WP-100c: schemaVersion 2 roundtrip (-1/0/75/501) und Migration von
 * schemaVersion 1 (Legacy-Choice 0/1/2 -> -1/150/501). */
void testP7PortamentoMigration(const std::string& root)
{
    std::printf("P7 - WP-100c Portamento-Migration & Roundtrip\n");

    const float v2Values[4] = { -1.0f, 0.0f, 75.0f, 501.0f };
    for (int k = 0; k < 4; ++k)
    {
        float values[PL_PARAM_COUNT];
        defaults(values);
        setP(values, PL_PARAM_PORTAMENTO_MODE, v2Values[k]);
        const std::string name = "Porta V2 " + std::to_string(k);
        {
            pldpf::DpfPresetManager mgr(root);
            mgr.init();
            check(mgr.saveAs(name, values, 1, makeMeta()),
                  "P7 schemaVersion 2 Preset gespeichert");
        }
        pldpf::DpfPresetManager fresh(root);
        fresh.init();
        const pldpf::DpfPreset* const p = fresh.findByName(name);
        check(p != nullptr
                  && near(p->params[PL_PARAM_PORTAMENTO_MODE], v2Values[k]),
              "P7 schemaVersion 2 portamentoMode exakt zurueckgelesen");
    }

    const float legacyIn[3] = { 0.0f, 1.0f, 2.0f };
    const float legacyOut[3] = { -1.0f, 150.0f, 501.0f };
    for (int k = 0; k < 3; ++k)
    {
        const std::string nm = "Legacy Porta " + std::to_string(k);
        const std::string path = root + "/" + nm + ".json";
        std::ofstream out(path.c_str(), std::ios::binary);
        out << "{\n"
               "  \"schemaVersion\": 1,\n"
               "  \"name\": \"" << nm << "\",\n"
               "  \"params\": { \"portamentoMode\": " << legacyIn[k] << " }\n"
               "}\n";
    }

    pldpf::DpfPresetManager mgr(root);
    mgr.init();
    for (int k = 0; k < 3; ++k)
    {
        const std::string nm = "Legacy Porta " + std::to_string(k);
        const pldpf::DpfPreset* const p = mgr.findByName(nm);
        check(p != nullptr
                  && near(p->params[PL_PARAM_PORTAMENTO_MODE], legacyOut[k]),
              "P7 schemaVersion 1 portamentoMode migriert (0->-1, 1->150, 2->501)");
    }
}

/* Audit E / P1.8b: eine Kern-Latenzformel fuer Factory-Metadaten und
 * eindeutige Temp-Dateien beim atomaren Schreiben. */
void testP8LatencyAndTempFiles(const std::string& root)
{
    std::printf("P8 - Kern-Latenzmetadaten & eindeutige Temp-Dateien\n");

    const int vocoder = pl_poly_engine_nominal_latency_for_config(
        0, 4096, 40, 48000.0, 0, 0, 1, 0, 0, 0.0f);
    const int wsola = pl_poly_engine_nominal_latency_for_config(
        3, 4096, 40, 48000.0, 0, 0, 1, 0, 0, 0.0f);
    const int wsolaLook = pl_poly_engine_nominal_latency_for_config(
        3, 4096, 40, 48000.0, 0, 1, 1, 0, 0, 0.0f);
    check(vocoder == 4224, "P8 Vocoder 4096 @48k == 4224");
    check(wsola == 1400,
          "P8 WSOLA 4096 @48k == 1400 (nicht Vocoder-Latenz)");
    check(wsola > 0 && wsolaLook == wsola + pl_lpc_lookahead_samples(48000.0),
          "P8 WSOLA + Lookahead addiert exakt die LPC-Vorlaufzeit");

    std::error_code ecClean;
    const std::string p8root = root + "/p8_factory";
    std::filesystem::remove_all(p8root, ecClean);
    std::filesystem::create_directories(p8root, ecClean);

    pldpf::DpfPresetManager mgr(p8root);
    mgr.init();
    bool metaOk = true;
    for (const pldpf::DpfPreset& p : mgr.presets())
    {
        const int motor = static_cast<int>(
            std::lround(p.params[PL_PARAM_ENGINE_MOTOR]));
        const int fftIdx = static_cast<int>(
            std::lround(p.params[PL_PARAM_FFT_SIZE]));
        const int psyncMs = static_cast<int>(
            std::lround(p.params[PL_PARAM_PSYNC_WINDOW_MS]));
        const int bb = (p.params[PL_PARAM_BEATBOX_BYPASS] > 0.5f) ? 1 : 0;
        const int look = (p.params[PL_PARAM_FORMANT_LOOKAHEAD] > 0.5f) ? 1 : 0;
        const int fmode = static_cast<int>(
            std::lround(p.params[PL_PARAM_FORMANT_MODE]));
        const int src = static_cast<int>(
            std::lround(p.params[PL_PARAM_PITCH_SOURCE]));
        const int smode = static_cast<int>(
            std::lround(p.params[PL_PARAM_DETECTOR_SYNC_MODE]));
        const float sms = p.params[PL_PARAM_DETECTOR_SYNC_MS];
        const int want = pl_poly_engine_nominal_latency_for_config(
            motor, pl_params_fft_size_from_index(fftIdx), psyncMs, 48000.0,
            bb, look, fmode, src, smode, sms);
        if (p.meta.latencySamples != static_cast<uint32_t>(want))
            metaOk = false;
    }
    check(metaOk, "P8 alle Factory-Metadaten == Kern-Nominalformel");

    bool noTmp = true;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(p8root, ec))
    {
        const std::string name = entry.path().filename().string();
        if (name.find(".tmp.") != std::string::npos)
            noTmp = false;
    }
    check(ec.value() == 0 && noTmp,
          "P8 keine .tmp.<pid>.<seq>-Dateien nach atomaren Saves");
}

} // namespace

int main()
{
    std::printf("PitchLab DPF-Preset-Tests (P1..P7)\n\n");

#if defined(_WIN32)
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const std::string root = std::string("tmp/dpf_presets_test_") + std::to_string(pid);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    if (ec)
    {
        std::printf("FAIL: Testverzeichnis %s nicht anlegbar\n", root.c_str());
        return 1;
    }

    testP1FactorySeedingRecovery(root);
    testP2Roundtrip(root);
    testP3Locale(root);
    testP4DuplicateNumbering(root);
    testP5RenameCollision(root);
    testP6DeleteAndForwardCompat(root);
    testP7PortamentoMigration(root);
    testP8LatencyAndTempFiles(root);

    std::filesystem::remove_all(root, ec);

    std::printf("\n%s (%d Fehler)\n",
                (g_failures == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER",
                g_failures);
    return (g_failures == 0) ? 0 : 1;
}
