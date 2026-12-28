/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ai_bridge/ai_bridge_tools.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

namespace AiBridge {

// Starts an event-driven, zero-polling wait for incoming messages.
// Returns a non-zero wait ID that can be passed to CancelWait().
// Calls `onDone` exactly once (on match, timeout, or explicit stop).
[[nodiscard]] uint64 StartWait(
	const QJsonObject &args,
	Fn<void(QJsonObject)> onDone);

// Cancels an active wait silently without calling onDone.
void CancelWait(uint64 waitId);

// Cross-session persistent watch management (for Antigravity auto-wakeup).
[[nodiscard]] ToolResult CreateWatch(const QJsonObject &args);
[[nodiscard]] QJsonObject ListWatches();
[[nodiscard]] QJsonObject RemoveWatch(const QString &watchId);

// Live status & emergency stop for Settings UI.
[[nodiscard]] int ActiveWaitCount();
[[nodiscard]] int ActiveWatchCount();
void StopAllListeners();
[[nodiscard]] rpl::producer<> ListenerChanges();

} // namespace AiBridge
