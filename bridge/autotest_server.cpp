// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-pragmas"
#pragma clang diagnostic ignored "-Wtautological-type-limit-compare"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
#include "vendor/httplib.h"
#ifdef __clang__
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif
#include "autotest_server.h"

#include <algorithm>
#include <chrono>
#include <format>

#include "autotest_input.h"
#include "autotest_recorder.h"
#include "autotest_shm.h"
#include "autotest_types.h"

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wunused-function"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4505 4996)
#endif
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "vendor/stb_image_write.h"
#ifdef __clang__
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "common/logging.h"
#include "core/core.h"
#include "input_common/main.h"
#include "video_core/renderer_base.h"
#ifdef EDEN_AUTOTEST_SDL3
#include "yuzu_cmd/emu_window/emu_window_sdl3.h"
#else
#include "core/frontend/framebuffer_layout.h"
#include "yuzu_cmd/emu_window/emu_window_sdl2.h"
#endif

namespace Autotest {

namespace {

inline void SendJson(httplib::Response& res, const json& body, int status = 200) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

void PngWriteCallback(void* context, void* data, int size) {
    auto* out = static_cast<std::string*>(context);
    out->append(static_cast<const char*>(data), static_cast<std::size_t>(size));
}

std::string EncodeBgraToPng(const std::vector<u8>& bgra, u32 width, u32 height) {
    const std::size_t pixel_count = static_cast<std::size_t>(width) * height;
    std::vector<u8> rgb(pixel_count * 3);
    for (std::size_t i = 0; i < pixel_count; ++i) {
        rgb[i * 3 + 0] = bgra[i * 4 + 2]; // R
        rgb[i * 3 + 1] = bgra[i * 4 + 1]; // G
        rgb[i * 3 + 2] = bgra[i * 4 + 0]; // B
    }
    std::string png;
    png.reserve(pixel_count / 2);
    stbi_write_png_to_func(PngWriteCallback, &png, static_cast<int>(width),
                           static_cast<int>(height), 3, rgb.data(),
                           static_cast<int>(width * 3));
    return png;
}

} // namespace

struct AutotestServer::Impl {
    Core::System& system;
    InputCommon::InputSubsystem& input_subsystem;
    AutotestEmuWindow& emu_window;
    std::string host;
    u16 port;

    httplib::Server server;
    std::thread server_thread;
    std::atomic<bool> running{false};

    // Frame telemetry ring
    std::atomic<u64> frame_count{0};
    std::mutex frame_mutex;
    std::condition_variable frame_cv;
    std::deque<u64> frame_timestamps_us;

    // Screenshot serialization & last-frame cache (for paused reads)
    std::mutex screenshot_mutex;
    std::vector<u8> cached_bgra;
    u32 cached_width{0};
    u32 cached_height{0};
    u64 cached_frame_index{0};
    u64 cached_timestamp_us{0};

    // Native Vulkan -> ffmpeg video recorder & shared-memory frame exporter (share one GPU stream)
    std::mutex stream_mutex;
    VideoRecorder recorder;
    u32 active_rec_width{0};
    u32 active_rec_height{0};
    SharedFrameBuffer shm;
    InputChunkPlayer chunk_player;

    void UpdateStreamCaptureLocked() {
        auto& rsettings = system.Renderer().Settings();
        const bool rec_on = recorder.IsActive();
        const bool shm_on = shm.IsActive();
        if (!rec_on && !shm_on) {
            rsettings.stream_active.store(false, std::memory_order_release);
            std::scoped_lock cblk{rsettings.autotest_callback_mutex};
            rsettings.stream_frame_callback = nullptr;
            return;
        }

        const u32 target_w = rec_on ? active_rec_width : shm.Width();
        const u32 target_h = rec_on ? active_rec_height : shm.Height();
        if (rsettings.stream_active.load(std::memory_order_relaxed) &&
            (rsettings.stream_width != target_w || rsettings.stream_height != target_h)) {
            rsettings.stream_active.store(false, std::memory_order_release);
        }

        rsettings.stream_width = target_w;
        rsettings.stream_height = target_h;
        {
            std::scoped_lock cblk{rsettings.autotest_callback_mutex};
            rsettings.stream_frame_callback = [this](const u8* bgra, u32 w, u32 h, u64 fidx,
                                                     u64 ts_us) {
                if (recorder.IsActive()) {
                    recorder.PushFrame(bgra, w, h, fidx, ts_us);
                }
                if (shm.IsActive()) {
                    shm.PushFrame(bgra, w, h, fidx, ts_us);
                }
            };
        }
        rsettings.stream_active.store(true, std::memory_order_release);
    }

