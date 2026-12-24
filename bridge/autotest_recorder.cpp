// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "autotest_recorder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <fmt/format.h>

#include "common/string_util.h"

namespace Autotest {

VideoRecorder::VideoRecorder() = default;

VideoRecorder::~VideoRecorder() {
    Stop();
}

bool VideoRecorder::IsActive() const {
    return active.load(std::memory_order_acquire);
}

std::string VideoRecorder::DetectEncoder(const std::string& ffmpeg_path) {
    static std::mutex cache_mutex;
    static std::unordered_map<std::string, std::string> cache;
    {
        std::scoped_lock lk{cache_mutex};
        if (const auto it = cache.find(ffmpeg_path); it != cache.end()) {
            return it->second;
        }
    }

    std::string chosen = "libx264";
#ifdef _WIN32
    static constexpr std::array<const char*, 4> kCandidates = {
        "h264_amf",
        "h264_nvenc",
        "h264_qsv",
        "libx264",
    };

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE h_nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    for (const char* enc : kCandidates) {
        const std::string cmd_utf8 = fmt::format(
            "\"{}\" -v error -f lavfi -i color=c=black:s=256x256:d=0.04 "
            "-frames:v 1 -c:v {} -f null -",
            ffmpeg_path, enc);
        std::wstring cmd_w = Common::UTF8ToUTF16W(cmd_utf8);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nullptr;
        si.hStdOutput = h_nul != INVALID_HANDLE_VALUE ? h_nul : nullptr;
        si.hStdError = h_nul != INVALID_HANDLE_VALUE ? h_nul : nullptr;

        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd_w.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) {
            continue;
        }
        CloseHandle(pi.hThread);
        const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 5000);
        DWORD exit_code = 1;
        if (wait_rc == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
        } else {
            GetExitCodeProcess(pi.hProcess, &exit_code);
        }
        CloseHandle(pi.hProcess);

        if (exit_code == 0) {
            chosen = enc;
            break;
        }
    }

    if (h_nul != INVALID_HANDLE_VALUE) {
        CloseHandle(h_nul);
    }
#endif

    {
        std::scoped_lock lk{cache_mutex};
        cache[ffmpeg_path] = chosen;
    }
    return chosen;
}

bool VideoRecorder::Start(const Config& cfg, std::string& error_out) {
    if (active.load(std::memory_order_acquire)) {
        error_out = "Recording already in progress";
        return false;
    }
    if (cfg.output_path.empty()) {
        error_out = "Missing 'output' path";
        return false;
    }

    config = cfg;
    if (config.ffmpeg_path.empty()) {
        if (const char* env_ff = std::getenv("EDEN_FFMPEG_EXE"); env_ff && *env_ff) {
            config.ffmpeg_path = env_ff;
        } else {
            config.ffmpeg_path = "ffmpeg";
        }
    }
    if (config.encoder.empty() || config.encoder == "auto") {
        config.encoder = DetectEncoder(config.ffmpeg_path);
    }

    std::error_code ec;
    const std::filesystem::path out_p = Common::UTF8ToUTF16W(config.output_path);
    if (out_p.has_parent_path()) {
        std::filesystem::create_directories(out_p.parent_path(), ec);
    }

    ffmpeg_log_path = config.output_path + ".ffmpeg.log";
    byte_size = static_cast<std::size_t>(config.width) * config.height * 4;

    if (!SpawnFfmpeg(error_out)) {
        return false;
    }

    // Pre-allocate bounded frame pool (16 slots) so Vulkan thread never allocates or blocks
    constexpr std::size_t PoolSize = 16;
    {
        std::scoped_lock lk{queue_mutex};
        free_pool.clear();
        ready_queue.clear();
        free_pool.reserve(PoolSize);
        for (std::size_t i = 0; i < PoolSize; ++i) {
            free_pool.emplace_back(byte_size);
        }
    }

    native_timestamps_us.clear();
    native_timestamps_us.reserve(4096);
    frames_received.store(0);
    frames_dropped.store(0);
    frames_written.store(0);
    frames_duplicated.store(0);
    first_ts_us.store(0);
    last_ts_us.store(0);
    pipe_error.store(false);
    stop_requested.store(false);
    accepting.store(true, std::memory_order_release);
    active.store(true, std::memory_order_release);

    writer_thread = std::thread([this] { WriterLoop(); });
    return true;
}

