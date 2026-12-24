// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace InputCommon {
class InputSubsystem;
}

class EmuWindow_SDL2;

namespace Autotest {

class AutotestServer {
public:
    AutotestServer(Core::System& system, InputCommon::InputSubsystem& input_subsystem,
                   EmuWindow_SDL2& emu_window, u16 port, std::string host = "127.0.0.1");
    ~AutotestServer();

    AutotestServer(const AutotestServer&) = delete;
    AutotestServer& operator=(const AutotestServer&) = delete;

    void Start();
    void Stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Autotest
