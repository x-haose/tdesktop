/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "data/data_msg_id.h"
#include "mtproto/sender.h"

#include <QtCore/QString>
#include <QtCore/QVector>
#include <rpl/producer.h>

#include <cstdint>
#include <vector>

class HistoryItem;
class PeerData;

namespace Main {
class Session;
} // namespace Main

namespace AiBridge::SearchIndex {

struct SearchHit {
	uint64_t peerId = 0;
	int64_t msgId = 0;
	int32_t date = 0;
	uint64_t fromId = 0;
	int64_t topicId = 0;
	bool outgoing = false;
	QString peerName;
	QString senderName;
	QString mediaType;
	QString fileName;
	QString text;
};

struct SearchQueryOptions {
	QString query;
	uint64_t peerId = 0;     // 0 = global across all indexed chats
	uint64_t fromId = 0;     // 0 = any sender
	int64_t topicId = 0;     // 0 = any topic
	int32_t sinceTime = 0;   // 0 = unbounded
	int32_t untilTime = 0;   // 0 = unbounded
	int limit = 60;
	int offset = 0;
};

struct SearchResultBatch {
	std::vector<SearchHit> hits;
	int totalMatched = 0;
};

struct SearchIndexStats {
	int64_t messageCount = 0;
	int64_t chatCount = 0;
	int64_t dbSizeBytes = 0;
	bool syncRunning = false;
	int syncChatsDone = 0;
	int syncChatsTotal = 0;
	int64_t syncMessagesAdded = 0;
	QString syncStatusText;
};

// Lifecycle (called from Core::Application alongside AiBridge::Start/Stop).
void Start();
void Stop();

// Passive ingestion hooks (fast, non-blocking, main-thread safe).
void IndexItem(not_null<HistoryItem*> item);
void DeleteMessages(
	not_null<Main::Session*> session,
	PeerId peerId,
	const QVector<MTPint> &msgIds);
void DeleteNonChannelMessages(
	not_null<Main::Session*> session,
	const QVector<MTPint> &msgIds);

// Full-text Chinese-aware search (FTS5 bigrams/unigrams + exact post-filter).
[[nodiscard]] SearchResultBatch SearchSync(
	uint64_t accountUserId,
	const SearchQueryOptions &opts);
void SearchAsync(
	uint64_t accountUserId,
	SearchQueryOptions opts,
	Fn<void(SearchResultBatch)> done);

// Index management & diagnostics.
[[nodiscard]] SearchIndexStats Stats(uint64_t accountUserId);
void ClearAccount(uint64_t accountUserId, Fn<void()> done = nullptr);

// Polite background history sync (rate-limited MTPmessages_GetHistory,
// indexes directly into SQLite without bloating Telegram's in-memory cache).
void StartHistorySync(
	not_null<Main::Session*> session,
	PeerData *singlePeer = nullptr,
	int maxChats = 80,
	int maxMessagesPerChat = 2000);
void StopHistorySync(uint64_t accountUserId);
[[nodiscard]] bool IsHistorySyncRunning(uint64_t accountUserId);

[[nodiscard]] rpl::producer<> StatusChanges();

} // namespace AiBridge::SearchIndex
