/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <optional>

namespace AiBridge {

// If argv contains "--mcp-stdio", runs a lightweight stdio <-> local HTTP MCP
// bridge without starting the GUI and returns the process exit code.
[[nodiscard]] std::optional<int> MaybeRunMcpStdio(int argc, char *argv[]);

} // namespace AiBridge
