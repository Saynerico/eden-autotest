// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "autotest_input.h"

#include <algorithm>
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

} // namespace Autotest
