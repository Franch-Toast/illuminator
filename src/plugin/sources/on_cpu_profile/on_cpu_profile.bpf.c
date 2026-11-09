// ============================================================================
// on_cpu_profile.bpf.c — 指定进程的 on-CPU 采样（perf_event 程序）
// ============================================================================
//
// 挂载方式：用户态对每个目标 PID 调用 perf_event_open(pid, cpu=-1, inherit=1)，
// 再用 PERF_EVENT_IOC_SET_BPF 绑定本程序。因此：
//   - 不做全系统采样；
//   - inherit=1 让目标进程新创建的线程也被采样；
//   - 采样频率由用户态 perf_event_attr.sample_freq 控制。
//
// 数据路径：
//   perf 采样 → gate/过滤 → bpf_get_stackid(内核栈/用户栈) → stack_counts
// 用户态按累计计数差分，不在内核输出事件，避免 ring buffer 丢样本。
//
// 过滤：
//   target_pids  ：PID（tgid）白名单；
//   target_names ：comm 白名单（与 PID 取并集）。
//   两者都为空时程序不做过滤（用户态会拒绝这种配置）。
// ============================================================================

#include "common.bpf.h"

// 采样开关：0 = 暂停，1 = 采样。用户态 Pause/Resume 时更新。
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, __u32);
} collection_gate SEC(".maps");

// 位 0：采集用户栈；位 1：采集内核栈。
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, __u32);
} cfg_flags SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 4096);
    __type(key, __u32);
    __type(value, __u8);
} target_pids SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 1024);
    __type(key, char[TASK_COMM_LEN]);
    __type(value, __u8);
} target_names SEC(".maps");

// 栈地址表：由 bpf_get_stackid 写入，用户态按 id 查询地址数组。
struct {
    __uint(type, BPF_MAP_TYPE_STACK_TRACE);
    __uint(max_entries, 16384);
    __uint(key_size, sizeof(__u32));
    __uint(value_size, MAX_STACK_DEPTH * sizeof(__u64));
} stacks SEC(".maps");

// 聚合计数：同一 (pid, tid, 内核栈 id, 用户栈 id, comm) 累加。
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 16384);
    __type(key, struct il_stack_key);
    __type(value, __u64);
} stack_counts SEC(".maps");

// 自观察：0=采样总数 1=过滤丢弃 2=栈采集失败
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 4);
    __type(key, __u32);
    __type(value, __u64);
} meta_stats SEC(".maps");

static __always_inline void inc_stat(__u32 index) {
    __u64* value = bpf_map_lookup_elem(&meta_stats, &index);
    if (value) __atomic_add_fetch(value, 1, __ATOMIC_RELAXED);
}

static __always_inline int pid_allowed(__u32 pid) {
    __u8* hit = bpf_map_lookup_elem(&target_pids, &pid);
    return hit != 0;
}

static __always_inline int comm_allowed(const char comm[TASK_COMM_LEN]) {
    char key[TASK_COMM_LEN] = {};
#pragma unroll
    for (int i = 0; i < TASK_COMM_LEN; ++i) key[i] = comm[i];
    __u8* hit = bpf_map_lookup_elem(&target_names, key);
    return hit != 0;
}

SEC("perf_event")
int on_cpu(struct bpf_perf_event_data* ctx) {
    __u32 gate_key = 0;
    __u32* gate = bpf_map_lookup_elem(&collection_gate, &gate_key);
    if (!gate || !*gate) return 0;

    __u64 pid_tgid = bpf_get_current_pid_tgid();
    __u32 pid = pid_tgid >> 32;
    __u32 tid = (__u32)pid_tgid;

    char comm[TASK_COMM_LEN] = {};
    bpf_get_current_comm(comm, sizeof(comm));

    // 两个 map 都为空时 lookup 必然失败，因此等价于“全部进程”；
    // 用户态要求至少配置一个目标，实际运行中始终有过滤。
    if (!pid_allowed(pid) && !comm_allowed(comm)) {
        inc_stat(1);
        return 0;
    }

    __u32* flags = bpf_map_lookup_elem(&cfg_flags, &gate_key);
    __u32 cfg = flags ? *flags : 0;

    struct il_stack_key key = {};
    key.pid = pid;
    key.tid = tid;
    key.kernel_stack_id = -1;
    key.user_stack_id = -1;
    __builtin_memcpy(key.comm, comm, TASK_COMM_LEN);

    if (cfg & 2) {
        key.kernel_stack_id = bpf_get_stackid(
            ctx, &stacks, BPF_F_FAST_STACK_CMP | BPF_F_REUSE_STACKID);
    }
    if (cfg & 1) {
        key.user_stack_id = bpf_get_stackid(
            ctx, &stacks,
            BPF_F_FAST_STACK_CMP | BPF_F_REUSE_STACKID | BPF_F_USER_STACK);
    }
    if (key.kernel_stack_id < 0 && key.user_stack_id < 0) {
        inc_stat(2);
        return 0;
    }

    __u64 zero = 0;
    __u64* count = bpf_map_lookup_elem(&stack_counts, &key);
    if (count) {
        __atomic_add_fetch(count, 1, __ATOMIC_RELAXED);
    } else {
        bpf_map_update_elem(&stack_counts, &key, &zero, BPF_NOEXIST);
        count = bpf_map_lookup_elem(&stack_counts, &key);
        if (count) __atomic_add_fetch(count, 1, __ATOMIC_RELAXED);
    }
    inc_stat(0);
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
