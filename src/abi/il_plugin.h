/* illuminator 插件 ABI v1 — 纯 C99，可被 C / C++ / Rust 实现。
 * 边界规则：不出现 C++ 类型、异常、STL 容器、虚函数、RTTI；
 *           不要求字符串 NUL
 * 结尾；所有权成对（create/destroy、begin/commit|abort）。 */
#ifndef ILLUMINATOR_ABI_IL_PLUGIN_H_
#define ILLUMINATOR_ABI_IL_PLUGIN_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IL_ABI_MAJOR 1u
#define IL_ABI_MINOR 0u

/* ---------- 基础类型 ---------- */

typedef int32_t il_errc;

enum {
    IL_OK = 0,
    IL_ERR_INVALID_ARG = 1,
    IL_ERR_UNSUPPORTED = 2, /* 平台/内核能力不支持 */
    IL_ERR_CONFIG = 3,      /* 配置 schema 或语义校验失败 */
    IL_ERR_STATE = 4,       /* 当前生命周期状态不允许该调用 */
    IL_ERR_IO = 5,
    IL_ERR_PERMISSION = 6,   /* 如 eBPF 需要 root 而当前无权限 */
    IL_ERR_BACKPRESSURE = 7, /* arena 或通道满，插件应降频/丢最旧 */
    IL_ERR_TIMEOUT = 8,
    IL_ERR_QUOTA = 9, /* 超出 max_series_per_instance 等配额 */
    IL_ERR_INTERNAL = 10,
    IL_ERR__MAX = 11
};

typedef struct il_str {
    const char* data;
    size_t len;
} il_str;

typedef struct il_status {
    il_errc code; /* IL_OK == 0 表示成功 */
    il_str message; /* 失败时的 UTF-8 说明；生命周期：本次调用内有效 */
} il_status;

static inline il_status il_ok(void) {
    il_status s;
    s.code = IL_OK;
    s.message.data = 0;
    s.message.len = 0;
    return s;
}

/* ---------- 能力位（host 与插件双向声明） ---------- */

enum il_capability {
    IL_CAP_PULL_STEP = 1u << 0, /* host 通过 step() 驱动采样 */
    IL_CAP_PUSH_EMIT =
        1u << 1, /* 插件在自有线程内 emit，经 host.wakeup 通知（一期不启用） */
    IL_CAP_HISTOGRAM = 1u << 2, /* 会输出 histogram */
    IL_CAP_EVENT = 1u << 3,     /* 会输出 event */
    IL_CAP_PROFILE = 1u << 4, /* 会输出栈采样（v1.0 无写入 API，位保留） */
    IL_CAP_NEEDS_ROOT = 1u << 5, /* 加载/启动时校验权限，前端展示提示 */
    IL_CAP_BLOCKING_STEP = 1u << 6, /* step() 可能阻塞，路由到 blocking 子池 */
    IL_CAP_HOT_RECONFIGURE = 1u << 7, /* 支持运行中 configure(dry_run=0) */
    IL_CAP__MAX = 1u << 8
};

/* step() 通过 *out_flags 返回的标志 */
enum il_step_flag {
    IL_STEP_MORE = 1u << 0, /* 预留：本步未完成，希望续跑。一期调度器忽略此位 */
    IL_STEP__MAX = 1u << 1
};

enum il_kind {
    IL_KIND_SOURCE = 1,    /* 产出指标：cpu_proc / cpu_ebpf */
    IL_KIND_PROCESSOR = 2, /* 加工已有 series */
    IL_KIND_SINK = 3,      /* 落盘/转发（一期不做） */
    IL_KIND__MAX = 4
};

enum il_value_type {
    IL_TYPE_COUNTER = 1,   /* u64 单调累计 */
    IL_TYPE_GAUGE = 2,     /* f64 瞬时值 */
    IL_TYPE_HISTOGRAM = 3, /* u64[n] 桶计数 */
    IL_TYPE_EVENT = 4,     /* 离散点 */
    IL_TYPE_PROFILE = 5,   /* 栈采样（v1.0 预留） */
    IL_TYPE__MAX = 6
};

/* ---------- host 服务表 ---------- */

