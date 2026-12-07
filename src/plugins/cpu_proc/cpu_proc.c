#define _POSIX_C_SOURCE 200809L
#include "src/abi/il_plugin.h"
#include "src/plugins/cpu_proc/config.h"
#include "src/plugins/cpu_proc/proc_stat.h"
#include "src/plugins/cpu_proc/config_schema.h"
#include "src/plugins/cpu_proc/metric_schema.h"
#include "src/plugins/cpu_proc/ui_schema.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { CREATED, CONFIGURED, RUNNING, PAUSED, STOPPED };

typedef struct cpu_proc {
    const il_host_v1* host;
    cpu_config config;
    int state;
    int have_previous;
    uint64_t previous_ns;
    uint64_t warmup_samples;
    proc_snapshot previous;
    proc_snapshot current;
    char stat_buffer[PROC_STAT_BYTES];
    char load_buffer[PROC_LOAD_BYTES];
} cpu_proc;

static il_str str(const char* s) {
    il_str result = {s, strlen(s)};
    return result;
}

static il_status error(il_errc code, const char* message) {
    il_status status = {code, str(message)};
    return status;
}

static int path(char* out, size_t capacity, const char* root, const char* file) {
    int n = snprintf(out, capacity, "%s/%s", root, file);
    return n > 0 && (size_t)n < capacity;
}

static int open_proc(const char* root, const char* file) {
    char filename[4128];
    if (!path(filename, sizeof(filename), root, file)) return -1;
    return open(filename, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
}

static int readable(const char* root) {
    const char* files[] = {"stat", "loadavg"};
    for (unsigned i = 0; i < 2; ++i) {
        int fd = open_proc(root, files[i]);
        if (fd < 0) return 0;
        struct stat info;
        int valid = fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
        close(fd);
        if (!valid) return 0;
    }
    return 1;
}

/* One open/read traversal per file, no stdio buffering or hot-path allocation.
 * O_NONBLOCK + regular-file validation avoid hanging on injected FIFOs. */
static int read_proc(const char* root, const char* file, char* buffer,
                     size_t capacity, size_t* size) {
    int fd = open_proc(root, file);
    if (fd < 0) return 0;
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) { close(fd); return 0; }
    *size = 0;
    for (;;) {
        ssize_t n = read(fd, buffer + *size, capacity - *size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return 0; }
        if (n == 0) break;
        *size += (size_t)n;
        if (*size == capacity) { close(fd); return 0; }
    }
    close(fd);
    return *size > 0;
}

static il_status configure(void* instance, il_str config, int32_t dry_run) {
    if (!instance) return error(IL_ERR_INVALID_ARG, "null instance");
    cpu_proc* p = instance;
    if (p->state == RUNNING || p->state == STOPPED)
        return error(IL_ERR_STATE, "configure requires a stopped sampling gate");
    cpu_config next;
    if (!cpu_config_parse(config, &next)) return error(IL_ERR_CONFIG, "invalid cpu_proc configuration");
    if (!readable(next.proc_root)) return error(IL_ERR_CONFIG, "proc_root must contain readable stat and loadavg files");
    if (!dry_run) {
        p->config = next;
        p->have_previous = 0;
        if (p->state == CREATED) p->state = CONFIGURED;
    }
    return il_ok();
}

static il_status create(const il_host_v1* host, il_str config, void** out) {
    if (!out) return error(IL_ERR_INVALID_ARG, "null out_instance");
    *out = NULL;
    if (!host || host->struct_size < sizeof(il_host_v1) ||
        !host->batch_begin || !host->batch_series || !host->batch_append_gauge ||
        !host->batch_append_counter || !host->batch_commit || !host->batch_abort ||
        !host->now_ns || !host->notify)
        return error(IL_ERR_INVALID_ARG, "missing host services");
    cpu_proc* p = calloc(1, sizeof(*p));
    if (!p) return error(IL_ERR_INTERNAL, "instance allocation failed");
    p->host = host;
    il_status status = configure(p, config, 0);
    if (status.code != IL_OK) { free(p); return status; }
    *out = p;
    return il_ok();
}

