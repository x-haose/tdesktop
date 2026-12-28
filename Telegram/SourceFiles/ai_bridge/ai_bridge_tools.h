/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

namespace AiBridge {

struct ToolResult {
	bool ok = true;
	QString text;
	QJsonObject data;
	QByteArray inlineImageBase64;
	QString inlineImageMime;
	QString error;
};

[[nodiscard]] QJsonArray ToolsListJson();

void ExecuteToolAsync(
	const QString &name,
	const QJsonObject &arguments,
	Fn<void(ToolResult)> done);

} // namespace AiBridge
