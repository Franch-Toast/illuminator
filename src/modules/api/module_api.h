// 模块级动态扩展 SDK：一个工厂创建一条完整业务工作流，而非一个处理节点。
// 这是带版本号的 C++ SDK，需要兼容的编译器、标准库和头文件。
// 宿主在最后一个工作流/工厂销毁后才 dlclose，回调捕获的资源不会提前失效。
#pragma once
#include "core/engine/workflow.h"
extern "C" {
#define IL_MODULE_API_VERSION 3
struct IlModuleDescriptor {
    uint32_t api_version;
    const char* name;
    const char* version;
    void* (*create)();
    void (*destroy)(void*);
};
using IlModuleDescribeFn = const IlModuleDescriptor* (*)();
#define IL_MODULE_EXPORT_NAME "illuminator_module_describe"
}
