/*
 * PitchLab - DPF preset storage, JSON codec and factory presets (WP-94).
 *
 * Pure C++17 + POSIX file APIs. No DPF, no Dear ImGui, no JUCE: the manager is
 * headless-testable and only ever runs on the UI/message thread. It serialises
 * all PL_PARAM_COUNT descriptor parameters plus phaseLockMode and the small
 * metadata block with a locale-independent JSON writer/reader.
 */
#ifndef PL_DPF_PRESETS_HPP_INCLUDED
#define PL_DPF_PRESETS_HPP_INCLUDED

#include <cstdint>
#include <string>
#include <vector>

#include "pl_params.h"

namespace pldpf {

struct DpfPresetMeta
{
    std::string modifiedUtc;       /* ISO-8601 UTC, e.g. 2026-12-05T17:15:00Z */
    uint32_t latencySamples = 0;
    double latencyMs = 0.0;
    double sampleRate = 48000.0;
};

struct DpfPreset
{
    std::string name;              /* Display name (unique case-insensitively) */
    std::string filePath;          /* Full path to the .json on disk */
    DpfPresetMeta meta;
    int phaseLockMode = 1;         /* 0 = Off, 1 = Phase-Lock, 2 = Region */
    float params[PL_PARAM_COUNT] = {};
};

class DpfPresetManager
{
public:
    explicit DpfPresetManager(std::string customDir = "");

    /* Creates the directory, seeds missing factory presets and refreshes the
     * in-memory list. Safe to call more than once. */
    bool init();

    /* Re-scans the preset directory. Corrupt files are skipped safely. */
    void refresh();

    const std::vector<DpfPreset>& presets() const { return presets_; }
    const std::string& directory() const { return dir_; }
    const std::string& lastError() const { return lastError_; }

    const DpfPreset* findByName(const std::string& name) const;
    int indexOf(const std::string& name) const;

    /* True for an empty/whitespace-only candidate or a case-insensitive match.
     * `ignoreIndex` is provided for callers that need to exclude one entry. */
    bool nameExistsCaseInsensitive(const std::string& candidate,
                                   int ignoreIndex = -1) const;

    /* "Foo" -> "Foo (1)", "Foo (1)" -> "Foo (2)", skipping occupied numbers. */
    std::string makeDuplicateName(const std::string& baseName) const;

    bool saveOverwrite(const std::string& name, const float* values,
                       int phaseLockMode, const DpfPresetMeta& meta);
    bool saveAs(const std::string& name, const float* values,
                int phaseLockMode, const DpfPresetMeta& meta);
    bool renamePreset(const std::string& oldName, const std::string& newName);
    bool duplicatePreset(const std::string& name, std::string* outNewName = nullptr);
    bool deletePreset(const std::string& name);

    static std::string defaultPresetsDir();
    static std::string sanitizeFilename(const std::string& name);
    static std::string trim(const std::string& text);
    static std::string nowUtcIso8601();
    static bool equalsIgnoreCase(const std::string& a, const std::string& b);

private:
    bool seedFactoryPresets();
    bool writePresetFile(const DpfPreset& preset);
    std::string uniqueFilePath(const std::string& requestedName,
                               const std::string& ignorePath) const;
    void sortPresets();

    std::string dir_;
    std::string lastError_;
    std::vector<DpfPreset> presets_;
};

} // namespace pldpf

#endif /* PL_DPF_PRESETS_HPP_INCLUDED */
