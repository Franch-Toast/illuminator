#define _POSIX_C_SOURCE 200809L
#include "src/abi/il_plugin.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
typedef struct {
    const il_host_v1* host;
    unsigned step_ms;
} Fixture;
static unsigned field(il_str cfg, const char* key) {
    char text[256];
    size_t n = cfg.len < 255 ? cfg.len : 255;
    memcpy(text, cfg.data, n);
    text[n] = 0;
    char* p = strstr(text, key);
    if (!p)
        return 0;
    p = strchr(p, ':');
    return p ? (unsigned)strtoul(p + 1, NULL, 10) : 0;
}
static void wait_ms(unsigned ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
    while (nanosleep(&t, &t) != 0) {
    }
}
static il_str str(const char* s) {
    il_str v = {s, strlen(s)};
    return v;
}
static il_status create(const il_host_v1* host, il_str cfg, void** out) {
    Fixture* f = calloc(1, sizeof(*f));
    if (!f) {
        il_status s = {IL_ERR_INTERNAL, {NULL, 0}};
        return s;
    }
    f->host = host;
    f->step_ms = field(cfg, "step_block_ms");
    *out = f;
    return il_ok();
}
static il_status configure(void* ptr, il_str cfg, int32_t dry) {
    if (!dry) {
        wait_ms(field(cfg, "configure_block_ms"));
        ((Fixture*)ptr)->step_ms = field(cfg, "step_block_ms");
    }
    return il_ok();
}
static il_status start(void* ptr) {
    return il_ok();
}
static il_status step(void* ptr, uint32_t budget, uint32_t* flags) {
    Fixture* f = ptr;
    *flags = 0;
    wait_ms(f->step_ms);
    void* batch = NULL;
    uint32_t id = 0;
    il_status s = f->host->batch_begin(f->host->ctx, f, 256, &batch);
    if (s.code)
        return s;
    s = f->host->batch_series(f->host->ctx, batch, str("timing.tick"), NULL,
                              NULL, 0, IL_TYPE_GAUGE, &id);
    if (!s.code)
        s = f->host->batch_append_gauge(f->host->ctx, batch, id,
                                        f->host->now_ns(f->host->ctx), 1);
    if (s.code) {
        f->host->batch_abort(f->host->ctx, batch);
        return s;
    }
    return f->host->batch_commit(f->host->ctx, batch);
}
static il_status pause_step(void* ptr) {
    return il_ok();
}
static il_status stop(void* ptr, uint32_t timeout) {
    return il_ok();
}
static void destroy(void* ptr) {
    free(ptr);
}
#define METRICS "{\"metrics\":[{\"name\":\"timing.tick\",\"type\":\"gauge\"}]}"
static const il_plugin_v1 descriptor = {sizeof(il_plugin_v1),
                                        IL_ABI_MAJOR,
                                        IL_ABI_MINOR,
                                        IL_KIND_SOURCE,
                                        IL_CAP_PULL_STEP,
                                        {"timing_fixture", 14},
                                        {"Timing fixture", 14},
                                        {"1.0.0", 5},
                                        {"{}", 2},
                                        {METRICS, sizeof(METRICS) - 1},
                                        {"{}", 2},
                                        create,
                                        configure,
                                        start,
                                        step,
                                        pause_step,
                                        stop,
                                        destroy};
__attribute__((visibility("default"))) const il_plugin_v1* il_plugin_entry(
    void) {
    return &descriptor;
}
