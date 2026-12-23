/*
 * PitchLab - DPF preset storage, JSON codec and factory presets (WP-94).
 *
 * The writer/reader deliberately uses <charconv> instead of printf/strtod:
 * a DAW may set LC_NUMERIC to a comma decimal separator, while JSON always
 * requires a dot. All file I/O is confined to the UI/message thread.
 */
#include "DpfPresets.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "pl_beatbox_sep.h"
#include "pl_latency.h"
#include "pl_poly_engine.h"

namespace pldpf {

namespace {

constexpr double kFactorySampleRate = 48000.0;

bool isAsciiSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r'
        || c == '\v' || c == '\f';
}

char lowerAscii(char c)
{
    const unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') ? static_cast<char>(u - 'A' + 'a') : c;
}

bool endsWith(const std::string& text, const char* suffix)
{
    const std::size_t n = std::strlen(suffix);
    return text.size() >= n
        && text.compare(text.size() - n, n, suffix) == 0;
}

std::string fileStem(const std::string& path)
{
    const std::size_t slash = path.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (endsWith(base, ".json"))
        base.resize(base.size() - 5);
    return base;
}

bool makeDirs(const std::string& dir)
{
    if (dir.empty())
        return false;

    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec)) return true;
    std::filesystem::create_directories(dir, ec);
    if (ec) return false;
    return std::filesystem::is_directory(dir, ec);
}

std::string readFile(const std::string& path, bool* ok)
{
    *ok = false;
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in)
        return std::string();
    std::ostringstream ss;
    ss << in.rdbuf();
    if (!in.good() && !in.eof())
        return std::string();
    *ok = true;
    return ss.str();
}

bool writeFileAtomic(const std::string& path, const std::string& data)
{
    /* Audit E / P1.8b: eindeutiger Temp-Name je Save, damit parallele
     * Plugin-Instanzen beim selben Preset nicht kollidieren. */
    static std::atomic<uint64_t> sTmpSeq{0};
    const uint64_t seq = sTmpSeq.fetch_add(1u, std::memory_order_relaxed);
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    const std::string tmp = path + ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
    {
        std::ofstream out(tmp.c_str(), std::ios::binary | std::ios::trunc);
        if (!out)
            return false;
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        out.flush();
        if (!out.good())
        {
            out.close();
            std::remove(tmp.c_str());
            return false;
        }
    }
#if defined(_WIN32)
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::remove(tmp.c_str());
        return false;
    }
#else
    if (std::rename(tmp.c_str(), path.c_str()) != 0)
    {
        std::remove(tmp.c_str());
        return false;
    }
#endif
    return true;
}

/* ------------------------------------------------------------------------- */
/* JSON value model                                                          */
/* ------------------------------------------------------------------------- */

struct JsonValue
{
    enum Type { Null, Bool, Number, String, Array, Object };

    Type type = Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;

    const JsonValue* find(const std::string& key) const
    {
        for (const auto& entry : object)
            if (entry.first == key)
                return &entry.second;
        return nullptr;
    }
};

