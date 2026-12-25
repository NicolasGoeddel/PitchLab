/*
 * PitchLab - PL_Instance: host-neutral JSON-v2 state serialization
 * (WP-121 Stage 4 split from monolithic pl_instance.c).
 */

#include "pl_instance_internal.h"

/* ------------------------------------------------------------------ */
/*              Zustandsschema (WP-31, host-neutral)                  */
/* ------------------------------------------------------------------ */

#define PL_STATE_VERSION    ( 2u )
#define PL_STATE_HEADER     ( 12u )
#define PL_REC_PARAMS       ( 1u )
#define PL_REC_ENGINE       ( 2u )
#define PL_ENGINE_PAYLOAD   ( 6u )

/* Legacy-Leser (PLST v1): little-endian, deterministisch. */
static unsigned st_rd_u16(const unsigned char* p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static uint32_t st_rd_u32(const unsigned char* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float st_rd_f32(const unsigned char* p)
{
    const uint32_t bits = st_rd_u32(p);
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

unsigned pl_instance_state_version(void)
{
    return PL_STATE_VERSION;
}

/* ------------------------------------------------------------------ */
/*       JSON-v2-Writer (deterministisch, 0 Heap, locale-unabhaengig) */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char* dst;   /* NULL = nur Zaehlpass */
    size_t cap;
    size_t len;
} StJsonOut;

static int st_jo_bytes(StJsonOut* o, const void* data, size_t n)
{
    if (o->dst != NULL) {
        if (o->len > o->cap || n > o->cap - o->len)
            return 0;
        memcpy(o->dst + o->len, data, n);
    }
    o->len += n;
    return 1;
}

static int st_jo_cstr(StJsonOut* o, const char* s)
{
    return st_jo_bytes(o, s, strlen(s));
}

static int st_jo_char(StJsonOut* o, char c)
{
    return st_jo_bytes(o, &c, 1u);
}

/* Locale-unabhaengige Float-Ausgabe: %.9g, Komma -> Punkt, -0 -> 0. */
static void st_json_float(char* buf, size_t cap, float value, double fallback)
{
    double v = (double)value;
    int n, i;

    if (!isfinite(v))
        v = fallback;
    if (!isfinite(v))
        v = 0.0;
    if (v == 0.0)
        v = 0.0;
    n = snprintf(buf, cap, "%.9g", v);
    if (n < 0) {
        if (cap > 0) {
            buf[0] = '0';
            if (cap > 1)
                buf[1] = '\0';
        }
        return;
    }
    if ((size_t)n >= cap) {
        n = (int)cap - 1;
        buf[n] = '\0';
    }
    for (i = 0; i < n; ++i)
        if (buf[i] == ',')
            buf[i] = '.';
}

static int st_write_state_json(const PL_Instance* inst, StJsonOut* o)
{
    char num[64];
    int i;

    if (!st_jo_cstr(o, "{\"schemaVersion\":2,\"params\":{"))
        return 0;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        float v;
        if (d == NULL)
            return 0;
        if (i > 0 && !st_jo_char(o, ','))
            return 0;
        if (!st_jo_char(o, '"') || !st_jo_cstr(o, d->id)
            || !st_jo_cstr(o, "\":"))
            return 0;
        v = atomic_load_explicit(&inst->param[i], memory_order_relaxed);
        st_json_float(num, sizeof(num), v, d->def);
        if (!st_jo_cstr(o, num))
            return 0;
    }
    if (!st_jo_cstr(o, "}}"))
        return 0;
    return 1;
}

size_t pl_instance_state_save(const PL_Instance* inst, void* dst, size_t cap)
{
    StJsonOut o;
    StJsonOut w;

    if (inst == NULL || dst == NULL)
        return 0;

    o.dst = NULL;
    o.cap = 0;
    o.len = 0;
    if (!st_write_state_json(inst, &o))
        return 0;
    if (cap < o.len)
        return 0;

    w.dst = (unsigned char*)dst;
    w.cap = cap;
    w.len = 0;
    if (!st_write_state_json(inst, &w))
        return 0;
    return w.len;
}

/* ------------------------------------------------------------------ */
/*      JSON-v2-Parser (bounded, 0 Heap, locale-unabhaengig)          */
/* ------------------------------------------------------------------ */

typedef struct {
    const unsigned char* p;
    size_t n;
    size_t pos;
    PL_StateResult err;
} StJson;

static void st_j_ws(StJson* j)
{
    while (j->pos < j->n) {
        const unsigned char c = j->p[j->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            j->pos++;
        else
            break;
    }
}

static int st_j_fail(StJson* j, PL_StateResult e)
{
    if (j->err == PL_STATE_OK)
        j->err = e;
    return 0;
}

static int st_j_expect(StJson* j, char c)
{
    st_j_ws(j);
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] != (unsigned char)c)
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    j->pos++;
    return 1;
}

