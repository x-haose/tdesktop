/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_updater.h"

#include "core/application.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QProcess>
#include <QtCore/QRegularExpression>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtGui/QDesktopServices>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <array>

#ifndef AI_BRIDGE_RELEASE_TAG
#define AI_BRIDGE_RELEASE_TAG "v7.5.4-ai.2"
#endif // AI_BRIDGE_RELEASE_TAG

#ifndef AI_BRIDGE_GITHUB_REPO
#define AI_BRIDGE_GITHUB_REPO "x-haose/tdesktop"
#endif // AI_BRIDGE_GITHUB_REPO

namespace AiBridge {
namespace {

struct ParsedTag {
	int major = 0;
	int minor = 0;
	int patch = 0;
	int rev = 0;
	bool valid = false;
};

[[nodiscard]] ParsedTag ParseTag(const QString &raw) {
	static const auto kRe = QRegularExpression(
		uR"(v?(\d+)\.(\d+)\.(\d+)(?:-[a-zA-Z]+\.(\d+))?)"_q);
	const auto m = kRe.match(raw.trimmed());
	if (!m.hasMatch()) {
		return {};
	}
	return ParsedTag{
		.major = m.captured(1).toInt(),
		.minor = m.captured(2).toInt(),
		.patch = m.captured(3).toInt(),
		.rev = m.captured(4).isEmpty() ? 0 : m.captured(4).toInt(),
		.valid = true,
	};
}

[[nodiscard]] bool IsNewerTag(const QString &latest, const QString &current) {
	if (latest.isEmpty() || latest == current) {
		return false;
	}
	const auto a = ParseTag(latest);
	const auto b = ParseTag(current);
	if (!a.valid || !b.valid) {
		return latest != current;
	}
	const auto ta = std::array{ a.major, a.minor, a.patch, a.rev };
	const auto tb = std::array{ b.major, b.minor, b.patch, b.rev };
	return ta > tb;
}

[[nodiscard]] QStringList PreferredAssetNames() {
#if defined Q_OS_MAC
#if defined Q_PROCESSOR_ARM_64 || defined __aarch64__
	return {
		u"Telegram-macos-arm64.zip"_q,
		u"Telegram-arm64.zip"_q,
	};
#else
	return {
		u"Telegram-macos-x64.zip"_q,
		u"Telegram-x64.zip"_q,
	};
#endif
#elif defined Q_OS_WIN
	return {
		u"Telegram-win64-portable.zip"_q,
		u"Telegram-win64.zip"_q,
	};
#else
	return {
		u"Telegram-linux-x64.tar.xz"_q,
		u"Telegram-linux-x64.zip"_q,
	};
#endif
}

[[nodiscard]] QString ComputeFileSha256(const QString &path) {
	auto file = QFile(path);
	if (!file.open(QIODevice::ReadOnly)) {
		return QString();
	}
	auto hash = QCryptographicHash(QCryptographicHash::Sha256);
	if (!hash.addData(&file)) {
		return QString();
	}
	return QString::fromLatin1(hash.result().toHex()).toLower();
}

[[nodiscard]] QString ParseExpectedSha256(const QByteArray &raw) {
	const auto text = QString::fromUtf8(raw).trimmed();
	const auto token = text.split(QRegularExpression(u"\\s+"_q)).value(0).trimmed().toLower();
	return (token.size() == 64) ? token : QString();
}

class UpdaterState final {
public:
	UpdaterState() {
		_info.currentTag = CurrentReleaseTag();
		_info.htmlUrl = ReleasesPageUrl();
	}

	[[nodiscard]] UpdateInfo info() const {
		return _info;
	}

	[[nodiscard]] rpl::producer<> changes() const {
		return _changes.events();
	}

