/*
 * PitchLab - Editor (P1 + P3 + P4 + Parameter-Vollstaendigkeit).
 */

#include "PluginEditor.h"
#include "PluginProcessor.h"
#include "pl_params.h"   /* WP-21: Choice-Strings aus dem Deskriptor */
#include "dsp/pl_multires.h" /* Paket F.1c: Empfohlener Multi-Res Split */
#include "pl_buildinfo.h" /* WP-45: Build-Info (generiert von CMake, nicht eingecheckt) */

namespace
{
    /*
     * Choice-Strings eines Parameters aus dem Deskriptor (einzige Wahrheit).
     * Die Reihenfolge ist exakt die Choice-Index-Reihenfolge: Anzeige und
     * Index-Abbildung koennen nicht auseinanderlaufen.
     */
    juce::StringArray descriptorChoiceItems(const char* paramId)
    {
        juce::StringArray items;

        for (int i = 0; ; ++i)
        {
            const char* text = pl_params_choice_label_by_id(paramId, i);
            if (text == nullptr)
                break;
            items.add(juce::String::fromUTF8(text));
        }

        return items;
    }

    juce::String noteName(int note)
    {
        static const char* names[12] = { "C", "C#", "D", "D#", "E", "F",
                                         "F#", "G", "G#", "A", "A#", "B" };
        if (note < 0 || note > 127)
            return "-";
        const int octave = note / 12 - 1;
        return juce::String(names[note % 12]) + juce::String(octave);
    }

    /* Format wie in PluginProcessor::formatNoteName: "C3 (48)". */
    juce::String noteNameWithNumber(int note)
    {
        return noteName(note) + " (" + juce::String(note) + ")";
    }

    void configureHorizontalSlider(juce::Slider& s, int textBoxWidth)
    {
        s.setSliderStyle(juce::Slider::LinearHorizontal);
        s.setTextBoxStyle(juce::Slider::TextBoxRight, false, textBoxWidth, 22);
    }
}