    Impl(Core::System& system_, InputCommon::InputSubsystem& input_subsystem_,
         AutotestEmuWindow& emu_window_, u16 port_, std::string host_)
        : system{system_}, input_subsystem{input_subsystem_}, emu_window{emu_window_},
          host{std::move(host_)}, port{port_}, chunk_player{input_subsystem_} {}

    void OnFrame(u64 frame_idx, u64 timestamp_us) {
        {
            std::scoped_lock lock{frame_mutex};
            frame_count.store(frame_idx, std::memory_order_release);
            frame_timestamps_us.push_back(timestamp_us);
            if (frame_timestamps_us.size() > MaxFrameHistory) {
                frame_timestamps_us.pop_front();
            }
        }
        frame_cv.notify_all();
    }

    bool CaptureLiveFrame(std::vector<u8>& out_bgra, u32 width, u32 height, u64& out_frame_idx,
                          u64& out_timestamp_us, int timeout_ms) {
        std::scoped_lock lock{screenshot_mutex};

        if (system.IsPaused()) {
            if (!cached_bgra.empty() && cached_width == width && cached_height == height) {
                out_bgra = cached_bgra;
                out_frame_idx = cached_frame_index;
                out_timestamp_us = cached_timestamp_us;
                return true;
            }
            return false;
        }

        struct CaptureJob {
            std::vector<u8> buffer;
            std::mutex mutex;
            std::condition_variable cv;
            bool done{false};
        };

        auto job = std::make_shared<CaptureJob>();
        job->buffer.resize(static_cast<std::size_t>(width) * height * 4);

        const Layout::FramebufferLayout layout{
            .width = width,
            .height = height,
            .screen = {0, 0, width, height},
            .is_srgb = false,
        };

        auto& renderer = system.Renderer();
        renderer.RequestScreenshot(
            job->buffer.data(),
            [job](bool /*invert_y*/) {
                {
                    std::scoped_lock lk{job->mutex};
                    job->done = true;
                }
                job->cv.notify_one();
            },
            layout);

        {
            std::unique_lock lk{job->mutex};
            if (!job->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                  [&] { return job->done; })) {
                renderer.Settings().screenshot_requested.store(false);
                if (!cached_bgra.empty() && cached_width == width && cached_height == height) {
                    out_bgra = cached_bgra;
                    out_frame_idx = cached_frame_index;
                    out_timestamp_us = cached_timestamp_us;
                    return true;
                }
                return false;
            }
        }

        out_frame_idx = frame_count.load(std::memory_order_acquire);
        out_timestamp_us = NowMicros();
        out_bgra = std::move(job->buffer);

        cached_bgra = out_bgra;
        cached_width = width;
        cached_height = height;
        cached_frame_index = out_frame_idx;
        cached_timestamp_us = out_timestamp_us;
        return true;
    }

    void RefreshCacheBeforePause() {
        if (system.IsPaused()) {
            return;
        }
        std::vector<u8> tmp;
        u64 fidx = 0;
        u64 ts = 0;
        CaptureLiveFrame(tmp, DefaultCaptureWidth, DefaultCaptureHeight, fidx, ts, 400);
    }

    json BuildHealthJson() {
        const u64 tid = system.GetApplicationProcessProgramID();
        double recent_fps = 0.0;
        {
            std::scoped_lock lock{frame_mutex};
            if (frame_timestamps_us.size() >= 2) {
                const std::size_t n = std::min<std::size_t>(frame_timestamps_us.size(), 61);
                const u64 t_first = frame_timestamps_us[frame_timestamps_us.size() - n];
                const u64 t_last = frame_timestamps_us.back();
                if (t_last > t_first) {
                    recent_fps =
                        static_cast<double>(n - 1) * 1e6 / static_cast<double>(t_last - t_first);
                }
            }
        }
        json j{
            {"ok", true},
#ifdef EDEN_AUTOTEST_SDL3
            {"version", "eden-autotest-nightly"},
#else
            {"version", "eden-autotest-0.2.1"},
#endif
            {"title_id", std::format("{:016X}", tid)},
            {"paused", system.IsPaused()},
            {"visible", emu_window.IsShown()},
            {"frame_count", frame_count.load(std::memory_order_acquire)},
            {"current_fps", recent_fps},
            {"recording", recorder.IsActive()},
            {"shm_active", shm.IsActive()},
        };
        if (shm.IsActive()) {
            j["shm_name"] = shm.Name();
        }
        return j;
    }