static il_status start(void* instance) {
    if (!instance) return error(IL_ERR_INVALID_ARG, "null instance");
    cpu_proc* p = instance;
    if (p->state != CONFIGURED && p->state != PAUSED)
        return error(IL_ERR_STATE, "start requires configured or paused instance");
    p->have_previous = 0; /* Paused time never leaks into a new usage interval. */
    p->state = RUNNING;
    return il_ok();
}

typedef struct writer {
    cpu_proc* plugin;
    void* batch;
    uint64_t ts;
    unsigned samples;
} writer;

static il_status append(writer* w, const char* metric, const char* cpu,
                         const char* state, int counter, uint64_t raw, double value) {
    const il_host_v1* h = w->plugin->host;
    /* Each sample is a separate wire chunk (<48 bytes). Limit a 64 KiB batch
     * to 1024 samples even when raw_per_cpu creates thousands of series. */
    if (w->batch && w->samples == 1024) {
        void* batch = w->batch;
        w->batch = NULL;
        il_status status = h->batch_commit(h->ctx, batch);
        if (status.code != IL_OK) return status;
    }
    if (!w->batch) {
        il_status status = h->batch_begin(h->ctx, w->plugin, 65536, &w->batch);
        if (status.code != IL_OK) return status;
        w->samples = 0;
    }
    il_str keys[2] = {str("cpu"), str("state")};
    il_str values[2] = {str(cpu ? cpu : ""), str(state ? state : "")};
    uint32_t id;
    il_status status = h->batch_series(h->ctx, w->batch, str(metric), keys, values,
                                       cpu ? (state ? 2 : 1) : 0,
                                       counter ? IL_TYPE_COUNTER : IL_TYPE_GAUGE, &id);
    if (status.code != IL_OK) return status;
    status = counter ? h->batch_append_counter(h->ctx, w->batch, id, w->ts, raw) :
                       h->batch_append_gauge(h->ctx, w->batch, id, w->ts, value);
    if (status.code == IL_OK) ++w->samples;
    return status;
}

#define EMIT(call) do { il_status emitted = (call); if (emitted.code != IL_OK) return emitted; } while (0)
#define GAUGE(w, name, value) append(w, name, NULL, NULL, 0, 0, (double)(value))
#define COUNTER(w, name, value) append(w, name, NULL, NULL, 1, value, 0)

static il_status emit_metrics(cpu_proc* p, writer* w, const double loads[3]) {
    EMIT(GAUGE(w, "system.load1", loads[0]));
    EMIT(GAUGE(w, "system.load5", loads[1]));
    EMIT(GAUGE(w, "system.load15", loads[2]));
    if (!p->have_previous) return il_ok();
    static const char* states[PROC_CPU_STATES] = {
        "user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal", "guest", "guest_nice"
    };
    for (size_t i = 0; i <= PROC_MAX_CPUS; ++i) {
        const proc_cpu* current = &p->current.cpus[i];
        if (!current->count) continue;
        if (i && !p->config.per_cpu && !p->config.raw_per_cpu) continue;
        char label[24];
        if (!i) strcpy(label, "total");
        else snprintf(label, sizeof(label), "%zu", i - 1);
        double usage;
        if ((!i || p->config.per_cpu) && proc_cpu_usage(&p->previous.cpus[i], current, &usage))
            EMIT(append(w, "cpu.usage", label, NULL, 0, 0, usage));
        if (!i || p->config.raw_per_cpu) {
            for (unsigned s = 0; s < current->count; ++s)
                EMIT(append(w, "cpu.jiffies", label, states[s], 1, current->ticks[s], 0));
        }
    }
    const proc_snapshot* c = &p->current;
    const proc_snapshot* prev = &p->previous;
    if (c->fields & PROC_RUNNING) EMIT(GAUGE(w, "system.procs_running", c->running));
    if (c->fields & PROC_BLOCKED) EMIT(GAUGE(w, "system.procs_blocked", c->blocked));
    if (c->fields & PROC_CTXT) {
        EMIT(COUNTER(w, "system.context_switches", c->ctxt));
        double rate;
        if ((prev->fields & PROC_CTXT) && proc_counter_rate(prev->ctxt, c->ctxt, p->previous_ns, w->ts, &rate))
            EMIT(GAUGE(w, "system.context_switch_rate", rate));
    }
    if (c->fields & PROC_INTR) {
        EMIT(COUNTER(w, "system.interrupts", c->intr));
        double rate;
        if ((prev->fields & PROC_INTR) && proc_counter_rate(prev->intr, c->intr, p->previous_ns, w->ts, &rate))
            EMIT(GAUGE(w, "system.interrupt_rate", rate));
    }
    if (c->fields & PROC_FORKS) EMIT(COUNTER(w, "system.forks", c->forks));
    return il_ok();
}