PluginEditor::PluginEditor(PluginProcessor& p)
    : AudioProcessorEditor(&p), processorRef(p), analyzer(p)
{
    processorRef.setEditorVisible(true);
    titleLabel.setText(JucePlugin_Name, juce::dontSendNotification);
    titleLabel.setFont(juce::FontOptions(18.0f, juce::Font::bold));
    addAndMakeVisible(titleLabel);

    /* WP-75: Analyzer unter dem Titel; reine Diagnose, kein DSP-Eingriff. */
    addAndMakeVisible(analyzer);

    auto styleSection = [this](juce::Label& l, const juce::String& text) {
        l.setText(text, juce::dontSendNotification);
        l.setFont(juce::FontOptions(13.0f, juce::Font::bold));
        l.setColour(juce::Label::textColourId, juce::Colours::orange);
        addAndMakeVisible(l);
    };
    styleSection(pitchSection, "Pitch");
    styleSection(voicesSection, "Voices");
    styleSection(harmonySection, "Harmony");
    styleSection(midiSection, "MIDI");
    styleSection(detectionSection, "Detection");

    /* ---- Pitch ---- */
    pitchLabel.setText("Pitch (semitones)", juce::dontSendNotification);
    addAndMakeVisible(pitchLabel);
    configureHorizontalSlider(pitchSlider, 80);
    /* Anzeige mit Vorzeichen und zwei Dezimalstellen ("+7.00 st"). */
    pitchSlider.textFromValueFunction = [](double v) {
        juce::String s;
        if (v > 0.0)
            s << "+";
        s << juce::String(v, 2) << " st";
        return s;
    };
    pitchSlider.valueFromTextFunction = [](const juce::String& t) {
        return t.getDoubleValue();
    };
    pitchSlider.setNumDecimalPlacesToDisplay(2);
    pitchSlider.updateText();
    addAndMakeVisible(pitchSlider);

    fftLabel.setText("FFT Size", juce::dontSendNotification);
    addAndMakeVisible(fftLabel);
    fftBox.addItemList(descriptorChoiceItems("fftSize"), 1);
    fftBox.setTooltip(
        "FFT-Fenstergroesse (1024..8192) fuer Phase Vocoder und Multi-Res FFT "
        "(dort N als Tiefband und N/4 als Hochband).");
    addAndMakeVisible(fftBox);

    osampLabel.setText("Oversampling", juce::dontSendNotification);
    addAndMakeVisible(osampLabel);
    osampBox.addItemList(descriptorChoiceItems("oversampling"), 1);
    osampBox.setTooltip(
        "Oversampling-Faktor (4 oder 8) fuer Phase Vocoder und Multi-Res FFT.");
    addAndMakeVisible(osampBox);

    /* ---- Voices ---- */
    maxVoicesLabel.setText("Max Voices", juce::dontSendNotification);
    addAndMakeVisible(maxVoicesLabel);
    {
        juce::StringArray items;
        for (int i = 1; i <= processorRef.getVoiceMax(); ++i)
            items.add(juce::String(i));
        maxVoicesBox.addItemList(items, 1);
    }
    addAndMakeVisible(maxVoicesBox);

    voiceMixLabel.setText("Voice Mix", juce::dontSendNotification);
    addAndMakeVisible(voiceMixLabel);
    voiceMixBox.addItemList(descriptorChoiceItems("voiceMix"), 1);
    addAndMakeVisible(voiceMixBox);

    /* WP-100: Voice Unison / adaptives Voice-Fill. Choice-Reihenfolge kommt
       aus dem Deskriptor (Off 1x / 2x / 3x / 4x / Fill). */
    voiceUnisonLabel.setText("Voice Unison", juce::dontSendNotification);
    addAndMakeVisible(voiceUnisonLabel);
    voiceUnisonBox.addItemList(descriptorChoiceItems("voiceUnison"), 1);
    voiceUnisonBox.setTooltip(
        "Verdoppelt Noten bzw. Harmoniestimmen bis Max Voices: fest 2x/3x/4x "
        "oder adaptives Fill (MIDI Poly, MIDI Mono, Scale, MIDI Chord). "
        "Off (1x) ist bit-identisch und kostet 0 ms Extra-Latenz.");
    addAndMakeVisible(voiceUnisonBox);

    /* WP-48b: Klangmotor der Poly-Engine. Choice-Reihenfolge == Motor 0/1
       (Phase Vocoder, PSOLA) und kommt aus dem Deskriptor. Beim Umschalten
       baut der Kern die Engine im Hintergrund neu, blendet ueber und meldet
       die neue Latenz an den Host. */
    motorLabel.setText("Engine Motor", juce::dontSendNotification);
    addAndMakeVisible(motorLabel);
    motorBox.addItemList(descriptorChoiceItems("engineMotor"), 1);
    motorBox.setTooltip(
        "Klangmotor: Phase Vocoder ist der bisherige Klang mit 128 + FFT "
        "Samples Verzoegerung. PSOLA setzt Koerner auf die Pitch-Periode und "
        "kommt mit zwei Perioden aus (bei 48 kHz ca. 15 ms). Pitch-Sync FFT "
        "passt die Fensterlaenge an die Tonhoehe an. WSOLA (Paket D) nutzt "
        "Wellenform-Aehnlichkeit im Zeitbereich ohne Pitch-Detektor-Abhaengigkeit "
        "(sauber fuer Bass bis B0, Vocals und Akkorde, ca. 29 ms bei 48 kHz). "
        "Multi-Res FFT (Paket F) kombiniert langes Tiefband (FFT N) fuer scharfe "
        "Baesse mit kurzem Hochband (N/4) fuer klare Transienten (gleiche Latenz "
        "wie Phase Vocoder). Der Wechsel laeuft im Hintergrund mit Ueberblendung; "
        "die Latenzmeldung folgt dem neuen Motor.");
    addAndMakeVisible(motorBox);

    /* Pitch-Sync FFT: Fensterobergrenze. Enginespezifisch - nur sinnvoll, wenn
       dieser Motor gewaehlt ist (Ausgrauen im Timer). Die zugehoerige
       Latenz meldet der Kern; dieses Control rechnet nichts. */
    psyncWindowLabel.setText("Pitch-Sync Window (ms)", juce::dontSendNotification);
    addAndMakeVisible(psyncWindowLabel);
    configureHorizontalSlider(psyncWindowSlider, 70);
    psyncWindowSlider.setTooltip(
        "Obergrenze der Fensterlaenge der Pitch-Sync-FFT in Millisekunden. "
        "Klein = kurz und knackig, aber bassschwach; gross = bassfest, aber "
        "laengere und damit konstante Latenz. Wirkt nur im Motor "
        "'Pitch-Sync FFT'.");
    addAndMakeVisible(psyncWindowSlider);

    /* Paket F.1c: Multi-Res FFT Feinsteuerung (nur bei Engine Motor = Multi-Res FFT
       aktiv; "Auto"-Knopf setzt FFT/Short-FFT/Split passend zur Samplerate). */
    multiResShortLabel.setText("Multi-Res Short FFT", juce::dontSendNotification);
    addAndMakeVisible(multiResShortLabel);
    multiResShortBox.addItemList(descriptorChoiceItems("multiResShortFft"), 1);
    multiResShortBox.setTooltip(
        "FFT-Groesse des Hochbands im Multi-Res-Motor: Auto (1024 bis 50 kHz, "
        "2048 ab 88,2/96 kHz) oder feste Wahl 512/1024/2048 (immer kleiner "
        "als die lange Basis-FFT). Aenderung triggert Hintergrund-Rebuild.");
    addAndMakeVisible(multiResShortBox);

    multiResAutoButton.setButtonText("Auto");
    multiResAutoButton.setTooltip(
        "Waehlt die empfohlenen Multi-Res-Einstellungen fuer die aktuelle "
        "Samplerate (FFT 4096 <= 50 kHz / 8192 > 50 kHz, Short FFT = Auto, "
        "Split = 1400 Hz). Kein eigener Host-Parameter.");
    multiResAutoButton.onClick = [this] {
        double sr = processorRef.getSampleRate();
        if (sr <= 0.0) sr = 48000.0;
        const float fftTargetIdx = (sr > 50000.0) ? 3.0f : 2.0f;
        const float splitTarget  = pl_multires_recommended_split_hz(sr);
        auto applyParam = [this](const char* id, float val) {
            if (auto* p = processorRef.parameters.getParameter(id)) {
                p->beginChangeGesture();
                p->setValueNotifyingHost(p->convertTo0to1(val));
                p->endChangeGesture();
            }
        };
        applyParam("fftSize", fftTargetIdx);
        applyParam("multiResShortFft", 0.0f);
        applyParam("multiResSplitHz", splitTarget);
    };
    addAndMakeVisible(multiResAutoButton);

    multiResSplitLabel.setText("Multi-Res Split (Hz)", juce::dontSendNotification);
    addAndMakeVisible(multiResSplitLabel);
    configureHorizontalSlider(multiResSplitSlider, 70);
    multiResSplitSlider.setTooltip(
        "Uebergangsfrequenz zwischen langer Tiefband-FFT und kurzer "
        "Hochband-FFT im Multi-Res-Motor (400..4000 Hz, Default 1400 Hz, "
        "live ohne Engine-Neubau).");
    addAndMakeVisible(multiResSplitSlider);

    /* WP-62: Formant-Shift. 100 % haelt die Spektralhuelle (Stimmfarbe) an
       ihrem Platz, 0 % laesst sie mit der Tonhoehe mitwandern (Chipmunk).
       Wirkt nur im PSOLA-Motor mit eingeschalteter Formant-Stufe. */
    formantShiftLabel.setText("Formant Shift (%)", juce::dontSendNotification);
    addAndMakeVisible(formantShiftLabel);
    configureHorizontalSlider(formantShiftSlider, 70);
    formantShiftSlider.setTooltip(
        "Wie stark die Spektralhuelle (die Resonanzen, die aus einer Stimme "
        "einen Bass oder eine Frauenstimme machen) beim Pitchen an ihrem Platz "
        "bleibt. 100 % = Huelle bleibt stehen (Anatomie erhalten), 0 % = sie "
        "wandert mit (Chipmunk). Wirkt im PSOLA-Motor mit eingeschalteter "
        "Formant-Stufe.");
    addAndMakeVisible(formantShiftSlider);

    /* WP-70a: Praegestaerke der Formant-Stufe. 100 % = voller Formant-Erhalt
       (kann bei starkem Up-Pitch rauschen), 0 % = neutral (kein Filter). */
    formantMixLabel.setText("Formant Amount (%)", juce::dontSendNotification);
    addAndMakeVisible(formantMixLabel);
    configureHorizontalSlider(formantMixSlider, 70);
    formantMixSlider.setTooltip(
        "Wie stark die Formant-Stufe praegt. 100 % = voller Erhalt der "
        "Stimmfarbe; bei starkem Up-Pitch hebt das aber das Rauschen in den "
        "Luecken zwischen den Obertönen an. 0 % = Stufe neutral, das Signal "
        "geht unveraendert durch. Dazwischen stufenlos: Die Polradien werden "
        "gedaempft, es werden keine zwei Signale gemischt (kein Kammfilter).");
    addAndMakeVisible(formantMixSlider);

    /* WP-62-Rest: LPC-Ordnung. Hoehere Ordnung loest Formanten feiner auf,
       kostet aber Rechenzeit und neigt bei Rauschen zu feineren Polen. */
    lpcOrderLabel.setText("LPC Order", juce::dontSendNotification);
    addAndMakeVisible(lpcOrderLabel);
    configureHorizontalSlider(lpcOrderSlider, 60);
    lpcOrderSlider.setTooltip(
        "Ordnung des LPC-Analysefilters (4..64). Hoeher loest Formanten "
        "feiner auf, hoehere Kosten; wirkt im PSOLA-Motor mit Formant-Stufe.");
    addAndMakeVisible(lpcOrderSlider);

    dryWetLabel.setText("Dry/Wet (%)", juce::dontSendNotification);
    addAndMakeVisible(dryWetLabel);
    configureHorizontalSlider(dryWetSlider, 70);
    addAndMakeVisible(dryWetSlider);

    spreadLabel.setText("Spread (%)", juce::dontSendNotification);
    addAndMakeVisible(spreadLabel);
    configureHorizontalSlider(spreadSlider, 70);
    addAndMakeVisible(spreadSlider);

    /* WP-45 / Paket E.3: Auswahl der Phase-Lock-Betriebsart.
       Bewusst OHNE Parameter-Attachment: kein Preset-/State-Einfluss, keine
       Automatisierung, kein Eintrag im Deskriptor. Der Ist-Zustand kommt aus
       der Instanz (Standard Phase-Lock), damit UI und Synthese nie
       auseinanderlaufen. Reihenfolge der Eintraege == Modus 0..2. */
    phaseLockLabel.setText("Phase-Lock", juce::dontSendNotification);
    addAndMakeVisible(phaseLockLabel);
    {
        juce::StringArray items;
        items.add("Aus");
        items.add("Phase-Lock");
        items.add("Gebiet");
        phaseLockBox.addItemList(items, 1);
    }
    phaseLockBox.setTooltip(
        "Phase-Lock und Abbildung der Synthese (Aus / Phase-Lock / Gebiet) "
        "fuer Phase Vocoder und Multi-Res FFT. "
        "Phase-Lock fuehrt Spektralspitzen ueber Bin-Grenzen mit und setzt "
        "Transienten auf die Fenstermitte zurueck; Gebiet verschiebt ganze "
        "Spektralgebiete statt einzelner Baender. "
        "Nicht in Presets gespeichert, nicht automatisierbar.");
    phaseLockBox.setSelectedItemIndex(processorRef.getPhaseLockMode(),
                                      juce::dontSendNotification);
    phaseLockBox.onChange = [this] {
        processorRef.setPhaseLockMode(phaseLockBox.getSelectedItemIndex());
    };
    addAndMakeVisible(phaseLockBox);

    /* WP-61: Betriebsart der Formant-Stufe als echter Deskriptor-Parameter.
       Reihenfolge == Choice-Indizes (0 aus, 1 bewahren, 2 entfernen), direkt
       aus dem Deskriptor; gebunden per ComboAttachment (unten). Der fruehere
       experimentelle Direktzugriff ist entfallen - kein Zweitzustand. */
    formantLabel.setText("Formant Mode", juce::dontSendNotification);
    addAndMakeVisible(formantLabel);
    formantBox.addItemList(descriptorChoiceItems("formantMode"), 1);
    formantBox.setTooltip(
        "Haelt die Formantlagen beim Verschieben an ihrer Frequenz "
        "(Bewahren) oder rechnet die Spektralhuellkurve heraus (Entfernen). "
        "Aus ist der bisherige Klang. Gilt in PSOLA, Pitch-Sync FFT, WSOLA, "
        "Multi-Res FFT und im Phasen-Vocoder. In Presets gespeichert.");
    addAndMakeVisible(formantBox);

    /* Paket H: Modellwahl fuer die Formant-Stufe. Nativ = klassische LPC-Kette,
       danach alle einkompilierten NN-Modelle. Wechsel nur per Zeiger. */
    formantModelLabel.setText("Formant Model", juce::dontSendNotification);
    addAndMakeVisible(formantModelLabel);
    formantModelBox.addItemList(descriptorChoiceItems("formantModel"), 1);
    formantModelBox.setTooltip(
        "Formant-Modell fuer den Modus 'Bewahren': Nativ (klassische LPC-Kette) "
        "oder ein einkompiliertes neuronales Modell. Der Wechsel ist klickfrei "
        "und kostet keine zusaetzliche CPU. In Presets gespeichert.");
    addAndMakeVisible(formantModelBox);

    beatboxBypassLabel.setText("Beatbox Bypass", juce::dontSendNotification);
    addAndMakeVisible(beatboxBypassLabel);
    beatboxBypassBox.addItemList(descriptorChoiceItems("beatboxBypass"), 1);
    beatboxBypassBox.setTooltip(
        "Echtzeit-Beatbox-/Gesangs-Trennung vor den Stimmen: Aus, Nativ "
        "(reiner DSP) oder ein einkompiliertes NN-Modell. Kicks, Snares und "
        "HiHats werden abgetrennt und ungepitcht mit +0 dB beigemischt "
        "(+21 ms Latenz bei An; 0 ms und 0 % CPU bei Aus).");
    addAndMakeVisible(beatboxBypassBox);

    /* WP-81a: Skalen-Harmonizer (Pitch Mode = Scale). */
    harmonyKeyLabel.setText("Key", juce::dontSendNotification);
    addAndMakeVisible(harmonyKeyLabel);
    harmonyKeyBox.addItemList(descriptorChoiceItems("harmonyKey"), 1);
    harmonyKeyBox.setTooltip("Grundton der Skala (C..B).");
    addAndMakeVisible(harmonyKeyBox);

    harmonyScaleLabel.setText("Scale", juce::dontSendNotification);
    addAndMakeVisible(harmonyScaleLabel);
    harmonyScaleBox.addItemList(descriptorChoiceItems("harmonyScale"), 1);
    harmonyScaleBox.setTooltip(
        "Skala fuer Rastung und diatonische Harmoniestimmen.");
    addAndMakeVisible(harmonyScaleBox);

    harmonyVoicingLabel.setText("Voicing", juce::dontSendNotification);
    addAndMakeVisible(harmonyVoicingLabel);
    harmonyVoicingBox.addItemList(descriptorChoiceItems("harmonyVoicing"), 1);
    harmonyVoicingBox.setTooltip(
        "Feste Rollen-Slots ober- und unterhalb der gesungenen Note.");
    addAndMakeVisible(harmonyVoicingBox);

    /* WP-81c: stufenloser Pitch Snap 0..100 %. */
    harmonyTrackLabel.setText("Pitch Snap", juce::dontSendNotification);
    addAndMakeVisible(harmonyTrackLabel);
    configureHorizontalSlider(harmonyTrackSlider, 70);
    harmonyTrackSlider.textFromValueFunction = [](double v) {
        return juce::String(juce::roundToInt(v)) + " %";
    };
    harmonyTrackSlider.valueFromTextFunction = [](const juce::String& t) {
        return t.getDoubleValue();
    };
    harmonyTrackSlider.setNumDecimalPlacesToDisplay(0);
    harmonyTrackSlider.updateText();
    harmonyTrackSlider.setTooltip(
        "0 % folgt dem Vibrato und den Scoops der Stimme, 100 % rastet jede "
        "Harmoniestimme exakt auf gleichtemperierte Noten.");
    addAndMakeVisible(harmonyTrackSlider);

    /* WP-81e: Choir Motion - ruhiges Pad (0 %) bis mitwandernde Oberstimmen. */
    harmonyMotionLabel.setText("Choir Motion", juce::dontSendNotification);
    addAndMakeVisible(harmonyMotionLabel);
    configureHorizontalSlider(harmonyMotionSlider, 70);
    harmonyMotionSlider.textFromValueFunction = [](double v) {
        return juce::String(juce::roundToInt(v)) + " %";
    };
    harmonyMotionSlider.valueFromTextFunction = [](const juce::String& t) {
        return t.getDoubleValue();
    };
    harmonyMotionSlider.setNumDecimalPlacesToDisplay(0);
    harmonyMotionSlider.updateText();
    harmonyMotionSlider.setTooltip(
        "0 % haelt die Oberstimmen als ruhiges Pad, 100 % laesst sie mit der "
        "Melodie wandern. Der Bass bleibt immer tief in G1-D3 verankert.");
    addAndMakeVisible(harmonyMotionSlider);

    /* WP-82: Voice-Humanizing. Master 0 % = bit-identischer Bypass. */
    humanizeAmountLabel.setText("Humanize (%)", juce::dontSendNotification);
    addAndMakeVisible(humanizeAmountLabel);
    configureHorizontalSlider(humanizeAmountSlider, 70);
    humanizeAmountSlider.textFromValueFunction = [](double v) {
        return juce::String(juce::roundToInt(v)) + " %";
    };
    humanizeAmountSlider.valueFromTextFunction = [](const juce::String& t) {
        return t.getDoubleValue();
    };
    humanizeAmountSlider.setNumDecimalPlacesToDisplay(0);
    humanizeAmountSlider.updateText();
    humanizeAmountSlider.setTooltip(
        "Master-Tiefe des Voice-Humanizers. 0 % ist ein bit-identischer "
        "Bypass; hoehere Werte erzeugen Mikro-Timing, Drift, Onset-Scoop und "
        "Stimm-Dynamik.");
    addAndMakeVisible(humanizeAmountSlider);

    humanizeTimingLabel.setText("Timing Spread (ms)", juce::dontSendNotification);
    addAndMakeVisible(humanizeTimingLabel);
    configureHorizontalSlider(humanizeTimingSlider, 70);
    humanizeTimingSlider.setTooltip(
        "Maximaler Mikro-Timing-Versatz je Stimme (0..30 ms). Stimme 0 bleibt "
        "enger, damit der Bass den Akkord verankert.");
    addAndMakeVisible(humanizeTimingSlider);

    humanizeDriftLabel.setText("Pitch Drift (ct)", juce::dontSendNotification);
    addAndMakeVisible(humanizeDriftLabel);
    configureHorizontalSlider(humanizeDriftSlider, 70);
    humanizeDriftSlider.setTooltip(
        "Skala des statischen Intonationsversatzes und des langsamen "
        "1/f-Stimm-Drifts je Stimme (0..30 Cent).");
    addAndMakeVisible(humanizeDriftSlider);

    humanizeScoopLabel.setText("Onset Scoop (%)", juce::dontSendNotification);
    addAndMakeVisible(humanizeScoopLabel);
    configureHorizontalSlider(humanizeScoopSlider, 70);
    humanizeScoopSlider.setTooltip(
        "Tiefe des natuerlichen Anschleifens von unten mit kleinem "
        "Ueberschwinger vor dem Einrasten (0..100 %).");
    addAndMakeVisible(humanizeScoopSlider);

    humanizeDynamicsLabel.setText("Voice Dynamics (%)", juce::dontSendNotification);
    addAndMakeVisible(humanizeDynamicsLabel);
    configureHorizontalSlider(humanizeDynamicsSlider, 70);
    humanizeDynamicsSlider.setTooltip(
        "Dezente Pegelvariation je Stimme (bis +/-1.5 dB), damit Akkorde atmen "
        "statt starr zu stehen (0..100 %).");
    addAndMakeVisible(humanizeDynamicsSlider);

    /* WP-98/WP-99c: per-Stimme-Formantspreizung (0..50 %, nur mit Formant
     * Mode = Preserve) und universeller Attack-Retrigger. */
    humanizeFormantSpreadLabel.setText("Formant Spread (%)",
                                       juce::dontSendNotification);
    addAndMakeVisible(humanizeFormantSpreadLabel);
    configureHorizontalSlider(humanizeFormantSpreadSlider, 70);
    humanizeFormantSpreadSlider.setTooltip(
        "Pro-Stimme-Formantspreizung in Prozent (0..50 %). Braucht Formant "
        "Mode: Preserve; 0 % ist ein bit-identischer Bypass.");
    addAndMakeVisible(humanizeFormantSpreadSlider);

    humanizeRetriggerLabel.setText("Attack Retrigger (ms)",
                                   juce::dontSendNotification);
    addAndMakeVisible(humanizeRetriggerLabel);
    configureHorizontalSlider(humanizeRetriggerSlider, 70);
    humanizeRetriggerSlider.textFromValueFunction = [](double v) {
        return (v < 0.5) ? juce::String("Off")
                         : juce::String(juce::roundToInt(v)) + " ms";
    };
    humanizeRetriggerSlider.setNumDecimalPlacesToDisplay(0);
    humanizeRetriggerSlider.updateText();
    humanizeRetriggerSlider.setTooltip(
        "Mindest-Stillepause, nach der ein neuer stimmhafter Einsatz den "
        "Humanizer erneut ausloest (0 = Off, 5..200 ms). Wirkt in allen "
        "Pitch-Modi ohne zusaetzliche Latenz.");
    addAndMakeVisible(humanizeRetriggerSlider);

    /* WP-81c: langsame Intonations-Schwerkraft, 0 = Off. */
    harmonyPullLabel.setText("Pitch Pull", juce::dontSendNotification);
    addAndMakeVisible(harmonyPullLabel);
    configureHorizontalSlider(harmonyPullSlider, 70);
    harmonyPullSlider.textFromValueFunction = [](double v) {
        if (v < 0.02)
            return juce::String("Off");
        return juce::String(v, 2) + " s";
    };
    harmonyPullSlider.valueFromTextFunction = [](const juce::String& t) {
        if (t.trim().startsWithIgnoreCase("off"))
            return 0.0;
        return t.getDoubleValue();
    };
    harmonyPullSlider.setNumDecimalPlacesToDisplay(2);
    harmonyPullSlider.updateText();
    harmonyPullSlider.setTooltip(
        "Langsame Intonation-Schwerkraft: Off oder 0.2..4 s Zeitkonstante. "
        "Schnelles Vibrato bleibt, stetige Abweichung zieht zur Note zurueck.");
    addAndMakeVisible(harmonyPullSlider);

    /* WP-81c: Avoid Lead. */
    harmonyAvoidLeadToggle.setButtonText("Avoid Lead");
    harmonyAvoidLeadToggle.setTooltip(
        "Haelt jede Harmoniestimme von der gesungenen Lead-Note fern.");
    addAndMakeVisible(harmonyAvoidLeadToggle);

    /* WP-81c: vier freie Custom-Choir-Slots. Die IDs stehen bewusst als
     * Literale hier, damit der Parameterabgleich sie statisch pruefen kann. */
    harmonySlotLabels[0].setText("V1", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[0]);
    harmonySlot1Box.addItemList(descriptorChoiceItems("harmonySlot1"), 1);
    harmonySlot1Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot1Box);

    harmonySlotLabels[1].setText("V2", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[1]);
    harmonySlot2Box.addItemList(descriptorChoiceItems("harmonySlot2"), 1);
    harmonySlot2Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot2Box);

    harmonySlotLabels[2].setText("V3", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[2]);
    harmonySlot3Box.addItemList(descriptorChoiceItems("harmonySlot3"), 1);
    harmonySlot3Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot3Box);

    harmonySlotLabels[3].setText("V4", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[3]);
    harmonySlot4Box.addItemList(descriptorChoiceItems("harmonySlot4"), 1);
    harmonySlot4Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot4Box);

    /* WP-81d: vier weitere Slots fuer den achtstimmigen Grosschor. */
    harmonySlotLabels[4].setText("V5", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[4]);
    harmonySlot5Box.addItemList(descriptorChoiceItems("harmonySlot5"), 1);
    harmonySlot5Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot5Box);

    harmonySlotLabels[5].setText("V6", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[5]);
    harmonySlot6Box.addItemList(descriptorChoiceItems("harmonySlot6"), 1);
    harmonySlot6Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot6Box);

    harmonySlotLabels[6].setText("V7", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[6]);
    harmonySlot7Box.addItemList(descriptorChoiceItems("harmonySlot7"), 1);
    harmonySlot7Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot7Box);

    harmonySlotLabels[7].setText("V8", juce::dontSendNotification);
    addAndMakeVisible(harmonySlotLabels[7]);
    harmonySlot8Box.addItemList(descriptorChoiceItems("harmonySlot8"), 1);
    harmonySlot8Box.setTooltip(
        "Stimmfach dieses Slots fuer das Voicing 'Custom Choir'.");
    addAndMakeVisible(harmonySlot8Box);

    /* WP-99: Fixed Stack - acht feste Halbton-Offsets plus Fill-Schalter.
     * Die IDs stehen bewusst als Literale in den Attachments unten, damit
     * der Parameterabgleich sie statisch pruefen kann. */
    {
        juce::Slider* const stackSliders[PL_STACK_MAX_SLOTS] = {
            &stackSlot1Slider, &stackSlot2Slider, &stackSlot3Slider,
            &stackSlot4Slider, &stackSlot5Slider, &stackSlot6Slider,
            &stackSlot7Slider, &stackSlot8Slider
        };
        for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
        {
            stackSlotLabels[i].setText("V" + juce::String(i + 1),
                                       juce::dontSendNotification);
            addAndMakeVisible(stackSlotLabels[i]);
            configureHorizontalSlider(*stackSliders[i], 46);
            stackSliders[i]->setNumDecimalPlacesToDisplay(0);
            stackSliders[i]->setTooltip(
                "Fester Halbton-Offset dieser Fixed-Stack-Stimme "
                "(-25 = Off, -24..+24 st). Mehrfach gleiche Offsets erzeugen "
                "einen Unison-Chorus.");
            addAndMakeVisible(*stackSliders[i]);
        }
    }
    stackFillLabel.setText("Fill to Max Voices", juce::dontSendNotification);
    addAndMakeVisible(stackFillLabel);
    stackFillToggle.setButtonText("Fill to Max Voices");
    stackFillToggle.setTooltip(
        "Wiederholt die aktiven Slots zyklisch bis Max Voices; Off spielt "
        "genau die aktiven Slots.");
    addAndMakeVisible(stackFillToggle);

    /* WP-81b: haelt den erkannten MIDI-Akkord nach dem Loslassen. */
    harmonyChordHoldToggle.setButtonText("Chord Hold");
    harmonyChordHoldToggle.setTooltip(
        "Haelt den erkannten MIDI-Akkord nach dem Loslassen aller Tasten, "
        "bis der naechste Akkord beginnt (Pitch Mode = MIDI Chord).");
    addAndMakeVisible(harmonyChordHoldToggle);

    /* ---- MIDI ---- */
    midiToggleLabel.setText("MIDI Out", juce::dontSendNotification);
    addAndMakeVisible(midiToggleLabel);
    addAndMakeVisible(midiToggle);

    bendLabel.setText("MIDI Out Bend", juce::dontSendNotification);
    addAndMakeVisible(bendLabel);
    {
        juce::StringArray items;
        for (int i = 1; i <= 24; ++i)
            items.add(juce::String(i));
        bendBox.addItemList(items, 1);
    }
    bendBox.setTooltip("Pitch-Bend-Bereich ausschliesslich fuer MIDI Out (1..24 st).");
    addAndMakeVisible(bendBox);

    pitchWheelLabel.setText("Pitch-Wheel Range", juce::dontSendNotification);
    addAndMakeVisible(pitchWheelLabel);
    configureHorizontalSlider(pitchWheelSlider, 70);
    pitchWheelSlider.textFromValueFunction = [](double v) {
        const int st = juce::roundToInt(v);
        return (st == 0) ? juce::String("Aus (0 st)")
                         : (juce::String(st) + " st");
    };
    pitchWheelSlider.valueFromTextFunction = [](const juce::String& t) {
        return (double) t.getIntValue();
    };
    pitchWheelSlider.setTooltip(
        "Eingehender MIDI-Pitch-Wheel-Bereich in Halbtoenen (0 = aus, 1..24 = +/-N st). "
        "Wirkt in allen vier Modi (FREE, Input 2, MIDI_MONO, MIDI_POLY).");
    addAndMakeVisible(pitchWheelSlider);

    velocityDepthLabel.setText("Velocity Depth (%)", juce::dontSendNotification);
    addAndMakeVisible(velocityDepthLabel);
    configureHorizontalSlider(velocityDepthSlider, 70);
    velocityDepthSlider.setTooltip(
        "Stufenlose Anschlagdynamik je Stimme (0 % = aus / neutral, 100 % = volle Dynamik).");
    addAndMakeVisible(velocityDepthSlider);

    modDepthLabel.setText("Mod Depth (ct)", juce::dontSendNotification);
    addAndMakeVisible(modDepthLabel);
    configureHorizontalSlider(modDepthSlider, 70);
    modDepthSlider.setTooltip(
        "Maximale Vibrato-Tiefe ueber Mod-Wheel (CC1) und Aftertouch in Cents.");
    addAndMakeVisible(modDepthSlider);

    aftertouchLabel.setText("Aftertouch", juce::dontSendNotification);
    addAndMakeVisible(aftertouchLabel);
    aftertouchBox.addItemList(descriptorChoiceItems("aftertouchMode"), 1);
    aftertouchBox.setTooltip(
        "Ziel fuer Channel Pressure & Polyphonic Aftertouch: Aus / Lautstaerke / Vibrato.");
    addAndMakeVisible(aftertouchBox);

    sourceLabel.setText("Pitch Source", juce::dontSendNotification);
    addAndMakeVisible(sourceLabel);
    /* Reihenfolge == Choice-Indizes: 0 FREE, 1 Input 2 (REFERENCE),
       2 MIDI_MONO, 3 MIDI_POLY - aus dem Deskriptor. */
    sourceBox.addItemList(descriptorChoiceItems("pitchSource"), 1);
    addAndMakeVisible(sourceBox);

    referenceLabel.setText("Reference", juce::dontSendNotification);
    addAndMakeVisible(referenceLabel);
    /* "Follow Reference" entfaellt (eigener pitchSource-Modus "Input 2");
       die Reihenfolge kommt aus dem Deskriptor. */
    referenceBox.addItemList(descriptorChoiceItems("pitchReference"), 1);
    addAndMakeVisible(referenceBox);

    /* fixedReferenceNote: ComboBox mit Notennamen 0..127 ("C-1 (0)".."G9 (127)").
       Index == MIDI-Note, damit AudioParameterInt 0..127 direkt abgebildet
       wird. Default A4 (69) setzt das Attachment automatisch. */
    fixedNoteLabel.setText("Fixed Ref. Note", juce::dontSendNotification);
    addAndMakeVisible(fixedNoteLabel);
    {
        juce::StringArray items;
        for (int n = 0; n <= 127; ++n)
            items.add(noteNameWithNumber(n));
        fixedNoteBox.addItemList(items, 1);
    }
    addAndMakeVisible(fixedNoteBox);

    glideLabel.setText("Glide (ms)", juce::dontSendNotification);
    addAndMakeVisible(glideLabel);
    configureHorizontalSlider(glideSlider, 70);
    glideSlider.setTooltip(
        "Time constant of the pitch glide, 0-3000 ms. 0 ms snaps "
        "instantaneously in every mode, including Scale and MIDI Chord. Above "
        "0 it only glides with Portamento Legato/Always; it shapes note "
        "slides, Harmony moves and Free-mode pitch moves.");
    addAndMakeVisible(glideSlider);

    /* WP-92/WP-100c: Portamento als stufenloser ms-Slider (-1..501, Default
       -1 = Off), der exakt den Deskriptor-Parameter bindet. */
    portamentoLabel.setText("Portamento", juce::dontSendNotification);
    addAndMakeVisible(portamentoLabel);
    configureHorizontalSlider(portamentoSlider, 70);
    portamentoSlider.setNumDecimalPlacesToDisplay(0);
    portamentoSlider.setTooltip(
        "One slider covers MIDI Mono, MIDI Poly, Scale and MIDI Chord. Off: "
        "every new note or harmony target starts on pitch. Overlap (0 ms): "
        "slides only while the previous key is still held. Legato 1..500 ms: "
        "also slides from a key you just released within that gap. Always: "
        "slides even after a long pause. In Scale/MIDI Chord a vocal or chord "
        "pause longer than the window resets the slide; Glide 0 ms still snaps.");
    addAndMakeVisible(portamentoSlider);

    /* WP-92: Choir Tone auf dem Wet-Bus (nur Wet, 0 ms Extra-Latenz). */
    choirBassLabel.setText("Choir Bass (dB)", juce::dontSendNotification);
    addAndMakeVisible(choirBassLabel);
    configureHorizontalSlider(choirBassSlider, 70);
    choirBassSlider.setTooltip(
        "150 Hz low-shelf on the wet choir bus only; the dry lead is untouched, "
        "0 dB is an exact bypass and there is zero latency. Boost for fuller "
        "low Phase-Vocoder voices, cut to remove mud from dense chords.");
    addAndMakeVisible(choirBassSlider);

    choirAirLabel.setText("Choir Air (dB)", juce::dontSendNotification);
    addAndMakeVisible(choirAirLabel);
    configureHorizontalSlider(choirAirSlider, 70);
    choirAirSlider.setTooltip(
        "3.5 kHz high-shelf on the wet choir bus only; the dry lead is "
        "untouched, 0 dB is an exact bypass and there is zero latency. A gentle "
        "cut tucks WSOLA/PSOLA harmonies softly behind the dry lead, a boost "
        "adds shimmer.");
    addAndMakeVisible(choirAirSlider);

    velocityFloorLabel.setText("Velocity Floor", juce::dontSendNotification);
    addAndMakeVisible(velocityFloorLabel);
    configureHorizontalSlider(velocityFloorSlider, 80);
    addAndMakeVisible(velocityFloorSlider);

    velocityCeilingLabel.setText("Velocity Ceiling", juce::dontSendNotification);
    addAndMakeVisible(velocityCeilingLabel);
    configureHorizontalSlider(velocityCeilingSlider, 80);
    addAndMakeVisible(velocityCeilingSlider);

    /* ---- Detection ---- */
    a4Label.setText("A4 Reference (Hz)", juce::dontSendNotification);
    addAndMakeVisible(a4Label);
    configureHorizontalSlider(a4Slider, 80);
    addAndMakeVisible(a4Slider);

    confidenceGateLabel.setText("Confidence Gate", juce::dontSendNotification);
    addAndMakeVisible(confidenceGateLabel);
    configureHorizontalSlider(confidenceGateSlider, 80);
    addAndMakeVisible(confidenceGateSlider);

    pitchThresholdLabel.setText("CMNDF Threshold", juce::dontSendNotification);
    addAndMakeVisible(pitchThresholdLabel);
    configureHorizontalSlider(pitchThresholdSlider, 80);
    addAndMakeVisible(pitchThresholdSlider);

    /* WP-62-Rest: Suchbereich der Tonhoehenerkennung. */
    pitchMinLabel.setText("Pitch Min (Hz)", juce::dontSendNotification);
    addAndMakeVisible(pitchMinLabel);
    configureHorizontalSlider(pitchMinSlider, 70);
    pitchMinSlider.setTooltip(
        "Untere Grenze der Tonhoehenerkennung. Toene tiefer als dieser Wert "
        "gelten als unvoiced.");
    addAndMakeVisible(pitchMinSlider);

    pitchMaxLabel.setText("Pitch Max (Hz)", juce::dontSendNotification);
    addAndMakeVisible(pitchMaxLabel);
    configureHorizontalSlider(pitchMaxSlider, 70);
    pitchMaxSlider.setTooltip(
        "Obere Grenze der Tonhoehenerkennung. Toene hoeher als dieser Wert "
        "gelten als unvoiced.");
    addAndMakeVisible(pitchMaxSlider);

    trackingLabel.setText("Tracking", juce::dontSendNotification);
    addAndMakeVisible(trackingLabel);
    configureHorizontalSlider(trackingSlider, 60);
    trackingSlider.setTooltip(
        "Zeitverhalten der F0-Nachfuehrung. Groesser = traeger, kleiner = "
        "flinker. 1.0 entspricht dem bisherigen Verhalten.");
    addAndMakeVisible(trackingSlider);

    /* WP-95: Detection-Profil und Eingangspegel-Gate. */
    detectionProfileLabel.setText("Detection Profile", juce::dontSendNotification);
    addAndMakeVisible(detectionProfileLabel);
    detectionProfileBox.addItemList(descriptorChoiceItems("detectionProfile"), 1);
    detectionProfileBox.setTooltip(
        "Vocal schuetzt vor Vocal Fry und schnellem Melisma. Bass senkt die "
        "Latenz und sichert Pluck-/Daempfungs-Oktavspruenge ab.");
    addAndMakeVisible(detectionProfileBox);

    levelGateLabel.setText("Level Gate (dBFS)", juce::dontSendNotification);
    addAndMakeVisible(levelGateLabel);
    configureHorizontalSlider(levelGateSlider, 80);
    levelGateSlider.setTooltip(
        "Mindestpegel fuer die Tonhoehenerkennung. -66 dBFS entspricht dem "
        "bisherigen Verhalten; hoeher (-40..-30 dBFS) ignoriert "
        "Pickup-Brummen, Bundgeraeusche und leise nachklingende Saiten.");
    addAndMakeVisible(levelGateSlider);

    /* WP-96b: Detector Sync (Off / Auto / Manual). */
    detectorSyncModeLabel.setText("Detector Sync", juce::dontSendNotification);
    addAndMakeVisible(detectorSyncModeLabel);
    detectorSyncModeBox.addItemList(descriptorChoiceItems("detectorSyncMode"), 1);
    detectorSyncModeBox.setTooltip(
        "Off: kein Vorlauf. Auto leitet das Ziel aus Detection Profile und "
        "Pitch Min ab und bleibt in Free / Fixed Root bei 0 ms. Manual nutzt "
        "den Sync Target-Regler.");
    addAndMakeVisible(detectorSyncModeBox);

    /* WP-96: Detector Sync (Ziel-Latenz-Lookahead) und Wet Attack Swell. */
    detectorSyncLabel.setText("Sync Target (ms)", juce::dontSendNotification);
    addAndMakeVisible(detectorSyncLabel);
    configureHorizontalSlider(detectorSyncSlider, 80);
    detectorSyncSlider.setTooltip(
        "Ziel-Latenz fuer den Detektor-Vorlauf (0..80 ms). Schnelle Motoren "
        "(WSOLA/PSOLA) werden vorgezogen, bis der Detektor nachgezogen hat; "
        "langsame Motoren bleiben unveraendert. 0 ms = Aus.");
    addAndMakeVisible(detectorSyncSlider);

    wetAttackSwellLabel.setText("Wet Attack Swell (ms)", juce::dontSendNotification);
    addAndMakeVisible(wetAttackSwellLabel);
    configureHorizontalSlider(wetAttackSwellSlider, 80);
    wetAttackSwellSlider.setTooltip(
        "Blendet nur den Wet-Bus nach Detektor-Uebergaengen weich ein "
        "(0..60 ms, 0 Samples Extra-Latenz). Aktiv in Scale, MIDI Chord und "
        "MIDI Mono/Poly ohne Fixed Root; Dry bleibt unberuehrt.");
    addAndMakeVisible(wetAttackSwellSlider);

    /* WP-97: umschaltbare Detektoren und getrennte Sidechain-Erkennung. */
    pitchDetectorLabel.setText("Pitch Detector", juce::dontSendNotification);
    addAndMakeVisible(pitchDetectorLabel);
    pitchDetectorBox.addItemList(descriptorChoiceItems("pitchDetector"), 1);
    pitchDetectorBox.setTooltip(
        "YIN: Legacy (bit-identisch, robust gegen Konsonanten). YIN Fast: "
        "rueckwaerts verankert, geringere Bass-Latenz. MPM: eine FFT, "
        "schnellster Lock, niedrigste CPU.");
    addAndMakeVisible(pitchDetectorBox);

    refPitchDetectorLabel.setText("Sidechain Detector", juce::dontSendNotification);
    addAndMakeVisible(refPitchDetectorLabel);
    refPitchDetectorBox.addItemList(descriptorChoiceItems("refPitchDetector"), 1);
    refPitchDetectorBox.setTooltip(
        "Detektor-Verfahren fuer Input 2 (Sidechain): YIN, YIN Fast oder MPM.");
    addAndMakeVisible(refPitchDetectorBox);

    refDetectionProfileLabel.setText("Sidechain Profile", juce::dontSendNotification);
    addAndMakeVisible(refDetectionProfileLabel);
    refDetectionProfileBox.addItemList(
        descriptorChoiceItems("refDetectionProfile"), 1);
    refDetectionProfileBox.setTooltip(
        "Erkennungsprofil fuer Input 2 (Sidechain): Vocal oder Bass.");
    addAndMakeVisible(refDetectionProfileBox);

    refPitchMinLabel.setText("Sidechain Pitch Min (Hz)", juce::dontSendNotification);
    addAndMakeVisible(refPitchMinLabel);
    configureHorizontalSlider(refPitchMinSlider, 70);
    refPitchMinSlider.setTooltip(
        "Untere Tonhoehengrenze fuer Input 2 (Sidechain).");
    addAndMakeVisible(refPitchMinSlider);

    refPitchMaxLabel.setText("Sidechain Pitch Max (Hz)", juce::dontSendNotification);
    addAndMakeVisible(refPitchMaxLabel);
    configureHorizontalSlider(refPitchMaxSlider, 70);
    refPitchMaxSlider.setTooltip(
        "Obere Tonhoehengrenze fuer Input 2 (Sidechain).");
    addAndMakeVisible(refPitchMaxSlider);

    refLevelGateLabel.setText("Sidechain Level Gate (dBFS)",
                              juce::dontSendNotification);
    addAndMakeVisible(refLevelGateLabel);
    configureHorizontalSlider(refLevelGateSlider, 80);
    refLevelGateSlider.setTooltip(
        "Mindestpegel fuer die Input-2-(Sidechain-)Erkennung.");
    addAndMakeVisible(refLevelGateSlider);

    /* ---- Monitoring ---- */
    detectLabel.setText("Detected: -", juce::dontSendNotification);
    detectLabel.setFont(juce::FontOptions(13.0f, juce::Font::plain));
    addAndMakeVisible(detectLabel);

    midiMonitorLabel.setText("MIDI: -", juce::dontSendNotification);
    midiMonitorLabel.setFont(juce::FontOptions(13.0f, juce::Font::plain));
    addAndMakeVisible(midiMonitorLabel);

    playedLabel.setText("Played: -   Factor: 1.000", juce::dontSendNotification);
    playedLabel.setFont(juce::FontOptions(13.0f, juce::Font::plain));
    addAndMakeVisible(playedLabel);

    voiceListLabel.setText("Voices: -", juce::dontSendNotification);
    voiceListLabel.setFont(juce::FontOptions(12.0f, juce::Font::plain));
    addAndMakeVisible(voiceListLabel);

    /* Dual-Input-Diagnose: zwei feste Monospace-Zeilen. */
    auto monoFont = juce::FontOptions(
        juce::Font::getDefaultMonospacedFontName(), 13.0f, juce::Font::plain);
    in1DiagLabel.setText("In 1: --", juce::dontSendNotification);
    in1DiagLabel.setFont(monoFont);
    addAndMakeVisible(in1DiagLabel);
    refDiagLabel.setText("Ref: -- (no input)", juce::dontSendNotification);
    refDiagLabel.setFont(monoFont);
    addAndMakeVisible(refDiagLabel);

    /* ---- Attachments (alle registrierten Parameter) ---- */
    pitchAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "pitchSemitones", pitchSlider);
    fftAttachment   = std::make_unique<ComboAttachment>(processorRef.parameters, "fftSize", fftBox);
    osampAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "oversampling", osampBox);
    maxVoicesAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "maxVoices", maxVoicesBox);
    voiceMixAttachment  = std::make_unique<ComboAttachment>(processorRef.parameters, "voiceMix", voiceMixBox);
    voiceUnisonAttachment = std::make_unique<ComboAttachment>(
        processorRef.parameters, "voiceUnison", voiceUnisonBox);
    motorAttachment     = std::make_unique<ComboAttachment>(processorRef.parameters, "engineMotor", motorBox);
    psyncWindowAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "psyncWindowMs", psyncWindowSlider);
    multiResShortAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "multiResShortFft", multiResShortBox);
    multiResSplitAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "multiResSplitHz", multiResSplitSlider);
    formantModeAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "formantMode", formantBox);
    formantModelAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "formantModel", formantModelBox);
    beatboxBypassAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "beatboxBypass", beatboxBypassBox);
    harmonyKeyAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "harmonyKey", harmonyKeyBox);
    harmonyScaleAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "harmonyScale", harmonyScaleBox);
    harmonyVoicingAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "harmonyVoicing", harmonyVoicingBox);
    humanizeAmountAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "humanizeAmount", humanizeAmountSlider);
    humanizeTimingAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "humanizeTimingMs", humanizeTimingSlider);
    humanizeDriftAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "humanizeDetuneCents", humanizeDriftSlider);
    humanizeScoopAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "humanizeScoop", humanizeScoopSlider);
    humanizeDynamicsAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "humanizeDynamics", humanizeDynamicsSlider);
    humanizeFormantSpreadAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "humanizeFormantSpread",
        humanizeFormantSpreadSlider);
    humanizeRetriggerAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "humanizeRetriggerMs",
        humanizeRetriggerSlider);
    harmonyTrackAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "harmonyTrack", harmonyTrackSlider);
    harmonyPullAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "harmonyPullSec", harmonyPullSlider);
    harmonyMotionAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "harmonyMotion", harmonyMotionSlider);
    harmonyChordHoldAttachment = std::make_unique<ButtonAttachment>(processorRef.parameters, "harmonyChordHold", harmonyChordHoldToggle);
    harmonyAvoidLeadAttachment = std::make_unique<ButtonAttachment>(processorRef.parameters, "harmonyAvoidLead", harmonyAvoidLeadToggle);
    harmonySlotAttachments[0] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot1", harmonySlot1Box);
    harmonySlotAttachments[1] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot2", harmonySlot2Box);
    harmonySlotAttachments[2] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot3", harmonySlot3Box);
    harmonySlotAttachments[3] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot4", harmonySlot4Box);
    harmonySlotAttachments[4] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot5", harmonySlot5Box);
    harmonySlotAttachments[5] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot6", harmonySlot6Box);
    harmonySlotAttachments[6] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot7", harmonySlot7Box);
    harmonySlotAttachments[7] = std::make_unique<ComboAttachment>(
        processorRef.parameters, "harmonySlot8", harmonySlot8Box);
    stackSlotAttachments[0] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot1", stackSlot1Slider);
    stackSlotAttachments[1] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot2", stackSlot2Slider);
    stackSlotAttachments[2] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot3", stackSlot3Slider);
    stackSlotAttachments[3] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot4", stackSlot4Slider);
    stackSlotAttachments[4] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot5", stackSlot5Slider);
    stackSlotAttachments[5] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot6", stackSlot6Slider);
    stackSlotAttachments[6] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot7", stackSlot7Slider);
    stackSlotAttachments[7] = std::make_unique<SliderAttachment>(
        processorRef.parameters, "stackSlot8", stackSlot8Slider);
    stackFillAttachment = std::make_unique<ButtonAttachment>(
        processorRef.parameters, "stackFill", stackFillToggle);
    formantShiftAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "formantShiftRatio", formantShiftSlider);
    formantMixAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "formantMix", formantMixSlider);
    lpcOrderAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "lpcOrder", lpcOrderSlider);
    pitchMinAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "pitchMinHz", pitchMinSlider);
    pitchMaxAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "pitchMaxHz", pitchMaxSlider);
    trackingAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "trackingResponsiveness", trackingSlider);
    dryWetAttachment    = std::make_unique<SliderAttachment>(processorRef.parameters, "dryWet", dryWetSlider);
    spreadAttachment    = std::make_unique<SliderAttachment>(processorRef.parameters, "spread", spreadSlider);
    midiAttachment  = std::make_unique<ButtonAttachment>(processorRef.parameters, "midiOutEnabled", midiToggle);
    bendAttachment  = std::make_unique<ComboAttachment>(processorRef.parameters, "bendRange", bendBox);
    pitchWheelAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "pitchWheelRange", pitchWheelSlider);
    velocityDepthAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "velocityDepth", velocityDepthSlider);
    modDepthAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "modDepthCents", modDepthSlider);
    aftertouchAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "aftertouchMode", aftertouchBox);
    sourceAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "pitchSource", sourceBox);
    referenceAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "pitchReference", referenceBox);
    fixedNoteAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "fixedReferenceNote", fixedNoteBox);
    glideAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "glideMs", glideSlider);
    portamentoAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "portamentoMode", portamentoSlider);
    choirBassAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "choirBassDb", choirBassSlider);
    choirAirAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "choirAirDb", choirAirSlider);
    velocityFloorAttachment   = std::make_unique<SliderAttachment>(processorRef.parameters, "velocityFloor", velocityFloorSlider);
    velocityCeilingAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "velocityCeiling", velocityCeilingSlider);
    a4Attachment = std::make_unique<SliderAttachment>(processorRef.parameters, "a4", a4Slider);
    confidenceGateAttachment  = std::make_unique<SliderAttachment>(processorRef.parameters, "confidenceGate", confidenceGateSlider);
    pitchThresholdAttachment  = std::make_unique<SliderAttachment>(processorRef.parameters, "pitchThreshold", pitchThresholdSlider);
    detectionProfileAttachment = std::make_unique<ComboAttachment>(
        processorRef.parameters, "detectionProfile", detectionProfileBox);
    levelGateAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "levelGateDb", levelGateSlider);
    detectorSyncModeAttachment = std::make_unique<ComboAttachment>(
        processorRef.parameters, "detectorSyncMode", detectorSyncModeBox);
    detectorSyncAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "detectorSyncMs", detectorSyncSlider);
    wetAttackSwellAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "wetAttackSwellMs", wetAttackSwellSlider);
    /* WP-97. */
    pitchDetectorAttachment = std::make_unique<ComboAttachment>(
        processorRef.parameters, "pitchDetector", pitchDetectorBox);
    refPitchDetectorAttachment = std::make_unique<ComboAttachment>(
        processorRef.parameters, "refPitchDetector", refPitchDetectorBox);
    refDetectionProfileAttachment = std::make_unique<ComboAttachment>(
        processorRef.parameters, "refDetectionProfile", refDetectionProfileBox);
    refPitchMinAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "refPitchMinHz", refPitchMinSlider);
    refPitchMaxAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "refPitchMaxHz", refPitchMaxSlider);
    refLevelGateAttachment = std::make_unique<SliderAttachment>(
        processorRef.parameters, "refLevelGateDb", refLevelGateSlider);

    /* WP-45: Build-Info einmalig zusammensetzen (Message-Thread, keine
       Allokation im Audio-Pfad). Format: vX.Y.Z · <hash> · <Bauzeit> [· dirty]

       Bauzeit kommt bewusst aus __DATE__/__TIME__ (Compile-Zeit dieser Datei)
       und nicht aus einem CMake-generierten Header: ein Header mit Zeitstempel
       aendert sich bei jeder Konfiguration und erzwingt dann einen kompletten
       Neuaufbau (auch bei `make install` nach `make`). */
    {
        const juce::String dot = juce::String::fromUTF8(" \xc2\xb7 ");
        juce::String info;
        info << "v" << PL_BUILD_VERSION << dot
             << PL_BUILD_GIT_HASH << dot
             << __DATE__ << " " << __TIME__;
        if (PL_BUILD_GIT_DIRTY)
            info << dot << "dirty";
        buildInfoText = info;
    }

    /* WP-75: zwei Spalten - breiter statt hoeher. Links Regler, rechts
     * Analyzer + Status. Paket F.1c: Hoehe auf 1020 erweitert fuer die zwei
     * Multi-Res-Feinsteuerungszeilen ohne Ueberlappung. */
    setSize(1000, 1350);
    startTimer(33);   /* ~30 Hz, gedrosseltes UI-Update */
}

