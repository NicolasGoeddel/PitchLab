/*
 * PitchLab - WP-75: WAV-Parser (Implementierung).
 *
 * Siehe pl_wav.h fuer den Umfang. Alle Mehrbyte-Werte sind little-endian
 * (RIFF-Vorgabe). Es wird ausschliesslich gelesen; die Datei wird genau
 * einmal komplett in den Speicher geladen und dann geparst.
 */
#include "pl_wav.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ---- Grundcodes -------------------------------------------------------- */
const char* pl_wav_status_code(PlWavStatus st)
{
    switch (st) {
    case PL_WAV_OK:             return "OK";
    case PL_WAV_ERR_OPEN:       return "OPEN";
    case PL_WAV_ERR_NOT_RIFF:   return "NOT_RIFF";
    case PL_WAV_ERR_NOT_PCM:    return "NOT_PCM";
    case PL_WAV_ERR_SR_MISMATCH:return "SR_MISMATCH";
    case PL_WAV_ERR_CHANNELS:   return "CHANNELS";
    case PL_WAV_ERR_TRUNCATED:  return "TRUNCATED";
    case PL_WAV_ERR_EMPTY:      return "EMPTY";
    case PL_WAV_ERR_BAD_FORMAT: return "BAD_FORMAT";
    default:                    return "UNKNOWN";
    }
}

const char* pl_wav_status_text(PlWavStatus st)
{
    switch (st) {
    case PL_WAV_OK:             return "ok";
    case PL_WAV_ERR_OPEN:       return "Datei nicht lesbar";
    case PL_WAV_ERR_NOT_RIFF:   return "kein RIFF/WAVE-Container";
    case PL_WAV_ERR_NOT_PCM:    return "Format/Kompression nicht unterstuetzt";
    case PL_WAV_ERR_SR_MISMATCH:return "Samplerate entspricht nicht der erwarteten";
    case PL_WAV_ERR_CHANNELS:   return "Kanalzahl 0 oder groesser 2";
    case PL_WAV_ERR_TRUNCATED:  return "Datei kuerzer als der Header behauptet";
    case PL_WAV_ERR_EMPTY:      return "keine Samples";
    case PL_WAV_ERR_BAD_FORMAT: return "struktureller Fehler im WAV";
    default:                    return "unbekannter Fehler";
    }
}

