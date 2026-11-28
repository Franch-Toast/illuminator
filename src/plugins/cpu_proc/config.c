#include "src/plugins/cpu_proc/config.h"

#include <string.h>

typedef struct json_reader { const char* p; const char* end; } json_reader;

static void ws(json_reader* r) {
    while (r->p < r->end && strchr(" \t\n\r", *r->p) && *r->p) ++r->p;
}

static int take(json_reader* r, char c) {
    ws(r);
    if (r->p == r->end || *r->p != c) return 0;
    ++r->p;
    return 1;
}

static int hex4(json_reader* r, uint32_t* code) {
    if (r->end - r->p < 4) return 0;
    *code = 0;
    for (int i = 0; i < 4; ++i) {
        char c = *r->p++;
        int digit = c >= '0' && c <= '9' ? c - '0' :
                    c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                    c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return 0;
        *code = *code * 16 + (unsigned)digit;
    }
    return 1;
}

static int string(json_reader* r, char* out, size_t capacity) {
    if (!take(r, '"')) return 0;
    size_t n = 0;
    while (r->p < r->end) {
        unsigned char c = (unsigned char)*r->p++;
        if (c == '"') { out[n] = 0; return 1; }
        if (c < 0x20) return 0;
        if (c == '\\') {
            if (r->p == r->end) return 0;
            c = (unsigned char)*r->p++;
            if (c == 'u') {
                uint32_t code;
                if (!hex4(r, &code) || !code) return 0; /* NUL cannot name a path. */
                if (code >= 0xd800 && code <= 0xdbff) {
                    if (r->end - r->p < 6 || r->p[0] != '\\' || r->p[1] != 'u') return 0;
                    r->p += 2;
                    uint32_t low;
                    if (!hex4(r, &low) || low < 0xdc00 || low > 0xdfff) return 0;
                    code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
                } else if (code >= 0xdc00 && code <= 0xdfff) return 0;
                int bytes = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
                if (n + (size_t)bytes >= capacity) return 0;
                if (bytes == 1) out[n++] = (char)code;
                else {
                    out[n++] = (char)((0xffu << (8 - bytes)) | (code >> (6 * (bytes - 1))));
                    for (int i = bytes - 2; i >= 0; --i)
                        out[n++] = (char)(0x80 | ((code >> (6 * i)) & 0x3f));
                }
                continue;
            }
            static const char escapes[] = "\"\\/bfnrt";
            static const char decoded[] = "\"\\/\b\f\n\r\t";
            const char* escape = strchr(escapes, c);
            if (!escape || !c) return 0;
            c = (unsigned char)decoded[escape - escapes];
        } else if (c >= 0x80) {
            /* Validate raw UTF-8 as well as escaped Unicode. */
            int rest = c >= 0xc2 && c < 0xe0 ? 1 :
                       c < 0xf0 && c >= 0xe0 ? 2 : c <= 0xf4 && c >= 0xf0 ? 3 : 0;
            if (!rest || r->end - r->p < rest || n + (size_t)rest + 1 >= capacity) return 0;
            unsigned char first = (unsigned char)r->p[0];
            if ((c == 0xe0 && first < 0xa0) || (c == 0xed && first >= 0xa0) ||
                (c == 0xf0 && first < 0x90) || (c == 0xf4 && first >= 0x90)) return 0;
            out[n++] = (char)c;
            for (int i = 0; i < rest; ++i) {
                c = (unsigned char)*r->p++;
                if ((c & 0xc0) != 0x80) return 0;
                out[n++] = (char)c;
            }
            continue;
        }
        if (n + 1 >= capacity) return 0;
        out[n++] = (char)c;
    }
    return 0;
}

static int boolean(json_reader* r, int* out) {
    ws(r);
    if (r->end - r->p >= 4 && memcmp(r->p, "true", 4) == 0) {
        r->p += 4; *out = 1; return 1;
    }
    if (r->end - r->p >= 5 && memcmp(r->p, "false", 5) == 0) {
        r->p += 5; *out = 0; return 1;
    }
    return 0;
}

static int digits(json_reader* r) {
    const char* before = r->p;
    while (r->p < r->end && *r->p >= '0' && *r->p <= '9') ++r->p;
    return r->p != before;
}

static int interval(json_reader* r, uint32_t* out) {
    ws(r);
    const char* first = r->p;
    if (r->p < r->end && *r->p == '-') ++r->p;
    if (r->p < r->end && *r->p == '0') ++r->p;
    else if (!digits(r)) return 0;
    if (r->p < r->end && *r->p == '.') { ++r->p; if (!digits(r)) return 0; }
    if (r->p < r->end && (*r->p == 'e' || *r->p == 'E')) {
        ++r->p;
        if (r->p < r->end && (*r->p == '+' || *r->p == '-')) ++r->p;
        if (!digits(r)) return 0;
    }
    size_t len = (size_t)(r->p - first);
    char value[128];
    if (len == 0 || len >= sizeof(value)) return 0;
    memcpy(value, first, len); value[len] = 0;
    /* strtod locale is avoided by accepting the JSON decimal syntax above and
     * evaluating it ourselves (including mathematically integral 1000.0/1e3). */
    double n = 0, scale = 0.1;
    const char* p = value;
    if (*p == '-') return 0;
    while (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
    if (*p == '.') {
        ++p;
        while (*p >= '0' && *p <= '9') { n += (*p++ - '0') * scale; scale *= 0.1; }
    }
    if (*p == 'e' || *p == 'E') {
        ++p;
        int negative = 0, exponent = 0;
        if (*p == '-' || *p == '+') negative = *p++ == '-';
        while (*p) {
            exponent = exponent * 10 + (*p++ - '0');
            if (exponent > 100) return 0;
        }
        while (exponent--) n = negative ? n / 10 : n * 10;
    }
    if (n < 100 || n > 60000 || n != (uint32_t)n) return 0;
    *out = (uint32_t)n;
    return 1;
}

int cpu_config_parse(il_str json, cpu_config* out) {
    if (!json.data || !out || !json.len || json.len > 65536) return 0;
    json_reader r = {json.data, json.data + json.len};
    out->interval_ms = 1000;
    out->per_cpu = 1;
    out->raw_per_cpu = 0;
    strcpy(out->proc_root, "/proc");
    if (!take(&r, '{')) return 0;
    unsigned seen = 0;
    if (!take(&r, '}')) {
        do {
            char key[32];
            if (!string(&r, key, sizeof(key)) || !take(&r, ':')) return 0;
            unsigned field;
            int valid;
            if (strcmp(key, "interval_ms") == 0) { field = 1; valid = interval(&r, &out->interval_ms); }
            else if (strcmp(key, "per_cpu") == 0) { field = 2; valid = boolean(&r, &out->per_cpu); }
            else if (strcmp(key, "raw_per_cpu") == 0) { field = 4; valid = boolean(&r, &out->raw_per_cpu); }
            else if (strcmp(key, "proc_root") == 0) { field = 8; valid = string(&r, out->proc_root, sizeof(out->proc_root)) && out->proc_root[0]; }
            else return 0;
            if (!valid || (seen & field)) return 0;
            seen |= field;
        } while (take(&r, ','));
        if (!take(&r, '}')) return 0;
    }
    ws(&r);
    return r.p == r.end;
}