static int st_j_hex4(StJson* j, unsigned* out)
{
    unsigned v = 0;
    int i;
    if (j->pos + 4u > j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    for (i = 0; i < 4; ++i) {
        const unsigned char c = j->p[j->pos + (size_t)i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a') + 10u;
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A') + 10u;
        else
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        v = (v << 4) | d;
    }
    j->pos += 4u;
    *out = v;
    return 1;
}

static void st_j_put(char* out, size_t cap, size_t* len, char c)
{
    if (out != NULL && cap > 0 && *len + 1u < cap)
        out[*len] = c;
    (*len)++;
}

static void st_j_put_utf8(char* out, size_t cap, size_t* len, unsigned cp)
{
    if (cp <= 0x7Fu) {
        st_j_put(out, cap, len, (char)cp);
    } else if (cp <= 0x7FFu) {
        st_j_put(out, cap, len, (char)(0xC0u | (cp >> 6)));
        st_j_put(out, cap, len, (char)(0x80u | (cp & 0x3Fu)));
    } else {
        st_j_put(out, cap, len, (char)(0xE0u | (cp >> 12)));
        st_j_put(out, cap, len, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        st_j_put(out, cap, len, (char)(0x80u | (cp & 0x3Fu)));
    }
}

static int st_j_string(StJson* j, char* out, size_t cap)
{
    size_t len = 0;

    st_j_ws(j);
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] != (unsigned char)'"')
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    j->pos++;

    while (j->pos < j->n) {
        const unsigned char c = j->p[j->pos++];
        if (c == (unsigned char)'"') {
            if (out != NULL && cap > 0)
                out[(len < cap) ? len : (cap - 1u)] = '\0';
            return 1;
        }
        if (c < 0x20u)
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        if (c != (unsigned char)'\\') {
            st_j_put(out, cap, &len, (char)c);
            continue;
        }
        if (j->pos >= j->n)
            return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
        {
            const unsigned char esc = j->p[j->pos++];
            char ch = 0;
            int haveCh = 1;
            switch (esc) {
            case '"':  ch = '"';  break;
            case '\\': ch = '\\'; break;
            case '/':  ch = '/';  break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'n':  ch = '\n'; break;
            case 'r':  ch = '\r'; break;
            case 't':  ch = '\t'; break;
            case 'u': {
                unsigned cp;
                if (!st_j_hex4(j, &cp))
                    return 0;
                st_j_put_utf8(out, cap, &len, cp);
                haveCh = 0;
                break;
            }
            default:
                return st_j_fail(j, PL_STATE_ERR_CORRUPT);
            }
            if (haveCh)
                st_j_put(out, cap, &len, ch);
        }
    }
    return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
}

/* Locale-unabhaengiger JSON-Zahlenparser (kein strtod). */
static int st_j_number(StJson* j, double* out)
{
    double sign = 1.0;
    double intPart = 0.0;
    double fracPart = 0.0;
    double scale = 0.1;
    long exp = 0;
    int negExp = 0;
    double v;

    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] == '-') {
        sign = -1.0;
        j->pos++;
    }
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] < '0' || j->p[j->pos] > '9')
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    if (j->p[j->pos] == '0') {
        j->pos++;
        if (j->pos < j->n && j->p[j->pos] >= '0' && j->p[j->pos] <= '9')
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    } else {
        while (j->pos < j->n && j->p[j->pos] >= '0'
               && j->p[j->pos] <= '9') {
            intPart = intPart * 10.0 + (double)(j->p[j->pos] - '0');
            j->pos++;
        }
    }
    if (j->pos < j->n && j->p[j->pos] == '.') {
        j->pos++;
        if (j->pos >= j->n || j->p[j->pos] < '0' || j->p[j->pos] > '9')
            return st_j_fail(j, (j->pos >= j->n)
                             ? PL_STATE_ERR_TRUNCATED
                             : PL_STATE_ERR_CORRUPT);
        while (j->pos < j->n && j->p[j->pos] >= '0'
               && j->p[j->pos] <= '9') {
            fracPart += (double)(j->p[j->pos] - '0') * scale;
            scale *= 0.1;
            j->pos++;
        }
    }
    if (j->pos < j->n && (j->p[j->pos] == 'e' || j->p[j->pos] == 'E')) {
        j->pos++;
        if (j->pos < j->n && (j->p[j->pos] == '+' || j->p[j->pos] == '-')) {
            negExp = (j->p[j->pos] == '-') ? 1 : 0;
            j->pos++;
        }
        if (j->pos >= j->n || j->p[j->pos] < '0' || j->p[j->pos] > '9')
            return st_j_fail(j, (j->pos >= j->n)
                             ? PL_STATE_ERR_TRUNCATED
                             : PL_STATE_ERR_CORRUPT);
        while (j->pos < j->n && j->p[j->pos] >= '0'
               && j->p[j->pos] <= '9') {
            if (exp < 10000)
                exp = exp * 10 + (long)(j->p[j->pos] - '0');
            j->pos++;
        }
    }

    v = intPart + fracPart;
    if (exp != 0) {
        const double p10 = pow(10.0, (double)exp);
        if (!isfinite(p10) || p10 <= 0.0)
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        if (negExp)
            v /= p10;
        else
            v *= p10;
    }
    v *= sign;
    if (!isfinite(v))
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    if (out != NULL)
        *out = v;
    return 1;
}