PluginEditor::~PluginEditor()
{
    processorRef.setEditorVisible(false);
    stopTimer();
}

void PluginEditor::timerCallback()
{
    /* Enginespezifische Regler: PSYNC nur bei Index 2, Multi-Res nur bei Index 4.
       Ausgrauen genuegt, die UI-Struktur bleibt. */
    {
        const int motorIdx = motorBox.getSelectedItemIndex();
        const bool psyncOn = (motorIdx == 2);
        const bool multiOn = (motorIdx == 4);
        psyncWindowSlider.setEnabled(psyncOn);
        psyncWindowLabel.setEnabled(psyncOn);
        multiResShortLabel.setEnabled(multiOn);
        multiResShortBox.setEnabled(multiOn);
        multiResAutoButton.setEnabled(multiOn);
        multiResSplitLabel.setEnabled(multiOn);
        multiResSplitSlider.setEnabled(multiOn);
    }

    /* Paket H: Modellwahl nur im Modus 'Bewahren' sinnvoll. */
    {
        const bool fmOn = (formantBox.getSelectedItemIndex() == 1);
        formantModelLabel.setEnabled(fmOn);
        formantModelBox.setEnabled(fmOn);
    }

    /* Nur atomare Reads; keine Allokation im Audio-Pfad, kein Locking. */
    const float f0     = processorRef.getDetectedF0();
    const float conf   = processorRef.getConfidence();
    const int   note   = processorRef.getDetectedNote();
    const float cents  = processorRef.getDetectedCents();
    const int   voiced = processorRef.getDetectedVoiced();

    juce::String det;
    if (voiced && note >= 0) {
        det << "Detected: " << noteName(note)
            << " " << (cents >= 0.0f ? "+" : "") << juce::String(cents, 1) << " cents"
            << "  (" << juce::String(f0, 1) << " Hz)"
            << "   conf " << juce::String(conf, 2);
    } else {
        det << "Detected: -- (unvoiced)"
            << "   conf " << juce::String(conf, 2);
    }
    if (detectLabel.getText() != det)
        detectLabel.setText(det, juce::dontSendNotification);

    const int activeNote = processorRef.getMidiActiveNote();
    const int bend14     = processorRef.getMidiBend14();
    juce::String mon;
    if (activeNote >= 0) {
        /* Bend als Halbton-Abweichung anzeigen. */
        const int bendRange = (int)processorRef.parameters.getRawParameterValue("bendRange")->load();
        const double semis = ((double)bend14 - 8192.0) / 8192.0 * (double)bendRange;
        mon << "MIDI: note " << noteName(activeNote)
            << " (" << activeNote << ")   bend " << bend14
            << "  (" << juce::String(semis, 2) << " st)";
    } else {
        mon << "MIDI: --   bend " << bend14;
    }
    if (midiMonitorLabel.getText() != mon)
        midiMonitorLabel.setText(mon, juce::dontSendNotification);

    /* P5: gespielte Note + aktuell wirksamer (geglaetteter) Faktor. */
    const int played = processorRef.getPlayedNote();
    const float eff  = processorRef.getEffectiveFactor();
    juce::String pl;
    pl << "Played: " << (played >= 0 ? noteName(played) : juce::String("-"))
       << "   Factor: " << juce::String(eff, 3);
    if (playedLabel.getText() != pl)
        playedLabel.setText(pl, juce::dontSendNotification);

    /* P6: Voice-Liste (Note + Status je Stimme), gedrosselt, atomare Reads. */
    {
        const int nact = processorRef.getActiveVoices();
        juce::String vl = "Voices: " + juce::String(nact) + " active";
        const int nv = processorRef.getVoiceMax();
        for (int v = 0; v < nv; ++v) {
            const int st = processorRef.getVoiceState(v);
            if (st == PL_VOICE_IDLE)
                continue;
            const int nt = processorRef.getVoiceNote(v);
            vl << "  [" << v << "]";
            if (nt >= 0)
                vl << noteName(nt);
            else
                vl << "-";
            if (st == PL_VOICE_STEALING)    vl << "~";
            else if (st == PL_VOICE_RELEASING) vl << "-";
        }
        if (voiceListLabel.getText() != vl)
            voiceListLabel.setText(vl, juce::dontSendNotification);
    }

    /* pitchReference ist in FREE und REFERENCE wirkungslos -> ausgrauen. */
    {
        int srcIdx = 0;
        if (auto* sp = processorRef.parameters.getRawParameterValue("pitchSource"))
            srcIdx = (int)(sp->load() + 0.5f);
        const bool applicable = pl_pitch_reference_applicable(srcIdx) != 0;
        if (referenceBox.isEnabled() != applicable) {
            referenceBox.setEnabled(applicable);
            referenceLabel.setEnabled(applicable);
        }
    }

    /* Dual-Input-Diagnose: zwei feste Zeilen (Monospace, kein Wandern). */
    {
        juce::String in1;
        if (voiced && note >= 0)
            in1 << "In 1: " << noteName(note) << "  "
                << juce::String(f0, 1) << " Hz  voiced";
        else
            in1 << "In 1: --  unvoiced";
        if (in1DiagLabel.getText() != in1)
            in1DiagLabel.setText(in1, juce::dontSendNotification);

        const int   rAct   = processorRef.getRefActive();
        const int   rVoiced= processorRef.getRefVoiced();
        const int   rValid = processorRef.getRefValid();
        const int   rNote  = processorRef.getRefNote();
        const float rF0    = processorRef.getRefF0();
        const juce::String dash = juce::String::fromUTF8(" \xe2\x80\x94 ");

        juce::String rf;
        if (!rAct) {
            rf << "Ref: -- (no input)";
        } else if (rVoiced && rNote >= 0) {
            rf << "Ref: " << juce::String(rF0, 1) << " Hz ("
               << noteName(rNote) << ")"
               << dash << (rValid ? "active" : "hold");
        } else {
            rf << "Ref: -- belegt" << dash << (rValid ? "active" : "hold");
        }
        if (refDiagLabel.getText() != rf)
            refDiagLabel.setText(rf, juce::dontSendNotification);
    }
}

