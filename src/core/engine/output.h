// 异步输出的窄接口。输出只有写入/刷新及资源生命周期，不参与主流程编排。
// 每个输出连接在 SinkPool 上串行运行，Write 接收不可变批次。
#pragma once
#include <unordered_map>
#include <vector>
#include "core/common/config.h"
#include "core/common/data_batch.h"
namespace illuminator {
class Output {
   public:
    virtual ~Output() = default;
    virtual const char* Name() const = 0;
    virtual const char* Version() const = 0;
    virtual std::vector<DataBatch::Type> InputTypes() const { return {}; }
    // Init 只解析配置；Start 才打开文件/连接，失败时 Stop 必须可清理部分资源。
    virtual Status Init(const ConfigValue&) { return Status::Ok(); }
    virtual Status Start() { return Status::Ok(); }
    virtual Status Pause() { return Status::Ok(); }
    virtual Status Resume() { return Status::Ok(); }
    virtual Status Stop() { return Status::Ok(); }
    virtual Status CheckSupport() const { return Status::Ok(); }
    // 写入严格由本连接的 SinkPool 串行调用；不得把 const 批次转回可变别名。
    virtual Status Write(ConstDataBatchPtr) = 0;
    // Flush 排在此前发布的数据之后；返回成功不强制承诺 fsync/远端持久化。
    virtual Status Flush() { return Status::Ok(); }
    // ResourceInfo 只在静默点采集，管理快照读取缓存，不阻塞数据执行。
    virtual std::unordered_map<std::string, std::string> ResourceInfo() const {
        return {};
    }
};
}  // namespace illuminator