    json BuildStatusJson(std::size_t max_frames) {
        json j = BuildHealthJson();
        std::vector<u64> recent;
        {
            std::scoped_lock lock{frame_mutex};
            if (frame_timestamps_us.size() >= 2) {
                const std::size_t count =
                    std::min<std::size_t>(frame_timestamps_us.size() - 1, max_frames);
                const std::size_t start = frame_timestamps_us.size() - 1 - count;
                recent.assign(frame_timestamps_us.begin() + static_cast<std::ptrdiff_t>(start),
                              frame_timestamps_us.end());
            }
        }
        std::vector<double> deltas_ms;
        const json stats = ComputeFrametimeStats(recent, &deltas_ms);
        j["frametimes_ms"] = deltas_ms;
        if (!stats.empty()) {
            j["stats"] = stats;
        }
        return j;
    }

    void RegisterRoutes() {
        server.Get("/health", [this](const httplib::Request&, httplib::Response& res) {
            SendJson(res, BuildHealthJson());
        });

        server.Get("/status", [this](const httplib::Request& req, httplib::Response& res) {
            std::size_t frames = 60;
            if (req.has_param("frames")) {
                try {
                    frames = std::clamp<std::size_t>(std::stoul(req.get_param_value("frames")), 1,
                                                     MaxFrameHistory);
                } catch (...) {
                }
            }
            SendJson(res, BuildStatusJson(frames));
        });

        server.Get("/screenshot", [this](const httplib::Request& req, httplib::Response& res) {
            u32 width = DefaultCaptureWidth;
            u32 height = DefaultCaptureHeight;
            std::string format = "png";
            if (req.has_param("width")) {
                try {
                    width = std::clamp<u32>(
                        static_cast<u32>(std::stoul(req.get_param_value("width"))), 64, 3840);
                } catch (...) {
                }
            }
            if (req.has_param("height")) {
                try {
                    height = std::clamp<u32>(
                        static_cast<u32>(std::stoul(req.get_param_value("height"))), 64, 2160);
                } catch (...) {
                }
            }
            if (req.has_param("format")) {
                format = req.get_param_value("format");
            }

            std::vector<u8> bgra;
            u64 fidx = 0;
            u64 ts = 0;
            if (!CaptureLiveFrame(bgra, width, height, fidx, ts, 3000)) {
                SendJson(
                    res,
                    json{{"ok", false},
                         {"error", "No frame available (timeout or paused before first capture)"}},
                    503);
                return;
            }

            res.set_header("X-Width", std::to_string(width));
            res.set_header("X-Height", std::to_string(height));
            res.set_header("X-Frame-Index", std::to_string(fidx));
            res.set_header("X-Timestamp-Us", std::to_string(ts));

            if (format == "raw") {
                res.status = 200;
                res.set_content(reinterpret_cast<const char*>(bgra.data()), bgra.size(),
                                "application/octet-stream");
            } else {
                res.status = 200;
                res.set_content(EncodeBgraToPng(bgra, width, height), "image/png");
            }
        });

        server.Post("/input", [this](const httplib::Request& req, httplib::Response& res) {
            json body;
            try {
                body = json::parse(req.body);
            } catch (const std::exception& e) {
                SendJson(res,
                         json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                         400);
                return;
            }
            chunk_player.Cancel();
            std::string err;
            if (!ApplyInputRequest(input_subsystem, body, err)) {
                SendJson(res, json{{"ok", false}, {"error", err}}, 400);
                return;
            }
            SendJson(res, json{{"ok", true}, {"frame_count", frame_count.load()}});
        });

        server.Post("/input/chunk", [this](const httplib::Request& req, httplib::Response& res) {
            json body;
            try {
                body = json::parse(req.body);
            } catch (const std::exception& e) {
                SendJson(res,
                         json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                         400);
                return;
            }
            json out;
            std::string err;
            if (!chunk_player.SubmitChunk(body, out, err)) {
                SendJson(res, json{{"ok", false}, {"error", err}}, 400);
                return;
            }
            out["frame_count"] = frame_count.load(std::memory_order_acquire);
            SendJson(res, out);
        });

        server.Post("/input/release", [this](const httplib::Request& req, httplib::Response& res) {
            std::size_t player = 0;
            if (!req.body.empty()) {
                try {
                    const auto body = json::parse(req.body);
                    player = std::min<std::size_t>(
                        body.value("player", static_cast<std::size_t>(0)), 7);
                } catch (...) {
                }
            }
            chunk_player.ReleaseAll(player);
            SendJson(res, json{{"ok", true}, {"released", true}, {"player", player}});
        });

        server.Post("/pause", [this](const httplib::Request&, httplib::Response& res) {
            RefreshCacheBeforePause();
            system.Pause();
            SendJson(res, BuildHealthJson());
        });

        server.Post("/resume", [this](const httplib::Request&, httplib::Response& res) {
            system.Run();
            SendJson(res, BuildHealthJson());
        });

        server.Post("/step", [this](const httplib::Request& req, httplib::Response& res) {
            u64 frames = 1;
            int timeout_ms = 5000;
            if (!req.body.empty()) {
                try {
                    const auto body = json::parse(req.body);
                    frames = std::clamp<u64>(body.value("frames", static_cast<u64>(1)), 1, 600);
                    timeout_ms = std::clamp<int>(body.value("timeout_ms", 5000), 100, 30000);
                } catch (const std::exception& e) {
                    SendJson(
                        res,
                        json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                        400);
                    return;
                }
            }

            const u64 start_frame = frame_count.load(std::memory_order_acquire);
            const u64 target_frame = start_frame + frames;
            system.Run();

            bool reached = true;
            if (frames > 1) {
                std::unique_lock lk{frame_mutex};
                reached = frame_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
                    return frame_count.load(std::memory_order_acquire) >= target_frame - 1;
                });
            }
            if (reached) {
                std::vector<u8> tmp;
                u64 fidx = 0;
                u64 ts = 0;
                reached = CaptureLiveFrame(tmp, DefaultCaptureWidth, DefaultCaptureHeight, fidx, ts,
                                           timeout_ms);
            }
            system.Pause();

            const u64 end_frame = frame_count.load(std::memory_order_acquire);
            SendJson(res, json{
                              {"ok", reached},
                              {"start_frame", start_frame},
                              {"end_frame", end_frame},
                              {"stepped", end_frame >= start_frame ? end_frame - start_frame : 0},
                              {"paused", system.IsPaused()},
                          });
        });

        server.Post("/record/start", [this](const httplib::Request& req, httplib::Response& res) {
            json body;
            try {
                body = json::parse(req.body);
            } catch (const std::exception& e) {
                SendJson(res,
                         json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                         400);
                return;
            }

            VideoRecorder::Config cfg;
            cfg.output_path = body.value("output", std::string{});
            cfg.ffmpeg_path = body.value("ffmpeg", std::string{});
            cfg.encoder = body.value("encoder", std::string{"auto"});
            cfg.mode = body.value("mode", std::string{"realtime"});
            cfg.width = std::clamp<u32>(body.value("width", DefaultCaptureWidth), 64, 3840);
            cfg.height = std::clamp<u32>(body.value("height", DefaultCaptureHeight), 64, 2160);
            cfg.fps = std::clamp<u32>(body.value("fps", 60U), 1U, 120U);
            cfg.qp = std::clamp<int>(body.value("qp", 23), 10, 45);
            cfg.duration_s = std::max<double>(0.0, body.value("duration_s", 0.0));
            cfg.write_meta = body.value("write_meta", true);

            std::scoped_lock lk{stream_mutex};
            std::string err;
            if (!recorder.Start(cfg, err)) {
                SendJson(res, json{{"ok", false}, {"error", err}}, 409);
                return;
            }
            active_rec_width = cfg.width;
            active_rec_height = cfg.height;
            UpdateStreamCaptureLocked();

            SendJson(res, recorder.Status());
        });

        server.Post("/record/stop", [this](const httplib::Request&, httplib::Response& res) {
            std::scoped_lock lk{stream_mutex};
            const json summary = recorder.Stop();
            active_rec_width = 0;
            active_rec_height = 0;
            UpdateStreamCaptureLocked();
            SendJson(res, summary);
        });

        server.Get("/record/status", [this](const httplib::Request&, httplib::Response& res) {
            std::scoped_lock lk{stream_mutex};
            SendJson(res, recorder.Status());
        });

        server.Post("/shm/start", [this](const httplib::Request& req, httplib::Response& res) {
            json body = json::object();
            if (!req.body.empty()) {
                try {
                    body = json::parse(req.body);
                } catch (const std::exception& e) {
                    SendJson(
                        res,
                        json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                        400);
                    return;
                }
            }

            SharedFrameBuffer::Config cfg;
            cfg.width = std::clamp<u32>(body.value("width", 640U), 64U, 3840U);
            cfg.height = std::clamp<u32>(body.value("height", 360U), 64U, 2160U);
            cfg.name = body.value("name", std::string{});
            if (cfg.name.empty()) {
#ifdef _WIN32
                cfg.name = std::format("Local\\eden-autotest-frame-{}", port);
#else
                cfg.name = std::format("/eden-autotest-frame-{}", port);
#endif
            }

            std::scoped_lock lk{stream_mutex};
            std::string err;
            if (!shm.Start(cfg, err)) {
                SendJson(res, json{{"ok", false}, {"error", err}}, 409);
                return;
            }
            if (system.IsPaused()) {
                std::scoped_lock slk{screenshot_mutex};
                if (!cached_bgra.empty() && cached_width > 0 && cached_height > 0) {
                    shm.PushFrame(cached_bgra.data(), cached_width, cached_height,
                                  cached_frame_index, cached_timestamp_us);
                }
            }
            UpdateStreamCaptureLocked();
            SendJson(res, shm.Status());
        });

        server.Post("/shm/stop", [this](const httplib::Request&, httplib::Response& res) {
            std::scoped_lock lk{stream_mutex};
            const json summary = shm.Stop();
            UpdateStreamCaptureLocked();
            SendJson(res, summary);
        });

        server.Get("/shm/status", [this](const httplib::Request&, httplib::Response& res) {
            std::scoped_lock lk{stream_mutex};
            SendJson(res, shm.Status());
        });

        server.Post("/window", [this](const httplib::Request& req, httplib::Response& res) {
            try {
                const auto body = json::parse(req.body);
                if (!body.contains("visible") || !body["visible"].is_boolean()) {
                    SendJson(res, json{{"ok", false}, {"error", "Missing boolean field 'visible'"}},
                             400);
                    return;
                }
                const bool visible = body["visible"].get<bool>();
                emu_window.RequestSetVisible(visible);
                SendJson(res, json{{"ok", true}, {"requested_visible", visible}});
            } catch (const std::exception& e) {
                SendJson(res,
                         json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                         400);
            }
        });

        server.Post("/shutdown", [this](const httplib::Request&, httplib::Response& res) {
            SendJson(res, json{{"ok", true}, {"shutting_down", true}});
            emu_window.RequestClose();
        });
    }
};

