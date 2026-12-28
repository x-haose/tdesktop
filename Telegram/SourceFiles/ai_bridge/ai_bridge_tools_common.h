/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ai_bridge/ai_bridge_tools.h"
#include "api/api_common.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QString>
#include <QtCore/QStringList>

class History;
class HistoryItem;

namespace Main {
class Account;
class Session;
} // namespace Main

namespace MTP {
class Error;
} // namespace MTP

namespace AiBridge::Detail {

struct ResolvedAccount {
	int index = 0;
	not_null<Main::Account*> account;
	not_null<Main::Session*> session;
};

[[nodiscard]] QString CheckRateLimit(not_null<Main::Session*> session);
void RecordFloodError(not_null<Main::Session*> session, const MTP::Error &error);

[[nodiscard]] ToolResult OkJson(QJsonObject data);
[[nodiscard]] ToolResult OkText(QString text, QJsonObject data = {});
[[nodiscard]] ToolResult Err(QString message);

[[nodiscard]] QJsonObject Prop(
	const QString &type,
	const QString &desc,
	const QStringList &enumValues = {});

[[nodiscard]] QJsonObject MakeToolDef(
	const QString &name,
	const QString &description,
	const QJsonObject &properties,
	const QStringList &required = {});

[[nodiscard]] std::vector<ResolvedAccount> ResolveAccounts(
	const QJsonValue &param);

[[nodiscard]] History *ResolveHistory(
	not_null<Main::Session*> session,
	const QJsonValue &chatVal);

[[nodiscard]] TimeId ParseScheduleDate(const QJsonValue &val);

[[nodiscard]] std::vector<not_null<HistoryItem*>> CollectLocalMessages(
	not_null<History*> history,
	MsgId topicRootId,
	MsgId beforeId,
	MsgId afterId,
	TimeId sinceTime,
	TimeId untilTime);

[[nodiscard]] std::vector<not_null<HistoryItem*>> ParseMtpMessages(
	not_null<Main::Session*> session,
	const MTPmessages_Messages &data);

} // namespace AiBridge::Detail
