// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "autotest_input.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"

namespace Autotest {

namespace {

using json = nlohmann::json;
using VirtualButton = InputCommon::VirtualGamepad::VirtualButton;
using VirtualStick = InputCommon::VirtualGamepad::VirtualStick;

constexpr std::array<VirtualButton, 20> kAllButtons = {
    VirtualButton::ButtonA,       VirtualButton::ButtonB,     VirtualButton::ButtonX,
    VirtualButton::ButtonY,       VirtualButton::StickL,      VirtualButton::StickR,
    VirtualButton::TriggerL,      VirtualButton::TriggerR,    VirtualButton::TriggerZL,
    VirtualButton::TriggerZR,     VirtualButton::ButtonPlus,  VirtualButton::ButtonMinus,
    VirtualButton::ButtonLeft,    VirtualButton::ButtonUp,    VirtualButton::ButtonRight,
    VirtualButton::ButtonDown,    VirtualButton::ButtonSL,    VirtualButton::ButtonSR,
    VirtualButton::ButtonHome,    VirtualButton::ButtonCapture,
};

u32 ButtonBit(VirtualButton btn) {
    for (std::size_t i = 0; i < kAllButtons.size(); ++i) {
        if (kAllButtons[i] == btn) {
            return 1u << i;
        }
    }
    return 0;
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

bool ApplySingleAction(InputCommon::InputSubsystem& input_subsystem, const json& action,
                       std::string& error_out) {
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

    // Motion sensor (gyro + accel)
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

    // Hold & auto-release for buttons/sticks when hold_ms > 0
    if (hold_ms > 0 &&
        (!auto_release_buttons.empty() || auto_release_left_stick || auto_release_right_stick)) {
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

} // namespace

bool ApplyInputRequest(InputCommon::InputSubsystem& input_subsystem, const nlohmann::json& body,
                       std::string& error_out) {
    if (body.contains("sequence") && body["sequence"].is_array()) {
        for (const auto& step : body["sequence"]) {
            if (!ApplySingleAction(input_subsystem, step, error_out)) {
                return false;
            }
        }
        return true;
    }
    return ApplySingleAction(input_subsystem, body, error_out);
}

InputChunkPlayer::InputChunkPlayer(InputCommon::InputSubsystem& input_subsystem_)
    : input_subsystem{input_subsystem_}, worker{[this] { WorkerLoop(); }} {}

InputChunkPlayer::~InputChunkPlayer() {
    Stop();
}

bool InputChunkPlayer::SubmitChunk(const nlohmann::json& body, nlohmann::json& response_out,
                                   std::string& error_out) {
    if (!body.contains("slices") || !body["slices"].is_array() || body["slices"].empty()) {
        error_out = "Missing non-empty 'slices' array";
        return false;
    }
    if (body["slices"].size() > 120) {
        error_out = "Maximum 120 slices per chunk";
        return false;
    }

    Chunk chunk;
    chunk.player = body.value("player", static_cast<std::size_t>(0));
    if (chunk.player >= 8) {
        error_out = "player must be in 0..7";
        return false;
    }
    const int default_slice_ms = std::clamp(body.value("slice_ms", 33), 5, 1000);
    chunk.release_at_end = body.value("release_at_end", false);
    chunk.idle_release_ms = std::clamp(body.value("idle_release_ms", 1200), 0, 10000);
    chunk.slices.reserve(body["slices"].size());

    int total_ms = 0;
    for (const auto& item : body["slices"]) {
        if (!item.is_object()) {
            error_out = "Each slice must be a JSON object";
            return false;
        }
        Slice s;
        s.duration_ms = std::clamp(item.value("ms", default_slice_ms), 5, 2000);
        if (item.contains("buttons") && item["buttons"].is_array()) {
            for (const auto& b : item["buttons"]) {
                if (!b.is_string()) {
                    continue;
                }
                const auto parsed = ParseButtonName(b.get<std::string>());
                if (!parsed.has_value()) {
                    error_out = fmt::format("Unknown button '{}'", b.get<std::string>());
                    return false;
                }
                s.button_bits |= ButtonBit(*parsed);
            }
        }
        if (item.contains("left_stick") && item["left_stick"].is_array() &&
            item["left_stick"].size() == 2) {
            s.lx = std::clamp(item["left_stick"][0].get<float>(), -1.0f, 1.0f);
            s.ly = std::clamp(item["left_stick"][1].get<float>(), -1.0f, 1.0f);
        }
        if (item.contains("right_stick") && item["right_stick"].is_array() &&
            item["right_stick"].size() == 2) {
            s.rx = std::clamp(item["right_stick"][0].get<float>(), -1.0f, 1.0f);
            s.ry = std::clamp(item["right_stick"][1].get<float>(), -1.0f, 1.0f);
        }
        total_ms += s.duration_ms;
        chunk.slices.push_back(s);
    }

    u64 gen = 0;
    const std::size_t count = chunk.slices.size();
    {
        std::scoped_lock lk{mutex};
        if (!running) {
            error_out = "InputChunkPlayer is stopped";
            return false;
        }
        pending_chunk = std::move(chunk);
        has_pending = true;
        gen = ++generation;
    }
    cv.notify_one();

    response_out = json{
        {"ok", true},
        {"generation", gen},
        {"slices", count},
        {"duration_ms", total_ms},
    };
    return true;
}

void InputChunkPlayer::Cancel() {
    {
        std::scoped_lock lk{mutex};
        has_pending = false;
        ++generation;
    }
    cv.notify_one();
}

void InputChunkPlayer::ReleaseAll(std::size_t player) {
    {
        std::scoped_lock lk{mutex};
        has_pending = false;
        ++generation;
        ReleasePad(player);
    }
    cv.notify_one();
}

void InputChunkPlayer::Stop() {
    {
        std::scoped_lock lk{mutex};
        if (!running) {
            return;
        }
        running = false;
        has_pending = false;
        ++generation;
        if (has_held_state) {
            ReleasePad(active_player);
        }
    }
    cv.notify_one();
    if (worker.joinable()) {
        worker.join();
    }
}

void InputChunkPlayer::ApplySliceToPad(std::size_t player, const Slice& slice) {
    auto* pad = input_subsystem.GetVirtualGamepad();
    if (!pad) {
        return;
    }
    if (has_held_state && active_player != player) {
        ReleasePad(active_player);
    }

    const u32 prev_bits = has_held_state ? held_button_bits : 0u;
    const u32 diff = prev_bits ^ slice.button_bits;
    if (diff != 0 || !has_held_state) {
        for (std::size_t i = 0; i < kAllButtons.size(); ++i) {
            const u32 mask = 1u << i;
            if (!has_held_state || (diff & mask) != 0) {
                pad->SetButtonState(player, kAllButtons[i], (slice.button_bits & mask) != 0);
            }
        }
    }
    pad->SetStickPosition(player, VirtualStick::Left, slice.lx, slice.ly);
    pad->SetStickPosition(player, VirtualStick::Right, slice.rx, slice.ry);

    active_player = player;
    held_button_bits = slice.button_bits;
    has_held_state = true;
}

void InputChunkPlayer::ReleasePad(std::size_t player) {
    auto* pad = input_subsystem.GetVirtualGamepad();
    if (pad) {
        for (const auto btn : kAllButtons) {
            pad->SetButtonState(player, btn, false);
        }
        pad->SetStickPosition(player, VirtualStick::Left, 0.0f, 0.0f);
        pad->SetStickPosition(player, VirtualStick::Right, 0.0f, 0.0f);
    }
    held_button_bits = 0;
    has_held_state = false;
}

void InputChunkPlayer::WorkerLoop() {
    std::unique_lock lk{mutex};
    int pending_idle_ms = 0;
    std::size_t pending_idle_player = 0;

    while (running) {
        if (!has_pending) {
            if (has_held_state && pending_idle_ms > 0) {
                const bool woke_for_work =
                    cv.wait_for(lk, std::chrono::milliseconds(pending_idle_ms),
                                [&] { return !running || has_pending; });
                if (!running) {
                    break;
                }
                if (!woke_for_work && !has_pending && has_held_state) {
                    ReleasePad(pending_idle_player);
                    pending_idle_ms = 0;
                }
                continue;
            }
            cv.wait(lk, [&] { return !running || has_pending; });
            if (!running) {
                break;
            }
        }

        Chunk chunk = std::move(pending_chunk);
        has_pending = false;
        const u64 my_gen = generation;

        bool preempted = false;
        for (const auto& slice : chunk.slices) {
            ApplySliceToPad(chunk.player, slice);
            const bool interrupted =
                cv.wait_for(lk, std::chrono::milliseconds(slice.duration_ms),
                            [&] { return !running || generation != my_gen; });
            if (!running) {
                ReleasePad(chunk.player);
                return;
            }
            if (interrupted) {
                preempted = true;
                break;
            }
        }

        if (!preempted) {
            if (chunk.release_at_end) {
                ReleasePad(chunk.player);
                pending_idle_ms = 0;
            } else {
                pending_idle_ms = chunk.idle_release_ms;
                pending_idle_player = chunk.player;
            }
        }
    }
}

} // namespace Autotest