	void check(Fn<void(UpdateInfo)> done) {
		if (_info.checking) {
			if (done) {
				_pendingCallbacks.push_back(std::move(done));
			}
			return;
		}
		_info.checking = true;
		_info.error.clear();
		if (done) {
			_pendingCallbacks.push_back(std::move(done));
		}
		_changes.fire({});

		const auto url = u"https://api.github.com/repos/%1/releases/latest"_q.arg(
			QString::fromLatin1(AI_BRIDGE_GITHUB_REPO));
		auto req = QNetworkRequest(QUrl(url));
		req.setRawHeader("Accept", "application/vnd.github+json");
		req.setRawHeader("User-Agent", "TelegramDesktop-AIBridge-Updater");
		req.setAttribute(
			QNetworkRequest::RedirectPolicyAttribute,
			QNetworkRequest::NoLessSafeRedirectPolicy);
		req.setTransferTimeout(15000);

		const auto reply = _nam.get(req);
		QObject::connect(reply, &QNetworkReply::finished, reply, [this, reply] {
			const auto raw = reply->readAll();
			const auto err = reply->error();
			const auto errStr = reply->errorString();
			reply->deleteLater();

			_info.checking = false;
			_info.checked = true;
			_info.currentTag = CurrentReleaseTag();
			if (err != QNetworkReply::NoError) {
				_info.error = errStr;
				finishCheck();
				return;
			}
			const auto doc = QJsonDocument::fromJson(raw);
			if (!doc.isObject()) {
				_info.error = u"Invalid response from GitHub API"_q;
				finishCheck();
				return;
			}
			const auto obj = doc.object();
			_info.latestTag = obj.value(u"tag_name"_q).toString().trimmed();
			_info.releaseName = obj.value(u"name"_q).toString().trimmed();
			_info.releaseNotes = obj.value(u"body"_q).toString().trimmed();
			_info.htmlUrl = obj.value(u"html_url"_q).toString(ReleasesPageUrl());
			_info.updateAvailable = IsNewerTag(_info.latestTag, _info.currentTag);

			_info.assetName.clear();
			_info.assetUrl.clear();
			_info.sha256Url.clear();
			_info.assetSize = 0;

			const auto preferred = PreferredAssetNames();
			const auto assets = obj.value(u"assets"_q).toArray();
			for (const auto &want : preferred) {
				for (const auto &v : assets) {
					const auto a = v.toObject();
					if (a.value(u"name"_q).toString() == want) {
						_info.assetName = want;
						_info.assetUrl = a.value(u"browser_download_url"_q).toString();
						_info.assetSize = a.value(u"size"_q).toInteger();
						break;
					}
				}
				if (!_info.assetUrl.isEmpty()) {
					break;
				}
			}
			if (!_info.assetName.isEmpty()) {
				const auto shaName = _info.assetName + u".sha256"_q;
				for (const auto &v : assets) {
					const auto a = v.toObject();
					if (a.value(u"name"_q).toString() == shaName) {
						_info.sha256Url = a.value(u"browser_download_url"_q).toString();
						break;
					}
				}
			}
			finishCheck();
		});
	}

	void downloadAndInstall(
			const UpdateInfo &info,
			Fn<void(int, QString)> progress,
			Fn<void(bool, QString)> done) {
		if (info.assetUrl.isEmpty()) {
			QDesktopServices::openUrl(QUrl(
				info.htmlUrl.isEmpty() ? ReleasesPageUrl() : info.htmlUrl));
			if (done) {
				done(true, u"Opened GitHub Releases page in browser"_q);
			}
			return;
		}
		if (_downloading) {
			if (done) {
				done(false, u"Update download already in progress"_q);
			}
			return;
		}
		_downloading = true;

		const auto dir = QDir::tempPath()
			+ u"/tg-ai-update/%1"_q.arg(
				info.latestTag.isEmpty() ? u"latest"_q : info.latestTag);
		QDir().mkpath(dir);
		const auto archivePath = dir + '/' + info.assetName;
		QFile::remove(archivePath);

		auto file = std::make_shared<QFile>(archivePath);
		if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			_downloading = false;
			if (done) {
				done(false, u"Cannot write update archive to %1"_q.arg(archivePath));
			}
			return;
		}

		auto req = QNetworkRequest(QUrl(info.assetUrl));
		req.setRawHeader("User-Agent", "TelegramDesktop-AIBridge-Updater");
		req.setAttribute(
			QNetworkRequest::RedirectPolicyAttribute,
			QNetworkRequest::NoLessSafeRedirectPolicy);

