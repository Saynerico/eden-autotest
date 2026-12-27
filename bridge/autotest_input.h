// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/common_types.h"

namespace InputCommon {
class InputSubsystem;
}

namespace Autotest {

/// Applies a single input action or a `sequence` array of actions to InputCommon::VirtualGamepad.
bool ApplyInputRequest(InputCommon::InputSubsystem& input_subsystem, const nlohmann::json& body,
                       std::string& error_out);

/// Non-blocking, latest-chunk-wins 30 Hz action-chunk playback worker for real-time AI pilots.
class InputChunkPlayer {
public:
    explicit InputChunkPlayer(InputCommon::InputSubsystem& input_subsystem);
    ~InputChunkPlayer();

    InputChunkPlayer(const InputChunkPlayer&) = delete;
    InputChunkPlayer& operator=(const InputChunkPlayer&) = delete;

    /// Queue a timed sequence of held button/stick slices, preempting any in-flight chunk.
    bool SubmitChunk(const nlohmann::json& body, nlohmann::json& response_out,
                     std::string& error_out);

    /// Cancel any in-flight chunk without resetting controller state.
    void Cancel();

    /// Cancel any in-flight chunk and release all held buttons/sticks for `player`.
    void ReleaseAll(std::size_t player = 0);

    /// Stop background playback thread and release inputs.
    void Stop();

private:
    struct Slice {
        u32 button_bits{0};
        float lx{0.0f};
        float ly{0.0f};
        float rx{0.0f};
        float ry{0.0f};
        int duration_ms{33};
    };

    struct Chunk {
        std::size_t player{0};
        std::vector<Slice> slices;
        bool release_at_end{false};
        int idle_release_ms{1200};
    };

    void WorkerLoop();
    void ApplySliceToPad(std::size_t player, const Slice& slice);
    void ReleasePad(std::size_t player);

    InputCommon::InputSubsystem& input_subsystem;
    std::mutex mutex;
    std::condition_variable cv;
    std::thread worker;

    bool running{true};
    u64 generation{0};
    bool has_pending{false};
    Chunk pending_chunk;

    // Tracks currently applied state so continuously held buttons don't flicker between slices
    std::size_t active_player{0};
    u32 held_button_bits{0};
    bool has_held_state{false};
};

} // namespace Autotest
