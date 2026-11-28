#include "src/plugins/cpu_proc/proc_stat.h"

#include <float.h>
#include <string.h>

static int space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

static void skip(const char** p, const char* end) {
    while (*p < end && space(**p)) ++*p;
}

static int number(const char** p, const char* end, uint64_t* value) {
    skip(p, end);
    const char* first = *p;
    uint64_t n = 0;
    while (*p < end && **p >= '0' && **p <= '9') {
        unsigned digit = (unsigned)(**p - '0');
        if (n > (UINT64_MAX - digit) / 10) return 0;
        n = n * 10 + digit;
        ++*p;
    }
    if (*p == first || (*p < end && !space(**p))) return 0;
    *value = n;
    return 1;
}

static int key(const char* p, size_t size, const char* name) {
    return size == strlen(name) && memcmp(p, name, size) == 0;
}

int proc_parse_stat(const char* text, size_t size, proc_snapshot* out) {
    if (!text || !out) return 0;
    memset(out, 0, sizeof(*out));
    const char* end = text + size;
    for (const char* line = text; line < end;) {
        const char* next = memchr(line, '\n', (size_t)(end - line));
        const char* stop = next ? next : end;
        const char* p = line;
        while (p < stop && !space(*p)) ++p;
        size_t len = (size_t)(p - line);
        if (len >= 3 && memcmp(line, "cpu", 3) == 0) {
            size_t slot = 0;
            if (len > 3) {
                const char* id = line + 3;
                uint64_t n = 0;
                if (!number(&id, p, &n) || id != p || n >= PROC_MAX_CPUS) return 0;
                slot = (size_t)n + 1;
            }
            proc_cpu* cpu = &out->cpus[slot];
            if (cpu->count) return 0;
            skip(&p, stop);
            while (p < stop && cpu->count < PROC_CPU_STATES) {
                if (!number(&p, stop, &cpu->ticks[cpu->count])) return 0;
                ++cpu->count;
                skip(&p, stop);
            }
            if (cpu->count < 4) return 0;
        } else {
            unsigned field = 0;
            uint64_t* value = NULL;
            if (key(line, len, "ctxt")) { field = PROC_CTXT; value = &out->ctxt; }
            if (key(line, len, "intr")) { field = PROC_INTR; value = &out->intr; }
            if (key(line, len, "processes")) { field = PROC_FORKS; value = &out->forks; }
            if (key(line, len, "procs_running")) { field = PROC_RUNNING; value = &out->running; }
            if (key(line, len, "procs_blocked")) { field = PROC_BLOCKED; value = &out->blocked; }
            if (value) {
                if (!number(&p, stop, value)) return 0;
                out->fields |= field;
            }
        }
        line = next ? next + 1 : end;
    }
    return out->cpus[0].count >= 4;
}

/* Parse the three nonnegative /proc decimals independently of process locale. */
int proc_parse_loadavg(const char* text, size_t size, double loads[3]) {
    if (!text || !loads) return 0;
    const char* p = text;
    const char* end = text + size;
    for (int i = 0; i < 3; ++i) {
        while (p < end && (space(*p) || *p == '\n')) ++p;
        int digits = 0;
        double n = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            if (n > (DBL_MAX - 9) / 10) return 0;
            n = n * 10 + (*p++ - '0');
            ++digits;
        }
        if (p < end && *p == '.') {
            ++p;
            double scale = 0.1;
            int fractions = 0;
            while (p < end && *p >= '0' && *p <= '9') {
                n += (*p++ - '0') * scale;
                scale *= 0.1;
                ++fractions;
            }
            if (!fractions) return 0;
        }
        if (!digits || (p < end && !space(*p) && *p != '\n')) return 0;
        loads[i] = n;
    }
    return 1;
}

int proc_cpu_usage(const proc_cpu* previous, const proc_cpu* current, double* usage) {
    if (!previous || !current || !usage || previous->count < 4 ||
        current->count < 4 || previous->count != current->count) return 0;
    uint64_t total = 0, idle = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (current->ticks[i] < previous->ticks[i]) return 0;
        uint64_t delta = current->ticks[i] - previous->ticks[i];
        if (total > UINT64_MAX - delta) return 0;
        total += delta;
        if (i == 3 || i == 4) idle += delta;
    }
    if (!total) return 0;
    *usage = 100.0 * ((double)(total - idle) / (double)total);
    return 1;
}

int proc_counter_rate(uint64_t previous, uint64_t current,
                      uint64_t previous_ns, uint64_t current_ns, double* rate) {
    if (!rate || current < previous || current_ns <= previous_ns) return 0;
    *rate = (double)(current - previous) * 1e9 / (double)(current_ns - previous_ns);
    return 1;
}
