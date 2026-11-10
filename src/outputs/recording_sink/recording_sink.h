// =============================================================================
// RecordingSink — 按需录制落盘 Sink
// =============================================================================
// 独立的 Pipeline 输出组件，由调用方显式开始录制，Stop() 关闭文件。
// .ilr v1 保留 feature / feature_name 命名以兼容已有文件和配置；
// 它们仅表示流名称，不依赖已移除的应用编排框架。
// 首行为元数据，后续每行一个 DataBatch（NDJSON），支持文件大小上限。
// =============================================================================

#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "core/common/logging.h"
#include "outputs/recording_interface.h"
#include "core/engine/output.h"
#include "core/common/json_serializer.h"

namespace illuminator {

struct RecordingSinkSession {
    std::string file_path;
    std::string feature_name;
    std::chrono::system_clock::time_point started_at;
    uint64_t bytes_written = 0;
    uint64_t batches_written = 0;
    uint64_t max_bytes = 0;
    bool active = false;
};

class RecordingSink : public Output, public RecordableInterface {
   public:
    const char* Name() const override { return "recording"; }
    const char* Version() const override { return "0.1.0"; }

    std::unordered_map<std::string, std::string> ResourceInfo() const override {
        auto session = GetSession();
        return {{"recording", session.file_path},
                {"recorded_batches", std::to_string(session.batches_written)}};
    }
    // 录制配置只在启动前设置，完整验证后提交，避免拼错字段被静默忽略。
    Status Init(const ConfigValue& config) override {
        for (const auto& item : config.Raw()) {
            if (item.first != "feature_name" && item.first != "output_dir" &&
                item.first != "max_file_mb" && item.first != "auto_start")
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "recording: unknown config key " + item.first);
        }
        const auto max_mb = config["max_file_mb"].AsInt(100);
        if (max_mb <= 0 || max_mb > int64_t(UINT64_MAX / (1024ULL * 1024ULL)))
            return Status::Error(
                StatusCode::kInvalidArgument,
                "recording: max_file_mb must be positive and bounded");
        feature_name_ = config["feature_name"].AsString("default");
        output_dir_ =
            config["output_dir"].AsString("/tmp/illuminator_recordings");
        max_file_bytes_ =
            static_cast<uint64_t>(config["max_file_mb"].AsInt(100)) * 1024ULL *
            1024ULL;
        // 配置驱动运行时没有宿主显式调用 StartRecording；auto_start 让
        // Pipeline 的 Start 直接开始录制。
        auto_start_ = config["auto_start"].AsBool(false);
        return Status::Ok();
    }

    Status Start() override {
        return auto_start_ ? StartRecordingWithStatus() : Status::Ok();
    }

    Status Write(ConstDataBatchPtr batch) override {
        if (!batch)
            return Status::Ok();
        std::lock_guard<std::mutex> lk(mu_);
        if (!recording_)
            return Status::Ok();

        nlohmann::json j;
        j["ts"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
        j["data"] = nlohmann::json::parse(BatchToJson(*batch, feature_name_));

        std::string line = j.dump() + "\n";
        if (session_.bytes_written + line.size() > max_file_bytes_) {
            IL_WARN(
                "RecordingSink: max file size reached ({}MB), stopping "
                "recording",
                max_file_bytes_ / (1024 * 1024));
            StopRecordingLocked();
            return Status::Ok();
        }

        if (file_) {
            file_->write(line.data(), line.size());
            file_->flush();
            if (!*file_) {
                StopRecordingLocked();
                return Status::Error(StatusCode::kInternal,
                                     "Recording write failed");
            }
            session_.bytes_written += line.size();
            session_.batches_written++;
        }
        return Status::Ok();
    }

    Status Flush() override {
        std::lock_guard<std::mutex> lk(mu_);
        if (file_) {
            file_->flush();
            if (!*file_)
                return Status::Error(StatusCode::kInternal,
                                     "recording flush failed");
        }
        return Status::Ok();
    }

    Status Stop() override {
        std::lock_guard<std::mutex> lk(mu_);
        if (recording_)
            StopRecordingLocked();
        return Status::Ok();
    }

    // 开始录制
    Status StartRecordingWithStatus() {
        std::lock_guard<std::mutex> lk(mu_);
        if (recording_) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "Already recording");
        }

