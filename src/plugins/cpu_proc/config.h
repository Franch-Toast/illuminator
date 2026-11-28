#ifndef ILLUMINATOR_PLUGINS_CPU_PROC_CONFIG_H_
#define ILLUMINATOR_PLUGINS_CPU_PROC_CONFIG_H_

#include "src/abi/il_plugin.h"

typedef struct cpu_config {
    uint32_t interval_ms;
    int per_cpu;
    int raw_per_cpu;
    char proc_root[4096];
} cpu_config;

/* Complete config with schema defaults; never mutates the active instance. */
int cpu_config_parse(il_str json, cpu_config* out);
#endif
