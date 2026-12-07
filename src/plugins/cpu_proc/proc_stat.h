#ifndef ILLUMINATOR_PLUGINS_CPU_PROC_PROC_STAT_H_
#define ILLUMINATOR_PLUGINS_CPU_PROC_PROC_STAT_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bounded storage: sparse/hotplug CPU IDs retain their actual label. */
#define PROC_MAX_CPUS 1024
#define PROC_CPU_STATES 10
#define PROC_STAT_BYTES (60 * 1024)
#define PROC_LOAD_BYTES (4 * 1024)

enum proc_field {
    PROC_CTXT = 1,
    PROC_INTR = 2,
    PROC_FORKS = 4,
    PROC_RUNNING = 8,
    PROC_BLOCKED = 16
};

typedef struct proc_cpu {
    uint64_t ticks[PROC_CPU_STATES];
    uint8_t count;
} proc_cpu;

typedef struct proc_snapshot {
    /* Slot zero = total, slot n+1 = cpu n. count=0 means absent. */
    proc_cpu cpus[PROC_MAX_CPUS + 1];
    uint64_t ctxt, intr, forks, running, blocked;
    unsigned fields;
} proc_snapshot;

int proc_parse_stat(const char* text, size_t size, proc_snapshot* out);
int proc_parse_loadavg(const char* text, size_t size, double loads[3]);
/* idle includes iowait; guest/guest_nice are already included in user/nice. */
int proc_cpu_usage(const proc_cpu* previous, const proc_cpu* current,
                   double* usage);
int proc_counter_rate(uint64_t previous, uint64_t current, uint64_t previous_ns,
                      uint64_t current_ns, double* rate);

#ifdef __cplusplus
}
#endif
#endif