void VideoRecorder::PushFrame(const u8* bgra, u32 w, u32 h, u64 frame_idx, u64 ts_us) {
    if (!accepting.load(std::memory_order_acquire) || w != config.width || h != config.height) {
        return;
    }

    std::vector<u8> slot;
    {
        std::scoped_lock lk{queue_mutex};
        if (free_pool.empty()) {
            frames_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        slot = std::move(free_pool.back());
        free_pool.pop_back();
    }

    std::memcpy(slot.data(), bgra, byte_size);
    frames_received.fetch_add(1, std::memory_order_relaxed);

    {
        std::scoped_lock lk{queue_mutex};
        ready_queue.push_back(QueuedFrame{std::move(slot), frame_idx, ts_us});
    }
    queue_cv.notify_one();
}

nlohmann::json VideoRecorder::Status() const {
    const u64 f_first = first_ts_us.load(std::memory_order_relaxed);
    const u64 f_last = last_ts_us.load(std::memory_order_relaxed);
    const double elapsed_s =
        (f_first > 0 && f_last >= f_first) ? static_cast<double>(f_last - f_first) / 1e6 : 0.0;
    return json{
        {"recording", active.load(std::memory_order_acquire)},
        {"accepting", accepting.load(std::memory_order_acquire)},
        {"output", config.output_path},
        {"width", config.width},
        {"height", config.height},
        {"fps", config.fps},
        {"qp", config.qp},
        {"encoder", config.encoder},
        {"mode", config.mode},
        {"duration_limit_s", config.duration_s},
        {"elapsed_s", elapsed_s},
        {"frames_received", frames_received.load()},
        {"frames_written", frames_written.load()},
        {"frames_duplicated", frames_duplicated.load()},
        {"frames_dropped", frames_dropped.load()},
        {"pipe_error", pipe_error.load()},
    };
}

nlohmann::json VideoRecorder::Stop() {
    if (!active.exchange(false)) {
        return last_summary.is_null() ? json{{"ok", false}, {"error", "Not recording"}}
                                      : last_summary;
    }

    accepting.store(false, std::memory_order_release);
    stop_requested.store(true, std::memory_order_release);
    queue_cv.notify_all();

    if (writer_thread.joinable()) {
        writer_thread.join();
    }

    const int ffmpeg_exit = CloseFfmpeg();
    std::string ffmpeg_stderr;

    if (ffmpeg_exit != 0 && std::filesystem::exists(Common::UTF8ToUTF16W(ffmpeg_log_path))) {
        std::ifstream log_in(Common::UTF8ToUTF16W(ffmpeg_log_path));
        std::string all((std::istreambuf_iterator<char>(log_in)),
                        std::istreambuf_iterator<char>());
        ffmpeg_stderr = all.size() > 1500 ? all.substr(all.size() - 1500) : std::move(all);
    } else {
        std::error_code ec;
        std::filesystem::remove(Common::UTF8ToUTF16W(ffmpeg_log_path), ec);
    }

    std::vector<double> deltas_ms;
    const json stats = ComputeFrametimeStats(native_timestamps_us, &deltas_ms);
    const u64 f_first = first_ts_us.load();
    const u64 f_last = last_ts_us.load();
    const double duration_s =
        (f_first > 0 && f_last >= f_first) ? static_cast<double>(f_last - f_first) / 1e6 : 0.0;

    u64 file_bytes = 0;
    {
        std::error_code ec;
        const auto out_p = Common::UTF8ToUTF16W(config.output_path);
        if (std::filesystem::exists(out_p, ec)) {
            file_bytes = static_cast<u64>(std::filesystem::file_size(out_p, ec));
        }
    }

    json summary{
        {"ok", ffmpeg_exit == 0 && !pipe_error.load() && file_bytes > 0},
        {"output", config.output_path},
        {"file_bytes", file_bytes},
        {"width", config.width},
        {"height", config.height},
        {"container_fps", config.fps},
        {"qp", config.qp},
        {"encoder", config.encoder},
        {"mode", config.mode},
        {"duration_s", duration_s},
        {"unique_frames", native_timestamps_us.size()},
        {"frames_received", frames_received.load()},
        {"frames_written", frames_written.load()},
        {"frames_duplicated", frames_duplicated.load()},
        {"frames_dropped", frames_dropped.load()},
        {"ffmpeg_exit_code", ffmpeg_exit},
        {"pipe_error", pipe_error.load()},
        {"stats", stats},
    };
    if (!ffmpeg_stderr.empty()) {
        summary["ffmpeg_stderr"] = ffmpeg_stderr;
    }

    if (config.write_meta && ffmpeg_exit == 0) {
        json meta = summary;
        meta["frametimes_ms"] = deltas_ms;
        std::ofstream meta_out(Common::UTF8ToUTF16W(config.output_path + ".meta.json"));
        if (meta_out) {
            meta_out << meta.dump(2);
        }
        summary["meta_path"] = config.output_path + ".meta.json";
    }

    last_summary = summary;
    return summary;
}

bool VideoRecorder::SpawnFfmpeg(std::string& error_out) {
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE h_pipe_read = INVALID_HANDLE_VALUE;
    HANDLE h_pipe_write = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&h_pipe_read, &h_pipe_write, &sa, 4 * 1024 * 1024)) {
        error_out = fmt::format("CreatePipe failed (err={})", GetLastError());
        return false;
    }
    SetHandleInformation(h_pipe_write, HANDLE_FLAG_INHERIT, 0);

    const std::wstring w_log = Common::UTF8ToUTF16W(ffmpeg_log_path);
    HANDLE h_log = CreateFileW(w_log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    std::string enc_args;
    if (config.encoder == "h264_amf") {
        enc_args = fmt::format("-c:v h264_amf -rc cqp -qp_i {} -qp_p {} -pix_fmt yuv420p",
                               config.qp, config.qp);
    } else if (config.encoder == "h264_nvenc") {
        enc_args = fmt::format("-c:v h264_nvenc -preset p4 -rc constqp -qp {} -pix_fmt yuv420p",
                               config.qp);
    } else if (config.encoder == "h264_qsv") {
        enc_args = fmt::format("-c:v h264_qsv -global_quality {} -pix_fmt nv12", config.qp);
    } else {
        enc_args = fmt::format("-c:v libx264 -preset veryfast -crf {} -pix_fmt yuv420p", config.qp);
    }

    const std::string cmd_utf8 = fmt::format(
        "\"{}\" -y -hide_banner -loglevel warning "
        "-f rawvideo -pix_fmt bgra -s {}x{} -r {} -i pipe:0 "
        "{} -movflags +faststart \"{}\"",
        config.ffmpeg_path, config.width, config.height, config.fps, enc_args, config.output_path);

    std::wstring cmd_w = Common::UTF8ToUTF16W(cmd_utf8);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = h_pipe_read;
    si.hStdOutput = h_log != INVALID_HANDLE_VALUE ? h_log : nullptr;
    si.hStdError = h_log != INVALID_HANDLE_VALUE ? h_log : nullptr;

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd_w.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                   nullptr, nullptr, &si, &pi);

    CloseHandle(h_pipe_read);

    if (!ok) {
        error_out = fmt::format("CreateProcessW(ffmpeg) failed (err={})", GetLastError());
        CloseHandle(h_pipe_write);
        if (h_log != INVALID_HANDLE_VALUE) {
            CloseHandle(h_log);
        }
        return false;
    }

    CloseHandle(pi.hThread);
    pipe_write_handle = h_pipe_write;
    ffmpeg_proc_handle = pi.hProcess;
    log_file_handle = (h_log != INVALID_HANDLE_VALUE) ? h_log : nullptr;
    return true;
