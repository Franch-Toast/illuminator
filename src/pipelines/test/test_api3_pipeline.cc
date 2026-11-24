// 模拟导出新符号但使用旧版本的库，宿主必须在创建对象前拒绝。
#include <cstdint>
#include <cstdlib>
extern "C" {
struct LegacyDescriptor {
    uint32_t api_version;
    const char* name;
    const char* version;
    void* (*create)();
    void (*destroy)(void*);
};
void* MustNotCreate() {
    std::abort();
}
void MustNotDestroy(void*) {
    std::abort();
}
const LegacyDescriptor* illuminator_pipeline_describe() {
    static const LegacyDescriptor descriptor{3, "old_pipeline", "3",
                                             MustNotCreate, MustNotDestroy};
    return &descriptor;
}
}
