/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

namespace AiBridge {

struct UpdateInfo {
	bool checked = false;
	bool checking = false;
	bool updateAvailable = false;
	QString currentTag;
	QString latestTag;
	QString releaseName;
	QString releaseNotes;
	QString htmlUrl;
	QString assetName;
	QString assetUrl;
	QString sha256Url;
	qint64 assetSize = 0;
	QString error;
};

[[nodiscard]] QString CurrentReleaseTag();
[[nodiscard]] QString ReleasesPageUrl();
[[nodiscard]] UpdateInfo LatestUpdateInfo();
[[nodiscard]] rpl::producer<> UpdateInfoChanges();

void ScheduleStartupUpdateCheck();
void CheckForUpdates(Fn<void(UpdateInfo)> done = nullptr);

// Downloads, verifies SHA-256 (when available), and installs the update
// (restarting Telegram automatically on macOS/Windows).
void DownloadAndInstallUpdate(
	const UpdateInfo &info,
	Fn<void(int percent, QString status)> progress,
	Fn<void(bool ok, QString message)> done);

} // namespace AiBridge
