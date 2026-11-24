// Pipeline 级动态扩展 SDK：一个工厂创建一条完整业务工作流，而非一个处理节点。
// 这是带版本号的 C++ SDK，需要兼容的编译器、标准库和头文件。
// create 返回已转换为 Pipeline* 的 new 对象；宿主先 Stop 排空，再调用 destroy。
// 注册工厂与对象都持有库句柄，具体子类析构完成前不会 dlclose。
#pragma once
#include "core/engine/pipeline.h"
extern "C" {
#define IL_PIPELINE_API_VERSION 4
struct IlPipelineDescriptor {
    uint32_t api_version;
    const char* name;
    const char* version;
    void* (*create)();
    void (*destroy)(void*);
};
using IlPipelineDescribeFn = const IlPipelineDescriptor* (*)();
#define IL_PIPELINE_EXPORT_NAME "illuminator_pipeline_describe"
}