		if (progress) {
			progress(0, u"Downloading %1..."_q.arg(info.assetName));
		}
		const auto reply = _nam.get(req);
		QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply, file] {
			file->write(reply->readAll());
		});
		QObject::connect(
			reply,
			&QNetworkReply::downloadProgress,
			reply,
			[progress](qint64 received, qint64 total) {
				if (progress && total > 0) {
					const auto pct = int((received * 100) / total);
					progress(pct, u"Downloading... %1%"_q.arg(pct));
				}
			});
		QObject::connect(
			reply,
			&QNetworkReply::finished,
			reply,
			[this, reply, file, info, dir, archivePath, progress, done] {
				file->write(reply->readAll());
				file->flush();
				file->close();
				const auto err = reply->error();
				const auto errStr = reply->errorString();
				reply->deleteLater();
				if (err != QNetworkReply::NoError) {
					_downloading = false;
					if (done) {
						done(false, u"Download failed: %1"_q.arg(errStr));
					}
					return;
				}
				if (info.sha256Url.isEmpty()) {
					applyDownloadedArchive(dir, archivePath, progress, done);
					return;
				}
				if (progress) {
					progress(100, u"Verifying SHA-256..."_q);
				}
				auto shaReq = QNetworkRequest(QUrl(info.sha256Url));
				shaReq.setRawHeader("User-Agent", "TelegramDesktop-AIBridge-Updater");
				shaReq.setAttribute(
					QNetworkRequest::RedirectPolicyAttribute,
					QNetworkRequest::NoLessSafeRedirectPolicy);
				shaReq.setTransferTimeout(15000);
				const auto shaReply = _nam.get(shaReq);
				QObject::connect(
					shaReply,
					&QNetworkReply::finished,
					shaReply,
					[this, shaReply, dir, archivePath, progress, done] {
						const auto raw = shaReply->readAll();
						const auto err = shaReply->error();
						shaReply->deleteLater();
						if (err == QNetworkReply::NoError) {
							const auto expected = ParseExpectedSha256(raw);
							const auto actual = ComputeFileSha256(archivePath);
							if (!expected.isEmpty() && expected != actual) {
								_downloading = false;
								QFile::remove(archivePath);
								if (done) {
									done(false, u"SHA-256 verification failed"_q);
								}
								return;
							}
						}
						applyDownloadedArchive(dir, archivePath, progress, done);
					});
			});
	}

private:
	void finishCheck() {
		_changes.fire({});
		auto callbacks = std::move(_pendingCallbacks);
		_pendingCallbacks.clear();
		for (auto &cb : callbacks) {
			if (cb) {
				cb(_info);
			}
		}
	}

	void applyDownloadedArchive(
			const QString &dir,
			const QString &archivePath,
			Fn<void(int, QString)> progress,
			Fn<void(bool, QString)> done) {
#if defined Q_OS_MAC
		if (progress) {
			progress(100, u"Extracting Telegram.app..."_q);
		}
		const auto extractDir = dir + u"/extracted"_q;
		QDir(extractDir).removeRecursively();
		QDir().mkpath(extractDir);
		const auto rc = QProcess::execute(
			u"/usr/bin/ditto"_q,
			{ u"-x"_q, u"-k"_q, archivePath, extractDir });
		const auto newApp = extractDir + u"/Telegram.app"_q;
		if (rc != 0 || !QDir(newApp).exists()) {
			_downloading = false;
			if (done) {
				done(false, u"Failed to extract update archive"_q);
			}
			return;
		}
		// Resolve running .app bundle path (.../Telegram.app/Contents/MacOS/Telegram).
		const auto exePath = QCoreApplication::applicationFilePath();
		auto targetApp = QFileInfo(exePath).dir().absolutePath(); // .../Contents/MacOS
		targetApp = QFileInfo(targetApp).dir().absolutePath();    // .../Contents
		targetApp = QFileInfo(targetApp).dir().absolutePath();    // .../Telegram.app
		if (!targetApp.endsWith(u".app"_q)) {
			targetApp = u"/Applications/Telegram.app"_q;
		}
		const auto scriptPath = dir + u"/apply_update.sh"_q;
		auto script = QFile(scriptPath);
		if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			_downloading = false;
			if (done) {
				done(false, u"Cannot create updater helper script"_q);
			}
			return;
		}
		const auto pid = qint64(QCoreApplication::applicationPid());
		const auto sh = uR"(#!/bin/sh
PID=%1
NEW_APP="%2"
TARGET_APP="%3"
while kill -0 "$PID" 2>/dev/null; do
  sleep 0.3
done
rm -rf "$TARGET_APP.old"
mv "$TARGET_APP" "$TARGET_APP.old" 2>/dev/null || true
if /usr/bin/ditto "$NEW_APP" "$TARGET_APP"; then
  rm -rf "$TARGET_APP.old"
  /usr/bin/xattr -dr com.apple.quarantine "$TARGET_APP" 2>/dev/null || true
  /usr/bin/open "$TARGET_APP"