typedef struct il_host_v1 {
    uint32_t struct_size; /* = sizeof(il_host_v1) */
    uint32_t abi_minor;   /* host 支持的最高 minor */
    void* ctx;            /* 宿主上下文，插件不解释 */

    /* 日志：level 见 il_log_level；线程安全；同步写，不得在热路径高频调用 */
    void (*log)(void* ctx, int32_t level, il_str msg);

    /* 批次写入：数据写在宿主 arena，提交后所有权移交宿主。
     * batch_begin(instance, max_bytes, &batch)  —— 取得一个可在本步写入的批次
     * batch_series(...)                        —— 声明/查找
     * series，返回实例内稳定的 series_id batch_append_counter/… —— 追加样本
     * batch_commit(batch)                      —— 提交；此后 batch 指针不可再用
     * batch_abort(batch)                       —— 放弃本批次，宿主回收内存
     * 以上均为实例亲和：只能在该实例的 step() 调用栈内使用。 */
    il_status (*batch_begin)(void* ctx, void* instance, uint32_t max_bytes,
                             void** out_batch);
    il_status (*batch_series)(void* ctx, void* batch, il_str metric,
                              const il_str* keys, const il_str* vals,
                              uint32_t n_keys, uint8_t value_type,
                              uint32_t* out_series_id);
    il_status (*batch_append_counter)(void* ctx, void* batch,
                                      uint32_t series_id, uint64_t ts_ns,
                                      uint64_t value);
    il_status (*batch_append_gauge)(void* ctx, void* batch, uint32_t series_id,
                                    uint64_t ts_ns, double value);
    il_status (*batch_append_hist)(void* ctx, void* batch, uint32_t series_id,
                                   uint64_t ts_ns, const uint64_t* counts,
                                   uint32_t n_buckets);
    il_status (*batch_append_event)(void* ctx, void* batch, uint64_t ts_ns,
                                    il_str name, const il_str* keys,
                                    const il_str* vals, uint32_t n_keys,
                                    double value, int32_t has_value);
    il_status (*batch_commit)(void* ctx, void* batch);
    void (*batch_abort)(void* ctx, void* batch);

    /* 单调时钟（ns），等价 CLOCK_MONOTONIC；供插件打时间戳，不要自己调
     * clock_gettime */
    uint64_t (*now_ns)(void* ctx);

    /* push
     * 模式通知（IL_CAP_PUSH_EMIT）：插件线程调用，宿主把该实例投递到调度器。
     * 一期插件禁止调用；未经声明使用属未定义行为。 */
    void (*wakeup)(void* ctx, void* instance);

    /* 卸载兜底：撤销本实例登记的所有回调（timer/fd/post），返回后保证不再回调。
     * 幂等；可在任意线程调用；卸载路径上由宿主先调用。 */
    void (*cancel_all)(void* ctx, void* instance);

    /* 上报诊断事件（不进数据面）：severity 见 il_severity。
     * 例：eBPF 无权限时 notify(..., IL_SEV_WARN, "permission_denied", "...") */
    void (*notify)(void* ctx, void* instance, int32_t severity, il_str code,
                   il_str message);
} il_host_v1;

enum il_log_level {
    IL_LOG_TRACE = 0,
    IL_LOG_DEBUG = 1,
    IL_LOG_INFO = 2,
    IL_LOG_WARN = 3,
    IL_LOG_ERROR = 4,
    IL_LOG_CRITICAL = 5
};
enum il_severity { IL_SEV_INFO = 0, IL_SEV_WARN = 1, IL_SEV_ERROR = 2 };

/* ---------- 插件描述符 ---------- */

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-009-c99-plugin-abi.md
typedef struct il_plugin_v1 {
    /* --- 描述字段（create 之前由宿主读取） --- */
    uint32_t struct_size; /* = sizeof(il_plugin_v1) */
    uint32_t abi_major;
    uint32_t abi_minor;
    uint32_t kind;         /* il_kind */
    uint64_t capabilities; /* il_capability 位或 */
    il_str id; /* 稳定标识，例 "cpu_proc"；用于 (id, abi_major, version) 索引 */
    il_str display_name;       /* 展示名 */
    il_str version;            /* semver，例 "1.0.0"，与 ABI 版本独立 */
    il_str config_schema_json; /* JSON Schema 2020-12，描述实例配置 */
    /* 输出指标声明：名称/类型/单位/标签名/直方图桶边界 */
    il_str metric_schema_json;
    il_str ui_schema_json; /* 前端面板描述，见 05-frontend.md */

    /* --- 生命周期函数（全部为必需，不可为空） --- */
    il_status (*create)(const il_host_v1* host, il_str config_json,
                        void** out_inst);
    il_status (*configure)(void* inst, il_str config_json, int32_t dry_run);
    il_status (*start)(void* inst);
    il_status (*step)(void* inst, uint32_t budget_us, uint32_t* out_flags);
    il_status (*pause)(void* inst);
    il_status (*stop)(void* inst, uint32_t timeout_ms);
    void (*destroy)(void* inst);
} il_plugin_v1;

/* ---------- 唯一导出符号 ---------- */

/* 返回指向库内静态常量的描述符；不得分配、不得抛异常、可被多次调用。
 * 同一 .so 内必须且只能导出这一个 illuminator 相关符号。 */
const il_plugin_v1* il_plugin_entry(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ILLUMINATOR_ABI_IL_PLUGIN_H_ */
