/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QJsonObject>
#include <QtCore/QString>
#include <vector>

namespace AiBridge {

struct PersonaConfig {
	QString mode = u"smart"_q; // "smart" | "default" | "custom"
	bool combineCustomWithSmart = true;
	QString customPrompt;
	QJsonObject perChatOverrides;
};

[[nodiscard]] QString PersonaConfigPath();
[[nodiscard]] PersonaConfig ReadPersonaConfig();
[[nodiscard]] bool SavePersonaConfig(const PersonaConfig &config);
[[nodiscard]] QJsonObject SerializePersonaConfig(const PersonaConfig &config);
[[nodiscard]] QString ResolveChatPersonaOverride(
	const PersonaConfig &config,
	qint64 chatId,
	const QString &username,
	const QString &title);
[[nodiscard]] rpl::producer<> PersonaChanges();

enum class AiClientKind {
	Antigravity,
	ClaudeCode,
	Cursor,
	Codex,
	ClaudeDesktop,
};

struct AiClientStatus {
	AiClientKind kind = AiClientKind::Antigravity;
	QString name;
	QString targetPath;
	bool appDetected = false;
	bool installed = false;
};

struct InstallResult {
	bool ok = false;
	QString message;
	QString path;
};

[[nodiscard]] std::vector<AiClientStatus> DetectAiClients();
[[nodiscard]] InstallResult InstallForClient(AiClientKind kind);
[[nodiscard]] InstallResult UninstallForClient(AiClientKind kind);

} // namespace AiBridge
