// ============================================================================
// FoldedStackSink — 输出 Brendan Gregg 折叠栈文本
// ============================================================================
//
// 每行格式（默认 root_first，FlameGraph/speedscope 可消费）：
//   comm;root_frame;...;leaf_frame  count
//
// 输入是 StackSymbolizerProcessor 处理后的 DataBatch::kProfile：
//   - StackSample::count 表示该栈在采集窗口内的出现次数；
//   - function_name 为空时输出原始地址（0x...），不丢弃栈帧；
//   - 同一折叠字符串在同一 Flush 周期内再次聚合。
//
// 配置：
//   output          输出路径（默认 /tmp/on_cpu.folded）
//   output_dir      未指定 output 时使用 output_dir/folded_stacks.folded
//   include_kernel  默认 true
//   include_user    默认 true
//   min_count       小于该计数的栈不输出（默认 1）
//   sort            true = 按计数降序输出，false = 按首次出现顺序
//   stack_order     root_first（默认）| leaf_first
//   max_file_mb     文件大小上限（默认 0 = 不限制；达到后停止写入）
//
// 生命周期：Start 打开并截断文件；Write 只累加内存聚合表；Flush 写盘并清空；
// Stop 先 Flush 再关闭。Stop 后不再接受写入。
// ============================================================================

#pragma once

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/common/data_batch.h"
#include "core/common/logging.h"
#include "core/common/status.h"
#include "core/engine/output.h"

namespace illuminator {

class FoldedStackSink : public Output {
   public:
    const char* Name() const override { return "folded_stack"; }
    const char* Version() const override { return "1.0.0"; }

    std::vector<DataBatch::Type> InputTypes() const override {
        return {DataBatch::Type::kProfile};
    }

    Status Init(const ConfigValue& config) override {
        return ApplyConfig(config, /*initial=*/true);
    }

    Status Start() override {
        if (output_.empty()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "folded_stack: output path is empty");
        }
        file_.open(output_, std::ios::out | std::ios::trunc);
        if (!file_.is_open()) {
            return Status::Error(StatusCode::kUnavailable,
                                 "folded_stack: cannot open " + output_);
        }
        open_ = true;
        bytes_written_ = 0;
        limit_warned_ = false;
        return Status::Ok();
    }

    Status Stop() override {
        Status status = Flush();
        if (file_.is_open())
            file_.close();
        open_ = false;
        return status;
    }

    Status Write(ConstDataBatchPtr batch) override {
        if (!batch)
            return Status::Ok();
        for (const auto& sample : batch->stack_samples()) {
            std::string line = BuildStack(sample);
            if (line.empty())
                continue;
            const uint64_t count = sample.count == 0 ? 1 : sample.count;
            auto it = folded_.find(line);
            if (it == folded_.end()) {
                order_.push_back(line);
                folded_.emplace(std::move(line), count);
            } else {
                it->second += count;
            }
        }
        return Status::Ok();
    }

    Status Flush() override {
        if (!open_)
            return Status::Ok();
        if (sort_) {
            std::stable_sort(
                order_.begin(), order_.end(),
                [this](const std::string& a, const std::string& b) {
                    return folded_.at(a) > folded_.at(b);
                });
        }
        for (const auto& stack : order_) {
            const uint64_t count = folded_.at(stack);
            if (count < min_count_)
                continue;
            if (max_bytes_ > 0 && bytes_written_ >= max_bytes_) {
                if (!limit_warned_) {
                    IL_WARN(
                        "folded_stack: {} reached max_file_mb={}; "
                        "further lines are dropped",
                        output_, max_bytes_ / (1024 * 1024));
                    limit_warned_ = true;
                }
                break;
            }
            std::string line = stack + " " + std::to_string(count) + "\n";
            file_ << line;
            bytes_written_ += line.size();
        }
        file_.flush();
        folded_.clear();
        order_.clear();
        return file_.good()
                   ? Status::Ok()
                   : Status::Error(StatusCode::kInternal,
                                   "folded_stack: write failed for " + output_);
    }

   private:
    Status ApplyConfig(const ConfigValue& config, bool initial) {
        for (const auto& entry : config.Raw()) {
            const std::string base =
                entry.first.substr(0, entry.first.find('.'));
            if (base != "output" && base != "output_dir" &&
                base != "include_kernel" && base != "include_user" &&
                base != "min_count" && base != "sort" &&
                base != "stack_order" && base != "max_file_mb" &&
                !entry.first.empty()) {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "folded_stack: unknown config key '" + entry.first + "'");
            }
        }

        std::string output = config["output"].AsString();
        if (output.empty()) {
            std::string dir = config["output_dir"].AsString("/tmp");
            output = dir + "/folded_stacks.folded";
        }
        if (!initial && open_ && output != output_) {
            return Status::Error(
                StatusCode::kRequiresRestart,
                "folded_stack: changing output while running requires restart");
        }
        output_ = output;

        include_kernel_ = config["include_kernel"].AsBool(true);
        include_user_ = config["include_user"].AsBool(true);
        sort_ = config["sort"].AsBool(true);
        min_count_ = static_cast<uint64_t>(config["min_count"].AsInt(1));
        if (config["min_count"].AsInt(1) < 0) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "folded_stack: min_count must be >= 0");
        }
        max_bytes_ = static_cast<uint64_t>(config["max_file_mb"].AsInt(0)) *
                     1024ULL * 1024ULL;
        stack_order_ = config["stack_order"].AsString("root_first");
        if (stack_order_ != "root_first" && stack_order_ != "leaf_first") {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "folded_stack: stack_order must be root_first or leaf_first");
        }
        return Status::Ok();
    }

    std::string BuildStack(const StackSample& sample) const {
        std::vector<std::string> frames;
        if (include_kernel_)
            AppendFrames(sample.kernel_stack, &frames);
        if (include_user_)
            AppendFrames(sample.user_stack, &frames);
        if (frames.empty())
            return {};
        if (stack_order_ == "leaf_first") {
            std::reverse(frames.begin(), frames.end());
        }

        std::string line =
            sample.comm.empty() ? "unknown" : std::string(sample.comm);
        for (const auto& frame : frames) {
            line.push_back(';');
            line += frame;
        }
        return line;
    }

    static void AppendFrames(const std::vector<StackFrame>& frames,
                             std::vector<std::string>* out) {
        for (const auto& frame : frames) {
            if (!frame.function_name.empty()) {
                out->push_back(std::string(frame.function_name));
            } else if (frame.address != 0) {
                char buffer[32];
                std::snprintf(buffer, sizeof(buffer), "0x%" PRIx64,
                              frame.address);
                out->emplace_back(buffer);
            }
        }
    }

    std::string output_;
    bool include_kernel_ = true;
    bool include_user_ = true;
    bool sort_ = true;
    uint64_t min_count_ = 1;
    uint64_t max_bytes_ = 0;
    std::string stack_order_ = "root_first";

    std::ofstream file_;
    bool open_ = false;
    uint64_t bytes_written_ = 0;
    bool limit_warned_ = false;

    std::unordered_map<std::string, uint64_t> folded_;
    std::vector<std::string> order_;
};

}  // namespace illuminator
