// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/common_types.h"
#include "common/httplib.h"

namespace Autotest {

using json = nlohmann::json;

constexpr u32 DefaultCaptureWidth = 1280;
constexpr u32 DefaultCaptureHeight = 720;
constexpr std::size_t MaxFrameHistory = 2048;

inline u64 NowMicros() {
    using namespace std::chrono;
    return static_cast<u64>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

inline void SendJson(httplib::Response& res, const json& body, int status = 200) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

inline json ComputeFrametimeStats(const std::vector<u64>& timestamps_us,
                                  std::vector<double>* out_deltas = nullptr) {
    std::vector<double> deltas_ms;
    if (timestamps_us.size() >= 2) {
        deltas_ms.reserve(timestamps_us.size() - 1);
        for (std::size_t i = 0; i + 1 < timestamps_us.size(); ++i) {
            const double dt =
                static_cast<double>(timestamps_us[i + 1] - timestamps_us[i]) / 1000.0;
            deltas_ms.push_back(dt);
        }
    }
    if (out_deltas) {
        *out_deltas = deltas_ms;
    }
    if (deltas_ms.empty()) {
        return json::object();
    }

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

    const double median_ms = pct(0.50);
    const double stutter_threshold_ms = median_ms * 1.5;
    std::size_t stutter_count = 0;
    for (double v : deltas_ms) {
        if (v > stutter_threshold_ms) {
            ++stutter_count;
        }
    }
    const double stutter_pct =
        100.0 * static_cast<double>(stutter_count) / static_cast<double>(sorted.size());

    return json{
        {"samples", sorted.size()},
        {"avg_ms", avg_ms},
        {"avg_fps", avg_ms > 0.0 ? 1000.0 / avg_ms : 0.0},
        {"min_ms", sorted.front()},
        {"median_ms", median_ms},
        {"p95_ms", pct(0.95)},
        {"p99_ms", pct(0.99)},
        {"max_ms", sorted.back()},
        {"stutter_count", stutter_count},
        {"stutter_pct", stutter_pct},
    };
}

} // namespace Autotest