void appendUtf8(std::string& out, unsigned int cp)
{
    if (cp <= 0x7Fu)
    {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp <= 0x7FFu)
    {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp <= 0xFFFFu)
    {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

class JsonParser
{
public:
    explicit JsonParser(const std::string& text) : text_(text) {}

    bool parse(JsonValue& out)
    {
        skipWs();
        if (!parseValue(out, 0))
            return false;
        skipWs();
        return pos_ == text_.size();
    }

private:
    void skipWs()
    {
        while (pos_ < text_.size() && isAsciiSpace(text_[pos_]))
            ++pos_;
    }

    bool fail() { ok_ = false; return false; }

    bool consume(char c)
    {
        if (pos_ >= text_.size() || text_[pos_] != c)
            return fail();
        ++pos_;
        return true;
    }

    bool parseValue(JsonValue& out, int depth)
    {
        if (depth > 64)
            return fail();
        skipWs();
        if (pos_ >= text_.size())
            return fail();

        const char c = text_[pos_];
        if (c == '{')
            return parseObject(out, depth);
        if (c == '[')
            return parseArray(out, depth);
        if (c == '"')
        {
            out.type = JsonValue::String;
            return parseString(out.string);
        }
        if (c == 't' && text_.compare(pos_, 4, "true") == 0)
        {
            pos_ += 4;
            out.type = JsonValue::Bool;
            out.boolean = true;
            return true;
        }
        if (c == 'f' && text_.compare(pos_, 5, "false") == 0)
        {
            pos_ += 5;
            out.type = JsonValue::Bool;
            out.boolean = false;
            return true;
        }
        if (c == 'n' && text_.compare(pos_, 4, "null") == 0)
        {
            pos_ += 4;
            out.type = JsonValue::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9'))
            return parseNumber(out);
        return fail();
    }

    bool parseObject(JsonValue& out, int depth)
    {
        out.type = JsonValue::Object;
        out.object.clear();
        if (!consume('{'))
            return false;
        skipWs();
        if (pos_ < text_.size() && text_[pos_] == '}')
        {
            ++pos_;
            return true;
        }
        for (;;)
        {
            skipWs();
            std::string key;
            if (!parseString(key))
                return false;
            skipWs();
            if (!consume(':'))
                return false;
            JsonValue value;
            if (!parseValue(value, depth + 1))
                return false;
            out.object.emplace_back(std::move(key), std::move(value));
            skipWs();
            if (pos_ >= text_.size())
                return fail();
            if (text_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (text_[pos_] == '}')
            {
                ++pos_;
                return true;
            }
            return fail();
        }
    }

    bool parseArray(JsonValue& out, int depth)
    {
        out.type = JsonValue::Array;
        out.array.clear();
        if (!consume('['))
            return false;
        skipWs();
        if (pos_ < text_.size() && text_[pos_] == ']')
        {
            ++pos_;
            return true;
        }
        for (;;)
        {
            JsonValue value;
            if (!parseValue(value, depth + 1))
                return false;
            out.array.emplace_back(std::move(value));
            skipWs();
            if (pos_ >= text_.size())
                return fail();
            if (text_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (text_[pos_] == ']')
            {
                ++pos_;
                return true;
            }
            return fail();
        }
    }

    int parseHex4()
    {
        if (pos_ + 4 > text_.size())
            return -1;
        int value = 0;
        for (int i = 0; i < 4; ++i)
        {
            const char c = text_[pos_ + static_cast<std::size_t>(i)];
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            if (digit < 0)
                return -1;
            value = value * 16 + digit;
        }
        pos_ += 4;
        return value;
    }

    bool parseString(std::string& out)
    {
        out.clear();
        if (!consume('"'))
            return false;
        while (pos_ < text_.size())
        {
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"')
                return true;
            if (c < 0x20u)
                return fail();
            if (c != '\\')
            {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= text_.size())
                return fail();
            const char esc = text_[pos_++];
            switch (esc)
            {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u':
            {
                int cp = parseHex4();
                if (cp < 0)
                    return fail();
                if (cp >= 0xD800 && cp <= 0xDBFF)
                {
                    if (pos_ + 1 < text_.size() && text_[pos_] == '\\'
                        && text_[pos_ + 1] == 'u')
                    {
                        pos_ += 2;
                        const int low = parseHex4();
                        if (low < 0)
                            return fail();
                        if (low >= 0xDC00 && low <= 0xDFFF)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        else
                            cp = 0xFFFD;
                    }
                    else
                        cp = 0xFFFD;
                }
                else if (cp >= 0xDC00 && cp <= 0xDFFF)
                    cp = 0xFFFD;
                appendUtf8(out, static_cast<unsigned int>(cp));
                break;
            }
            default:
                return fail();
            }
        }
        return fail();
    }

    bool parseNumber(JsonValue& out)
    {
        const std::size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-')
            ++pos_;
        if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9')
            return fail();
        if (text_[pos_] == '0')
            ++pos_;
        else
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
        if (pos_ < text_.size() && text_[pos_] == '.')
        {
            ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9')
                return fail();
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E'))
        {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-'))
                ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9')
                return fail();
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
        }

        double value = 0.0;
        const char* const begin = text_.data() + start;
        const char* const end = text_.data() + pos_;
        const auto result = std::from_chars(begin, end, value);
        if (result.ec != std::errc() || result.ptr != end || !std::isfinite(value))
            return fail();

        out.type = JsonValue::Number;
        out.number = value;
        return true;
    }

    const std::string& text_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

/* ------------------------------------------------------------------------- */
/* JSON writer                                                               */
/* ------------------------------------------------------------------------- */

void appendEscapedString(std::string& out, const std::string& text)
{
    out.push_back('"');
    for (const char raw : text)
    {
        const unsigned char c = static_cast<unsigned char>(raw);
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b";  break;
        case '\f': out += "\\f";  break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20u)
            {
                static const char* const hex = "0123456789ABCDEF";
                out += "\\u00";
                out.push_back(hex[(c >> 4) & 0x0Fu]);
                out.push_back(hex[c & 0x0Fu]);
            }
            else
                out.push_back(raw);
            break;
        }
    }
    out.push_back('"');
}

void appendInt(std::string& out, long long value)
{
    char buf[32];
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    if (result.ec == std::errc())
        out.append(buf, result.ptr);
    else
        out += "0";
}

void appendDouble(std::string& out, double value)
{
    if (!std::isfinite(value))
        value = 0.0;
    char buf[64];
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    if (result.ec != std::errc())
    {
        out += "0.0";
        return;
    }
    const std::size_t begin = out.size();
    out.append(buf, result.ptr);
    if (out.find_first_of(".eE", begin) == std::string::npos)
        out += ".0";
}

void appendFloat(std::string& out, float value)
{
    if (!std::isfinite(value))
        value = 0.0f;
    char buf[64];
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    if (result.ec != std::errc())
    {
        out += "0.0";
        return;
    }
    const std::size_t begin = out.size();
    out.append(buf, result.ptr);
    if (out.find_first_of(".eE", begin) == std::string::npos)
        out += ".0";
}

std::string serialisePreset(const DpfPreset& preset)
{
    std::string json;
    json.reserve(8192);
    json += "{\n";
    json += "  \"schemaVersion\": 2,\n";
    json += "  \"name\": ";
    appendEscapedString(json, preset.name);
    json += ",\n";
    json += "  \"meta\": {\n";
    json += "    \"modifiedUtc\": ";
    appendEscapedString(json, preset.meta.modifiedUtc);
    json += ",\n    \"latencySamples\": ";
    appendInt(json, static_cast<long long>(preset.meta.latencySamples));
    json += ",\n    \"latencyMs\": ";
    appendDouble(json, preset.meta.latencyMs);
    json += ",\n    \"sampleRate\": ";
    appendDouble(json, preset.meta.sampleRate);
    json += "\n  },\n";
    json += "  \"phaseLockMode\": ";
    appendInt(json, static_cast<long long>(preset.phaseLockMode));
    json += ",\n";
    json += "  \"params\": {\n";
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        if (d == nullptr)
            continue;
        json += "    ";
        appendEscapedString(json, d->id);
        json += ": ";
        appendFloat(json, preset.params[i]);
        json += (i + 1 < PL_PARAM_COUNT) ? ",\n" : "\n";
    }
    json += "  }\n";
    json += "}\n";
    return json;
}

/* ------------------------------------------------------------------------- */
/* Loading                                                                   */
/* ------------------------------------------------------------------------- */

bool loadPresetFile(const std::string& path, DpfPreset& out)
{
    bool readOk = false;
    const std::string text = readFile(path, &readOk);
    if (!readOk || text.empty())
        return false;

    JsonValue root;
    JsonParser parser(text);
    if (!parser.parse(root) || root.type != JsonValue::Object)
        return false;

    DpfPreset preset;
    preset.filePath = path;

    const JsonValue* const nameValue = root.find("name");
    if (nameValue != nullptr && nameValue->type == JsonValue::String)
        preset.name = nameValue->string;
    if (preset.name.empty())
        preset.name = fileStem(path);
    if (preset.name.empty())
        return false;

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        preset.params[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
    }
    preset.phaseLockMode = 1;

    /* WP-100c: schemaVersion 1 speicherte portamentoMode als Choice 0/1/2.
     * Version 2 nutzt den stufenlosen ms-Bereich -1..501. */
    int schemaVersion = 1;
    if (const JsonValue* const sv = root.find("schemaVersion"))
        if (sv->type == JsonValue::Number)
            schemaVersion = static_cast<int>(std::lround(sv->number));

    const JsonValue* const metaValue = root.find("meta");
    if (metaValue != nullptr && metaValue->type == JsonValue::Object)
    {
        if (const JsonValue* v = metaValue->find("modifiedUtc"))
            if (v->type == JsonValue::String)
                preset.meta.modifiedUtc = v->string;
        if (const JsonValue* v = metaValue->find("latencySamples"))
            if (v->type == JsonValue::Number)
                preset.meta.latencySamples = static_cast<uint32_t>(
                    std::max(0.0, std::min(v->number, 4294967295.0)));
        if (const JsonValue* v = metaValue->find("latencyMs"))
            if (v->type == JsonValue::Number)
                preset.meta.latencyMs = v->number;
        if (const JsonValue* v = metaValue->find("sampleRate"))
            if (v->type == JsonValue::Number)
                preset.meta.sampleRate = v->number;
    }

    if (const JsonValue* const phase = root.find("phaseLockMode"))
    {
        if (phase->type == JsonValue::Number)
        {
            const long rounded = std::lround(phase->number);
            preset.phaseLockMode = static_cast<int>(
                std::max(0L, std::min(rounded, 2L)));
        }
    }

    if (const JsonValue* const params = root.find("params"))
    {
        if (params->type == JsonValue::Object)
        {
            for (const auto& entry : params->object)
            {
                const int index = pl_params_index_of(entry.first.c_str());
                if (index < 0 || index >= PL_PARAM_COUNT)
                    continue;
                if (entry.second.type != JsonValue::Number)
                    continue;
                const PL_ParamDesc* const d = pl_params_at(index);
                if (d == nullptr)
                    continue;
                double value = entry.second.number;
                if (value < d->min) value = d->min;
                if (value > d->max) value = d->max;
                if (d->type == PL_PARAM_INT || d->type == PL_PARAM_CHOICE
                    || d->type == PL_PARAM_BOOL)
                    value = static_cast<double>(std::lround(value));
                if (index == static_cast<int>(PL_PARAM_PORTAMENTO_MODE)
                    && schemaVersion < 2)
                {
                    /* Legacy-Choice 0/1/2 verlustfrei auf die ms-Skala. */
                    if (value < 0.5)
                        value = -1.0;      /* Off */
                    else if (value < 1.5)
                        value = 150.0;     /* Legato 150 ms */
                    else
                        value = 501.0;     /* Always */
                }
                preset.params[index] = static_cast<float>(value);
            }
        }
    }

    out = std::move(preset);
    return true;
}

void setParam(DpfPreset& preset, PL_ParamId id, double value)
{
    preset.params[static_cast<int>(id)] = static_cast<float>(value);
}

DpfPreset makeFactoryPreset(const char* name)
{
    DpfPreset p;
    p.name = name;
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        p.params[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
    }
    p.phaseLockMode = 1;
    return p;
}

void finaliseFactoryMeta(DpfPreset& p)
{
    /* Audit E / P1.8b: exakt die eine Kern-Nominalformel verwenden, damit
     * WSOLA/PSOLA/PSYNC/Multi-Res/Lookahead-Presets korrekte Metadaten tragen. */
    const int motor = static_cast<int>(
        std::lround(p.params[PL_PARAM_ENGINE_MOTOR]));
    const int fftIndex = static_cast<int>(
        std::lround(p.params[PL_PARAM_FFT_SIZE]));
    const int fftSize = pl_params_fft_size_from_index(fftIndex);
    const int psyncWindowMs = static_cast<int>(
        std::lround(p.params[PL_PARAM_PSYNC_WINDOW_MS]));
    const int beatbox = (p.params[PL_PARAM_BEATBOX_BYPASS] > 0.5f) ? 1 : 0;
    const int lookahead =
        (p.params[PL_PARAM_FORMANT_LOOKAHEAD] > 0.5f) ? 1 : 0;
    const int formantMode = static_cast<int>(
        std::lround(p.params[PL_PARAM_FORMANT_MODE]));
    const int pitchSource = static_cast<int>(
        std::lround(p.params[PL_PARAM_PITCH_SOURCE]));
    const int syncMode = static_cast<int>(
        std::lround(p.params[PL_PARAM_DETECTOR_SYNC_MODE]));
    const float syncMs = p.params[PL_PARAM_DETECTOR_SYNC_MS];
    const int samples = pl_poly_engine_nominal_latency_for_config(
        motor, fftSize, psyncWindowMs, kFactorySampleRate, beatbox,
        lookahead, formantMode, pitchSource, syncMode, syncMs);

    p.meta.latencySamples = static_cast<uint32_t>(std::max(0, samples));
    p.meta.latencyMs = 1000.0 * static_cast<double>(p.meta.latencySamples)
                     / kFactorySampleRate;
    p.meta.sampleRate = kFactorySampleRate;
    p.meta.modifiedUtc = DpfPresetManager::nowUtcIso8601();
}

std::vector<DpfPreset> buildFactoryPresets()
{
    std::vector<DpfPreset> out;

    {
        DpfPreset p = makeFactoryPreset("Init");
        setParam(p, PL_PARAM_PITCH_SOURCE, 0.0);
        setParam(p, PL_PARAM_PITCH_SEMITONES, 0.0);
        setParam(p, PL_PARAM_ENGINE_MOTOR, 0.0);
        setParam(p, PL_PARAM_FFT_SIZE, 2.0);
        setParam(p, PL_PARAM_OVERSAMPLING, 0.0);
        setParam(p, PL_PARAM_FORMANT_MODE, 0.0);
        setParam(p, PL_PARAM_DRY_WET, 100.0);
        p.phaseLockMode = 1;
        finaliseFactoryMeta(p);
        out.emplace_back(std::move(p));
    }
    {
        DpfPreset p = makeFactoryPreset("Simple Mono Pitcher");
        setParam(p, PL_PARAM_PITCH_SOURCE, 0.0);
        setParam(p, PL_PARAM_ENGINE_MOTOR, 0.0);
        setParam(p, PL_PARAM_FFT_SIZE, 1.0);
        setParam(p, PL_PARAM_OVERSAMPLING, 0.0);
        p.phaseLockMode = 1;
        setParam(p, PL_PARAM_MAX_VOICES, 1.0);
        setParam(p, PL_PARAM_FORMANT_MODE, 1.0);
        setParam(p, PL_PARAM_PITCH_MIN_HZ, 60.0);
        setParam(p, PL_PARAM_PITCH_MAX_HZ, 1200.0);
        setParam(p, PL_PARAM_GLIDE_MS, 40.0);
        setParam(p, PL_PARAM_PORTAMENTO_MODE, 150.0);
        setParam(p, PL_PARAM_DRY_WET, 100.0);
        finaliseFactoryMeta(p);
        out.emplace_back(std::move(p));
    }
    {
        DpfPreset p = makeFactoryPreset("Sidechain E-Bass +24st");
        setParam(p, PL_PARAM_PITCH_SOURCE, 1.0);
        setParam(p, PL_PARAM_PITCH_SEMITONES, 24.0);
        setParam(p, PL_PARAM_PITCH_MIN_HZ, 25.0);
        setParam(p, PL_PARAM_PITCH_MAX_HZ, 500.0);
        /* WP-97: dedizierter Sidechain-Bass-Pfad (YIN Fast + Bass 25..600). */
        setParam(p, PL_PARAM_REF_PITCH_DETECTOR, 1.0);
        setParam(p, PL_PARAM_REF_DETECTION_PROFILE, 1.0);
        setParam(p, PL_PARAM_REF_PITCH_MIN_HZ, 25.0);
        setParam(p, PL_PARAM_REF_PITCH_MAX_HZ, 600.0);
        setParam(p, PL_PARAM_REF_LEVEL_GATE_DB, -36.0);
        setParam(p, PL_PARAM_ENGINE_MOTOR, 0.0);
        setParam(p, PL_PARAM_FFT_SIZE, 2.0);
        setParam(p, PL_PARAM_OVERSAMPLING, 0.0);
        p.phaseLockMode = 1;
        setParam(p, PL_PARAM_FORMANT_MODE, 0.0);
        setParam(p, PL_PARAM_MAX_VOICES, 1.0);
        setParam(p, PL_PARAM_GLIDE_MS, 30.0);
        setParam(p, PL_PARAM_PORTAMENTO_MODE, 150.0);
        setParam(p, PL_PARAM_DRY_WET, 100.0);
        finaliseFactoryMeta(p);
        out.emplace_back(std::move(p));
    }
    {
        DpfPreset p = makeFactoryPreset("MIDI Poly Synth");
        setParam(p, PL_PARAM_PITCH_SOURCE, 3.0);
        setParam(p, PL_PARAM_PITCH_REFERENCE, 0.0);
        setParam(p, PL_PARAM_MAX_VOICES, 8.0);
        setParam(p, PL_PARAM_VOICE_MIX, 1.0);
        setParam(p, PL_PARAM_ENGINE_MOTOR, 0.0);
        setParam(p, PL_PARAM_FFT_SIZE, 2.0);
        setParam(p, PL_PARAM_OVERSAMPLING, 0.0);
        p.phaseLockMode = 1;
        setParam(p, PL_PARAM_FORMANT_MODE, 1.0);
        setParam(p, PL_PARAM_GLIDE_MS, 60.0);
        setParam(p, PL_PARAM_PORTAMENTO_MODE, 150.0);
        setParam(p, PL_PARAM_SPREAD, 45.0);
        setParam(p, PL_PARAM_DRY_WET, 100.0);
        finaliseFactoryMeta(p);
        out.emplace_back(std::move(p));
    }
    {
        DpfPreset p = makeFactoryPreset("MIDI Chord Big Choir");
        setParam(p, PL_PARAM_PITCH_SOURCE, 5.0);
        setParam(p, PL_PARAM_HARMONY_VOICING, 16.0);
        setParam(p, PL_PARAM_HARMONY_CHORD_HOLD, 1.0);
        setParam(p, PL_PARAM_HARMONY_TRACK, 90.0);
        setParam(p, PL_PARAM_HARMONY_MOTION, 50.0);
        setParam(p, PL_PARAM_MAX_VOICES, 8.0);
        setParam(p, PL_PARAM_VOICE_MIX, 1.0);
        setParam(p, PL_PARAM_ENGINE_MOTOR, 0.0);
        setParam(p, PL_PARAM_FFT_SIZE, 2.0);
        setParam(p, PL_PARAM_OVERSAMPLING, 0.0);
        p.phaseLockMode = 1;
        setParam(p, PL_PARAM_FORMANT_MODE, 1.0);
        setParam(p, PL_PARAM_HUMANIZE_AMOUNT, 55.0);
        setParam(p, PL_PARAM_HUMANIZE_TIMING_MS, 14.0);
        setParam(p, PL_PARAM_HUMANIZE_DETUNE_CENTS, 12.0);
        setParam(p, PL_PARAM_HUMANIZE_SCOOP, 40.0);
        setParam(p, PL_PARAM_HUMANIZE_DYNAMICS, 35.0);
        setParam(p, PL_PARAM_HUMANIZE_FORMANT_SPREAD, 3.5);
        setParam(p, PL_PARAM_SPREAD, 70.0);
        setParam(p, PL_PARAM_GLIDE_MS, 80.0);
        setParam(p, PL_PARAM_PORTAMENTO_MODE, 150.0);
        setParam(p, PL_PARAM_DRY_WET, 100.0);
        finaliseFactoryMeta(p);
        out.emplace_back(std::move(p));
    }
    {
        DpfPreset p = makeFactoryPreset("Scale SATB & Beatbox");
        setParam(p, PL_PARAM_PITCH_SOURCE, 4.0);
        setParam(p, PL_PARAM_HARMONY_KEY, 0.0);
        setParam(p, PL_PARAM_HARMONY_SCALE, 0.0);
        setParam(p, PL_PARAM_HARMONY_VOICING, 10.0);
        setParam(p, PL_PARAM_HARMONY_TRACK, 85.0);
        setParam(p, PL_PARAM_BEATBOX_BYPASS, 1.0);
        setParam(p, PL_PARAM_MAX_VOICES, 4.0);
        setParam(p, PL_PARAM_VOICE_MIX, 1.0);
        setParam(p, PL_PARAM_ENGINE_MOTOR, 0.0);
        setParam(p, PL_PARAM_FFT_SIZE, 2.0);
        setParam(p, PL_PARAM_OVERSAMPLING, 0.0);
        p.phaseLockMode = 1;
        setParam(p, PL_PARAM_FORMANT_MODE, 1.0);
        setParam(p, PL_PARAM_HUMANIZE_AMOUNT, 35.0);
        setParam(p, PL_PARAM_HUMANIZE_FORMANT_SPREAD, 2.5);
        setParam(p, PL_PARAM_SPREAD, 55.0);
        setParam(p, PL_PARAM_GLIDE_MS, 60.0);
        setParam(p, PL_PARAM_PORTAMENTO_MODE, 150.0);
        setParam(p, PL_PARAM_DRY_WET, 100.0);
        finaliseFactoryMeta(p);
        out.emplace_back(std::move(p));
    }
    {
        /* WP-99: audition WP-98 + WP-99 in one click - a 6-voice unison
         * chorus with humanize, formant spread and stereo width. */
        DpfPreset p = makeFactoryPreset("Unison Vocal Chorus");
        setParam(p, PL_PARAM_PITCH_SOURCE, 6.0);
        setParam(p, PL_PARAM_STACK_SLOT_1, 0.0);
        for (int i = 1; i < PL_STACK_MAX_SLOTS; ++i)
            setParam(p, static_cast<PL_ParamId>(PL_PARAM_STACK_SLOT_1 + i),
                     -25.0);
        setParam(p, PL_PARAM_STACK_FILL, 1.0);
        setParam(p, PL_PARAM_MAX_VOICES, 6.0);
        /* WP-99d: 1/N-Mix haelt 6..16 kohaerente Unison-Stimmen pegelneutral
         * (0 dB), auch wenn Humanize = 0 % ist. */
        setParam(p, PL_PARAM_VOICE_MIX, 0.0);
        setParam(p, PL_PARAM_ENGINE_MOTOR, 0.0);
        setParam(p, PL_PARAM_FFT_SIZE, 2.0);
        setParam(p, PL_PARAM_OVERSAMPLING, 0.0);
        p.phaseLockMode = 1;
        setParam(p, PL_PARAM_FORMANT_MODE, 1.0);
        setParam(p, PL_PARAM_HUMANIZE_AMOUNT, 55.0);
        setParam(p, PL_PARAM_HUMANIZE_TIMING_MS, 14.0);
        setParam(p, PL_PARAM_HUMANIZE_DETUNE_CENTS, 11.0);
        setParam(p, PL_PARAM_HUMANIZE_SCOOP, 25.0);
        setParam(p, PL_PARAM_HUMANIZE_DYNAMICS, 30.0);
        /* WP-99c: 6 % Formant Spread plus 50 ms Attack Retrigger machen den
         * Chor schon beim ersten gesungenen Einsatz hoerbar breiter. */
        setParam(p, PL_PARAM_HUMANIZE_FORMANT_SPREAD, 6.0);
        setParam(p, PL_PARAM_HUMANIZE_RETRIGGER_MS, 50.0);
        setParam(p, PL_PARAM_SPREAD, 75.0);
        setParam(p, PL_PARAM_GLIDE_MS, 40.0);
        setParam(p, PL_PARAM_DRY_WET, 75.0);
        finaliseFactoryMeta(p);
        out.emplace_back(std::move(p));
    }

    return out;
}

} // namespace

/* ------------------------------------------------------------------------- */
/* DpfPresetManager                                                          */
/* ------------------------------------------------------------------------- */

DpfPresetManager::DpfPresetManager(std::string customDir)
    : dir_(customDir.empty() ? defaultPresetsDir() : std::move(customDir))
{
}

std::string DpfPresetManager::defaultPresetsDir()
{
#if defined(_WIN32)
    const char* const appdata = std::getenv("APPDATA");
    if (appdata != nullptr && appdata[0] != '\0')
        return std::string(appdata) + "\\PitchLab\\presets";

    const char* const profile = std::getenv("USERPROFILE");
    if (profile != nullptr && profile[0] != '\0')
        return std::string(profile) + "\\AppData\\Roaming\\PitchLab\\presets";

    return std::string();
#elif defined(__APPLE__)
    const char* const home = std::getenv("HOME");
    if (home != nullptr && home[0] != '\0')
        return std::string(home) + "/Library/Application Support/PitchLab/presets";

    return std::string();
#else
    const char* const xdg = std::getenv("XDG_DATA_HOME");
    if (xdg != nullptr && xdg[0] != '\0')
        return std::string(xdg) + "/PitchLab/presets";

    const char* const home = std::getenv("HOME");
    if (home != nullptr && home[0] != '\0')
        return std::string(home) + "/.local/share/PitchLab/presets";

    return std::string();
#endif
}

std::string DpfPresetManager::trim(const std::string& text)
{
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && isAsciiSpace(text[begin]))
        ++begin;
    while (end > begin && isAsciiSpace(text[end - 1]))
        --end;
    return text.substr(begin, end - begin);
}

std::string DpfPresetManager::sanitizeFilename(const std::string& name)
{
    std::string out;
    out.reserve(name.size());
    for (const char raw : name)
    {
        const unsigned char c = static_cast<unsigned char>(raw);
        if (c < 0x20u || c == '/' || c == '\\' || c == ':' || c == '*'
            || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            out.push_back('_');
        else
            out.push_back(raw);
    }

    std::size_t begin = 0;
    std::size_t end = out.size();
    while (begin < end && (isAsciiSpace(out[begin]) || out[begin] == '.'))
        ++begin;
    while (end > begin && (isAsciiSpace(out[end - 1]) || out[end - 1] == '.'))
        --end;
    out = out.substr(begin, end - begin);
    if (out.empty())
        out = "Preset";
    return out;
}

std::string DpfPresetManager::nowUtcIso8601()
{
    const std::time_t now = std::time(nullptr);
    std::tm tm {};
#if defined(_WIN32)
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

bool DpfPresetManager::equalsIgnoreCase(const std::string& a,
                                        const std::string& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (lowerAscii(a[i]) != lowerAscii(b[i]))
            return false;
    return true;
}

bool DpfPresetManager::init()
{
    lastError_.clear();
    presets_.clear();

    if (!dir_.empty())
    {
        if (!makeDirs(dir_))
            lastError_ = "cannot create preset directory: " + dir_;
        else
            seedFactoryPresets();
    }

    refresh();

    if (presets_.empty())
    {
        presets_ = buildFactoryPresets();
        sortPresets();
    }

    return !presets_.empty();
}

void DpfPresetManager::refresh()
{
    presets_.clear();
    lastError_.clear();
    if (dir_.empty())
        return;

    std::error_code ec;
    std::filesystem::directory_iterator it(dir_, ec);
    if (ec) {
        lastError_ = "cannot open preset directory: " + dir_;
        return;
    }

    for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) {
            lastError_ = "cannot read preset directory: " + dir_;
            break;
        }
        const std::string fileName = it->path().filename().string();
        if (!endsWith(fileName, ".json") || endsWith(fileName, ".json.tmp"))
            continue;

        DpfPreset preset;
        if (!loadPresetFile(dir_ + "/" + fileName, preset))
        {
            lastError_ = "skipped invalid preset: " + fileName;
            continue;
        }

        bool duplicate = false;
        for (const DpfPreset& existing : presets_)
        {
            if (equalsIgnoreCase(existing.name, preset.name))
            {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            presets_.emplace_back(std::move(preset));
    }

    sortPresets();
}

void DpfPresetManager::sortPresets()
{
    std::sort(presets_.begin(), presets_.end(),
              [](const DpfPreset& a, const DpfPreset& b) {
                  const std::size_t n = std::min(a.name.size(), b.name.size());
                  for (std::size_t i = 0; i < n; ++i)
                  {
                      const char ca = lowerAscii(a.name[i]);
                      const char cb = lowerAscii(b.name[i]);
                      if (ca != cb)
                          return ca < cb;
                  }
                  if (a.name.size() != b.name.size())
                      return a.name.size() < b.name.size();
                  return a.name < b.name;
              });
}

const DpfPreset* DpfPresetManager::findByName(const std::string& name) const
{
    for (const DpfPreset& preset : presets_)
        if (equalsIgnoreCase(preset.name, name))
            return &preset;
    return nullptr;
}

int DpfPresetManager::indexOf(const std::string& name) const
{
    for (std::size_t i = 0; i < presets_.size(); ++i)
        if (equalsIgnoreCase(presets_[i].name, name))
            return static_cast<int>(i);
    return -1;
}

bool DpfPresetManager::nameExistsCaseInsensitive(const std::string& candidate,
                                                 int ignoreIndex) const
{
    const std::string clean = trim(candidate);
    if (clean.empty())
        return true;
    for (std::size_t i = 0; i < presets_.size(); ++i)
    {
        if (static_cast<int>(i) == ignoreIndex)
            continue;
        if (equalsIgnoreCase(presets_[i].name, clean))
            return true;
    }
    return false;
}

std::string DpfPresetManager::makeDuplicateName(const std::string& baseName) const
{
    std::string base = trim(baseName);
    unsigned long long start = 1;

    if (base.size() >= 4 && base.back() == ')')
    {
        const std::size_t open = base.rfind('(');
        if (open != std::string::npos && open > 0 && base[open - 1] == ' '
            && open + 1 < base.size() - 1)
        {
            bool allDigits = true;
            unsigned long long parsed = 0;
            for (std::size_t i = open + 1; i + 1 < base.size(); ++i)
            {
                const char c = base[i];
                if (c < '0' || c > '9')
                {
                    allDigits = false;
                    break;
                }
                if (parsed > (std::numeric_limits<unsigned long long>::max() - 9ull) / 10ull)
                {
                    allDigits = false;
                    break;
                }
                parsed = parsed * 10ull + static_cast<unsigned long long>(c - '0');
            }
            if (allDigits)
            {
                base = trim(base.substr(0, open - 1));
                start = parsed + 1ull;
            }
        }
    }

    if (base.empty())
        base = "Preset";

    for (unsigned long long n = start; ; ++n)
    {
        const std::string candidate = base + " (" + std::to_string(n) + ")";
        if (!nameExistsCaseInsensitive(candidate))
            return candidate;
    }
}

std::string DpfPresetManager::uniqueFilePath(const std::string& requestedName,
                                             const std::string& ignorePath) const
{
    const std::string base = dir_ + "/" + sanitizeFilename(requestedName);
    std::error_code ec;

    for (int n = 0; ; ++n)
    {
        const std::string candidate = (n == 0)
            ? base + ".json"
            : base + " (" + std::to_string(n) + ").json";

        if (!ignorePath.empty() && candidate == ignorePath)
            return candidate;

        bool used = false;
        for (const DpfPreset& preset : presets_)
        {
            if (preset.filePath == candidate)
            {
                used = true;
                break;
            }
        }
        if (!used && !std::filesystem::exists(candidate, ec)) return candidate;
    }
}

bool DpfPresetManager::writePresetFile(const DpfPreset& preset)
{
    if (preset.filePath.empty())
        return false;
    if (!makeDirs(dir_))
        return false;
    return writeFileAtomic(preset.filePath, serialisePreset(preset));
}

bool DpfPresetManager::seedFactoryPresets()
{
    const std::vector<DpfPreset> factory = buildFactoryPresets();
    for (const DpfPreset& source : factory)
    {
        const std::string path = dir_ + "/"
            + sanitizeFilename(source.name) + ".json";
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) continue;

        DpfPreset preset = source;
        preset.filePath = path;
        if (!writePresetFile(preset))
            lastError_ = "cannot write factory preset: " + path;
    }
    return true;
}

bool DpfPresetManager::saveOverwrite(const std::string& name,
                                     const float* values,
                                     int phaseLockMode,
                                     const DpfPresetMeta& meta)
{
    if (values == nullptr)
        return false;
    const int index = indexOf(name);
    if (index < 0)
        return false;

    DpfPreset preset = presets_[static_cast<std::size_t>(index)];
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        preset.params[i] = values[i];
    preset.phaseLockMode = std::max(0, std::min(phaseLockMode, 2));
    preset.meta = meta;
    if (!writePresetFile(preset))
    {
        lastError_ = "cannot save preset: " + name;
        return false;
    }
    refresh();
    return true;
}

bool DpfPresetManager::saveAs(const std::string& name,
                              const float* values,
                              int phaseLockMode,
                              const DpfPresetMeta& meta)
{
    if (values == nullptr)
        return false;
    const std::string clean = trim(name);
    if (clean.empty() || dir_.empty())
        return false;
    if (nameExistsCaseInsensitive(clean))
        return false;

    DpfPreset preset;
    preset.name = clean;
    preset.filePath = uniqueFilePath(clean, std::string());
    preset.meta = meta;
    preset.phaseLockMode = std::max(0, std::min(phaseLockMode, 2));
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        preset.params[i] = values[i];

    if (!writePresetFile(preset))
    {
        lastError_ = "cannot create preset: " + clean;
        return false;
    }
    refresh();
    return true;
}

bool DpfPresetManager::renamePreset(const std::string& oldName,
                                    const std::string& newName)
{
    const int index = indexOf(oldName);
    if (index < 0 || dir_.empty())
        return false;

    const std::string clean = trim(newName);
    if (clean.empty() || nameExistsCaseInsensitive(clean))
        return false;

    DpfPreset preset = presets_[static_cast<std::size_t>(index)];
    const std::string oldPath = preset.filePath;
    const std::string newPath = uniqueFilePath(clean, oldPath);

    preset.name = clean;
    preset.filePath = newPath;
    if (!writePresetFile(preset))
    {
        lastError_ = "cannot rename preset: " + oldName;
        return false;
    }

    if (newPath != oldPath)
        std::remove(oldPath.c_str());

    refresh();
    return true;
}

bool DpfPresetManager::duplicatePreset(const std::string& name,
                                       std::string* outNewName)
{
    const int index = indexOf(name);
    if (index < 0 || dir_.empty())
        return false;

    const std::string newName = makeDuplicateName(name);
    DpfPreset preset = presets_[static_cast<std::size_t>(index)];
    preset.name = newName;
    preset.filePath = uniqueFilePath(newName, std::string());

    if (!writePresetFile(preset))
    {
        lastError_ = "cannot duplicate preset: " + name;
        return false;
    }

    refresh();
    if (outNewName != nullptr)
        *outNewName = newName;
    return true;
}

bool DpfPresetManager::deletePreset(const std::string& name)
{
    const int index = indexOf(name);
    if (index < 0)
        return false;

    const std::string path = presets_[static_cast<std::size_t>(index)].filePath;
    if (!path.empty() && std::remove(path.c_str()) != 0 && errno != ENOENT)
    {
        lastError_ = "cannot delete preset: " + name;
        return false;
    }

    refresh();
    return true;
}

} // namespace pldpf
