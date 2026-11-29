/*
 * PitchLab - Host-Seite des Zustandsschemas (WP-31, JUCE-gebundener Teil).
 *
 * Dieser Test schliesst die Luecke, die im C-Test (tests/state_test.c) offen
 * blieb: Der XML-Transport des PITCHLAB_STATE-Blobs, der Legacy-Fallback
 * (Schema 1/2 ohne Blob, u. a. pitchReference), die Anwendung auf die APVTS-
 * Werte und die Fehlerflanken im Adapter (src/PluginProcessor.cpp).
 *
 * Er laeuft OHNE Host und OHNE Display: JUCE wird nur ueber
 * juce::ScopedJuceInitialiser_GUI (MessageManager, kein Audio-Device, kein
 * Editor) initialisiert und der PluginProcessor direkt instanziiert (kein
 * createPluginFilter). Es werden keine Audio-Blocks gerendert.
 *
 * Fixtures (tests/data/): reines APVTS-XML im von JUCE geschriebenen Format
 *   <PITCHLABSETTINGS VersionCode=.. ReferenceSchema=..>
 *     <PARAM id="<paramID>" value="<denormalisierter Wert>"/>
 * Als Wurzel-Tag wird "PITCHLABSETTINGS" verwendet, weil
 * PluginProcessor::getStateInformation() genau das schreibt.
 *
 * WICHTIG ZUR HERKUNFT DER H3-FIXTURES:
 * Die Dateien legacy_schema1.xml und legacy_schema2.xml sind KONSTRUIERT aus
 * der tatsaechlichen Migrationslogik (pl_migrate_legacy_state() in
 * src/midi/pl_factor_resolver.c sowie der Legacy-Zweig in
 * setStateInformation()). Es lagen KEINE echten historischen Presets vor;
 * die Dateien sind entsprechend als konstruiert markiert und NICHT als "echt"
 * ausgewiesen.
 *
 * Testfaelle:
 *   H1  Neues Format, Roundtrip: setzen -> getState -> 2. Instanz setState.
 *       Alle APVTS-Werte gleich; PITCHLAB_STATE vorhanden und dekodierbar.
 *   H2  Legacy ohne Blob (Schema 3): Laden gelingt, Werte == Fixture.
 *   H3  Legacy-Migration (Schema 1 und 2): migrierte Werte == dokumentierte
 *       Semantik.
 *   H4  Korrupter Blob (manipulierte Version / abgeschnitten): Blob wird NICHT
 *       teilweise angewandt; die APVTS-Werte bleiben unveraendert; kein Crash.
 *       Der Adapter faellt auf den Legacy-Pfad zurueck (dokumentiert).
 *   H5  Fremder Zusatzknoten: Laden gelingt weiter (Vorwaertskompatibilitaet).
 *   H6  Blob hat Vorrang vor dem widerspruechlichen APVTS-Baum.
 */

#include <JuceHeader.h>

#include "PluginProcessor.h"
#include "core/pl_params.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <memory>

namespace
{
    constexpr double kSampleRate = 48000.0;
    constexpr int    kBlockSize  = 512;
    /* Header 12 + PARAMS (4 + 4*PL_PARAM_COUNT) + ENGINE 10 + ROUTING 4.
       Aus PL_PARAM_COUNT berechnet, damit ein neuer Parameter hier nicht
       still eine falsche Groesse prueft. */
    constexpr size_t kBlobSize   = 12u + (4u + 4u * PL_PARAM_COUNT)
                                 + 10u + 4u;

    int g_fail = 0;

    void report (const char* name, bool ok, const juce::String& detail = {})
    {
        std::printf ("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name,
                     detail.toRawUTF8());
        if (! ok)
            ++g_fail;
    }

    /* --- Parameter-Zugriff ueber die APVTS (nicht ueber die UI) ----------- */

    float rawValue (PluginProcessor& p, const char* id)
    {
        if (auto* a = p.parameters.getRawParameterValue (id))
            return a->load();
        return 0.0f;
    }

    void setValue (PluginProcessor& p, const char* id, float value)
    {
        if (auto* param = p.parameters.getParameter (id))
        {
            const auto& range = param->getNormalisableRange();
            param->setValueNotifyingHost (range.convertTo0to1 (value));
        }
    }

