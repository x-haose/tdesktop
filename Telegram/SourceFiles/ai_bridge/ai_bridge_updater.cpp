/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_updater.h"

#include "core/application.h"
#include "core/core_settings.h"
#include "mtproto/mtproto_proxy_data.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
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
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <array>

#ifndef AI_BRIDGE_RELEASE_TAG
#define AI_BRIDGE_RELEASE_TAG "v7.5.4-ai.4"
#endif // AI_BRIDGE_RELEASE_TAG

#ifndef AI_BRIDGE_GITHUB_REPO
#define AI_BRIDGE_GITHUB_REPO "x-haose/tdesktop"
#endif // AI_BRIDGE_GITHUB_REPO

#ifndef AI_BRIDGE_UPDATE_CHANNEL
#define AI_BRIDGE_UPDATE_CHANNEL "x_haose_tg_ai"
#endif // AI_BRIDGE_UPDATE_CHANNEL

namespace AiBridge {
namespace {

constexpr auto kStartupCheckDelayMs = 12 * 1000;
constexpr auto kPeriodicCheckIntervalMs = 30 * 60 * 1000; // 30 minutes
constexpr auto kWakeHeartbeatIntervalMs = 60 * 1000;      // 1 minute
constexpr auto kWakeJumpThresholdSecs = qint64(180);      // >3 min jump = system woke
constexpr auto kAutoCheckThrottleSecs = qint64(10 * 60);  // 10 min throttle for wake checks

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

[[nodiscard]] QString ExtractNewestTagFromText(const QString &text) {
	static const auto kRe = QRegularExpression(
		uR"(\b(v\d+\.\d+\.\d+(?:-[a-zA-Z]+\.\d+)?)\b)"_q);
	auto best = QString();
	auto it = kRe.globalMatch(text);
	while (it.hasNext()) {
		const auto cand = it.next().captured(1);
		if (best.isEmpty() || IsNewerTag(cand, best)) {
			best = cand;
		}
	}
	return best;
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

void ApplyTelegramProxy(QNetworkAccessManager &nam) {
	if (!Core::IsAppLaunched()) {
		return;
	}
	const auto &proxySettings = Core::App().settings().proxy();
	const auto mode = proxySettings.settings();
	if (mode == MTP::ProxyData::Settings::Enabled) {
		const auto selected = proxySettings.selected();
		if (selected.type == MTP::ProxyData::Type::Socks5
			|| selected.type == MTP::ProxyData::Type::Http) {
			nam.setProxy(MTP::ToNetworkProxy(selected));
			return;
		}
	} else if (mode == MTP::ProxyData::Settings::Disabled) {
		nam.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
		return;
	}
	nam.setProxy(QNetworkProxy(QNetworkProxy::DefaultProxy));
}

[[nodiscard]] QString StageDirForTag(const QString &tag) {
	return QDir::tempPath()
		+ u"/tg-ai-update/%1"_q.arg(tag.isEmpty() ? u"latest"_q : tag);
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

	void scheduleChecks() {
		if (_scheduled) {
			return;
		}
		_scheduled = true;
		_lastHeartbeatSecs = QDateTime::currentSecsSinceEpoch();

		// 1. Startup silent check (+12s).
		QTimer::singleShot(kStartupCheckDelayMs, QCoreApplication::instance(), [this] {
			if (cAutoUpdate()) {
				check(nullptr, false);
			}
		});

		// 2. Periodic zero-rate-limit check (every 30 min via HEAD + ETag).
		auto *periodic = new QTimer(QCoreApplication::instance());
		periodic->setInterval(kPeriodicCheckIntervalMs);
		QObject::connect(periodic, &QTimer::timeout, periodic, [this] {
			if (cAutoUpdate()) {
				check(nullptr, false);
			}
		});
		periodic->start();

		// 3. System sleep/wake clock-jump detector (1-min heartbeat).
		auto *heartbeat = new QTimer(QCoreApplication::instance());
		heartbeat->setInterval(kWakeHeartbeatIntervalMs);
		QObject::connect(heartbeat, &QTimer::timeout, heartbeat, [this] {
			const auto now = QDateTime::currentSecsSinceEpoch();
			const auto delta = now - _lastHeartbeatSecs;
			_lastHeartbeatSecs = now;
			if (delta > kWakeJumpThresholdSecs
				&& cAutoUpdate()
				&& (now - _lastCheckSecs >= kAutoCheckThrottleSecs)) {
				QTimer::singleShot(6000, QCoreApplication::instance(), [this] {
					if (cAutoUpdate()) {
						check(nullptr, false);
					}
				});
			}
		});
		heartbeat->start();
	}

	void notifyChannelHint(const QString &text) {
		const auto tag = ExtractNewestTagFromText(text);
		if (tag.isEmpty() || !IsNewerTag(tag, CurrentReleaseTag())) {
			return;
		}
		const auto now = QDateTime::currentSecsSinceEpoch();
		if (tag == _lastHintTag && (now - _lastHintSecs) < 60) {
			return;
		}
		if (_info.readyToInstall && _info.latestTag == tag) {
			return;
		}
		_lastHintTag = tag;
		_lastHintSecs = now;
		// Instant 1-second MTProto push triggered! Fetch full GitHub release now.
		check(nullptr, true);
	}

	void check(Fn<void(UpdateInfo)> done, bool forceFullApi) {
		if (_info.checking) {
			if (done) {
				_pendingCallbacks.push_back(std::move(done));
			}
			return;
		}
		_info.checking = true;
		_info.error.clear();
		_lastCheckSecs = QDateTime::currentSecsSinceEpoch();
		if (done) {
			_pendingCallbacks.push_back(std::move(done));
		}
		_changes.fire({});

		ApplyTelegramProxy(_nam);

		if (!forceFullApi) {
			// Zero-rate-limit preflight: HEAD /releases/latest returns 302 Location
			// with the exact latest tag without touching GitHub's 60/hr API quota!
			const auto headUrl = u"https://github.com/%1/releases/latest"_q.arg(
				QString::fromLatin1(AI_BRIDGE_GITHUB_REPO));
			auto headReq = QNetworkRequest(QUrl(headUrl));
			headReq.setRawHeader("User-Agent", "TelegramDesktop-AIBridge-Updater");
			headReq.setAttribute(
				QNetworkRequest::RedirectPolicyAttribute,
				QNetworkRequest::ManualRedirectPolicy);
			headReq.setTransferTimeout(10000);

			const auto headReply = _nam.head(headReq);
			QObject::connect(headReply, &QNetworkReply::finished, headReply, [this, headReply] {
				const auto location = headReply->header(QNetworkRequest::LocationHeader)
					.toUrl()
					.toString();
				const auto status = headReply->attribute(
					QNetworkRequest::HttpStatusCodeAttribute).toInt();
				headReply->deleteLater();

				if (status >= 300 && status < 400 && location.contains(u"/tag/"_q)) {
					const auto tag = location.section(u"/tag/"_q, 1).section('?', 0, 0).trimmed();
					if (!tag.isEmpty() && !IsNewerTag(tag, CurrentReleaseTag())) {
						_info.checking = false;
						_info.checked = true;
						_info.currentTag = CurrentReleaseTag();
						_info.latestTag = tag;
						_info.updateAvailable = false;
						finishCheck();
						return;
					}
				}
				fetchLatestReleaseApi();
			});
			return;
		}

		fetchLatestReleaseApi();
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

		// Fast path: already pre-downloaded & SHA-256 verified in the background!
		if (_info.readyToInstall
			&& _info.latestTag == info.latestTag
			&& !_info.stagedArchivePath.isEmpty()
			&& QFileInfo::exists(_info.stagedArchivePath)) {
			applyDownloadedArchive(
				_info.stagedDir,
				_info.stagedArchivePath,
				progress,
				done);
			return;
		}

		// Attach path: background pre-download is already running for this tag!
		if (_downloading) {
			if (progress) {
				_installProgressCallbacks.push_back(std::move(progress));
			}
			if (done) {
				_installDoneCallbacks.push_back(std::move(done));
			}
			_installOnDownloadComplete = true;
			if (!_installProgressCallbacks.empty()) {
				_installProgressCallbacks.back()(
					_info.downloadPercent,
					_info.downloadStatus.isEmpty()
						? u"Downloading... %1%"_q.arg(_info.downloadPercent)
						: _info.downloadStatus);
			}
			return;
		}

		if (progress) {
			_installProgressCallbacks.push_back(std::move(progress));
		}
		if (done) {
			_installDoneCallbacks.push_back(std::move(done));
		}
		_installOnDownloadComplete = true;
		startDownload(info);
	}

private:
	void fetchLatestReleaseApi() {
		ApplyTelegramProxy(_nam);
		const auto url = u"https://api.github.com/repos/%1/releases/latest"_q.arg(
			QString::fromLatin1(AI_BRIDGE_GITHUB_REPO));
		auto req = QNetworkRequest(QUrl(url));
		req.setRawHeader("Accept", "application/vnd.github+json");
		req.setRawHeader("User-Agent", "TelegramDesktop-AIBridge-Updater");
		if (!_etag.isEmpty()) {
			req.setRawHeader("If-None-Match", _etag);
		}
		req.setAttribute(
			QNetworkRequest::RedirectPolicyAttribute,
			QNetworkRequest::NoLessSafeRedirectPolicy);
		req.setTransferTimeout(15000);

		const auto reply = _nam.get(req);
		QObject::connect(reply, &QNetworkReply::finished, reply, [this, reply] {
			const auto status = reply->attribute(
				QNetworkRequest::HttpStatusCodeAttribute).toInt();
			const auto newEtag = reply->rawHeader("ETag");
			const auto raw = reply->readAll();
			const auto err = reply->error();
			const auto errStr = reply->errorString();
			reply->deleteLater();

			_info.checking = false;
			_info.checked = true;
			_info.currentTag = CurrentReleaseTag();

			if (status == 304) {
				// Not modified (0 API quota consumed!) — reuse cached _info.
				maybeStartBackgroundPreDownload();
				finishCheck();
				return;
			}
			if (err != QNetworkReply::NoError) {
				_info.error = errStr;
				finishCheck();
				return;
			}
			if (!newEtag.isEmpty()) {
				_etag = newEtag;
			}
			const auto doc = QJsonDocument::fromJson(raw);
			if (!doc.isObject()) {
				_info.error = u"Invalid response from GitHub API"_q;
				finishCheck();
				return;
			}
			const auto obj = doc.object();
			const auto prevTag = _info.latestTag;
			_info.latestTag = obj.value(u"tag_name"_q).toString().trimmed();
			_info.releaseName = obj.value(u"name"_q).toString().trimmed();
			_info.releaseNotes = obj.value(u"body"_q).toString().trimmed();
			_info.htmlUrl = obj.value(u"html_url"_q).toString(ReleasesPageUrl());
			_info.updateAvailable = IsNewerTag(_info.latestTag, _info.currentTag);

			if (prevTag != _info.latestTag) {
				_info.readyToInstall = false;
				_info.stagedDir.clear();
				_info.stagedArchivePath.clear();
			}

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

			maybeStartBackgroundPreDownload();
			finishCheck();
		});
	}

	void maybeStartBackgroundPreDownload() {
		if (!_info.updateAvailable
			|| _info.assetUrl.isEmpty()
			|| _info.assetName.isEmpty()
			|| !cAutoUpdate()) {
			return;
		}
		// Check if already verified on disk from an earlier run.
		const auto dir = StageDirForTag(_info.latestTag);
		const auto archivePath = dir + '/' + _info.assetName;
		const auto markerPath = archivePath + u".verified"_q;
		if (QFileInfo::exists(archivePath) && QFileInfo::exists(markerPath)) {
			_info.readyToInstall = true;
			_info.downloading = false;
			_info.downloadPercent = 100;
			_info.stagedDir = dir;
			_info.stagedArchivePath = archivePath;
			return;
		}
		if (!_downloading && !_info.readyToInstall) {
			_installOnDownloadComplete = false;
			startDownload(_info);
		}
	}

	void startDownload(const UpdateInfo &info) {
		_downloading = true;
		_info.downloading = true;
		_info.readyToInstall = false;
		_info.downloadPercent = 0;
		_info.downloadStatus = u"Downloading %1..."_q.arg(info.assetName);
		_lastEmittedPercent = -1;
		_changes.fire({});

		ApplyTelegramProxy(_nam);

		const auto dir = StageDirForTag(info.latestTag);
		QDir().mkpath(dir);
		const auto archivePath = dir + '/' + info.assetName;
		const auto markerPath = archivePath + u".verified"_q;
		QFile::remove(archivePath);
		QFile::remove(markerPath);

		auto file = std::make_shared<QFile>(archivePath);
		if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			failDownload(u"Cannot write update archive to %1"_q.arg(archivePath));
			return;
		}

		auto req = QNetworkRequest(QUrl(info.assetUrl));
		req.setRawHeader("User-Agent", "TelegramDesktop-AIBridge-Updater");
		req.setAttribute(
			QNetworkRequest::RedirectPolicyAttribute,
			QNetworkRequest::NoLessSafeRedirectPolicy);

		emitProgress(0, _info.downloadStatus);
		const auto reply = _nam.get(req);
		QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply, file] {
			file->write(reply->readAll());
		});
		QObject::connect(
			reply,
			&QNetworkReply::downloadProgress,
			reply,
			[this](qint64 received, qint64 total) {
				if (total > 0) {
					const auto pct = int((received * 100) / total);
					_info.downloadPercent = pct;
					_info.downloadStatus = u"Downloading... %1%"_q.arg(pct);
					emitProgress(pct, _info.downloadStatus);
					if (pct == 100 || pct - _lastEmittedPercent >= 5) {
						_lastEmittedPercent = pct;
						_changes.fire({});
					}
				}
			});
		QObject::connect(
			reply,
			&QNetworkReply::finished,
			reply,
			[this, reply, file, info, dir, archivePath, markerPath] {
				file->write(reply->readAll());
				file->flush();
				file->close();
				const auto err = reply->error();
				const auto errStr = reply->errorString();
				reply->deleteLater();
				if (err != QNetworkReply::NoError) {
					QFile::remove(archivePath);
					failDownload(u"Download failed: %1"_q.arg(errStr));
					return;
				}
				if (info.sha256Url.isEmpty()) {
					markVerifiedAndFinish(dir, archivePath, markerPath);
					return;
				}
				_info.downloadPercent = 100;
				_info.downloadStatus = u"Verifying SHA-256..."_q;
				emitProgress(100, _info.downloadStatus);
				_changes.fire({});

				ApplyTelegramProxy(_nam);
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
					[this, shaReply, dir, archivePath, markerPath] {
						const auto raw = shaReply->readAll();
						const auto err = shaReply->error();
						shaReply->deleteLater();
						if (err == QNetworkReply::NoError) {
							const auto expected = ParseExpectedSha256(raw);
							const auto actual = ComputeFileSha256(archivePath);
							if (!expected.isEmpty() && expected != actual) {
								QFile::remove(archivePath);
								failDownload(u"SHA-256 verification failed"_q);
								return;
							}
						}
						markVerifiedAndFinish(dir, archivePath, markerPath);
					});
			});
	}

	void markVerifiedAndFinish(
			const QString &dir,
			const QString &archivePath,
			const QString &markerPath) {
		auto marker = QFile(markerPath);
		if (marker.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			marker.write("ok\n");
			marker.close();
		}
		_downloading = false;
		_info.downloading = false;
		_info.readyToInstall = true;
		_info.downloadPercent = 100;
		_info.downloadStatus = u"Ready to install"_q;
		_info.stagedDir = dir;
		_info.stagedArchivePath = archivePath;
		_changes.fire({});

		if (_installOnDownloadComplete) {
			_installOnDownloadComplete = false;
			auto progCbs = std::move(_installProgressCallbacks);
			auto doneCbs = std::move(_installDoneCallbacks);
			_installProgressCallbacks.clear();
			_installDoneCallbacks.clear();
			applyDownloadedArchive(
				dir,
				archivePath,
				[progCbs](int p, QString msg) {
					for (const auto &cb : progCbs) {
						if (cb) cb(p, msg);
					}
				},
				[doneCbs](bool ok, QString msg) {
					for (const auto &cb : doneCbs) {
						if (cb) cb(ok, msg);
					}
				});
		}
	}

	void emitProgress(int pct, const QString &msg) {
		for (const auto &cb : _installProgressCallbacks) {
			if (cb) cb(pct, msg);
		}
	}

	void failDownload(const QString &reason) {
		_downloading = false;
		_info.downloading = false;
		_info.downloadStatus = reason;
		_installOnDownloadComplete = false;
		_installProgressCallbacks.clear();
		auto doneCbs = std::move(_installDoneCallbacks);
		_installDoneCallbacks.clear();
		_changes.fire({});
		for (const auto &cb : doneCbs) {
			if (cb) cb(false, reason);
		}
	}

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
			if (done) {
				done(false, u"Failed to extract update archive"_q);
			}
			return;
		}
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
		if (done) {
			done(true, u"Restarting to apply update..."_q);
		}
		QTimer::singleShot(300, QCoreApplication::instance(), [] {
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
			if (done) {
				done(false, u"Failed to extract Windows update archive"_q);
			}
			return;
		}
		// Portable archive wraps payload under Telegram\ (Telegram.exe + modules\x64\*).
		const auto nestedRoot = extractDir + u"/Telegram"_q;
		const auto copySource = QFileInfo::exists(nestedRoot + u"/Telegram.exe"_q)
			? nestedRoot
			: extractDir;
		const auto targetDir = QCoreApplication::applicationDirPath();
		const auto exePath = QCoreApplication::applicationFilePath();
		const auto pid = qint64(QCoreApplication::applicationPid());
		const auto batPath = dir + u"/apply_update.cmd"_q;
		auto bat = QFile(batPath);
		if (!bat.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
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
			.arg(QDir::toNativeSeparators(copySource))
			.arg(QDir::toNativeSeparators(targetDir))
			.arg(QDir::toNativeSeparators(exePath));
		bat.write(cmd.toUtf8());
		bat.close();
		QProcess::startDetached(u"cmd.exe"_q, { u"/C"_q, batPath });
		if (done) {
			done(true, u"Restarting to apply update..."_q);
		}
		QTimer::singleShot(300, QCoreApplication::instance(), [] {
			Core::Quit();
		});
#else
		QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
		if (done) {
			done(true, u"Downloaded update archive to %1"_q.arg(archivePath));
		}
#endif
	}

	QNetworkAccessManager _nam;
	UpdateInfo _info;
	QByteArray _etag;
	bool _scheduled = false;
	bool _downloading = false;
	bool _installOnDownloadComplete = false;
	int _lastEmittedPercent = -1;
	qint64 _lastHeartbeatSecs = 0;
	qint64 _lastCheckSecs = 0;
	qint64 _lastHintSecs = 0;
	QString _lastHintTag;
	std::vector<Fn<void(UpdateInfo)>> _pendingCallbacks;
	std::vector<Fn<void(int, QString)>> _installProgressCallbacks;
	std::vector<Fn<void(bool, QString)>> _installDoneCallbacks;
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

QString UpdateChannelUsername() {
	return QString::fromLatin1(AI_BRIDGE_UPDATE_CHANNEL);
}

QString UpdateChannelUrl() {
	return u"https://t.me/%1"_q.arg(UpdateChannelUsername());
}

UpdateInfo LatestUpdateInfo() {
	return GlobalUpdater().info();
}

rpl::producer<> UpdateInfoChanges() {
	return GlobalUpdater().changes();
}

void ScheduleStartupUpdateCheck() {
	GlobalUpdater().scheduleChecks();
}

void CheckForUpdates(Fn<void(UpdateInfo)> done, bool forceFullApi) {
	GlobalUpdater().check(std::move(done), forceFullApi);
}

void NotifyChannelReleaseHint(const QString &messageText) {
	GlobalUpdater().notifyChannelHint(messageText);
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
