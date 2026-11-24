// 保留 API 1 布局和旧符号，验证宿主在读取旧描述符或调用工厂前就拒绝加载。
#include <cstdint>

extern "C" {
struct Api1Descriptor {
    uint32_t api_version;
    const char* name;
    const char* version;
    uint32_t type;
    void* (*create)(const char*);
    int (*process)(void*, void*, void*);
    void (*destroy)(void*);
};
const Api1Descriptor* illuminator_plugin_describe() {
    static const Api1Descriptor descriptor{1,       "legacy_plugin", "1",    0,
                                           nullptr, nullptr,         nullptr};
    return &descriptor;
}
}