    /* Gleichheit "gleicher Parameterwert": Float mit kleiner Toleranz (die
     * APVTS normalisiert/denormalisiert beim Setzen), Choice/Int/Bool als
     * gleicher ganzzahliger Index. */
    bool paramEqual (PluginProcessor& p, const char* id, double expected,
                     juce::String& err)
    {
        const PL_ParamDesc* d = pl_params_find (id);
        const float got = rawValue (p, id);
        const bool ok = (d != nullptr && d->type == PL_PARAM_FLOAT)
                            ? std::abs ((double) got - expected) <= 1e-4
                            : std::abs ((double) got - expected) < 0.5;
        if (! ok)
            err << id << ": erwartet " << expected << ", bekam " << got << "; ";
        return ok;
    }

    bool compareProcessors (PluginProcessor& a, PluginProcessor& b,
                            juce::String& err)
    {
        bool allOk = true;
        for (int i = 0; i < PL_PARAM_COUNT; ++i)
        {
            const PL_ParamDesc* d = pl_params_at (i);
            if (d == nullptr)
                continue;
            const float va = rawValue (a, d->id);
            const float vb = rawValue (b, d->id);
            const bool ok = (d->type == PL_PARAM_FLOAT)
                                ? std::abs (va - vb) <= 1e-4f
                                : std::abs (va - vb) < 0.5f;
            if (! ok)
            {
                allOk = false;
                err << d->id << " A=" << va << " B=" << vb << "; ";
            }
        }
        return allOk;
    }

    bool compareToDefaults (PluginProcessor& p, juce::String& err)
    {
        bool allOk = true;
        for (int i = 0; i < PL_PARAM_COUNT; ++i)
        {
            const PL_ParamDesc* d = pl_params_at (i);
            if (d == nullptr)
                continue;
            const float got = rawValue (p, d->id);
            const bool ok = (d->type == PL_PARAM_FLOAT)
                                ? std::abs ((double) got - d->def) <= 1e-4
                                : std::abs ((double) got - d->def) < 0.5;
            if (! ok)
            {
                allOk = false;
                err << d->id << " erwartet(default)=" << d->def
                    << " bekam=" << got << "; ";
            }
        }
        return allOk;
    }

    /* --- XML-/Blob-Helfer ------------------------------------------------ */

    std::unique_ptr<juce::XmlElement> loadFixture (const char* name)
    {
        const juce::File f = juce::File (PL_STATE_DATA_DIR).getChildFile (name);
        if (! f.existsAsFile())
        {
            std::printf ("FEHLER: Fixture fehlt: %s\n", f.getFullPathName().toRawUTF8());
            return {};
        }
        return juce::XmlDocument (f).getDocumentElement();
    }

    void applyXml (PluginProcessor& p, const juce::XmlElement& xml)
    {
        juce::MemoryBlock mb;
        juce::AudioProcessor::copyXmlToBinary (xml, mb);
        p.setStateInformation (mb.getData(), (int) mb.getSize());
    }

    std::unique_ptr<juce::XmlElement> saveXml (PluginProcessor& p)
    {
        juce::MemoryBlock mb;
        p.getStateInformation (mb);
        return juce::AudioProcessor::getXmlFromBinary (mb.getData(), (int) mb.getSize());
    }

    juce::MemoryBlock decodeBlob (const juce::XmlElement& node)
    {
        juce::MemoryOutputStream out;
        juce::Base64::convertFromBase64 (out, node.getAllSubText());
        return juce::MemoryBlock (out.getData(), out.getDataSize());
    }

    void replaceBlobText (juce::XmlElement& node,
                          const void* data, size_t size)
    {
        node.deleteAllChildElements();
        node.addTextElement (juce::Base64::toBase64 (data, size));
    }

    /* Setzt alle Spiegel-<PARAM>-Werte auf die Deskriptor-Defaults. */
    void mirrorToDefaults (juce::XmlElement& root)
    {
        for (auto* child : root.getChildIterator())
        {
            if (! child->hasTagName ("PARAM"))
                continue;
            const auto id = child->getStringAttribute ("id");
            if (const PL_ParamDesc* d = pl_params_find (id.toRawUTF8()))
                child->setAttribute ("value", d->def);
        }
    }

    /* Setzt einzelne Spiegel-<PARAM>-Werte (fuer den Widerspruchsfall H6). */
    void mirrorSet (juce::XmlElement& root, const char* id, double value)
    {
        for (auto* child : root.getChildIterator())
            if (child->hasTagName ("PARAM")
                && child->getStringAttribute ("id") == id)
            {
                child->setAttribute ("value", value);
                return;
            }
    }