#else
    error_out = "VideoRecorder pipe currently implemented for Windows only";
    return false;
#endif
}

bool VideoRecorder::WriteAll(const u8* data, std::size_t len) {
#ifdef _WIN32
    auto h = static_cast<HANDLE>(pipe_write_handle);
    std::size_t offset = 0;
    while (offset < len) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(len - offset, 1u << 20));
        if (!WriteFile(h, data + offset, chunk, &written, nullptr) || written == 0) {
            pipe_error.store(true);
            return false;
        }
        offset += written;
    }
    return true;
#else
    (void)data;
    (void)len;
    pipe_error.store(true);
    return false;
#endif
}

int VideoRecorder::CloseFfmpeg() {
#ifdef _WIN32
    if (pipe_write_handle) {
        CloseHandle(static_cast<HANDLE>(pipe_write_handle));
        pipe_write_handle = nullptr;
    }
    int exit_code = -1;
    if (ffmpeg_proc_handle) {
        auto proc = static_cast<HANDLE>(ffmpeg_proc_handle);
        const DWORD wait_rc = WaitForSingleObject(proc, 10000);
        if (wait_rc == WAIT_TIMEOUT) {
            TerminateProcess(proc, 1);
            WaitForSingleObject(proc, 2000);
        }
        DWORD code = 1;
        if (GetExitCodeProcess(proc, &code)) {
            exit_code = static_cast<int>(code);
        }
        CloseHandle(proc);
        ffmpeg_proc_handle = nullptr;
    }
    if (log_file_handle) {
        CloseHandle(static_cast<HANDLE>(log_file_handle));
        log_file_handle = nullptr;
    }
    return exit_code;
#else
    return -1;
#endif
}

