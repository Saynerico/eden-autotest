// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "autotest_server.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/httplib.h"
#include "common/logging.h"
#include "common/stb.h"
#include "core/core.h"
#include "core/frontend/framebuffer_layout.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"
#include "video_core/renderer_base.h"
#include "yuzu_cmd/emu_window/emu_window_sdl2.h"

namespace Autotest {

namespace {

using json = nlohmann::json;
using VirtualButton = InputCommon::VirtualGamepad::VirtualButton;
using VirtualStick = InputCommon::VirtualGamepad::VirtualStick;

constexpr u32 DefaultCaptureWidth = 1280;
constexpr u32 DefaultCaptureHeight = 720;
constexpr std::size_t MaxFrameHistory = 2048;

u64 NowMicros() {
    using namespace std::chrono;
    return static_cast<u64>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

std::optional<VirtualButton> ParseButtonName(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

    static const std::unordered_map<std::string, VirtualButton> kMap = {
        {"A", VirtualButton::ButtonA},
        {"B", VirtualButton::ButtonB},
        {"X", VirtualButton::ButtonX},
        {"Y", VirtualButton::ButtonY},
        {"LSTICK", VirtualButton::StickL},
        {"L3", VirtualButton::StickL},
        {"STICK_L", VirtualButton::StickL},
        {"RSTICK", VirtualButton::StickR},
        {"R3", VirtualButton::StickR},
        {"STICK_R", VirtualButton::StickR},
        {"L", VirtualButton::TriggerL},
        {"R", VirtualButton::TriggerR},
        {"ZL", VirtualButton::TriggerZL},
        {"ZR", VirtualButton::TriggerZR},
        {"PLUS", VirtualButton::ButtonPlus},
        {"START", VirtualButton::ButtonPlus},
        {"MINUS", VirtualButton::ButtonMinus},
        {"SELECT", VirtualButton::ButtonMinus},
        {"DLEFT", VirtualButton::ButtonLeft},
        {"LEFT", VirtualButton::ButtonLeft},
        {"DUP", VirtualButton::ButtonUp},
        {"UP", VirtualButton::ButtonUp},
        {"DRIGHT", VirtualButton::ButtonRight},
        {"RIGHT", VirtualButton::ButtonRight},
        {"DDOWN", VirtualButton::ButtonDown},
        {"DOWN", VirtualButton::ButtonDown},
        {"SL", VirtualButton::ButtonSL},
        {"SR", VirtualButton::ButtonSR},
        {"HOME", VirtualButton::ButtonHome},
        {"CAPTURE", VirtualButton::ButtonCapture},
        {"SCREENSHOT", VirtualButton::ButtonCapture},
    };

    if (const auto it = kMap.find(name); it != kMap.end()) {
        return it->second;
    }
    return std::nullopt;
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

void SendJson(httplib::Response& res, const json& body, int status = 200) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

} // namespace

struct AutotestServer::Impl {
    Core::System& system;
    InputCommon::InputSubsystem& input_subsystem;
    EmuWindow_SDL2& emu_window;
    u16 port;

    httplib::Server server;
    std::thread server_thread;
    std::atomic<bool> running{false};

    // Frame telemetry
    std::atomic<u64> frame_count{0};
    std::mutex frame_mutex;
    std::condition_variable frame_cv;
    std::deque<u64> frame_timestamps_us;

    // Screenshot serialization & last-frame cache (so /screenshot works while paused)
    std::mutex screenshot_mutex;
    std::vector<u8> cached_bgra;
    u32 cached_width{0};
    u32 cached_height{0};
    u64 cached_frame_index{0};
    u64 cached_timestamp_us{0};

    Impl(Core::System& system_, InputCommon::InputSubsystem& input_subsystem_,
         EmuWindow_SDL2& emu_window_, u16 port_)
        : system{system_}, input_subsystem{input_subsystem_}, emu_window{emu_window_},
          port{port_} {}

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
                    recent_fps = static_cast<double>(n - 1) * 1e6 / static_cast<double>(t_last - t_first);
                }
            }
        }
        return json{
            {"ok", true},
            {"version", "eden-autotest-0.2.1"},
            {"title_id", fmt::format("{:016X}", tid)},
            {"paused", system.IsPaused()},
            {"visible", emu_window.IsShown()},
            {"frame_count", frame_count.load(std::memory_order_acquire)},
            {"current_fps", recent_fps},
            {"recording", system.Renderer().Settings().stream_active.load()},
        };
    }

    json BuildStatusJson(std::size_t max_frames) {
        json j = BuildHealthJson();
        std::vector<double> deltas_ms;
        {
            std::scoped_lock lock{frame_mutex};
            if (frame_timestamps_us.size() >= 2) {
                const std::size_t available = frame_timestamps_us.size() - 1;
                const std::size_t count = std::min(available, max_frames);
                const std::size_t start = frame_timestamps_us.size() - 1 - count;
                deltas_ms.reserve(count);
                for (std::size_t i = start; i + 1 < frame_timestamps_us.size(); ++i) {
                    const double dt =
                        static_cast<double>(frame_timestamps_us[i + 1] - frame_timestamps_us[i]) /
                        1000.0;
                    deltas_ms.push_back(dt);
                }
            }
        }

        j["frametimes_ms"] = deltas_ms;
        if (!deltas_ms.empty()) {
            std::vector<double> sorted = deltas_ms;
            std::sort(sorted.begin(), sorted.end());
            double sum = 0.0;
            for (double v : sorted) {
                sum += v;
            }
            const double avg_ms = sum / static_cast<double>(sorted.size());
            const auto pct = [&](double p) {
                const std::size_t idx = std::min(
                    sorted.size() - 1,
                    static_cast<std::size_t>(std::floor(p * static_cast<double>(sorted.size() - 1))));
                return sorted[idx];
            };
            j["stats"] = json{
                {"samples", sorted.size()},
                {"avg_ms", avg_ms},
                {"avg_fps", avg_ms > 0.0 ? 1000.0 / avg_ms : 0.0},
                {"min_ms", sorted.front()},
                {"median_ms", pct(0.50)},
                {"p95_ms", pct(0.95)},
                {"p99_ms", pct(0.99)},
                {"max_ms", sorted.back()},
            };
        }
        return j;
    }

    bool ApplySingleInputAction(const json& action, std::string& error_out) {
        auto* pad = input_subsystem.GetVirtualGamepad();
        if (!pad) {
            error_out = "VirtualGamepad not initialized";
            return false;
        }

        const std::size_t player = action.value("player", static_cast<std::size_t>(0));
        if (player >= 8) {
            error_out = "player must be in 0..7";
            return false;
        }

        if (action.value("reset", false)) {
            pad->ResetControllers();
        }

        std::vector<VirtualButton> auto_release_buttons;
        bool auto_release_left_stick = false;
        bool auto_release_right_stick = false;

        const int hold_ms = action.value("hold_ms", 0);

        // High-level tap: ["A", "B"]
        if (action.contains("tap") && action["tap"].is_array()) {
            const int tap_hold = action.contains("hold_ms") ? std::max(1, hold_ms) : 80;
            std::vector<VirtualButton> tapped;
            for (const auto& item : action["tap"]) {
                if (!item.is_string()) {
                    continue;
                }
                const auto btn = ParseButtonName(item.get<std::string>());
                if (!btn.has_value()) {
                    error_out = fmt::format("Unknown button '{}'", item.get<std::string>());
                    return false;
                }
                pad->SetButtonState(player, *btn, true);
                tapped.push_back(*btn);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(tap_hold));
            for (const auto btn : tapped) {
                pad->SetButtonState(player, btn, false);
            }
        }

        // Explicit button states: {"A": true, "ZL": false}
        if (action.contains("buttons") && action["buttons"].is_object()) {
            for (const auto& [name, val] : action["buttons"].items()) {
                const auto btn = ParseButtonName(name);
                if (!btn.has_value()) {
                    error_out = fmt::format("Unknown button '{}'", name);
                    return false;
                }
                const bool pressed = val.get<bool>();
                pad->SetButtonState(player, *btn, pressed);
                if (hold_ms > 0 && pressed) {
                    auto_release_buttons.push_back(*btn);
                }
            }
        }

        // Analog sticks: [x, y] in [-1.0, 1.0]
        if (action.contains("left_stick") && action["left_stick"].is_array() &&
            action["left_stick"].size() == 2) {
            const float x = std::clamp(action["left_stick"][0].get<float>(), -1.0f, 1.0f);
            const float y = std::clamp(action["left_stick"][1].get<float>(), -1.0f, 1.0f);
            pad->SetStickPosition(player, VirtualStick::Left, x, y);
            if (hold_ms > 0) {
                auto_release_left_stick = true;
            }
        }

        if (action.contains("right_stick") && action["right_stick"].is_array() &&
            action["right_stick"].size() == 2) {
            const float x = std::clamp(action["right_stick"][0].get<float>(), -1.0f, 1.0f);
            const float y = std::clamp(action["right_stick"][1].get<float>(), -1.0f, 1.0f);
            pad->SetStickPosition(player, VirtualStick::Right, x, y);
            if (hold_ms > 0) {
                auto_release_right_stick = true;
            }
        }

        // Optional motion (gyro + accel)
        if (action.contains("motion") && action["motion"].is_object()) {
            const auto& m = action["motion"];
            const u64 delta_us = m.value("delta_us", static_cast<u64>(16667));
            float gx = 0.0f, gy = 0.0f, gz = 0.0f;
            float ax = 0.0f, ay = 0.0f, az = -1.0f;
            if (m.contains("gyro") && m["gyro"].is_array() && m["gyro"].size() == 3) {
                gx = m["gyro"][0].get<float>();
                gy = m["gyro"][1].get<float>();
                gz = m["gyro"][2].get<float>();
            }
            if (m.contains("accel") && m["accel"].is_array() && m["accel"].size() == 3) {
                ax = m["accel"][0].get<float>();
                ay = m["accel"][1].get<float>();
                az = m["accel"][2].get<float>();
            }
            pad->SetMotionState(player, delta_us, gx, gy, gz, ax, ay, az);
        }

        // Hold & auto-release for buttons/sticks if hold_ms > 0 (and not already handled by tap)
        if (hold_ms > 0 && (!auto_release_buttons.empty() || auto_release_left_stick ||
                            auto_release_right_stick)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
            for (const auto btn : auto_release_buttons) {
                pad->SetButtonState(player, btn, false);
            }
            if (auto_release_left_stick) {
                pad->SetStickPosition(player, VirtualStick::Left, 0.0f, 0.0f);
            }
            if (auto_release_right_stick) {
                pad->SetStickPosition(player, VirtualStick::Right, 0.0f, 0.0f);
            }
        }

        const int wait_ms = action.value("wait_ms", 0);
        if (wait_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
        }

        return true;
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
                    width = std::clamp<u32>(static_cast<u32>(std::stoul(req.get_param_value("width"))),
                                            64, 3840);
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
                SendJson(res, json{{"ok", false}, {"error", "No frame available (timeout or paused before first capture)"}},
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
                std::string png = EncodeBgraToPng(bgra, width, height);
                res.status = 200;
                res.set_content(std::move(png), "image/png");
            }
        });

        server.Post("/input", [this](const httplib::Request& req, httplib::Response& res) {
            json body;
            try {
                body = json::parse(req.body);
            } catch (const std::exception& e) {
                SendJson(res, json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                         400);
                return;
            }

            std::string err;
            if (body.contains("sequence") && body["sequence"].is_array()) {
                for (const auto& step : body["sequence"]) {
                    if (!ApplySingleInputAction(step, err)) {
                        SendJson(res, json{{"ok", false}, {"error", err}}, 400);
                        return;
                    }
                }
            } else {
                if (!ApplySingleInputAction(body, err)) {
                    SendJson(res, json{{"ok", false}, {"error", err}}, 400);
                    return;
                }
            }
            SendJson(res, json{{"ok", true}, {"frame_count", frame_count.load()}});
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
                    SendJson(res, json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
                             400);
                    return;
                }
            }

            const u64 start_frame = frame_count.load(std::memory_order_acquire);
            const u64 target_frame = start_frame + frames;

            system.Run();

            bool reached = false;
            {
                std::unique_lock lk{frame_mutex};
                reached = frame_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
                    return frame_count.load(std::memory_order_acquire) >= target_frame;
                });
            }

            RefreshCacheBeforePause();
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
                SendJson(res, json{{"ok", false}, {"error", std::string("Invalid JSON: ") + e.what()}},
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
                               EmuWindow_SDL2& emu_window, u16 port)
    : impl{std::make_unique<Impl>(system, input_subsystem, emu_window, port)} {}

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
        LOG_INFO(Frontend, "Autotest RPC server listening on http://127.0.0.1:{}", impl->port);
        if (!impl->server.listen("127.0.0.1", impl->port)) {
            LOG_ERROR(Frontend, "Autotest RPC server failed to bind 127.0.0.1:{}", impl->port);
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
    impl->server.stop();
    if (impl->server_thread.joinable()) {
        impl->server_thread.join();
    }
}

} // namespace Autotest