/* ---- kleine LE-Leser --------------------------------------------------- */
static unsigned int le16(const unsigned char* p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static unsigned long le32(const unsigned char* p)
{
    return (unsigned long)p[0]
         | ((unsigned long)p[1] << 8)
         | ((unsigned long)p[2] << 16)
         | ((unsigned long)p[3] << 24);
}

static int fourcc_is(const unsigned char* p, const char* tag)
{
    return memcmp(p, tag, 4) == 0;
}

typedef struct {
    unsigned int  audioFormat;
    unsigned int  channels;
    unsigned long sampleRate;
    unsigned int  bitsPerSample;
    int           haveFmt;
    int           haveData;
    size_t        dataOffset;   /* Byte-Offset in buffer */
    size_t        dataSize;     /* Nutzbytes der data-Chunk */
    int           subFormatFloat;
} WavInfo;

/* parst den fmt-Chunk; 0 = OK, sonst BAD_FORMAT */
static int parse_fmt(const unsigned char* p, size_t len, WavInfo* info)
{
    unsigned int fmt;
    unsigned int bits;

    if (len < 16)
        return 0;
    fmt    = le16(p + 0);
    info->channels = le16(p + 2);
    info->sampleRate = le32(p + 4);
    /* p+8 byteRate, p+12 blockAlign werden nicht gebraucht */
    bits   = le16(p + 14);

    info->audioFormat = fmt;
    info->bitsPerSample = bits;
    info->subFormatFloat = 0;

    if (fmt == 0xFFFEu) {
        /* WAVE_FORMAT_EXTENSIBLE: SubFormat-GUID beginnt bei p+24 (nach
         * cbSize(2) + validBits(2) + channelMask(4) = 8 Byte ab p+16).
         * Nur die ersten zwei Bytes der GUID sind der Formatcode. */
        if (len < 40)
            return 0;
        fmt = le16(p + 24);
        info->audioFormat = fmt;
    }

    if (fmt == 1u) {
        info->subFormatFloat = 0;
    } else if (fmt == 3u) {
        info->subFormatFloat = 1;
    } else {
        return 0; /* NOT_PCM wird vom Aufrufer gemeldet */
    }
    info->haveFmt = 1;
    return 1;
}

PlWavStatus pl_wav_load_mono(const char* path, int expectedRate, PlWav* out)
{
    FILE* f;
    unsigned char* buf = NULL;
    long fileSize;
    size_t readBytes;
    WavInfo info;
    size_t pos;
    long long frames;
    int bytesPerSample;
    int blockAlign;
    float* mono;
    long long i;
    PlWavStatus status = PL_WAV_OK;

    if (path == NULL || out == NULL)
        return PL_WAV_ERR_OPEN;

    f = fopen(path, "rb");
    if (f == NULL)
        return PL_WAV_ERR_OPEN;

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return PL_WAV_ERR_OPEN;
    }
    fileSize = ftell(f);
    if (fileSize < 12) {
        fclose(f);
        return (fileSize < 0) ? PL_WAV_ERR_OPEN : PL_WAV_ERR_TRUNCATED;
    }
    rewind(f);

    buf = (unsigned char*)malloc((size_t)fileSize);
    if (buf == NULL) {
        fclose(f);
        return PL_WAV_ERR_OPEN;
    }
    readBytes = fread(buf, 1, (size_t)fileSize, f);
    fclose(f);
    if (readBytes != (size_t)fileSize) {
        free(buf);
        return PL_WAV_ERR_TRUNCATED;
    }

    if (!fourcc_is(buf, "RIFF") || !fourcc_is(buf + 8, "WAVE")) {
        free(buf);
        return PL_WAV_ERR_NOT_RIFF;
    }

    memset(&info, 0, sizeof(info));
    pos = 12;
    while (pos + 8 <= (size_t)fileSize) {
        const unsigned char* id = buf + pos;
        unsigned long chunkSize = le32(buf + pos + 4);
        size_t chunkData = pos + 8;
        size_t padded = chunkSize + (chunkSize & 1u); /* Wortausrichtung */

        if (chunkSize > (unsigned long)fileSize || chunkData > (size_t)fileSize) {
            free(buf);
            return PL_WAV_ERR_TRUNCATED;
        }
        if (chunkData + (size_t)chunkSize > (size_t)fileSize) {
            free(buf);
            return PL_WAV_ERR_TRUNCATED;
        }

        if (fourcc_is(id, "fmt ")) {
            if (!parse_fmt(buf + chunkData, (size_t)chunkSize, &info)) {
                /* Format bekannt, aber nicht PCM/Float -> NOT_PCM, sonst
                 * struktureller Fehler. */
                free(buf);
                return (chunkSize >= 16) ? PL_WAV_ERR_NOT_PCM
                                         : PL_WAV_ERR_BAD_FORMAT;
            }
        } else if (fourcc_is(id, "data")) {
            info.dataOffset = chunkData;
            info.dataSize = (size_t)chunkSize;
            info.haveData = 1;
            /* data ist meist die letzte Chunk; weitersuchen ist erlaubt. */
        }

        if (padded > (size_t)fileSize - chunkData)
            break; /* keine weitere Chunk mehr */
        pos = chunkData + padded;
    }

    /* buf bleibt bis zur Konvertierung erhalten: die Datei wird genau einmal
     * gelesen, es gibt keine zweite Kopie. Alle Fehlerpfade geben ihn frei. */
    if (!info.haveFmt || !info.haveData) {
        free(buf);
        return PL_WAV_ERR_BAD_FORMAT;
    }
    if (info.channels == 0 || info.channels > 2) {
        free(buf);
        return PL_WAV_ERR_CHANNELS;
    }
    if (expectedRate > 0 && (unsigned long)expectedRate != info.sampleRate) {
        free(buf);
        return PL_WAV_ERR_SR_MISMATCH;
    }

    if (info.subFormatFloat) {
        if (info.bitsPerSample != 32) {
            free(buf);
            return PL_WAV_ERR_NOT_PCM;
        }
        bytesPerSample = 4;
    } else {
        if (info.bitsPerSample != 16 && info.bitsPerSample != 24) {
            free(buf);
            return PL_WAV_ERR_NOT_PCM;
        }
        bytesPerSample = info.bitsPerSample / 8;
    }

    blockAlign = (int)info.channels * bytesPerSample;
    if (blockAlign <= 0) {
        free(buf);
        return PL_WAV_ERR_BAD_FORMAT;
    }
    frames = (long long)(info.dataSize / (size_t)blockAlign);
    if (frames <= 0) {
        free(buf);
        return PL_WAV_ERR_EMPTY;
    }

    mono = (float*)malloc((size_t)frames * sizeof(float));
    if (mono == NULL) {
        free(buf);
        return PL_WAV_ERR_OPEN;
    }

    for (i = 0; i < frames; ++i) {
        const unsigned char* base = buf + info.dataOffset
                                  + (size_t)i * (size_t)blockAlign;
        double acc = 0.0;
        int ch;
        for (ch = 0; ch < (int)info.channels; ++ch) {
            const unsigned char* s = base + (size_t)ch * (size_t)bytesPerSample;
            double v;
            if (info.subFormatFloat) {
                float fv;
                memcpy(&fv, s, sizeof(fv));
                v = isfinite((double)fv) ? (double)fv : 0.0;
            } else if (info.bitsPerSample == 16) {
                int iv = (int)(short)((unsigned int)s[0]
                                    | ((unsigned int)s[1] << 8));
                v = (double)iv / 32768.0;
            } else { /* 24 Bit, little-endian, vorzeichenbehaftet */
                unsigned int uv = (unsigned int)s[0]
                                | ((unsigned int)s[1] << 8)
                                | ((unsigned int)s[2] << 16);
                int iv;
                if (uv & 0x800000u)
                    iv = (int)uv - 0x1000000;
                else
                    iv = (int)uv;
                v = (double)iv / 8388608.0;
            }
            acc += v;
        }
        mono[i] = (float)(acc / (double)info.channels);
    }

    free(buf);

    out->samples = mono;
    out->frames = frames;
    out->channels = (int)info.channels;
    out->sampleRate = (int)info.sampleRate;
    out->bitsPerSample = (int)info.bitsPerSample;
    out->isFloat = info.subFormatFloat;
    return status;
}

