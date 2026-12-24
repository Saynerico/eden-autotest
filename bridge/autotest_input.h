// SPDX-FileCopyrightText: Copyright 2026 eden-autotest contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace InputCommon {
class InputSubsystem;
}

namespace Autotest {

/// Applies a single input action or a `sequence` array of actions to InputCommon::VirtualGamepad.
bool ApplyInputRequest(InputCommon::InputSubsystem& input_subsystem, const nlohmann::json& body,
                       std::string& error_out);

} // namespace Autotest