static int st_j_bool(StJson* j, int* out)
{
    const size_t rem = j->n - j->pos;
    if (j->pos + 4u <= j->n && memcmp(j->p + j->pos, "true", 4u) == 0) {
        j->pos += 4u;
        if (out != NULL) *out = 1;
        return 1;
    }
    if (j->pos + 5u <= j->n && memcmp(j->p + j->pos, "false", 5u) == 0) {
        j->pos += 5u;
        if (out != NULL) *out = 0;
        return 1;
    }
    if (rem < 5u
        && ((rem <= 4u && memcmp(j->p + j->pos, "true", rem) == 0)
            || memcmp(j->p + j->pos, "false", rem) == 0))
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    return st_j_fail(j, PL_STATE_ERR_CORRUPT);
}

static int st_j_skip_value(StJson* j, int depth)
{
    unsigned char c;

    if (depth > 16)
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    st_j_ws(j);
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    c = j->p[j->pos];
    if (c == (unsigned char)'"')
        return st_j_string(j, NULL, 0);
    if (c == (unsigned char)'{') {
        j->pos++;
        st_j_ws(j);
        if (j->pos < j->n && j->p[j->pos] == (unsigned char)'}') {
            j->pos++;
            return 1;
        }
        for (;;) {
            st_j_ws(j);
            if (!st_j_string(j, NULL, 0))
                return 0;
            if (!st_j_expect(j, ':'))
                return 0;
            if (!st_j_skip_value(j, depth + 1))
                return 0;
            st_j_ws(j);
            if (j->pos >= j->n)
                return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
            if (j->p[j->pos] == (unsigned char)',') {
                j->pos++;
                continue;
            }
            if (j->p[j->pos] == (unsigned char)'}') {
                j->pos++;
                return 1;
            }
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        }
    }
    if (c == (unsigned char)'[') {
        j->pos++;
        st_j_ws(j);
        if (j->pos < j->n && j->p[j->pos] == (unsigned char)']') {
            j->pos++;
            return 1;
        }
        for (;;) {
            if (!st_j_skip_value(j, depth + 1))
                return 0;
            st_j_ws(j);
            if (j->pos >= j->n)
                return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
            if (j->p[j->pos] == (unsigned char)',') {
                j->pos++;
                continue;
            }
            if (j->p[j->pos] == (unsigned char)']') {
                j->pos++;
                return 1;
            }
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        }
    }
    if (c == (unsigned char)'t' || c == (unsigned char)'f') {
        int b;
        return st_j_bool(j, &b);
    }
    if (c == (unsigned char)'n') {
        const size_t rem = j->n - j->pos;
        if (rem < 4u) {
            if (memcmp(j->p + j->pos, "null", rem) == 0)
                return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        }
        if (memcmp(j->p + j->pos, "null", 4u) != 0)
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        j->pos += 4u;
        return 1;
    }
    if (c == (unsigned char)'-' || (c >= '0' && c <= '9'))
        return st_j_number(j, NULL);
    return st_j_fail(j, PL_STATE_ERR_CORRUPT);
}

