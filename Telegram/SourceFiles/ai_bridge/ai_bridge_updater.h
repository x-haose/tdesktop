/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>
#include <rpl/producer.h>

namespace AiBridge {

struct UpdateInfo {
	bool checked = false;
	bool checking = false;
	bool updateAvailable = false;
	bool downloading = false;
	bool readyToInstall = false;
	int downloadPercent = 0;
	QString downloadStatus;
	QString stagedDir;
	QString stagedArchivePath;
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
[[nodiscard]] QString UpdateChannelUsername();
[[nodiscard]] QString UpdateChannelUrl();
[[nodiscard]] UpdateInfo LatestUpdateInfo();
[[nodiscard]] rpl::producer<> UpdateInfoChanges();

// Schedules startup (+12s), 30-minute periodic (zero-rate-limit HEAD + ETag),
// and sleep/wake resume update checks.
void ScheduleStartupUpdateCheck();

// Checks GitHub Releases (uses zero-rate-limit HEAD + ETag unless forceFullApi).
// When cAutoUpdate() is enabled and a newer release is found, silently
// pre-downloads and SHA-256 verifies the archive in the background.
void CheckForUpdates(
	Fn<void(UpdateInfo)> done = nullptr,
	bool forceFullApi = false);

// Instant 1-second MTProto push hook: called when a new message arrives in the
// official update channel (@x_haose_tg_ai). Triggers immediate check if newer.
void NotifyChannelReleaseHint(const QString &messageText);

// Downloads (or attaches to in-progress / already-verified staged download),
// verifies SHA-256, and swaps + restarts Telegram automatically on macOS/Win.
void DownloadAndInstallUpdate(
	const UpdateInfo &info,
	Fn<void(int percent, QString status)> progress,
	Fn<void(bool ok, QString message)> done);

} // namespace AiBridge