AutotestServer::AutotestServer(Core::System& system, InputCommon::InputSubsystem& input_subsystem,
                               AutotestEmuWindow& emu_window, u16 port, std::string host)
    : impl{std::make_unique<Impl>(system, input_subsystem, emu_window, port, std::move(host))} {}

AutotestServer::~AutotestServer() {
    Stop();
}

void AutotestServer::Start() {
    if (impl->running.exchange(true)) {
        return;
    }

    auto& rsettings = impl->system.Renderer().Settings();
    rsettings.allow_hidden_render.store(true);
    {
        std::scoped_lock lock{rsettings.autotest_callback_mutex};
        rsettings.on_frame_callback = [this](u64 frame_idx, u64 ts_us) {
            impl->OnFrame(frame_idx, ts_us);
        };
    }

    impl->RegisterRoutes();
    impl->server_thread = std::thread([this] {
        LOG_INFO(Frontend, "Autotest RPC server listening on http://{}:{}", impl->host, impl->port);
        if (!impl->server.listen(impl->host, impl->port)) {
            LOG_ERROR(Frontend, "Autotest RPC server failed to bind {}:{}", impl->host, impl->port);
        }
    });
}

void AutotestServer::Stop() {
    if (!impl->running.exchange(false)) {
        return;
    }
    if (impl->system.IsPoweredOn()) {
        auto& rsettings = impl->system.Renderer().Settings();
        rsettings.stream_active.store(false);
        std::scoped_lock lock{rsettings.autotest_callback_mutex};
        rsettings.on_frame_callback = nullptr;
        rsettings.stream_frame_callback = nullptr;
    }
    impl->chunk_player.Stop();
    {
        std::scoped_lock rlk{impl->stream_mutex};
        if (impl->recorder.IsActive()) {
            impl->recorder.Stop();
        }
        if (impl->shm.IsActive()) {
            impl->shm.Stop();
        }
    }
    impl->server.stop();
    if (impl->server_thread.joinable()) {
        impl->server_thread.join();
    }
}

} // namespace Autotest