/* Erster Durchlauf: Syntax pruefen, schemaVersion finden, params vorhanden. */
static PL_StateResult st_json_scan(const unsigned char* p, size_t n,
                                   size_t start, int* schemaOut,
                                   int* hasParamsOut)
{
    StJson j;
    int schema = -1;
    int hasParams = 0;

    j.p = p;
    j.n = n;
    j.pos = start;
    j.err = PL_STATE_OK;

    if (!st_j_expect(&j, '{'))
        return j.err;
    st_j_ws(&j);
    if (j.pos < n && p[j.pos] == (unsigned char)'}') {
        j.pos++;
        st_j_ws(&j);
        return (j.pos == n) ? PL_STATE_ERR_CORRUPT : PL_STATE_ERR_CORRUPT;
    }
    for (;;) {
        char key[64];
        st_j_ws(&j);
        if (!st_j_string(&j, key, sizeof(key)))
            return j.err;
        if (!st_j_expect(&j, ':'))
            return j.err;
        if (strcmp(key, "schemaVersion") == 0) {
            double dv;
            st_j_ws(&j);
            if (j.pos >= n)
                return PL_STATE_ERR_TRUNCATED;
            if (p[j.pos] != (unsigned char)'-'
                && (p[j.pos] < '0' || p[j.pos] > '9')) {
                if (!st_j_skip_value(&j, 1))
                    return j.err;
                return PL_STATE_ERR_VERSION;
            }
            if (!st_j_number(&j, &dv))
                return j.err;
            if (dv < 1.0 || dv > 2.0 || dv != floor(dv))
                return PL_STATE_ERR_VERSION;
            schema = (int)dv;
        } else {
            if (strcmp(key, "params") == 0) {
                st_j_ws(&j);
                if (j.pos >= n)
                    return PL_STATE_ERR_TRUNCATED;
                if (p[j.pos] != (unsigned char)'{')
                    return PL_STATE_ERR_CORRUPT;
                hasParams = 1;
            }
            if (!st_j_skip_value(&j, 1))
                return j.err;
        }
        st_j_ws(&j);
        if (j.pos >= n)
            return PL_STATE_ERR_TRUNCATED;
        if (p[j.pos] == (unsigned char)',') {
            j.pos++;
            continue;
        }
        if (p[j.pos] == (unsigned char)'}') {
            j.pos++;
            break;
        }
        return PL_STATE_ERR_CORRUPT;
    }
    st_j_ws(&j);
    if (j.pos != n)
        return PL_STATE_ERR_CORRUPT;
    if (schema != 1 && schema != 2)
        return PL_STATE_ERR_CORRUPT;
    *schemaOut = schema;
    *hasParamsOut = hasParams;
    return PL_STATE_OK;
}