        auto now = std::chrono::system_clock::now();
        auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch())
                            .count();

        // 同一毫秒内重启或并行创建多个录制也不能相互覆盖。
        static std::atomic<uint64_t> next_file{1};
        std::string filename = feature_name_ + "_" + std::to_string(epoch_ms) +
                               "_" + std::to_string(next_file++) + ".ilr";
        std::string path = output_dir_ + "/" + filename;

        // 确保输出目录存在
        std::error_code error;
        std::filesystem::create_directories(output_dir_, error);
        if (error) {
            return Status::Error(
                StatusCode::kInternal,
                "Cannot create recording directory: " + error.message());
        }

        file_ = std::make_unique<std::ofstream>(path, std::ios::binary);
        if (!file_->is_open()) {
            file_.reset();
            return Status::Error(StatusCode::kInternal,
                                 "Cannot open recording file: " + path);
        }

        session_ = {};
        session_.file_path = path;
        session_.feature_name = feature_name_;
        session_.started_at = now;
        session_.max_bytes = max_file_bytes_;
        session_.active = true;

        // 写入文件头
        nlohmann::json header;
        header["format"] = "ilr";
        header["version"] = 1;
        header["feature"] = feature_name_;
        header["started_at"] = epoch_ms;
        header["max_bytes"] = max_file_bytes_;

        std::string header_line = header.dump() + "\n";
        file_->write(header_line.data(), header_line.size());
        if (!*file_) {
            file_.reset();
            session_.active = false;
            return Status::Error(StatusCode::kInternal,
                                 "recording header write failed");
        }
        session_.bytes_written += header_line.size();

        recording_ = true;
        IL_INFO("RecordingSink: started recording to {}", path);
        return Status::Ok();
    }

    void StartRecording() override {
        auto status = StartRecordingWithStatus();
        if (!status.ok()) {
            IL_WARN("RecordingSink: StartRecording failed: {}",
                    status.message());
        }
    }

    // 停止录制
    Status StopRecordingWithStatus() {
        std::lock_guard<std::mutex> lk(mu_);
        if (!recording_) {
            return Status::Error(StatusCode::kInvalidArgument, "Not recording");
        }
        StopRecordingLocked();
        return Status::Ok();
    }

    void StopRecording() override {
        auto status = StopRecordingWithStatus();
        if (!status.ok()) {
            IL_WARN("RecordingSink: StopRecording failed: {}",
                    status.message());
        }
    }

    bool IsRecording() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return recording_;
    }

    RecordingSession GetSession() const override {
        std::lock_guard<std::mutex> lk(mu_);
        RecordingSession session;
        session.file_path = session_.file_path;
        session.feature_name = session_.feature_name;
        session.bytes_written = session_.bytes_written;
        session.batches_written = session_.batches_written;
        return session;
    }

    RecordingSinkSession GetFullSession() const {
        std::lock_guard<std::mutex> lk(mu_);
        return session_;
    }

    void SetFeatureName(const std::string& name) { feature_name_ = name; }
    void SetOutputDir(const std::string& dir) { output_dir_ = dir; }

   private:
    void StopRecordingLocked() {
        if (file_) {
            file_->flush();
            file_.reset();
        }
        recording_ = false;
        session_.active = false;
        IL_INFO("RecordingSink: stopped recording {} ({} batches, {} bytes)",
                session_.file_path, session_.batches_written,
                session_.bytes_written);
    }

    mutable std::mutex mu_;
    std::string feature_name_ = "default";
    std::string output_dir_ = "/tmp/illuminator_recordings";
    uint64_t max_file_bytes_ = 100ULL * 1024 * 1024;

    bool recording_ = false;
    bool auto_start_ = false;
    RecordingSinkSession session_;
    std::unique_ptr<std::ofstream> file_;
};

}  // namespace illuminator