    /* Konfiguration V1 fuer H1/H6 (bewusst nicht die Defaults). */
    void configureV1 (PluginProcessor& p)
    {
        setValue (p, "pitchSemitones", 7.0f);
        setValue (p, "fftSize", 1.0f);            /* 2048 */
        setValue (p, "oversampling", 1.0f);       /* 8 */
        setValue (p, "a4", 432.0f);
        setValue (p, "fixedReferenceNote", 60.0f);
        setValue (p, "confidenceGate", 0.6f);
        setValue (p, "pitchThreshold", 0.2f);
        setValue (p, "midiOutEnabled", 0.0f);
        setValue (p, "bendRange", 5.0f);
        setValue (p, "pitchSource", 2.0f);        /* MIDI_MONO */
        setValue (p, "pitchReference", 1.0f);     /* Follow Input */
        setValue (p, "glideMs", 120.0f);
        setValue (p, "maxVoices", 6.0f);
        setValue (p, "voiceMix", 1.0f);
        setValue (p, "dryWet", 55.0f);
        setValue (p, "spread", 40.0f);
        setValue (p, "velocityFloor", -40.0f);
        setValue (p, "velocityCeiling", -4.0f);
        setValue (p, "formantMode", 1.0f);    /* bewahren (WP-61) */
    }

    /* --- H1 -------------------------------------------------------------- */

    void testH1()
    {
        PluginProcessor a;
        a.prepareToPlay (kSampleRate, kBlockSize);
        configureV1 (a);

        juce::MemoryBlock mb;
        a.getStateInformation (mb);
        report ("H1a", mb.getSize() > kBlobSize,
                "getStateInformation liefert einen XML-/Blob-Traeger");

        /* PITCHLAB_STATE vorhanden und dekodierbar. */
        auto xml = juce::AudioProcessor::getXmlFromBinary (mb.getData(), (int) mb.getSize());
        report ("H1b",
                xml != nullptr && xml->hasTagName ("PITCHLABSETTINGS"),
                "Wurzel-Tag PITCHLABSETTINGS");
        const juce::XmlElement* node = xml != nullptr
                                           ? xml->getChildByName ("PITCHLAB_STATE")
                                           : nullptr;
        report ("H1c", node != nullptr, "PITCHLAB_STATE-Knoten vorhanden");
        if (node != nullptr)
        {
            const juce::MemoryBlock blob = decodeBlob (*node);
            const auto* b = static_cast<const unsigned char*> (blob.getData());
            const bool decodable = blob.getSize() == kBlobSize
                                   && b[0] == 'P' && b[1] == 'L'
                                   && b[2] == 'S' && b[3] == 'T'
                                   && (unsigned) (b[4] | (b[5] << 8)) == 1u
                                   && (unsigned) (b[6] | (b[7] << 8))
                                          == (unsigned) PL_PARAM_COUNT;
            report ("H1d", decodable,
                    "Blob base64-dekodierbar, Magic/Version/ParamCount gueltig");
        }

        PluginProcessor b;
        b.prepareToPlay (kSampleRate, kBlockSize);
        b.setStateInformation (mb.getData(), (int) mb.getSize());

        juce::String err;
        const bool roundtrip = compareProcessors (a, b, err);
        report ("H1e", roundtrip,
                roundtrip ? "alle " + juce::String (PL_PARAM_COUNT)
                                + " APVTS-Werte gleich"
                          : err);
    }

    /* --- H2 -------------------------------------------------------------- */

    void testH2()
    {
        auto xml = loadFixture ("legacy_apvts_schema3.xml");
        if (xml == nullptr)
        {
            report ("H2", false, "Fixture legacy_apvts_schema3.xml fehlt");
            return;
        }
        report ("H2a", xml->getChildByName ("PITCHLAB_STATE") == nullptr,
                "Fixture enthaelt keinen PITCHLAB_STATE-Knoten");

        PluginProcessor b;
        b.prepareToPlay (kSampleRate, kBlockSize);
        applyXml (b, *xml);

        struct Expect { const char* id; double v; };
        static const Expect kExpect[] = {
            { "pitchSemitones", 5.0 }, { "fftSize", 1.0 },
            { "oversampling", 1.0 },   { "a4", 432.0 },
            { "fixedReferenceNote", 60.0 }, { "confidenceGate", 0.6 },
            { "pitchThreshold", 0.2 }, { "midiOutEnabled", 0.0 },
            { "bendRange", 5.0 },      { "pitchSource", 2.0 },
            { "pitchReference", 1.0 }, { "glideMs", 120.0 },
            { "maxVoices", 7.0 },      { "voiceMix", 2.0 },
            { "dryWet", 55.0 },        { "spread", 40.0 },
            { "velocityFloor", -40.0 },{ "velocityCeiling", -4.0 }
        };
        bool ok = true;
        juce::String err;
        for (const auto& e : kExpect)
            ok = paramEqual (b, e.id, e.v, err) && ok;
        report ("H2b", ok, ok ? juce::String ("Legacy-Schema 3 1:1 geladen") : err);
    }

