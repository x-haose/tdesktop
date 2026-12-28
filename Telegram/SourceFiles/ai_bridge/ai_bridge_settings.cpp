/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_settings.h"

#include "core/application.h"
#include "core/core_settings.h"
#include "data/data_peer.h"
#include "data/data_user.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QStandardPaths>

namespace AiBridge {
namespace {

constexpr auto kPrefEnabled = std::string_view("ai_bridge.enabled");
constexpr auto kPrefPort = std::string_view("ai_bridge.port");
constexpr auto kPrefProtectOtp = std::string_view("ai_bridge.protect_otp");
constexpr auto kPrefAllowSendSaved = std::string_view(
	"ai_bridge.allow_send_saved");
constexpr auto kPrefAllowSendAny = std::string_view(
	"ai_bridge.allow_send_any");
constexpr auto kPrefAllowDeleteDeleted = std::string_view(
	"ai_bridge.allow_delete_deleted");
constexpr auto kPrefAllowDeleteAny = std::string_view(
	"ai_bridge.allow_delete_any");
constexpr auto kPrefSendWhitelist = std::string_view(
	"ai_bridge.send_whitelist");
constexpr auto kPrefExcludedPeers = std::string_view(
	"ai_bridge.excluded_peers");
constexpr auto kPrefAutoMarkdownPaste = std::string_view(
	"ai_bridge.auto_markdown_paste");
constexpr auto kPrefLocalSearchIndex = std::string_view(
	"ai_bridge.local_search_index");

constexpr auto kMaxAuditLogBytes = qint64(5 * 1024 * 1024);

[[nodiscard]] QStringList SplitPeerList(const QString &raw) {
	auto result = QStringList();
	for (const auto &part : raw.split(',', Qt::SkipEmptyParts)) {
		const auto trimmed = part.trimmed();
		if (!trimmed.isEmpty()) {
			result.push_back(trimmed);
		}
	}
	return result;
}

[[nodiscard]] bool PeerMatchesToken(
		not_null<PeerData*> peer,
		const QString &token) {
	const auto lower = token.toLower();
	if (lower == u"saved"_q || lower == u"me"_q) {
		return peer->isSelf();
	}
	const auto username = peer->username().toLower();
	if (!username.isEmpty()) {
		const auto stripped = lower.startsWith('@') ? lower.mid(1) : lower;
		if (stripped == username) {
			return true;
		}
	}
	bool ok = false;
	const auto numeric = token.toLongLong(&ok);
	if (ok) {
		if (uint64(numeric) == peer->id.value) {
			return true;
		}
		if (peer->isUser()
			&& uint64(numeric) == peerToUser(peer->id).bare) {
			return true;
		}
		if (peer->isChat()
			&& (uint64(std::abs(numeric)) == peerToChat(peer->id).bare)) {
			return true;
		}
		if (peer->isChannel()) {
			const auto bare = peerToChannel(peer->id).bare;
			if (uint64(std::abs(numeric)) == bare
				|| numeric == -1000000000000LL - qint64(bare)) {
				return true;
			}
		}
	}
	return false;
}

[[nodiscard]] bool PeerInList(
		not_null<PeerData*> peer,
		const QString &raw) {
	for (const auto &token : SplitPeerList(raw)) {
		if (PeerMatchesToken(peer, token)) {
			return true;
		}
	}
	return false;
}

} // namespace

bool Enabled() {
	return Core::App().settings().readPref<bool>(kPrefEnabled, true);
}

void SetEnabled(bool enabled) {
	Core::App().settings().writePref<bool>(kPrefEnabled, enabled);
	Core::App().saveSettingsDelayed();
}

int ConfiguredPort() {
	const auto port = Core::App().settings().readPref<int>(
		kPrefPort,
		kDefaultPort);
	return (port >= 1024 && port <= 65535) ? port : kDefaultPort;
}

void SetConfiguredPort(int port) {
	if (port >= 1024 && port <= 65535) {
		Core::App().settings().writePref<int>(kPrefPort, port);
		Core::App().saveSettingsDelayed();
	}
}

bool ProtectOtpPeer() {
	return Core::App().settings().readPref<bool>(kPrefProtectOtp, true);
}

void SetProtectOtpPeer(bool protect) {
	Core::App().settings().writePref<bool>(kPrefProtectOtp, protect);
	Core::App().saveSettingsDelayed();
}

bool AllowSendSavedMessages() {
	return Core::App().settings().readPref<bool>(kPrefAllowSendSaved, true);
}

void SetAllowSendSavedMessages(bool allow) {
	Core::App().settings().writePref<bool>(kPrefAllowSendSaved, allow);
	Core::App().saveSettingsDelayed();
}

bool AllowSendAnyPeer() {
	return Core::App().settings().readPref<bool>(kPrefAllowSendAny, false);
}

void SetAllowSendAnyPeer(bool allow) {
	Core::App().settings().writePref<bool>(kPrefAllowSendAny, allow);
	Core::App().saveSettingsDelayed();
}

bool AllowDeleteDeletedAccounts() {
	return Core::App().settings().readPref<bool>(
		kPrefAllowDeleteDeleted,
		true);
}

void SetAllowDeleteDeletedAccounts(bool allow) {
	Core::App().settings().writePref<bool>(kPrefAllowDeleteDeleted, allow);
	Core::App().saveSettingsDelayed();
}

bool AllowDeleteAnyChat() {
	return Core::App().settings().readPref<bool>(kPrefAllowDeleteAny, false);
}

void SetAllowDeleteAnyChat(bool allow) {
	Core::App().settings().writePref<bool>(kPrefAllowDeleteAny, allow);
	Core::App().saveSettingsDelayed();
}

QString SendWhitelistRaw() {
	return QString::fromUtf8(Core::App().settings().readPref<QByteArray>(
		kPrefSendWhitelist,
		QByteArray()));
}

void SetSendWhitelistRaw(const QString &value) {
	Core::App().settings().writePref<QByteArray>(
		kPrefSendWhitelist,
		value.toUtf8());
	Core::App().saveSettingsDelayed();
}

QString ExcludedPeersRaw() {
	return QString::fromUtf8(Core::App().settings().readPref<QByteArray>(
		kPrefExcludedPeers,
		QByteArray()));
}

void SetExcludedPeersRaw(const QString &value) {
	Core::App().settings().writePref<QByteArray>(
		kPrefExcludedPeers,
		value.toUtf8());
	Core::App().saveSettingsDelayed();
}

bool AutoMarkdownPasteEnabled() {
	return Core::App().settings().readPref<bool>(
		kPrefAutoMarkdownPaste,
		true);
}

void SetAutoMarkdownPasteEnabled(bool enabled) {
	Core::App().settings().writePref<bool>(kPrefAutoMarkdownPaste, enabled);
	Core::App().saveSettingsDelayed();
}

bool LocalSearchIndexEnabled() {
	return Core::App().settings().readPref<bool>(
		kPrefLocalSearchIndex,
		true);
}

void SetLocalSearchIndexEnabled(bool enabled) {
	Core::App().settings().writePref<bool>(kPrefLocalSearchIndex, enabled);
	Core::App().saveSettingsDelayed();
}

bool IsPeerExcluded(not_null<PeerData*> peer) {
	if (ProtectOtpPeer() && peer->isNotificationsUser()) {
		return true;
	}
	return PeerInList(peer, ExcludedPeersRaw());
}

bool CanSendToPeer(not_null<PeerData*> peer) {
	if (IsPeerExcluded(peer)) {
		return false;
	}
	if (AllowSendAnyPeer()) {
		return true;
	}
	if (AllowSendSavedMessages() && peer->isSelf()) {
		return true;
	}
	return PeerInList(peer, SendWhitelistRaw());
}

bool CanDeletePeer(not_null<PeerData*> peer) {
	if (peer->isSelf() || IsPeerExcluded(peer)) {
		return false;
	}
	if (AllowDeleteAnyChat()) {
		return true;
	}
	if (const auto user = peer->asUser()) {
		if (AllowDeleteDeletedAccounts() && user->isInaccessible()) {
			return true;
		}
	}
	return false;
}

void AuditLog(const QString &action, const QJsonObject &meta) {
	const auto path = cWorkingDir() + u"ai-bridge-audit.log"_q;
	if (QFileInfo::exists(path)
		&& QFileInfo(path).size() > kMaxAuditLogBytes) {
		const auto rotated = path + u".old"_q;
		QFile::remove(rotated);
		QFile::rename(path, rotated);
	}
	auto file = QFile(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Append)) {
		return;
	}
	auto row = meta;
	row.insert(
		u"ts"_q,
		QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
	row.insert(u"action"_q, action);
	auto line = QJsonDocument(row).toJson(QJsonDocument::Compact);
	line.append('\n');
	file.write(line);
}

QString RuntimeDiscoveryPath() {
	return cWorkingDir() + u"ai-bridge.json"_q;
}

QString GlobalDiscoveryPath() {
	const auto base = QDir::homePath() + u"/.config/tg-ai-bridge"_q;
	QDir().mkpath(base);
	return base + u"/runtime.json"_q;
}

QString BuildMcpConfigJson(const QString &url) {
	auto server = QJsonObject();
	server.insert(u"url"_q, url);
	auto servers = QJsonObject();
	servers.insert(u"telegram"_q, server);
	auto root = QJsonObject();
	root.insert(u"mcpServers"_q, servers);
	return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

QString BuildStdioConfigJson() {
	auto server = QJsonObject();
	server.insert(u"command"_q, QCoreApplication::applicationFilePath());
	auto args = QJsonArray();
	args.append(u"--mcp-stdio"_q);
	server.insert(u"args"_q, args);
	auto servers = QJsonObject();
	servers.insert(u"telegram"_q, server);
	auto root = QJsonObject();
	root.insert(u"mcpServers"_q, servers);
	return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

} // namespace AiBridge
