/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

class History;
class HistoryItem;
class PeerData;

namespace Data {
class ForumTopic;
} // namespace Data

namespace Main {
class Account;
} // namespace Main

namespace AiBridge {

[[nodiscard]] QString PeerTypeString(not_null<PeerData*> peer);
[[nodiscard]] qint64 PeerExternalId(not_null<PeerData*> peer);

[[nodiscard]] QJsonObject SerializeAccount(
	int index,
	not_null<Main::Account*> account,
	bool isActive);

[[nodiscard]] QJsonObject SerializeChatSummary(
	not_null<History*> history,
	bool archived = false);

[[nodiscard]] QJsonObject SerializeChatDetail(not_null<History*> history);

[[nodiscard]] QJsonObject SerializeTopic(not_null<Data::ForumTopic*> topic);

[[nodiscard]] QJsonObject SerializeMessage(
	not_null<HistoryItem*> item,
	bool includeReplies = true,
	bool includeMediaMeta = true);

[[nodiscard]] QString FormatMessagesAsMarkdown(
	const QString &title,
	const std::vector<not_null<HistoryItem*>> &items);

[[nodiscard]] QString SaveMarkdownContextToFile(
	const QString &slug,
	const QString &markdown);

} // namespace AiBridge
