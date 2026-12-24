// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "autotest_types.h"
#include "common/common_types.h"

namespace Autotest {

/// Streams native offscreen Vulkan BGRA frames over a bounded ring pool into ffmpeg.
class VideoRecorder {
public:
    struct Config {
        std::string output_path;
        std::string ffmpeg_path;
        std::string encoder{"auto"}; // "auto", "h264_amf", "h264_nvenc", "h264_qsv", "libx264"
        std::string mode{"realtime"}; // "realtime" (CFR wall-clock) or "native" (1:1)
        u32 width{DefaultCaptureWidth};
        u32 height{DefaultCaptureHeight};
        u32 fps{60};
        int qp{23};
        double duration_s{0.0};
        bool write_meta{true};
    };

    VideoRecorder();
    ~VideoRecorder();

    VideoRecorder(const VideoRecorder&) = delete;
    VideoRecorder& operator=(const VideoRecorder&) = delete;

    bool IsActive() const;
    static std::string DetectEncoder(const std::string& ffmpeg_path);
    bool Start(const Config& cfg, std::string& error_out);
    void PushFrame(const u8* bgra, u32 w, u32 h, u64 frame_idx, u64 ts_us);
    nlohmann::json Status() const;
    nlohmann::json Stop();

private:
    struct QueuedFrame {
        std::vector<u8> pixels;
        u64 frame_idx{0};
        u64 ts_us{0};
    };

    void WriterLoop();
    bool SpawnFfmpeg(std::string& error_out);
    bool WriteAll(const u8* data, std::size_t len);
    int CloseFfmpeg();

    Config config;
    std::string ffmpeg_log_path;
    std::size_t byte_size{0};

    std::atomic<bool> active{false};
    std::atomic<bool> accepting{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> pipe_error{false};

    std::atomic<u64> first_ts_us{0};
    std::atomic<u64> last_ts_us{0};
    std::atomic<u64> frames_received{0};
    std::atomic<u64> frames_dropped{0};
    std::atomic<u64> frames_written{0};
    std::atomic<u64> frames_duplicated{0};

    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::vector<std::vector<u8>> free_pool;
    std::deque<QueuedFrame> ready_queue;
    std::vector<u64> native_timestamps_us;
    std::thread writer_thread;
    nlohmann::json last_summary;

    void* pipe_write_handle{nullptr};
    void* ffmpeg_proc_handle{nullptr};
    void* log_file_handle{nullptr};
};

} // namespace Autotest