    /* --- H3 -------------------------------------------------------------- */

    void testH3()
    {
        {   /* Schema 1: altes 3er-Referenzschema. */
            auto xml = loadFixture ("legacy_schema1.xml");
            if (xml == nullptr)
            {
                report ("H3-1", false, "Fixture legacy_schema1.xml fehlt");
            }
            else
            {
                PluginProcessor b;
                b.prepareToPlay (kSampleRate, kBlockSize);
                applyXml (b, *xml);

                juce::String err;
                bool ok = true;
                /* pitchSource 1(MIDI_MONO) -> 2; pitchReference 1(RELATIVE) -> 1 */
                ok = paramEqual (b, "pitchSource", 2.0, err) && ok;
                ok = paramEqual (b, "pitchReference", 1.0, err) && ok;
                ok = paramEqual (b, "pitchSemitones", 3.0, err) && ok;
                ok = paramEqual (b, "dryWet", 70.0, err) && ok;
                report ("H3-1", ok,
                        ok ? juce::String ("Schema 1: src 1->2, ref 1->1, Rest erhalten")
                           : err);
            }
        }

        {   /* Schema 2: "Follow Reference" -> pitchSource REFERENCE. */
            auto xml = loadFixture ("legacy_schema2.xml");
            if (xml == nullptr)
            {
                report ("H3-2", false, "Fixture legacy_schema2.xml fehlt");
            }
            else
            {
                PluginProcessor b;
                b.prepareToPlay (kSampleRate, kBlockSize);
                applyXml (b, *xml);

                juce::String err;
                bool ok = true;
                /* pitchReference 2(Follow Reference) -> src 1(REFERENCE), ref 0 */
                ok = paramEqual (b, "pitchSource", 1.0, err) && ok;
                ok = paramEqual (b, "pitchReference", 0.0, err) && ok;
                ok = paramEqual (b, "pitchSemitones", 4.0, err) && ok;
                ok = paramEqual (b, "maxVoices", 3.0, err) && ok;
                report ("H3-2", ok,
                        ok ? juce::String ("Schema 2: Follow Reference -> src REFERENCE(1), ref Snap(0)")
                           : err);
            }
        }
    }

    /* --- H4 -------------------------------------------------------------- */

    /* Baut aus einem gueltigen A-Zustand ein XML mit korruptem Blob und
     * Mirror == Defaults; laedt es in eine frische Default-Instanz. */
    void runH4Case (const char* label, bool truncate)
    {
        PluginProcessor a;
        a.prepareToPlay (kSampleRate, kBlockSize);
        configureV1 (a);   /* Blob traegt V1 (bewusst != Defaults). */

        auto xml = saveXml (a);
        if (xml == nullptr)
        {
            report (label, false, "A-Zustand nicht lesbar");
            return;
        }

        auto* node = xml->getChildByName ("PITCHLAB_STATE");
        if (node == nullptr)
        {
            report (label, false, "PITCHLAB_STATE fehlt im A-Zustand");
            return;
        }

        juce::MemoryBlock blob = decodeBlob (*node);
        if (truncate)
        {
            /* Abgeschnittene Daten: nur die ersten 60 Byte. */
            replaceBlobText (*node, blob.getData(), 60);
        }
        else
        {
            /* Manipulierte Version: Formatversion 1 -> 2. */
            auto* bytes = static_cast<unsigned char*> (blob.getData());
            bytes[4] = 2;
            bytes[5] = 0;
            replaceBlobText (*node, blob.getData(), blob.getSize());
            node->setAttribute ("version", 2);
        }

        /* Spiegel == Defaults: so ist "unveraendert" beobachtbar und ein
         * (fehlerhaftes) Teil-Anwenden des V1-Blobs wuerde auffallen. */
        mirrorToDefaults (*xml);

        PluginProcessor b;
        b.prepareToPlay (kSampleRate, kBlockSize);

        applyXml (b, *xml);   /* darf nicht crashen */

        juce::String err;
        const bool unchanged = compareToDefaults (b, err);
        report (label, unchanged,
                unchanged
                    ? juce::String ("Blob abgelehnt, Legacy-Pfad (Mirror=Defaults) "
                                    "=> APVTS unveraendert, kein Crash")
                    : err);
    }

