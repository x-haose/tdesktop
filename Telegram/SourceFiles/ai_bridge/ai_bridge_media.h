/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

class HistoryItem;

namespace Main {
class Session;
} // namespace Main

namespace AiBridge {

struct MediaExportResult {
	bool ok = false;
	QString error;
	QString kind;
	QString path;
	QString mime;
	qint64 size = 0;
	QByteArray inlineImageBase64;
	QString inlineImageMime;
};

struct OcrResult {
	bool ok = false;
	QString error;
	QString text;
	QString path;
};

[[nodiscard]] QString MediaCacheDirectory();
void PruneMediaCacheDirectory();

void ResolveMediaAsync(
	not_null<Main::Session*> session,
	not_null<HistoryItem*> item,
	bool downloadIfNeeded,
	int maxSizeMb,
	bool inlineImage,
	Fn<void(MediaExportResult)> done);

void OcrMediaAsync(
	not_null<Main::Session*> session,
	not_null<HistoryItem*> item,
	Fn<void(OcrResult)> done);

} // namespace AiBridge
