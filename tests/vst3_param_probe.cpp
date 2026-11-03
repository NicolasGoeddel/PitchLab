/*
 * PitchLab - VST3 Parameter-Probe (Nachweis fuer das Entfernen der
 * MIDI-CC-Parameter, Task "Parameter-Tabelle aufraeumen").
 *
 * Laedt ein gebautes VST3-Artefakt ueber den JUCE-Host-Wrapper
 * (VST3PluginFormat) und gibt die Anzahl der vom Host sichtbaren Parameter
 * aus. Vor dem Abschalten von JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS
 * erzeugt der VST3-Wrapper zusaetzlich 16*128 = 2048
 * "MIDI CC <kanal>|<controller>"-Parameter; danach bleiben nur die echten
 * Plugin-Parameter uebrig.
 *
 * Aufruf:
 *   pl_vst3_param_probe <pfad/zu/PitchLab.vst3>
 *
 * Kein Bestandteil der ctest-Suite (benoetigt ein gebautes Artefakt).
 */

#include <juce_audio_processors/juce_audio_processors.h>
#include <cstdio>

int main (int argc, char** argv)
{
    if (argc < 2)
    {
        std::fprintf (stderr, "usage: %s <plugin.vst3>\n", argc > 0 ? argv[0] : "probe");
        return 2;
    }

    const juce::String path (argv[1]);

    juce::ScopedJuceInitialiser_GUI juceInit;

    juce::VST3PluginFormat vst3;

    juce::AudioPluginFormatManager formatManager;
    formatManager.addFormat (std::make_unique<juce::VST3PluginFormat>());

    juce::OwnedArray<juce::PluginDescription> types;
    vst3.findAllTypesForFile (types, path);

    if (types.isEmpty())
    {
        std::fprintf (stderr, "FEHLER: keine VST3-Typen in '%s' gefunden\n", path.toRawUTF8());
        return 3;
    }

    juce::String error;
    std::unique_ptr<juce::AudioPluginInstance> instance (
        formatManager.createPluginInstance (*types[0], 48000.0, 512, error));

    if (instance == nullptr)
    {
        std::fprintf (stderr, "FEHLER: Laden fehlgeschlagen: %s\n", error.toRawUTF8());
        return 4;
    }

    const auto& params = instance->getParameters();
    int midiCcParams = 0;

    for (auto* p : params)
        if (p != nullptr && p->getName (128).startsWith ("MIDI CC "))
            ++midiCcParams;

    std::printf ("VST3-Artefakt : %s\n", path.toRawUTF8());
    std::printf ("Parameter total : %d\n", params.size());
    std::printf ("davon MIDI CC    : %d\n", midiCcParams);

    return 0;
}
