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

#include "autotest_types.h"

namespace Core {
class System;
}

namespace InputCommon {
class InputSubsystem;
}

#ifdef EDEN_AUTOTEST_SDL3
class EmuWindow_SDL3;
#else
class EmuWindow_SDL2;
#endif

namespace Autotest {

#ifdef EDEN_AUTOTEST_SDL3
using AutotestEmuWindow = EmuWindow_SDL3;
#else
using AutotestEmuWindow = EmuWindow_SDL2;
#endif

class AutotestServer {
public:
    AutotestServer(Core::System& system, InputCommon::InputSubsystem& input_subsystem,
                   AutotestEmuWindow& emu_window, u16 port, std::string host = "127.0.0.1");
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
