/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ai_bridge/ai_bridge_tools.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

namespace AiBridge::Detail {

void AppendExtraToolsList(QJsonArray &tools);

// Returns true if the tool name was recognized and handled.
[[nodiscard]] bool TryExecuteExtraTool(
	const QString &name,
	const QJsonObject &arguments,
	Fn<void(ToolResult)> &done);

} // namespace AiBridge::Detail
