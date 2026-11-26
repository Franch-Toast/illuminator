#include "src/abi/il_plugin.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const il_host_v1* host;
    int stop_fails;
    int emits_batch;
} Fixture;

static il_str str(const char* text) {
    il_str result = {text, strlen(text)};
    return result;
}

static int equals(il_str input, const char* expected) {
    return input.len == strlen(expected) &&
           memcmp(input.data, expected, input.len) == 0;
}

static il_status error(il_errc code, const char* message) {
    il_status result = {code, str(message)};
    return result;
}

static il_status create(const il_host_v1* host, il_str config, void** out) {
    if (equals(config, "\"create\""))
        return error(IL_ERR_CONFIG, "fixture create failure");
    if (equals(config, "\"null\""))
        return il_ok();
    Fixture* fixture = calloc(1, sizeof(*fixture));
    if (!fixture)
        return error(IL_ERR_INTERNAL, "fixture allocation failure");
    fixture->host = host;
    fixture->stop_fails = equals(config, "\"stop\"");
    fixture->emits_batch = equals(config, "\"sample\"");
    *out = fixture;
    return il_ok();
}

static il_status configure(void* instance, il_str config, int32_t dry_run) {
    Fixture* fixture = instance;
    if (dry_run && equals(config, "\"dry\""))
        return error(IL_ERR_CONFIG, "fixture dry-run failure");
    if (!dry_run && equals(config, "\"config\""))
        return error(IL_ERR_CONFIG, "fixture apply failure");
    if (!dry_run && equals(config, "\"start\""))
        fixture->stop_fails = -1;
    return il_ok();
}

static il_status start(void* instance) {
    Fixture* fixture = instance;
    if (fixture->stop_fails < 0)
        return error(IL_ERR_IO, "fixture start failure");
    return il_ok();
}

static il_status emit(Fixture* fixture) {
    const il_host_v1* host = fixture->host;
    void* batch = NULL;
    uint32_t series = 0;
    il_status status = host->batch_begin(host->ctx, fixture, 128, &batch);
    if (status.code != IL_OK)
        return status;
    status = host->batch_series(host->ctx, batch, str("fixture.gauge"), NULL,
                                NULL, 0, IL_TYPE_GAUGE, &series);
    if (status.code == IL_OK) {
        status = host->batch_append_gauge(host->ctx, batch, series,
                                          host->now_ns(host->ctx), -3.25);
    }
    if (status.code != IL_OK) {
        host->batch_abort(host->ctx, batch);
        return status;
    }
    return host->batch_commit(host->ctx, batch);
}

static il_status step(void* instance, uint32_t budget, uint32_t* out_flags) {
    (void)budget;
    Fixture* fixture = instance;
    const il_host_v1* host = fixture->host;
    *out_flags = IL_STEP_MORE;
    host->notify(host->ctx, fixture, IL_SEV_INFO, str("step"),
                 str("fixture entered step"));
    return fixture->emits_batch ? emit(fixture) : il_ok();
}

static il_status pause_step(void* instance) {
    (void)instance;
    return il_ok();
}

static il_status stop(void* instance, uint32_t timeout) {
    (void)timeout;
    Fixture* fixture = instance;
    if (fixture->stop_fails > 0)
        return error(IL_ERR_TIMEOUT, "fixture stop failure");
    return fixture->emits_batch ? emit(fixture) : il_ok();
}

static void destroy(void* instance) {
    free(instance);
}

#define METRIC_SCHEMA                                                        \
    "{\"metrics\":[{\"name\":\"fixture.gauge\",\"type\":\"gauge\",\"unit\":" \
    "\"count\"}]}"

static const il_plugin_v1 descriptor = {
    sizeof(il_plugin_v1),
    IL_ABI_MAJOR,
    IL_ABI_MINOR,
    IL_KIND_SOURCE,
    IL_CAP_PULL_STEP | IL_CAP_HOT_RECONFIGURE,
    {"fixture", sizeof("fixture") - 1},
    {"Fixture", sizeof("Fixture") - 1},
    {"1.0.0", 5},
    {"{}", 2},
    {METRIC_SCHEMA, sizeof(METRIC_SCHEMA) - 1},
    {"{}", 2},
    create,
    configure,
    start,
    step,
    pause_step,
    stop,
    destroy};

#if defined(IL_FIXTURE_NO_ENTRY)
__attribute__((visibility("default")))
const il_plugin_v1* fixture_other_symbol(void) {
    return &descriptor;
}
#else
__attribute__((visibility("default")))
const il_plugin_v1* il_plugin_entry(void) {
#if defined(IL_FIXTURE_NULL_ENTRY)
    (void)descriptor;
    return NULL;
#else
    return &descriptor;
#endif
}
#endif