int pl_wav_peek_sample_rate(const char* path, int* outRate)
{
    FILE* f;
    unsigned char buf[4096];
    size_t got, pos;

    if (path == NULL || outRate == NULL)
        return 0;
    f = fopen(path, "rb");
    if (f == NULL)
        return 0;
    got = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (got < 12)
        return 0;
    if (!fourcc_is(buf, "RIFF") || !fourcc_is(buf + 8, "WAVE"))
        return 0;

    pos = 12;
    while (pos + 8 <= got) {
        unsigned long chunkSize = le32(buf + pos + 4);
        size_t data = pos + 8;
        size_t padded;

        if (fourcc_is(buf + pos, "fmt ")) {
            if (chunkSize < 8 || data + 8 > got)
                return 0;
            *outRate = (int)le32(buf + data + 4);
            return (*outRate > 0) ? 1 : 0;
        }
        if (chunkSize > (unsigned long)got)
            return 0;
        padded = chunkSize + (chunkSize & 1u);
        if (padded > got - data)
            return 0;
        pos = data + padded;
    }
    return 0;
}

void pl_wav_free(PlWav* w)
{
    if (w == NULL)
        return;
    free(w->samples);
    w->samples = NULL;
    w->frames = 0;
    w->channels = 0;
    w->sampleRate = 0;
    w->bitsPerSample = 0;
    w->isFloat = 0;
}