void PluginEditor::paint(juce::Graphics& g)
{
    g.fillAll(getLookAndFeel().findColour(juce::ResizableWindow::backgroundColourId));

    /* WP-45: dezente Fusszeile mit Build-Info (Version · Hash · Zeitstempel). */
    g.setColour(juce::Colours::white.withAlpha(0.55f));
    g.setFont(juce::FontOptions(11.0f, juce::Font::plain));
    g.drawText(buildInfoText,
               12, getHeight() - 24, getWidth() - 24, 18,
               juce::Justification::centredLeft, true);
}

void PluginEditor::resized()
{
    auto area = getLocalBounds().reduced(12);
    const int labelW = 140;
    const int gap = 4;

    auto sectionHeader = [this](juce::Rectangle<int>& a, juce::Label& l) {
        a.removeFromTop(gap);
        l.setBounds(a.removeFromTop(20));
    };
    auto sliderRow = [labelW](juce::Rectangle<int>& a, juce::Label& lab,
                              juce::Slider& s) {
        auto row = a.removeFromTop(26);
        lab.setBounds(row.removeFromLeft(labelW));
        s.setBounds(row);
        a.removeFromTop(gap);
    };
    auto comboRow = [labelW](juce::Rectangle<int>& a, juce::Label& lab,
                             juce::ComboBox& b, int w) {
        auto row = a.removeFromTop(26);
        lab.setBounds(row.removeFromLeft(labelW));
        b.setBounds(row.removeFromLeft(w));
        a.removeFromTop(gap);
    };

    titleLabel.setBounds(area.removeFromTop(26));
    area.removeFromTop(6);

    /* WP-75: zwei Spalten. Links die Regler, rechts Analyzer + Status -
     * breiter statt hoeher. */
    const int colGap = 14;
    auto left = area.removeFromLeft((area.getWidth() - colGap) / 2);
    area.removeFromLeft(colGap);
    auto right = area;

    /* ---------------- Linke Spalte ---------------- */

    /* Pitch */
    sectionHeader(left, pitchSection);
    sliderRow(left, pitchLabel, pitchSlider);
    comboRow(left, fftLabel, fftBox, 120);
    comboRow(left, osampLabel, osampBox, 120);

    /* Voices */
    sectionHeader(left, voicesSection);
    comboRow(left, maxVoicesLabel, maxVoicesBox, 80);
    comboRow(left, voiceMixLabel, voiceMixBox, 170);
    comboRow(left, voiceUnisonLabel, voiceUnisonBox, 110);
    comboRow(left, motorLabel, motorBox, 150);
    sliderRow(left, psyncWindowLabel, psyncWindowSlider);
    {
        auto row = left.removeFromTop(26);
        multiResShortLabel.setBounds(row.removeFromLeft(labelW));
        multiResShortBox.setBounds(row.removeFromLeft(110));
        row.removeFromLeft(8);
        multiResAutoButton.setBounds(row.removeFromLeft(64));
        left.removeFromTop(gap);
    }
    sliderRow(left, multiResSplitLabel, multiResSplitSlider);
    sliderRow(left, formantShiftLabel, formantShiftSlider);
    sliderRow(left, formantMixLabel, formantMixSlider);
    sliderRow(left, lpcOrderLabel, lpcOrderSlider);
    sliderRow(left, dryWetLabel, dryWetSlider);
    sliderRow(left, spreadLabel, spreadSlider);
    comboRow(left, phaseLockLabel, phaseLockBox, 120);
    comboRow(left, formantLabel, formantBox, 170);
    comboRow(left, formantModelLabel, formantModelBox, 170);
    comboRow(left, beatboxBypassLabel, beatboxBypassBox, 120);

    /* WP-81a/81c: Harmony */
    sectionHeader(left, harmonySection);
    comboRow(left, harmonyKeyLabel, harmonyKeyBox, 120);
    comboRow(left, harmonyScaleLabel, harmonyScaleBox, 170);
    comboRow(left, harmonyVoicingLabel, harmonyVoicingBox, 170);
    sliderRow(left, harmonyTrackLabel, harmonyTrackSlider);
    sliderRow(left, harmonyPullLabel, harmonyPullSlider);
    sliderRow(left, harmonyMotionLabel, harmonyMotionSlider);
    {
        auto row = left.removeFromTop(26);
        harmonyAvoidLeadToggle.setBounds(row.removeFromLeft(170));
        left.removeFromTop(gap);
    }
    {
        juce::ComboBox* const slotBoxes[8] = {
            &harmonySlot1Box, &harmonySlot2Box, &harmonySlot3Box,
            &harmonySlot4Box, &harmonySlot5Box, &harmonySlot6Box,
            &harmonySlot7Box, &harmonySlot8Box
        };
        for (int line = 0; line < 2; ++line)
        {
            auto row = left.removeFromTop(24);
            const int groupW = row.getWidth() / 4;
            for (int i = 0; i < 4; ++i)
            {
                const int slot = line * 4 + i;
                harmonySlotLabels[slot].setBounds(row.removeFromLeft(20));
                slotBoxes[slot]->setBounds(
                    row.removeFromLeft(juce::jmax(50, groupW - 24)));
                if (i < 3)
                    row.removeFromLeft(6);
            }
            left.removeFromTop(4);
        }
        left.removeFromTop(gap);
    }
    {
        auto row = left.removeFromTop(26);
        harmonyChordHoldToggle.setBounds(row.removeFromLeft(170));
        left.removeFromTop(gap);
    }
    /* WP-99: Fixed-Stack-Slots (2x4) und Fill-Schalter. */
    {
        juce::Slider* const stackSliders[PL_STACK_MAX_SLOTS] = {
            &stackSlot1Slider, &stackSlot2Slider, &stackSlot3Slider,
            &stackSlot4Slider, &stackSlot5Slider, &stackSlot6Slider,
            &stackSlot7Slider, &stackSlot8Slider
        };
        for (int line = 0; line < 2; ++line)
        {
            auto row = left.removeFromTop(24);
            const int groupW = row.getWidth() / 4;
            for (int i = 0; i < 4; ++i)
            {
                const int slot = line * 4 + i;
                stackSlotLabels[slot].setBounds(row.removeFromLeft(20));
                stackSliders[slot]->setBounds(
                    row.removeFromLeft(juce::jmax(50, groupW - 24)));
                if (i < 3)
                    row.removeFromLeft(6);
            }
            left.removeFromTop(4);
        }
    }
    {
        auto row = left.removeFromTop(26);
        stackFillLabel.setBounds(row.removeFromLeft(labelW));
        stackFillToggle.setBounds(row.removeFromLeft(170));
        left.removeFromTop(gap);
    }

    /* WP-82/WP-99c: Voice-Humanizing. */
    sliderRow(left, humanizeAmountLabel, humanizeAmountSlider);
    sliderRow(left, humanizeTimingLabel, humanizeTimingSlider);
    sliderRow(left, humanizeDriftLabel, humanizeDriftSlider);
    sliderRow(left, humanizeScoopLabel, humanizeScoopSlider);
    sliderRow(left, humanizeDynamicsLabel, humanizeDynamicsSlider);
    sliderRow(left, humanizeFormantSpreadLabel, humanizeFormantSpreadSlider);
    sliderRow(left, humanizeRetriggerLabel, humanizeRetriggerSlider);

    /* MIDI */
    sectionHeader(left, midiSection);
    {
        auto row = left.removeFromTop(26);
        midiToggleLabel.setBounds(row.removeFromLeft(labelW));
        midiToggle.setBounds(row.removeFromLeft(60));
        left.removeFromTop(gap);
    }
    comboRow(left, bendLabel, bendBox, 80);
    sliderRow(left, pitchWheelLabel, pitchWheelSlider);
    comboRow(left, sourceLabel, sourceBox, 150);
    comboRow(left, referenceLabel, referenceBox, 170);
    comboRow(left, fixedNoteLabel, fixedNoteBox, 170);
    sliderRow(left, glideLabel, glideSlider);
    sliderRow(left, portamentoLabel, portamentoSlider);
    sliderRow(left, choirBassLabel, choirBassSlider);
    sliderRow(left, choirAirLabel, choirAirSlider);
    sliderRow(left, velocityDepthLabel, velocityDepthSlider);
    sliderRow(left, modDepthLabel, modDepthSlider);
    comboRow(left, aftertouchLabel, aftertouchBox, 150);
    sliderRow(left, velocityFloorLabel, velocityFloorSlider);
    sliderRow(left, velocityCeilingLabel, velocityCeilingSlider);

    /* ---------------- Rechte Spalte ---------------- */

    /* Analyzer oben; darunter Detection und Monitoring. */
    analyzer.setBounds(right.removeFromTop(300));
    right.removeFromTop(6);

    /* Detection */
    sectionHeader(right, detectionSection);
    comboRow(right, pitchDetectorLabel, pitchDetectorBox, 120);
    comboRow(right, detectionProfileLabel, detectionProfileBox, 120);
    sliderRow(right, a4Label, a4Slider);
    sliderRow(right, confidenceGateLabel, confidenceGateSlider);
    sliderRow(right, pitchThresholdLabel, pitchThresholdSlider);
    sliderRow(right, pitchMinLabel, pitchMinSlider);
    sliderRow(right, pitchMaxLabel, pitchMaxSlider);
    sliderRow(right, levelGateLabel, levelGateSlider);
    comboRow(right, refPitchDetectorLabel, refPitchDetectorBox, 120);
    comboRow(right, refDetectionProfileLabel, refDetectionProfileBox, 120);
    sliderRow(right, refPitchMinLabel, refPitchMinSlider);
    sliderRow(right, refPitchMaxLabel, refPitchMaxSlider);
    sliderRow(right, refLevelGateLabel, refLevelGateSlider);
    comboRow(right, detectorSyncModeLabel, detectorSyncModeBox, 120);
    sliderRow(right, detectorSyncLabel, detectorSyncSlider);
    sliderRow(right, wetAttackSwellLabel, wetAttackSwellSlider);
    sliderRow(right, trackingLabel, trackingSlider);

    /* Monitoring */
    right.removeFromTop(gap);
    voiceListLabel.setBounds(right.removeFromTop(38));
    playedLabel.setBounds(right.removeFromTop(24));
    detectLabel.setBounds(right.removeFromTop(24));
    midiMonitorLabel.setBounds(right.removeFromTop(24));
    right.removeFromTop(gap);
    in1DiagLabel.setBounds(right.removeFromTop(22));
    refDiagLabel.setBounds(right.removeFromTop(22));
}