void VideoRecorder::WriterLoop() {
    std::vector<u8> prev_frame;
    u64 next_slot = 0;
    const bool realtime = (config.mode != "native");
    const u64 max_fill_gap = static_cast<u64>(config.fps) * 2;
    const u64 duration_limit_us =
        config.duration_s > 0.0 ? static_cast<u64>(config.duration_s * 1e6) : 0;

    while (true) {
        QueuedFrame item;
        {
            std::unique_lock lk{queue_mutex};
            queue_cv.wait(lk, [&] {
                return !ready_queue.empty() || stop_requested.load(std::memory_order_acquire);
            });
            if (ready_queue.empty()) {
                break;
            }
            item = std::move(ready_queue.front());
            ready_queue.pop_front();
        }

        if (!pipe_error.load(std::memory_order_relaxed)) {
            u64 f_first = first_ts_us.load(std::memory_order_relaxed);
            if (f_first == 0) {
                f_first = item.ts_us;
                first_ts_us.store(f_first, std::memory_order_relaxed);
            }
            last_ts_us.store(item.ts_us, std::memory_order_relaxed);
            native_timestamps_us.push_back(item.ts_us);

            bool keep_writing = true;
            if (duration_limit_us > 0 && item.ts_us >= f_first &&
                (item.ts_us - f_first) > duration_limit_us) {
                accepting.store(false, std::memory_order_release);
                keep_writing = false;
            }

            if (keep_writing) {
                if (!realtime) {
                    if (WriteAll(item.pixels.data(), byte_size)) {
                        frames_written.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    const u64 elapsed_us = item.ts_us >= f_first ? (item.ts_us - f_first) : 0;
                    const u64 target_slot = static_cast<u64>(std::floor(
                        static_cast<double>(elapsed_us) * static_cast<double>(config.fps) / 1e6));

                    if (next_slot == 0) {
                        if (WriteAll(item.pixels.data(), byte_size)) {
                            frames_written.fetch_add(1, std::memory_order_relaxed);
                            next_slot = 1;
                            prev_frame = item.pixels;
                        }
                    } else {
                        u64 fills = 0;
                        while (next_slot < target_slot && fills < max_fill_gap &&
                               !prev_frame.empty()) {
                            if (!WriteAll(prev_frame.data(), byte_size)) {
                                break;
                            }
                            frames_written.fetch_add(1, std::memory_order_relaxed);
                            frames_duplicated.fetch_add(1, std::memory_order_relaxed);
                            ++next_slot;
                            ++fills;
                        }
                        if (!pipe_error.load(std::memory_order_relaxed)) {
                            if (target_slot >= next_slot) {
                                if (WriteAll(item.pixels.data(), byte_size)) {
                                    frames_written.fetch_add(1, std::memory_order_relaxed);
                                    next_slot = target_slot + 1;
                                }
                            }
                            prev_frame = item.pixels;
                        }
                    }
                }
            }
        }

        {
            std::scoped_lock lk{queue_mutex};
            free_pool.push_back(std::move(item.pixels));
        }
    }
}

} // namespace Autotest