else
  mv "$TARGET_APP.old" "$TARGET_APP" 2>/dev/null || true
fi
)"_q.arg(pid).arg(newApp, targetApp);
		script.write(sh.toUtf8());
		script.close();
		script.setPermissions(
			QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

		QProcess::startDetached(u"/bin/sh"_q, { scriptPath });
		_downloading = false;
		if (done) {
			done(true, u"Restarting to apply update..."_q);
		}
		QTimer::singleShot(400, QCoreApplication::instance(), [] {
			Core::Quit();
		});
#elif defined Q_OS_WIN
		const auto extractDir = dir + u"/extracted"_q;
		QDir(extractDir).removeRecursively();
		QDir().mkpath(extractDir);
		const auto rc = QProcess::execute(
			u"powershell"_q,
			{
				u"-NoProfile"_q,
				u"-Command"_q,
				u"Expand-Archive -LiteralPath '%1' -DestinationPath '%2' -Force"_q
					.arg(archivePath, extractDir),
			});
		if (rc != 0) {
			_downloading = false;
			if (done) {
				done(false, u"Failed to extract Windows update archive"_q);
			}
			return;
		}
		const auto targetDir = QCoreApplication::applicationDirPath();
		const auto exePath = QCoreApplication::applicationFilePath();
		const auto pid = qint64(QCoreApplication::applicationPid());
		const auto batPath = dir + u"/apply_update.cmd"_q;
		auto bat = QFile(batPath);
		if (!bat.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			_downloading = false;
			if (done) {
				done(false, u"Cannot create updater batch script"_q);
			}
			return;
		}
		const auto cmd = u"@echo off\r\n"
			":wait\r\n"
			"tasklist /FI \"PID eq %1\" | find \"%1\" >nul && (timeout /t 1 /nobreak >nul & goto wait)\r\n"
			"xcopy /E /Y /I \"%2\\*\" \"%3\\\" >nul\r\n"
			"start \"\" \"%4\"\r\n"_q
			.arg(pid)
			.arg(QDir::toNativeSeparators(extractDir))
			.arg(QDir::toNativeSeparators(targetDir))
			.arg(QDir::toNativeSeparators(exePath));
		bat.write(cmd.toUtf8());
		bat.close();
		QProcess::startDetached(u"cmd.exe"_q, { u"/C"_q, batPath });
		_downloading = false;
		if (done) {
			done(true, u"Restarting to apply update..."_q);
		}
		QTimer::singleShot(400, QCoreApplication::instance(), [] {
			Core::Quit();
		});
#else
		_downloading = false;
		QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
		if (done) {
			done(true, u"Downloaded update archive to %1"_q.arg(archivePath));
		}
#endif
	}

	QNetworkAccessManager _nam;
	UpdateInfo _info;
	bool _downloading = false;
	std::vector<Fn<void(UpdateInfo)>> _pendingCallbacks;
	rpl::event_stream<> _changes;
};

[[nodiscard]] UpdaterState &GlobalUpdater() {
	static auto instance = UpdaterState();
	return instance;
}

} // namespace

QString CurrentReleaseTag() {
	return QString::fromLatin1(AI_BRIDGE_RELEASE_TAG);
}

QString ReleasesPageUrl() {
	return u"https://github.com/%1/releases"_q.arg(
		QString::fromLatin1(AI_BRIDGE_GITHUB_REPO));
}

UpdateInfo LatestUpdateInfo() {
	return GlobalUpdater().info();
}

rpl::producer<> UpdateInfoChanges() {
	return GlobalUpdater().changes();
}

void ScheduleStartupUpdateCheck() {
	QTimer::singleShot(12000, QCoreApplication::instance(), [] {
		CheckForUpdates();
	});
}

void CheckForUpdates(Fn<void(UpdateInfo)> done) {
	GlobalUpdater().check(std::move(done));
}

void DownloadAndInstallUpdate(
		const UpdateInfo &info,
		Fn<void(int percent, QString status)> progress,
		Fn<void(bool ok, QString message)> done) {
	GlobalUpdater().downloadAndInstall(
		info,
		std::move(progress),
		std::move(done));
}

} // namespace AiBridge