static PL_StateResult st_json_parse_params(const unsigned char* p, size_t n,
                                           size_t start, int schemaVersion,
                                           float* vals)
{
    StJson j;
    int haveParams = 0;

    j.p = p;
    j.n = n;
    j.pos = start;
    j.err = PL_STATE_OK;

    if (!st_j_expect(&j, '{'))
        return j.err;
    for (;;) {
        char key[64];
        st_j_ws(&j);
        if (!st_j_string(&j, key, sizeof(key)))
            return j.err;
        if (!st_j_expect(&j, ':'))
            return j.err;
        if (strcmp(key, "params") == 0) {
            haveParams = 1;
            st_j_ws(&j);
            if (j.pos >= n)
                return PL_STATE_ERR_TRUNCATED;
            if (p[j.pos] != (unsigned char)'{')
                return PL_STATE_ERR_CORRUPT;
            j.pos++;
            st_j_ws(&j);
            if (j.pos < n && p[j.pos] == (unsigned char)'}') {
                j.pos++;
            } else {
                for (;;) {
                    char pkey[64];
                    int idx;
                    st_j_ws(&j);
                    if (!st_j_string(&j, pkey, sizeof(pkey)))
                        return j.err;
                    if (!st_j_expect(&j, ':'))
                        return j.err;
                    idx = pl_params_index_of(pkey);
                    if (idx < 0) {
                        if (!st_j_skip_value(&j, 2))
                            return j.err;
                    } else {
                        double dv = 0.0;
                        int isBool = 0;
                        const PL_ParamDesc* d = pl_params_at(idx);
                        if (d == NULL)
                            return PL_STATE_ERR_CORRUPT;
                        st_j_ws(&j);
                        if (j.pos >= n)
                            return PL_STATE_ERR_TRUNCATED;
                        if (p[j.pos] == (unsigned char)'t'
                            || p[j.pos] == (unsigned char)'f') {
                            int bv = 0;
                            if (!st_j_bool(&j, &bv))
                                return j.err;
                            dv = bv ? 1.0 : 0.0;
                            isBool = 1;
                        } else if (p[j.pos] == (unsigned char)'"'
                                   || p[j.pos] == (unsigned char)'{'
                                   || p[j.pos] == (unsigned char)'['
                                   || p[j.pos] == (unsigned char)'n') {
                            return PL_STATE_ERR_CORRUPT;
                        } else {
                            if (!st_j_number(&j, &dv))
                                return j.err;
                        }
                        if (isBool) {
                            if (d->type != PL_PARAM_BOOL)
                                return PL_STATE_ERR_CORRUPT;
                        } else if (!isfinite(dv)) {
                            return PL_STATE_ERR_CORRUPT;
                        }
                        if (schemaVersion == 1
                            && idx == (int)PL_PARAM_PORTAMENTO_MODE) {
                            if (dv < 0.5)
                                dv = -1.0;
                            else if (dv < 1.5)
                                dv = 150.0;
                            else
                                dv = 501.0;
                        }
                        if (dv < d->min) dv = d->min;
                        if (dv > d->max) dv = d->max;
                        vals[idx] = (float)dv;
                    }
                    st_j_ws(&j);
                    if (j.pos >= n)
                        return PL_STATE_ERR_TRUNCATED;
                    if (p[j.pos] == (unsigned char)',') {
                        j.pos++;
                        continue;
                    }
                    if (p[j.pos] == (unsigned char)'}') {
                        j.pos++;
                        break;
                    }
                    return PL_STATE_ERR_CORRUPT;
                }
            }
        } else {
            if (!st_j_skip_value(&j, 1))
                return j.err;
        }
        st_j_ws(&j);
        if (j.pos >= n)
            return PL_STATE_ERR_TRUNCATED;
        if (p[j.pos] == (unsigned char)',') {
            j.pos++;
            continue;
        }
        if (p[j.pos] == (unsigned char)'}') {
            j.pos++;
            break;
        }
        return PL_STATE_ERR_CORRUPT;
    }
    st_j_ws(&j);
    if (j.pos != n)
        return PL_STATE_ERR_CORRUPT;
    if (!haveParams)
        return PL_STATE_ERR_CORRUPT;
    return PL_STATE_OK;
}

/* Legacy-Binary PLST v1: laengentolerant (Default-Fill, Extra-Parameter
 * werden validiert und verworfen). */