    void testH4()
    {
        runH4Case ("H4a", false);   /* manipulierte Version */
        runH4Case ("H4b", true);    /* abgeschnittene Daten */
    }

    /* --- H5 -------------------------------------------------------------- */

    void testH5()
    {
        PluginProcessor a;
        a.prepareToPlay (kSampleRate, kBlockSize);
        configureV1 (a);

        auto xml = saveXml (a);
        if (xml == nullptr)
        {
            report ("H5", false, "A-Zustand nicht lesbar");
            return;
        }

        auto* foreign = xml->createNewChildElement ("FUTURE_NODE");
        foreign->setAttribute ("answer", 42);
        foreign->setAttribute ("note", "unbekannt");

        PluginProcessor b;
        b.prepareToPlay (kSampleRate, kBlockSize);
        applyXml (b, *xml);

        juce::String err;
        const bool ok = compareProcessors (a, b, err);
        report ("H5", ok,
                ok ? juce::String ("fremder Zusatzknoten ignoriert, Werte korrekt")
                   : err);
    }

    /* --- H6 -------------------------------------------------------------- */

    void testH6()
    {
        PluginProcessor a;
        a.prepareToPlay (kSampleRate, kBlockSize);
        configureV1 (a);

        auto xml = saveXml (a);
        if (xml == nullptr)
        {
            report ("H6", false, "A-Zustand nicht lesbar");
            return;
        }

        /* Widerspruechlicher APVTS-Baum; der Blob bleibt der von V1. */
        mirrorSet (*xml, "pitchSemitones", -12.0);
        mirrorSet (*xml, "fftSize", 0.0);
        mirrorSet (*xml, "dryWet", 0.0);
        mirrorSet (*xml, "maxVoices", 1.0);
        mirrorSet (*xml, "pitchSource", 0.0);

        PluginProcessor b;
        b.prepareToPlay (kSampleRate, kBlockSize);
        applyXml (b, *xml);

        juce::String err;
        bool ok = compareProcessors (a, b, err);   /* Blob == V1 gewinnt */
        ok = paramEqual (b, "pitchSemitones", 7.0, err) && ok;
        report ("H6", ok,
                ok ? juce::String ("Blob hat Vorrang (Werte == V1, nicht Mirror)")
                   : err);
    }

    /* --- H7 -------------------------------------------------------------- */

    void populateChoiceBox (juce::ComboBox& box, const char* id)
    {
        const PL_ParamDesc* d = pl_params_find (id);
        if (d == nullptr || d->choices == nullptr)
            return;
        for (int c = 0; c < d->nChoices; ++c)
            box.addItem (d->choices[c], c + 1);
    }