static il_status step(void* instance, uint32_t budget_us, uint32_t* flags) {
    (void)budget_us;
    if (!instance || !flags) return error(IL_ERR_INVALID_ARG, "null step argument");
    *flags = 0;
    cpu_proc* p = instance;
    if (p->state != RUNNING) return error(IL_ERR_STATE, "step requires running instance");
    size_t stat_size, load_size;
    double loads[3];
    if (!read_proc(p->config.proc_root, "stat", p->stat_buffer, sizeof(p->stat_buffer), &stat_size) ||
        !read_proc(p->config.proc_root, "loadavg", p->load_buffer, sizeof(p->load_buffer), &load_size) ||
        !proc_parse_stat(p->stat_buffer, stat_size, &p->current) ||
        !proc_parse_loadavg(p->load_buffer, load_size, loads)) {
        p->host->notify(p->host->ctx, p, IL_SEV_WARN, str("proc_read_failed"),
                         str("cannot read or parse proc stat/loadavg within bounded storage"));
        p->have_previous = 0;
        return il_ok(); /* Transient I/O failure must not fail the feature. */
    }
    writer w = {p, NULL, p->host->now_ns(p->host->ctx), 0};
    il_status status = emit_metrics(p, &w, loads);
    if (status.code != IL_OK) {
        if (w.batch) p->host->batch_abort(p->host->ctx, w.batch);
    } else if (w.batch) status = p->host->batch_commit(p->host->ctx, w.batch);
    if (!p->have_previous) ++p->warmup_samples;
    p->previous = p->current;
    p->previous_ns = w.ts;
    p->have_previous = 1;
    return status;
}

static il_status pause_sampling(void* instance) {
    if (!instance) return error(IL_ERR_INVALID_ARG, "null instance");
    cpu_proc* p = instance;
    if (p->state != RUNNING) return error(IL_ERR_STATE, "pause requires running instance");
    p->state = PAUSED;
    return il_ok();
}

static il_status stop(void* instance, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (!instance) return error(IL_ERR_INVALID_ARG, "null instance");
    ((cpu_proc*)instance)->state = STOPPED;
    return il_ok();
}

static void destroy(void* instance) { free(instance); }

#define STRING_FIELD(text) {text, sizeof(text) - 1}
// Note:.agents/notes/implemented/feature/2026-11-26-adr-004-phase-one-scope.md
static const il_plugin_v1 descriptor = {
    sizeof(il_plugin_v1), IL_ABI_MAJOR, IL_ABI_MINOR, IL_KIND_SOURCE, IL_CAP_PULL_STEP,
    STRING_FIELD("cpu_proc"), STRING_FIELD("CPU"), STRING_FIELD("1.0.0"),
    STRING_FIELD(cpu_proc_config_schema), STRING_FIELD(cpu_proc_metric_schema),
    STRING_FIELD(cpu_proc_ui_schema),
    create, configure, start, step, pause_sampling, stop, destroy
};

__attribute__((visibility("default")))
const il_plugin_v1* il_plugin_entry(void) { return &descriptor; }