static PL_StateResult st_load_legacy_plst(PL_Instance* inst,
                                          const unsigned char* p, size_t n,
                                          float* vals)
{
    PL_ParamBlock block;
    size_t pos;
    uint32_t total;
    unsigned ver, paramCount;
    int haveParams = 0, haveEngine = 0;
    unsigned engFft = 0, engOs = 0, engSrc = 0;
    int i;

    if (n < PL_STATE_HEADER)
        return PL_STATE_ERR_TRUNCATED;
    ver = st_rd_u16(p + 4);
    if (ver != 1u)
        return PL_STATE_ERR_VERSION;
    paramCount = st_rd_u16(p + 6);
    if (paramCount == 0u)
        return PL_STATE_ERR_CORRUPT;
    total = st_rd_u32(p + 8);
    if (total < PL_STATE_HEADER)
        return PL_STATE_ERR_CORRUPT;
    if (total > n)
        return PL_STATE_ERR_TRUNCATED;
    if (total < n)
        return PL_STATE_ERR_CORRUPT;

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        vals[i] = (d != NULL) ? (float)d->def : 0.0f;
    }

    pos = PL_STATE_HEADER;
    while (pos < total) {
        unsigned type, len;
        if (pos + 4u > total)
            return PL_STATE_ERR_TRUNCATED;
        type = st_rd_u16(p + pos);
        len  = st_rd_u16(p + pos + 2u);
        if ((size_t)len > total - pos - 4u)
            return PL_STATE_ERR_TRUNCATED;

        if (type == PL_REC_PARAMS) {
            if ((size_t)len != (size_t)paramCount * 4u)
                return PL_STATE_ERR_CORRUPT;
            for (i = 0; i < (int)paramCount; ++i) {
                const float v = st_rd_f32(p + pos + 4u + (size_t)i * 4u);
                if (!isfinite(v))
                    return PL_STATE_ERR_CORRUPT;
                if (i < PL_PARAM_COUNT) {
                    const PL_ParamDesc* d = pl_params_at(i);
                    float cv = v;
                    if (d != NULL) {
                        if (cv < (float)d->min) cv = (float)d->min;
                        if (cv > (float)d->max) cv = (float)d->max;
                    }
                    vals[i] = cv;
                }
            }
            haveParams = 1;
        } else if (type == PL_REC_ENGINE) {
            if (len < PL_ENGINE_PAYLOAD)
                return PL_STATE_ERR_CORRUPT;
            engFft = st_rd_u16(p + pos + 4u);
            engOs  = st_rd_u16(p + pos + 6u);
            engSrc = st_rd_u16(p + pos + 8u);
            haveEngine = 1;
        }
        /* ROUTING und unbekannte Typen: ueberspringen (vorwaertskompatibel). */
        pos += 4u + (size_t)len;
    }
    if (!haveParams)
        return PL_STATE_ERR_CORRUPT;

    for (i = 0; i < PL_PARAM_COUNT; ++i)
        block.value[i] = vals[i];
    block.generation = 0;
    if (haveEngine) {
        if (engFft > 3u || engOs > 1u || engSrc > (unsigned)PL_SRC_FIXED_STACK)
            return PL_STATE_ERR_CORRUPT;
        block.value[PL_PARAM_FFT_SIZE]     = (float)engFft;
        block.value[PL_PARAM_OVERSAMPLING] = (float)engOs;
        block.value[PL_PARAM_PITCH_SOURCE] = (float)engSrc;
    }
    pl_instance_resync(inst, &block);
    pl_instance_request_panic(inst);
    return PL_STATE_OK;
}

PL_StateResult pl_instance_state_load(PL_Instance* inst,
                                      const void* src, size_t n)
{
    const unsigned char* p = (const unsigned char*)src;
    float vals[PL_PARAM_COUNT];
    PL_ParamBlock block;
    size_t start = 0;
    int schemaVersion = 0;
    int hasParams = 0;
    PL_StateResult rc;
    int i;

    if (inst == NULL || src == NULL)
        return PL_STATE_ERR_MAGIC;
    if (n < 4u)
        return PL_STATE_ERR_TRUNCATED;

    if (p[0] == 'P' && p[1] == 'L' && p[2] == 'S' && p[3] == 'T')
        return st_load_legacy_plst(inst, p, n, vals);

    if (n >= 3u && p[0] == 0xEFu && p[1] == 0xBBu && p[2] == 0xBFu)
        start = 3u;
    while (start < n && (p[start] == ' ' || p[start] == '\t'
                         || p[start] == '\n' || p[start] == '\r'))
        start++;
    if (start >= n || p[start] != (unsigned char)'{')
        return PL_STATE_ERR_MAGIC;

    rc = st_json_scan(p, n, start, &schemaVersion, &hasParams);
    if (rc != PL_STATE_OK)
        return rc;
    if (!hasParams)
        return PL_STATE_ERR_CORRUPT;

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        vals[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    rc = st_json_parse_params(p, n, start, schemaVersion, vals);
    if (rc != PL_STATE_OK)
        return rc;

    for (i = 0; i < PL_PARAM_COUNT; ++i)
        block.value[i] = vals[i];
    block.generation = 0;
    pl_instance_resync(inst, &block);
    pl_instance_request_panic(inst);
    return PL_STATE_OK;
}