    void testH7()
    {
        PluginProcessor a;
        a.prepareToPlay (kSampleRate, kBlockSize);
        setValue (a, "engineMotor", 2.0f);
        setValue (a, "formantMode", 1.0f);
        setValue (a, "pitchSource", 3.0f);

        juce::MemoryBlock mb;
        a.getStateInformation (mb);

        PluginProcessor b;
        b.prepareToPlay (kSampleRate, kBlockSize);

        juce::ComboBox motorBox, formantBox, sourceBox;
        populateChoiceBox (motorBox, "engineMotor");
        populateChoiceBox (formantBox, "formantMode");
        populateChoiceBox (sourceBox, "pitchSource");

        using Attach = juce::AudioProcessorValueTreeState::ComboBoxAttachment;
        Attach motorAtt (b.parameters, "engineMotor", motorBox);
        Attach formantAtt (b.parameters, "formantMode", formantBox);
        Attach sourceAtt (b.parameters, "pitchSource", sourceBox);

        b.setStateInformation (mb.getData(), (int) mb.getSize());

        juce::String err;
        bool okLoad = (motorBox.getSelectedItemIndex() == 2
                       && formantBox.getSelectedItemIndex() == 1
                       && sourceBox.getSelectedItemIndex() == 3);
        okLoad = paramEqual (b, "engineMotor", 2.0, err) && okLoad;
        okLoad = paramEqual (b, "formantMode", 1.0, err) && okLoad;
        okLoad = paramEqual (b, "pitchSource", 3.0, err) && okLoad;
        report ("H7a", okLoad,
                okLoad ? juce::String ("ComboBoxes zeigen geladene Blob-Werte (2/1/3)")
                       : ("Laden: motor=" + juce::String (motorBox.getSelectedItemIndex())
                          + " formant=" + juce::String (formantBox.getSelectedItemIndex())
                          + " source=" + juce::String (sourceBox.getSelectedItemIndex()) + " " + err));

        /* Anschliessende UI-Aenderung darf nicht zurueckschnappen. */
        motorBox.setSelectedItemIndex (3, juce::sendNotificationSync);
        formantBox.setSelectedItemIndex (0, juce::sendNotificationSync);
        sourceBox.setSelectedItemIndex (2, juce::sendNotificationSync);

        err.clear();
        bool okUi = (motorBox.getSelectedItemIndex() == 3
                     && formantBox.getSelectedItemIndex() == 0
                     && sourceBox.getSelectedItemIndex() == 2);
        okUi = paramEqual (b, "engineMotor", 3.0, err) && okUi;
        okUi = paramEqual (b, "formantMode", 0.0, err) && okUi;
        okUi = paramEqual (b, "pitchSource", 2.0, err) && okUi;

        /* Auch im Kern-State (PITCHLAB_STATE Blob) ueberpruefen. */
        auto xml = saveXml (b);
        const juce::XmlElement* node = (xml != nullptr) ? xml->getChildByName ("PITCHLAB_STATE") : nullptr;
        if (node != nullptr)
        {
            const juce::MemoryBlock blob = decodeBlob (*node);
            PL_Instance* probe = pl_instance_create();
            PL_InstanceState st {};
            const bool loaded = (probe != nullptr
                                 && pl_instance_state_load (probe, blob.getData(), blob.getSize()) == PL_STATE_OK
                                 && pl_instance_state_get (probe, &st) == 0);
            if (! loaded
                || std::abs (st.param[PL_PARAM_ENGINE_MOTOR] - 3.0f) >= 0.5f
                || std::abs (st.param[PL_PARAM_FORMANT_MODE] - 0.0f) >= 0.5f
                || std::abs (st.param[PL_PARAM_PITCH_SOURCE] - 2.0f) >= 0.5f)
            {
                okUi = false;
                err << "pl_instance state mismatch after UI change; ";
            }
            pl_instance_destroy (&probe);
        }
        else
        {
            okUi = false;
            err << "PITCHLAB_STATE fehlt nach UI-Aenderung; ";
        }

        report ("H7b", okUi,
                okUi ? juce::String ("ComboBoxes + APVTS + pl_instance uebernehmen neue UI-Auswahl (3/0/2)")
                     : err);
    }

    /* --- H8 (Paket H): Legacy formantMode == 3 migrieren --------------- */
    void testH8()
    {
        juce::XmlElement xml ("PITCHLABSETTINGS");
        xml.setAttribute ("ReferenceSchema", 3);
        auto* mode = xml.createNewChildElement ("PARAM");
        mode->setAttribute ("id", "formantMode");
        mode->setAttribute ("value", 3.0);

        PluginProcessor p;
        p.prepareToPlay (kSampleRate, kBlockSize);
        applyXml (p, xml);

        juce::String err;
        const bool ok = paramEqual (p, "formantMode", 1.0, err)
                        && paramEqual (p, "formantModel", 1.0, err);
        report ("H8", ok,
                ok ? juce::String ("formantMode=3 -> 1 + formantModel=1")
                   : err);
    }
}

int main()
{
    /* Kein Display, kein Audio-Device, kein Editor: nur der MessageManager. */
    juce::ScopedJuceInitialiser_GUI juceInit;

    std::printf ("PitchLab Zustandsschema - JUCE-Adapter (WP-31)\n");

    testH1();
    testH2();
    testH3();
    testH4();
    testH5();
    testH6();
    testH7();
    testH8();

    std::printf ("\n%s (%d Fehler)\n",
                 g_fail == 0 ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
