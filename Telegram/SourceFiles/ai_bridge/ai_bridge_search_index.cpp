/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_search_index.h"

#include "ai_bridge/ai_bridge_cjk.h"
#include "ai_bridge/ai_bridge_settings.h"
#include "ai_bridge/sqlite3/sqlite3.h"
#include "apiwrap.h"
#include "base/weak_ptr.h"
#include "core/application.h"
#include "data/data_channel.h"
#include "data/data_document.h"
#include "data/data_folder.h"
#include "data/data_media_types.h"
#include "data/data_peer.h"
#include "data/data_poll.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/data_web_page.h"
#include "dialogs/dialogs_indexed_list.h"
#include "dialogs/dialogs_main_list.h"
#include "dialogs/dialogs_row.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "storage/localstorage.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTimer>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace AiBridge::SearchIndex {
namespace {

constexpr auto kFlushIntervalMs = 400;
constexpr auto kFlushBatchThreshold = 150;
constexpr auto kMaxPendingUpserts = 20000;
constexpr auto kSyncPageLimit = 100;
constexpr auto kSyncPageDelayMs = 350;
constexpr auto kMaxCandidateRows = 450;

struct IndexedRecord {
	uint64_t accountUserId = 0;
	uint64_t peerId = 0;
	int64_t msgId = 0;
	int32_t date = 0;
	uint64_t fromId = 0;
	int64_t topicId = 0;
	int32_t flags = 0;
	QString peerName;
	QString senderName;
	QString mediaType;
	QString fileName;
	QString text;
};

struct RecordKey {
	uint64_t accountUserId = 0;
	uint64_t peerId = 0;
	int64_t msgId = 0;

	bool operator==(const RecordKey &other) const = default;
};

struct RecordKeyHash {
	size_t operator()(const RecordKey &k) const noexcept {
		auto h = std::hash<uint64_t>{}(k.accountUserId);
		h ^= std::hash<uint64_t>{}(k.peerId) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
		h ^= std::hash<int64_t>{}(k.msgId) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
		return h;
	}
};

struct SyncProgress {
	bool running = false;
	int chatsDone = 0;
	int chatsTotal = 0;
	int64_t messagesAdded = 0;
	QString statusText;
};

[[nodiscard]] QString DbPathForAccount(uint64_t accountUserId) {
	const auto dir = cWorkingDir() + u"tdata/"_q;
	QDir().mkpath(dir);
	return dir + u"ai_search_index_%1.db"_q.arg(accountUserId);
}

[[nodiscard]] QString BuildSearchableBlob(
		const QString &text,
		const QString &fileName,
		const QString &senderName) {
	auto parts = QStringList();
	if (!text.isEmpty()) {
		parts.push_back(text);
	}
	if (!fileName.isEmpty()) {
		parts.push_back(fileName);
	}
	if (!senderName.isEmpty()) {
		parts.push_back(senderName);
	}
	return parts.join(QChar(' '));
}

bool ExecSql(sqlite3 *db, const char *sql) {
	char *err = nullptr;
	const auto rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
	if (err) {
		sqlite3_free(err);
	}
	return (rc == SQLITE_OK);
}

sqlite3 *OpenAccountDb(uint64_t accountUserId) {
	const auto path = DbPathForAccount(accountUserId);
	const auto pathUtf8 = path.toUtf8();
	sqlite3 *db = nullptr;
	if (sqlite3_open_v2(
			pathUtf8.constData(),
			&db,
			SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
			nullptr) != SQLITE_OK) {
		if (db) {
			sqlite3_close(db);
		}
		return nullptr;
	}
	sqlite3_busy_timeout(db, 3000);
	ExecSql(db, "PRAGMA journal_mode=WAL;");
	ExecSql(db, "PRAGMA synchronous=NORMAL;");
	ExecSql(db, "PRAGMA temp_store=MEMORY;");
	ExecSql(db, "PRAGMA cache_size=-8000;");

	const auto schemaOk = ExecSql(db, R"SQL(
		CREATE TABLE IF NOT EXISTS messages (
			peer_id INTEGER NOT NULL,
			msg_id INTEGER NOT NULL,
			date INTEGER NOT NULL,
			from_id INTEGER NOT NULL DEFAULT 0,
			topic_id INTEGER NOT NULL DEFAULT 0,
			flags INTEGER NOT NULL DEFAULT 0,
			peer_name TEXT NOT NULL DEFAULT '',
			sender_name TEXT NOT NULL DEFAULT '',
			media_type TEXT NOT NULL DEFAULT '',
			file_name TEXT NOT NULL DEFAULT '',
			text TEXT NOT NULL DEFAULT '',
			tokens TEXT NOT NULL DEFAULT '',
			PRIMARY KEY (peer_id, msg_id)
		);
		CREATE INDEX IF NOT EXISTS idx_messages_date
			ON messages(date DESC);
		CREATE INDEX IF NOT EXISTS idx_messages_peer_date
			ON messages(peer_id, date DESC);

		CREATE VIRTUAL TABLE IF NOT EXISTS messages_fts USING fts5(
			tokens,
			content='messages',
			content_rowid='rowid',
			tokenize='unicode61 remove_diacritics 2'
		);

		CREATE TRIGGER IF NOT EXISTS messages_ai AFTER INSERT ON messages BEGIN
			INSERT INTO messages_fts(rowid, tokens) VALUES (new.rowid, new.tokens);
		END;
		CREATE TRIGGER IF NOT EXISTS messages_ad AFTER DELETE ON messages BEGIN
			INSERT INTO messages_fts(messages_fts, rowid, tokens)
				VALUES('delete', old.rowid, old.tokens);
		END;
		CREATE TRIGGER IF NOT EXISTS messages_au AFTER UPDATE ON messages BEGIN
			INSERT INTO messages_fts(messages_fts, rowid, tokens)
				VALUES('delete', old.rowid, old.tokens);
			INSERT INTO messages_fts(rowid, tokens) VALUES (new.rowid, new.tokens);
		END;

		CREATE TABLE IF NOT EXISTS sync_state (
			peer_id INTEGER PRIMARY KEY,
			oldest_msg_id INTEGER NOT NULL DEFAULT 0,
			reached_start INTEGER NOT NULL DEFAULT 0,
			updated_at INTEGER NOT NULL DEFAULT 0
		);
	)SQL");
	if (!schemaOk) {
		sqlite3_close(db);
		return nullptr;
	}
	return db;
}

class Engine {
public:
	static Engine &Instance() {
		static Engine instance;
		return instance;
	}

	void start() {
		std::lock_guard<std::mutex> lock(_mutex);
		if (_running) {
			return;
		}
		_stopping = false;
		_running = true;
		_worker = std::thread([this] { workerLoop(); });
	}

	void stop() {
		{
			std::lock_guard<std::mutex> lock(_mutex);
			if (!_running) {
				return;
			}
			_stopping = true;
		}
		_cv.notify_all();
		if (_worker.joinable()) {
			_worker.join();
		}
		std::lock_guard<std::mutex> lock(_mutex);
		_running = false;
	}

	void enqueueUpsert(IndexedRecord record) {
		std::lock_guard<std::mutex> lock(_mutex);
		if (!_running || _stopping) {
			return;
		}
		if (_pendingUpserts.size() >= kMaxPendingUpserts) {
			// Drop oldest overflow politely instead of growing unbounded.
			return;
		}
		const auto key = RecordKey{
			record.accountUserId,
			record.peerId,
			record.msgId,
		};
		_pendingUpserts[key] = std::move(record);
		if (_pendingUpserts.size() >= kFlushBatchThreshold) {
			_cv.notify_one();
		}
	}

	void enqueueWork(std::function<void()> task) {
		std::lock_guard<std::mutex> lock(_mutex);
		if (!_running || _stopping) {
			return;
		}
		_tasks.push_back(std::move(task));
		_cv.notify_one();
	}

	SearchResultBatch searchSync(
			uint64_t accountUserId,
			const SearchQueryOptions &opts) {
		{
			std::lock_guard<std::mutex> lock(_mutex);
			if (!_running || _stopping) {
				return {};
			}
		}
		auto promise = std::make_shared<std::promise<SearchResultBatch>>();
		auto future = promise->get_future();
		enqueueWork([this, accountUserId, opts, promise] {
			promise->set_value(runSearchOnWorker(accountUserId, opts));
		});
		if (future.wait_for(std::chrono::seconds(5)) == std::future_status::ready) {
			return future.get();
		}
		return {};
	}

	void searchAsync(
			uint64_t accountUserId,
			SearchQueryOptions opts,
			Fn<void(SearchResultBatch)> done) {
		if (!done) {
			return;
		}
		{
			std::lock_guard<std::mutex> lock(_mutex);
			if (!_running || _stopping) {
				crl::on_main([done = std::move(done)]() mutable {
					done(SearchResultBatch{});
				});
				return;
			}
		}
		auto cb = std::make_shared<Fn<void(SearchResultBatch)>>(std::move(done));
		enqueueWork([this, accountUserId, opts = std::move(opts), cb] {
			auto batch = runSearchOnWorker(accountUserId, opts);
			crl::on_main([cb, batch = std::move(batch)]() mutable {
				if (*cb) {
					(*cb)(std::move(batch));
				}
			});
		});
	}

	SearchIndexStats statsSync(uint64_t accountUserId) {
		auto out = SearchIndexStats();
		{
			std::lock_guard<std::mutex> lock(_syncStateMutex);
			if (const auto it = _syncProgress.find(accountUserId);
					it != _syncProgress.end()) {
				out.syncRunning = it->second.running;
				out.syncChatsDone = it->second.chatsDone;
				out.syncChatsTotal = it->second.chatsTotal;
				out.syncMessagesAdded = it->second.messagesAdded;
				out.syncStatusText = it->second.statusText;
			}
		}
		const auto dbPath = DbPathForAccount(accountUserId);
		const auto fi = QFileInfo(dbPath);
		if (fi.exists()) {
			out.dbSizeBytes = fi.size();
			const auto walFi = QFileInfo(dbPath + u"-wal"_q);
			if (walFi.exists()) {
				out.dbSizeBytes += walFi.size();
			}
		}
		{
			std::lock_guard<std::mutex> lock(_mutex);
			if (!_running || _stopping) {
				return out;
			}
		}
		struct Counts {
			int64_t msgs = 0;
			int64_t chats = 0;
		};
		auto promise = std::make_shared<std::promise<Counts>>();
		auto future = promise->get_future();
		enqueueWork([this, accountUserId, promise] {
			auto c = Counts();
			if (auto *db = ensureDb(accountUserId)) {
				sqlite3_stmt *stmt = nullptr;
				if (sqlite3_prepare_v2(
						db,
						"SELECT COUNT(*), COUNT(DISTINCT peer_id) FROM messages;",
						-1,
						&stmt,
						nullptr) == SQLITE_OK) {
					if (sqlite3_step(stmt) == SQLITE_ROW) {
						c.msgs = sqlite3_column_int64(stmt, 0);
						c.chats = sqlite3_column_int64(stmt, 1);
					}
					sqlite3_finalize(stmt);
				}
			}
			promise->set_value(c);
		});
		if (future.wait_for(std::chrono::seconds(3)) == std::future_status::ready) {
			const auto c = future.get();
			out.messageCount = c.msgs;
			out.chatCount = c.chats;
		}
		return out;
	}

	void deleteMessages(
			uint64_t accountUserId,
			uint64_t peerId,
			std::vector<int64_t> msgIds) {
		if (msgIds.empty()) {
			return;
		}
		enqueueWork([this, accountUserId, peerId, ids = std::move(msgIds)] {
			auto *db = ensureDb(accountUserId);
			if (!db) {
				return;
			}
			ExecSql(db, "BEGIN IMMEDIATE;");
			sqlite3_stmt *stmt = nullptr;
			if (sqlite3_prepare_v2(
					db,
					"DELETE FROM messages WHERE peer_id = ?1 AND msg_id = ?2;",
					-1,
					&stmt,
					nullptr) == SQLITE_OK) {
				for (const auto id : ids) {
					sqlite3_reset(stmt);
					sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(peerId));
					sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(id));
					sqlite3_step(stmt);
				}
				sqlite3_finalize(stmt);
			}
			ExecSql(db, "COMMIT;");
		});
	}

	void deleteNonChannelMessages(
			uint64_t accountUserId,
			std::vector<int64_t> msgIds) {
		if (msgIds.empty()) {
			return;
		}
		enqueueWork([this, accountUserId, ids = std::move(msgIds)] {
			auto *db = ensureDb(accountUserId);
			if (!db) {
				return;
			}
			ExecSql(db, "BEGIN IMMEDIATE;");
			sqlite3_stmt *stmt = nullptr;
			// Non-channel peers have PeerId outside Channel range; safest match
			// is deleting by msg_id where peer_id is not a channel peer.
			// In tdesktop PeerId::kChatTypeMask: channels have high bits 0x2000000000000000ULL.
			if (sqlite3_prepare_v2(
					db,
					"DELETE FROM messages WHERE msg_id = ?1 "
					"AND (peer_id < 2305843009213693952 OR peer_id >= 3458764513820540928);",
					-1,
					&stmt,
					nullptr) == SQLITE_OK) {
				for (const auto id : ids) {
					sqlite3_reset(stmt);
					sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(id));
					sqlite3_step(stmt);
				}
				sqlite3_finalize(stmt);
			}
			ExecSql(db, "COMMIT;");
		});
	}

	void clearAccount(uint64_t accountUserId, Fn<void()> done) {
		auto cb = std::make_shared<Fn<void()>>(std::move(done));
		enqueueWork([this, accountUserId, cb] {
			if (const auto it = _dbs.find(accountUserId); it != _dbs.end()) {
				sqlite3_close(it->second);
				_dbs.erase(it);
			}
			const auto path = DbPathForAccount(accountUserId);
			QFile::remove(path);
			QFile::remove(path + u"-wal"_q);
			QFile::remove(path + u"-shm"_q);
			crl::on_main([this, cb] {
				notifyStatusChanged();
				if (*cb) {
					(*cb)();
				}
			});
		});
	}

	void setSyncProgress(uint64_t accountUserId, SyncProgress progress) {
		{
			std::lock_guard<std::mutex> lock(_syncStateMutex);
			_syncProgress[accountUserId] = std::move(progress);
		}
		notifyStatusChanged();
	}

	bool isSyncRunning(uint64_t accountUserId) {
		std::lock_guard<std::mutex> lock(_syncStateMutex);
		const auto it = _syncProgress.find(accountUserId);
		return (it != _syncProgress.end()) && it->second.running;
	}

	rpl::producer<> statusChanges() {
		return _statusChanges.events();
	}

	void notifyStatusChanged() {
		_statusChanges.fire({});
	}

	void loadSyncStateAsync(
			uint64_t accountUserId,
			uint64_t peerId,
			Fn<void(int64_t oldestMsgId, bool reachedStart)> done) {
		auto cb = std::make_shared<Fn<void(int64_t, bool)>>(std::move(done));
		enqueueWork([this, accountUserId, peerId, cb] {
			int64_t oldest = 0;
			bool reached = false;
			if (auto *db = ensureDb(accountUserId)) {
				sqlite3_stmt *stmt = nullptr;
				if (sqlite3_prepare_v2(
						db,
						"SELECT oldest_msg_id, reached_start FROM sync_state WHERE peer_id = ?1;",
						-1,
						&stmt,
						nullptr) == SQLITE_OK) {
					sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(peerId));
					if (sqlite3_step(stmt) == SQLITE_ROW) {
						oldest = sqlite3_column_int64(stmt, 0);
						reached = (sqlite3_column_int(stmt, 1) != 0);
					}
					sqlite3_finalize(stmt);
				}
			}
			crl::on_main([cb, oldest, reached] {
				if (*cb) {
					(*cb)(oldest, reached);
				}
			});
		});
	}

	void saveSyncState(
			uint64_t accountUserId,
			uint64_t peerId,
			int64_t oldestMsgId,
			bool reachedStart) {
		enqueueWork([this, accountUserId, peerId, oldestMsgId, reachedStart] {
			if (auto *db = ensureDb(accountUserId)) {
				sqlite3_stmt *stmt = nullptr;
				if (sqlite3_prepare_v2(
						db,
						"INSERT INTO sync_state(peer_id, oldest_msg_id, reached_start, updated_at) "
						"VALUES(?1, ?2, ?3, strftime('%s','now')) "
						"ON CONFLICT(peer_id) DO UPDATE SET "
						"oldest_msg_id=excluded.oldest_msg_id, "
						"reached_start=excluded.reached_start, "
						"updated_at=excluded.updated_at;",
						-1,
						&stmt,
						nullptr) == SQLITE_OK) {
					sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(peerId));
					sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(oldestMsgId));
					sqlite3_bind_int(stmt, 3, reachedStart ? 1 : 0);
					sqlite3_step(stmt);
					sqlite3_finalize(stmt);
				}
			}
		});
	}

private:
	sqlite3 *ensureDb(uint64_t accountUserId) {
		if (!accountUserId) {
			return nullptr;
		}
		if (const auto it = _dbs.find(accountUserId); it != _dbs.end()) {
			return it->second;
		}
		if (auto *db = OpenAccountDb(accountUserId)) {
			_dbs.emplace(accountUserId, db);
			return db;
		}
		return nullptr;
	}

	void flushPending(std::unordered_map<RecordKey, IndexedRecord, RecordKeyHash> &batch) {
		if (batch.empty()) {
			return;
		}
		// Group by account so each account commits in a single fast WAL transaction.
		auto byAccount = std::map<uint64_t, std::vector<IndexedRecord>>();
		for (auto &[k, rec] : batch) {
			byAccount[k.accountUserId].push_back(std::move(rec));
		}
		batch.clear();

		for (const auto &[accId, records] : byAccount) {
			auto *db = ensureDb(accId);
			if (!db) {
				continue;
			}
			ExecSql(db, "BEGIN IMMEDIATE;");
			sqlite3_stmt *stmt = nullptr;
			if (sqlite3_prepare_v2(
					db,
					"INSERT INTO messages("
					"peer_id, msg_id, date, from_id, topic_id, flags, "
					"peer_name, sender_name, media_type, file_name, text, tokens"
					") VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12) "
					"ON CONFLICT(peer_id, msg_id) DO UPDATE SET "
					"date=excluded.date, from_id=excluded.from_id, "
					"topic_id=excluded.topic_id, flags=excluded.flags, "
					"peer_name=excluded.peer_name, sender_name=excluded.sender_name, "
					"media_type=excluded.media_type, file_name=excluded.file_name, "
					"text=excluded.text, tokens=excluded.tokens;",
					-1,
					&stmt,
					nullptr) == SQLITE_OK) {
				for (const auto &rec : records) {
					const auto blob = BuildSearchableBlob(
						rec.text,
						rec.fileName,
						rec.senderName);
					const auto tokens = Cjk::BuildFtsTokens(blob);
					if (tokens.isEmpty()) {
						continue;
					}
					const auto peerNameUtf8 = rec.peerName.toUtf8();
					const auto senderNameUtf8 = rec.senderName.toUtf8();
					const auto mediaTypeUtf8 = rec.mediaType.toUtf8();
					const auto fileNameUtf8 = rec.fileName.toUtf8();
					const auto textUtf8 = rec.text.toUtf8();
					const auto tokensUtf8 = tokens.toUtf8();

					sqlite3_reset(stmt);
					sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(rec.peerId));
					sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(rec.msgId));
					sqlite3_bind_int(stmt, 3, rec.date);
					sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(rec.fromId));
					sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(rec.topicId));
					sqlite3_bind_int(stmt, 6, rec.flags);
					sqlite3_bind_text(stmt, 7, peerNameUtf8.constData(), peerNameUtf8.size(), SQLITE_TRANSIENT);
					sqlite3_bind_text(stmt, 8, senderNameUtf8.constData(), senderNameUtf8.size(), SQLITE_TRANSIENT);
					sqlite3_bind_text(stmt, 9, mediaTypeUtf8.constData(), mediaTypeUtf8.size(), SQLITE_TRANSIENT);
					sqlite3_bind_text(stmt, 10, fileNameUtf8.constData(), fileNameUtf8.size(), SQLITE_TRANSIENT);
					sqlite3_bind_text(stmt, 11, textUtf8.constData(), textUtf8.size(), SQLITE_TRANSIENT);
					sqlite3_bind_text(stmt, 12, tokensUtf8.constData(), tokensUtf8.size(), SQLITE_TRANSIENT);
					sqlite3_step(stmt);
				}
				sqlite3_finalize(stmt);
			}
			ExecSql(db, "COMMIT;");
		}
	}

	SearchResultBatch runSearchOnWorker(
			uint64_t accountUserId,
			const SearchQueryOptions &opts) {
		auto out = SearchResultBatch();
		const auto parsed = Cjk::BuildFtsQuery(opts.query);
		if (!parsed.valid) {
			return out;
		}
		auto *db = ensureDb(accountUserId);
		if (!db) {
			return out;
		}

		const auto limit = std::clamp(opts.limit, 1, 200);
		const auto offset = std::max(opts.offset, 0);
		const auto candidateCap = std::min(
			std::max((offset + limit) * 6, 120),
			kMaxCandidateRows);

		auto sql = std::string(
			"SELECT m.peer_id, m.msg_id, m.date, m.from_id, m.topic_id, m.flags, "
			"m.peer_name, m.sender_name, m.media_type, m.file_name, m.text "
			"FROM messages_fts f "
			"JOIN messages m ON m.rowid = f.rowid "
			"WHERE messages_fts MATCH ?1");
		if (opts.peerId != 0) {
			sql += " AND m.peer_id = ?2";
		}
		if (opts.fromId != 0) {
			sql += " AND m.from_id = ?3";
		}
		if (opts.topicId != 0) {
			sql += " AND m.topic_id = ?4";
		}
		if (opts.sinceTime > 0) {
			sql += " AND m.date >= ?5";
		}
		if (opts.untilTime > 0) {
			sql += " AND m.date <= ?6";
		}
		sql += " ORDER BY m.date DESC, m.msg_id DESC LIMIT ?7;";

		sqlite3_stmt *stmt = nullptr;
		if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
			return out;
		}

		const auto matchUtf8 = parsed.matchExpr.toUtf8();
		sqlite3_bind_text(stmt, 1, matchUtf8.constData(), matchUtf8.size(), SQLITE_TRANSIENT);
		if (opts.peerId != 0) {
			sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(opts.peerId));
		}
		if (opts.fromId != 0) {
			sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(opts.fromId));
		}
		if (opts.topicId != 0) {
			sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(opts.topicId));
		}
		if (opts.sinceTime > 0) {
			sqlite3_bind_int(stmt, 5, opts.sinceTime);
		}
		if (opts.untilTime > 0) {
			sqlite3_bind_int(stmt, 6, opts.untilTime);
		}
		sqlite3_bind_int(stmt, 7, candidateCap);

		auto colStr = [](sqlite3_stmt *s, int col) {
			const auto *txt = sqlite3_column_text(s, col);
			const auto len = sqlite3_column_bytes(s, col);
			return txt ? QString::fromUtf8(reinterpret_cast<const char*>(txt), len) : QString();
		};

		int matched = 0;
		while (sqlite3_step(stmt) == SQLITE_ROW) {
			auto hit = SearchHit{
				.peerId = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0)),
				.msgId = sqlite3_column_int64(stmt, 1),
				.date = sqlite3_column_int(stmt, 2),
				.fromId = static_cast<uint64_t>(sqlite3_column_int64(stmt, 3)),
				.topicId = sqlite3_column_int64(stmt, 4),
				.outgoing = (sqlite3_column_int(stmt, 5) & 1) != 0,
				.peerName = colStr(stmt, 6),
				.senderName = colStr(stmt, 7),
				.mediaType = colStr(stmt, 8),
				.fileName = colStr(stmt, 9),
				.text = colStr(stmt, 10),
			};

			const auto blob = BuildSearchableBlob(
				hit.text,
				hit.fileName,
				hit.senderName);
			const auto normHaystack = Cjk::NormalizeText(blob);
			if (!Cjk::MatchesNormalizedText(normHaystack, parsed)) {
				continue;
			}
			++matched;
			if (matched > offset && int(out.hits.size()) < limit) {
				out.hits.push_back(std::move(hit));
			}
		}
		sqlite3_finalize(stmt);
		out.totalMatched = matched;
		return out;
	}

	void workerLoop() {
		while (true) {
			auto pending = std::unordered_map<RecordKey, IndexedRecord, RecordKeyHash>();
			auto tasks = std::deque<std::function<void()>>();
			bool exiting = false;

			{
				std::unique_lock<std::mutex> lock(_mutex);
				if (_tasks.empty() && _pendingUpserts.empty() && !_stopping) {
					_cv.wait(lock, [this] {
						return _stopping || !_tasks.empty() || !_pendingUpserts.empty();
					});
				} else if (_tasks.empty()
						&& !_pendingUpserts.empty()
						&& _pendingUpserts.size() < kFlushBatchThreshold
						&& !_stopping) {
					_cv.wait_for(
						lock,
						std::chrono::milliseconds(kFlushIntervalMs),
						[this] {
							return _stopping
								|| !_tasks.empty()
								|| _pendingUpserts.size() >= kFlushBatchThreshold;
						});
				}
				pending.swap(_pendingUpserts);
				tasks.swap(_tasks);
				exiting = _stopping;
			}

			// Always flush pending writes BEFORE executing read/search/delete tasks
			// to guarantee read-your-own-writes consistency.
			if (!pending.empty()) {
				flushPending(pending);
			}
			while (!tasks.empty()) {
				auto fn = std::move(tasks.front());
				tasks.pop_front();
				if (fn) {
					fn();
				}
			}
			if (exiting) {
				// One final drain before closing DBs.
				std::lock_guard<std::mutex> lock(_mutex);
				if (!_pendingUpserts.empty()) {
					pending.swap(_pendingUpserts);
				}
				if (!pending.empty()) {
					flushPending(pending);
				}
				break;
			}
		}

		for (auto &[accId, db] : _dbs) {
			if (db) {
				sqlite3_close(db);
			}
		}
		_dbs.clear();
	}

	std::mutex _mutex;
	std::condition_variable _cv;
	bool _running = false;
	bool _stopping = false;
	std::thread _worker;
	std::unordered_map<RecordKey, IndexedRecord, RecordKeyHash> _pendingUpserts;
	std::deque<std::function<void()>> _tasks;
	std::map<uint64_t, sqlite3*> _dbs;

	std::mutex _syncStateMutex;
	std::map<uint64_t, SyncProgress> _syncProgress;
	rpl::event_stream<> _statusChanges;
};

struct HistorySyncJob {
	uint64_t accountUserId = 0;
	base::weak_ptr<Main::Session> session;
	std::vector<PeerId> peerIds;
	int peerIndex = 0;
	int maxMessagesPerChat = 2000;
	int currentPeerLimit = 2000;
	int messagesForCurrentPeer = 0;
	int64_t offsetId = 0;
	int64_t totalAdded = 0;
	bool cancelled = false;
	mtpRequestId activeRequest = 0;
};

std::map<uint64_t, std::shared_ptr<HistorySyncJob>> gActiveSyncJobs;

[[nodiscard]] QString ExtractMtpMessageTextAndMeta(
		const MTPDmessage &data,
		QString &outMediaType,
		QString &outFileName) {
	auto text = qs(data.vmessage());
	if (const auto media = data.vmedia()) {
		media->match([&](const MTPDmessageMediaPhoto &) {
			outMediaType = u"photo"_q;
		}, [&](const MTPDmessageMediaDocument &d) {
			outMediaType = u"document"_q;
			if (const auto doc = d.vdocument()) {
				doc->match([&](const MTPDdocument &docData) {
					for (const auto &attr : docData.vattributes().v) {
						attr.match([&](const MTPDdocumentAttributeFilename &fn) {
							outFileName = qs(fn.vfile_name());
						}, [&](const MTPDdocumentAttributeVideo &) {
							outMediaType = u"video"_q;
						}, [&](const MTPDdocumentAttributeAudio &a) {
							outMediaType = a.is_voice() ? u"voice"_q : u"audio"_q;
						}, [](const auto &) {
						});
					}
				}, [](const MTPDdocumentEmpty &) {
				});
			}
		}, [&](const MTPDmessageMediaWebPage &w) {
			outMediaType = u"webpage"_q;
			w.vwebpage().match([&](const MTPDwebPage &wp) {
				if (const auto t = wp.vtitle()) {
					if (!text.isEmpty()) text.append(QChar('\n'));
					text.append(qs(*t));
				}
				if (const auto desc = wp.vdescription()) {
					if (!text.isEmpty()) text.append(QChar('\n'));
					text.append(qs(*desc));
				}
			}, [](const auto &) {
			});
		}, [&](const MTPDmessageMediaPoll &p) {
			outMediaType = u"poll"_q;
			const auto &poll = p.vpoll().data();
			if (!text.isEmpty()) text.append(QChar('\n'));
			text.append(qs(poll.vquestion().data().vtext()));
			for (const auto &ans : poll.vanswers().v) {
				ans.match([&](const MTPDpollAnswer &pa) {
					text.append(QChar(' '));
					text.append(qs(pa.vtext().data().vtext()));
				}, [](const auto &) {
				});
			}
		}, [&](const MTPDmessageMediaContact &c) {
			outMediaType = u"contact"_q;
			if (!text.isEmpty()) text.append(QChar('\n'));
			text.append(qs(c.vfirst_name()) + QChar(' ') + qs(c.vlast_name()) + QChar(' ') + qs(c.vphone_number()));
		}, [](const auto &) {
		});
	}
	return text;
}

struct SyncRunner {
	static void Finish(std::shared_ptr<HistorySyncJob> job, const QString &status) {
		const auto accId = job->accountUserId;
		if (const auto it = gActiveSyncJobs.find(accId);
				it != gActiveSyncJobs.end() && it->second == job) {
			gActiveSyncJobs.erase(it);
		}
		Engine::Instance().setSyncProgress(accId, SyncProgress{
			.running = false,
			.chatsDone = job->peerIndex,
			.chatsTotal = int(job->peerIds.size()),
			.messagesAdded = job->totalAdded,
			.statusText = status,
		});
	}

	static void NextPeer(std::shared_ptr<HistorySyncJob> job) {
		if (job->cancelled || !job->session) {
			Finish(job, u"stopped"_q);
			return;
		}
		while (job->peerIndex < int(job->peerIds.size())) {
			const auto peerId = job->peerIds[job->peerIndex];
			const auto peer = job->session->data().peerLoaded(peerId);
			if (!peer || IsPeerExcluded(peer)) {
				++job->peerIndex;
				continue;
			}
			job->messagesForCurrentPeer = 0;
			job->offsetId = 0;

			Engine::Instance().setSyncProgress(job->accountUserId, SyncProgress{
				.running = true,
				.chatsDone = job->peerIndex,
				.chatsTotal = int(job->peerIds.size()),
				.messagesAdded = job->totalAdded,
				.statusText = peer->name(),
			});

			Engine::Instance().loadSyncStateAsync(
				job->accountUserId,
				peerId.value,
				[job, peerId](int64_t oldestMsgId, bool reachedStart) {
					if (job->cancelled || !job->session) {
						Finish(job, u"stopped"_q);
						return;
					}
					job->currentPeerLimit = job->maxMessagesPerChat;
					if (reachedStart && oldestMsgId > 0) {
						// Already reached full history start on a previous run;
						// fetch just the newest page to catch any missed recent msgs.
						job->offsetId = 0;
						job->currentPeerLimit = std::min(job->maxMessagesPerChat, 200);
					} else if (oldestMsgId > 0) {
						job->offsetId = oldestMsgId;
					}
					FetchPage(job, peerId);
				});
			return;
		}
		Finish(job, u"completed"_q);
	}

	static void FetchPage(std::shared_ptr<HistorySyncJob> job, PeerId peerId) {
		if (job->cancelled || !job->session) {
			Finish(job, u"stopped"_q);
			return;
		}
		const auto peer = job->session->data().peerLoaded(peerId);
		if (!peer) {
			++job->peerIndex;
			NextPeer(job);
			return;
		}
		const auto peerName = peer->name();
		const auto accId = job->accountUserId;
		job->activeRequest = job->session->api().request(MTPmessages_GetHistory(
			peer->input(),
			MTP_int(int32(job->offsetId)),
			MTP_int(0), // offset_date
			MTP_int(0), // add_offset
			MTP_int(kSyncPageLimit),
			MTP_int(0), // max_id
			MTP_int(0), // min_id
			MTP_long(0) // hash
		)).done([job, peerId, peerName, accId](const MTPmessages_Messages &result) {
			job->activeRequest = 0;
			if (job->cancelled || !job->session) {
				Finish(job, u"stopped"_q);
				return;
			}
			// Build temporary sender name map from returned users/chats without mutating RAM history.
			auto userNames = std::unordered_map<uint64_t, QString>();
			auto processUsers = [&](const MTPVector<MTPUser> &users) {
				for (const auto &u : users.v) {
					u.match([&](const MTPDuser &ud) {
						auto nm = qs(ud.vfirst_name().value_or_empty());
						const auto last = qs(ud.vlast_name().value_or_empty());
						if (!last.isEmpty()) {
							if (!nm.isEmpty()) nm.append(QChar(' '));
							nm.append(last);
						}
						userNames[peerFromUser(ud.vid().v).value] = nm;
					}, [](const auto &) {
					});
				}
			};
			auto processMessages = [&](const MTPVector<MTPMessage> &msgs) {
				int count = 0;
				int64_t minId = job->offsetId;
				for (const auto &m : msgs.v) {
					m.match([&](const MTPDmessage &d) {
						const auto msgId = int64_t(d.vid().v);
						if (minId == 0 || msgId < minId) {
							minId = msgId;
						}
						++count;
						QString mediaType;
						QString fileName;
						const auto text = ExtractMtpMessageTextAndMeta(d, mediaType, fileName);
						if (text.isEmpty() && fileName.isEmpty()) {
							return;
						}
						uint64_t fromId = 0;
						QString senderName;
						if (const auto from = d.vfrom_id()) {
							const auto fp = peerFromMTP(*from);
							fromId = fp.value;
							if (const auto it = userNames.find(fromId); it != userNames.end()) {
								senderName = it->second;
							} else if (const auto loaded = job->session->data().peerLoaded(fp)) {
								senderName = loaded->name();
							}
						} else if (d.is_out()) {
							fromId = job->session->userPeerId().value;
							senderName = job->session->user()->name();
						} else {
							fromId = peerId.value;
							senderName = peerName;
						}
						int64_t topicId = 0;
						if (const auto reply = d.vreply_to()) {
							reply->match([&](const MTPDmessageReplyHeader &rh) {
								if (const auto top = rh.vreply_to_top_id()) {
									topicId = top->v;
								} else if (rh.is_forum_topic()) {
									if (const auto rid = rh.vreply_to_msg_id()) {
										topicId = rid->v;
									}
								}
							}, [](const auto &) {
							});
						}
						Engine::Instance().enqueueUpsert(IndexedRecord{
							.accountUserId = accId,
							.peerId = peerId.value,
							.msgId = msgId,
							.date = d.vdate().v,
							.fromId = fromId,
							.topicId = topicId,
							.flags = d.is_out() ? 1 : 0,
							.peerName = peerName,
							.senderName = senderName,
							.mediaType = mediaType,
							.fileName = fileName,
							.text = text,
						});
						++job->totalAdded;
					}, [&](const MTPDmessageService &s) {
						const auto msgId = int64_t(s.vid().v);
						if (minId == 0 || msgId < minId) {
							minId = msgId;
						}
						++count;
					}, [](const MTPDmessageEmpty &) {
					});
				}
				return std::pair{ count, minId };
			};

			auto [count, minId] = result.match([&](const MTPDmessages_messages &d) {
				processUsers(d.vusers());
				return processMessages(d.vmessages());
			}, [&](const MTPDmessages_messagesSlice &d) {
				processUsers(d.vusers());
				return processMessages(d.vmessages());
			}, [&](const MTPDmessages_channelMessages &d) {
				processUsers(d.vusers());
				return processMessages(d.vmessages());
			}, [&](const MTPDmessages_messagesNotModified &) {
				return std::pair{ 0, job->offsetId };
			});

			job->messagesForCurrentPeer += count;
			const auto reachedStart = (count < kSyncPageLimit) || (minId == job->offsetId);
			job->offsetId = minId;

			if (minId > 0) {
				Engine::Instance().saveSyncState(accId, peerId.value, minId, reachedStart);
			}
			Engine::Instance().setSyncProgress(accId, SyncProgress{
				.running = true,
				.chatsDone = job->peerIndex,
				.chatsTotal = int(job->peerIds.size()),
				.messagesAdded = job->totalAdded,
				.statusText = peerName,
			});

			if (reachedStart || job->messagesForCurrentPeer >= job->currentPeerLimit) {
				++job->peerIndex;
				QTimer::singleShot(kSyncPageDelayMs, QCoreApplication::instance(), [job] {
					NextPeer(job);
				});
			} else {
				QTimer::singleShot(kSyncPageDelayMs, QCoreApplication::instance(), [job, peerId] {
					FetchPage(job, peerId);
				});
			}
		}).fail([job, peerId](const MTP::Error &error) {
			job->activeRequest = 0;
			if (error.type().startsWith(u"FLOOD_WAIT_"_q)) {
				Finish(job, u"flood_wait"_q);
				return;
			}
			++job->peerIndex;
			QTimer::singleShot(kSyncPageDelayMs, QCoreApplication::instance(), [job] {
				NextPeer(job);
			});
		}).send();
	}
};

} // namespace

void Start() {
	Engine::Instance().start();
}

void Stop() {
	for (auto &[accId, job] : gActiveSyncJobs) {
		job->cancelled = true;
		if (job->session && job->activeRequest) {
			job->session->api().request(job->activeRequest).cancel();
		}
	}
	gActiveSyncJobs.clear();
	Engine::Instance().stop();
}

void IndexItem(not_null<HistoryItem*> item) {
	if (!LocalSearchIndexEnabled()) {
		return;
	}
	if (!item->isRegular()
		|| item->isService()
		|| !IsServerMsgId(item->id)) {
		return;
	}
	const auto history = item->history();
	const auto peer = history->peer;
	if (!peer || IsPeerExcluded(peer)) {
		return;
	}

	auto text = item->originalText().text;
	auto mediaType = QString();
	auto fileName = QString();

	if (const auto media = item->media()) {
		if (const auto doc = media->document()) {
			fileName = doc->filename();
			if (doc->isVideoFile()) {
				mediaType = u"video"_q;
			} else if (doc->isVoiceMessage()) {
				mediaType = u"voice"_q;
			} else if (doc->isAudioFile()) {
				mediaType = u"audio"_q;
			} else {
				mediaType = u"document"_q;
			}
		} else if (media->photo()) {
			mediaType = u"photo"_q;
		} else if (const auto webpage = media->webpage()) {
			mediaType = u"webpage"_q;
			if (!webpage->title.isEmpty()) {
				if (!text.isEmpty()) text.append(QChar('\n'));
				text.append(webpage->title);
			}
			if (!webpage->description.text.isEmpty()) {
				if (!text.isEmpty()) text.append(QChar('\n'));
				text.append(webpage->description.text);
			}
		} else if (const auto poll = media->poll()) {
			mediaType = u"poll"_q;
			if (!poll->question.text.isEmpty()) {
				if (!text.isEmpty()) text.append(QChar('\n'));
				text.append(poll->question.text);
			}
			for (const auto &ans : poll->answers) {
				if (!ans.text.text.isEmpty()) {
					text.append(QChar(' '));
					text.append(ans.text.text);
				}
			}
		}
	}

	if (text.isEmpty() && fileName.isEmpty()) {
		return;
	}

	const auto from = item->from();
	Engine::Instance().enqueueUpsert(IndexedRecord{
		.accountUserId = history->session().userId().bare,
		.peerId = peer->id.value,
		.msgId = item->id.bare,
		.date = item->date(),
		.fromId = from ? from->id.value : 0,
		.topicId = item->topicRootId().bare,
		.flags = item->out() ? 1 : 0,
		.peerName = peer->name(),
		.senderName = from ? from->name() : QString(),
		.mediaType = std::move(mediaType),
		.fileName = std::move(fileName),
		.text = std::move(text),
	});
}

void DeleteMessages(
		not_null<Main::Session*> session,
		PeerId peerId,
		const QVector<MTPint> &msgIds) {
	if (msgIds.isEmpty()) {
		return;
	}
	auto ids = std::vector<int64_t>();
	ids.reserve(msgIds.size());
	for (const auto &id : msgIds) {
		ids.push_back(id.v);
	}
	Engine::Instance().deleteMessages(
		session->userId().bare,
		peerId.value,
		std::move(ids));
}

void DeleteNonChannelMessages(
		not_null<Main::Session*> session,
		const QVector<MTPint> &msgIds) {
	if (msgIds.isEmpty()) {
		return;
	}
	auto ids = std::vector<int64_t>();
	ids.reserve(msgIds.size());
	for (const auto &id : msgIds) {
		ids.push_back(id.v);
	}
	Engine::Instance().deleteNonChannelMessages(
		session->userId().bare,
		std::move(ids));
}

SearchResultBatch SearchSync(
		uint64_t accountUserId,
		const SearchQueryOptions &opts) {
	if (!LocalSearchIndexEnabled()) {
		return {};
	}
	return Engine::Instance().searchSync(accountUserId, opts);
}

void SearchAsync(
		uint64_t accountUserId,
		SearchQueryOptions opts,
		Fn<void(SearchResultBatch)> done) {
	if (!LocalSearchIndexEnabled()) {
		if (done) {
			crl::on_main([done = std::move(done)]() mutable {
				done(SearchResultBatch{});
			});
		}
		return;
	}
	Engine::Instance().searchAsync(accountUserId, std::move(opts), std::move(done));
}

SearchIndexStats Stats(uint64_t accountUserId) {
	return Engine::Instance().statsSync(accountUserId);
}

void ClearAccount(uint64_t accountUserId, Fn<void()> done) {
	StopHistorySync(accountUserId);
	Engine::Instance().clearAccount(accountUserId, std::move(done));
}

void StartHistorySync(
		not_null<Main::Session*> session,
		PeerData *singlePeer,
		int maxChats,
		int maxMessagesPerChat) {
	if (!LocalSearchIndexEnabled()) {
		return;
	}
	const auto accId = session->userId().bare;
	StopHistorySync(accId);

	auto job = std::make_shared<HistorySyncJob>();
	job->accountUserId = accId;
	job->session = base::make_weak(session.get());
	job->maxMessagesPerChat = std::clamp(maxMessagesPerChat, 50, 20000);

	if (singlePeer) {
		if (!IsPeerExcluded(singlePeer)) {
			job->peerIds.push_back(singlePeer->id);
		}
	} else {
		const auto cap = std::clamp(maxChats, 1, 500);
		auto seen = base::flat_set<PeerId>();
		const auto collectList = [&](Dialogs::IndexedList *list) {
			if (!list) {
				return;
			}
			for (const auto &row : list->all()) {
				if (int(job->peerIds.size()) >= cap) {
					break;
				}
				const auto history = row->history();
				if (!history || !history->peer) {
					continue;
				}
				const auto peer = history->peer;
				if (IsPeerExcluded(peer) || !seen.emplace(peer->id).second) {
					continue;
				}
				job->peerIds.push_back(peer->id);
			}
		};
		collectList(session->data().chatsList()->indexed());
		if (const auto archive = session->data().folderLoaded(Data::Folder::kId)) {
			collectList(archive->chatsList()->indexed());
		}
	}

	if (job->peerIds.empty()) {
		return;
	}
	gActiveSyncJobs[accId] = job;
	SyncRunner::NextPeer(job);
}

void StopHistorySync(uint64_t accountUserId) {
	if (const auto it = gActiveSyncJobs.find(accountUserId);
			it != gActiveSyncJobs.end()) {
		const auto job = it->second;
		job->cancelled = true;
		if (job->session && job->activeRequest) {
			job->session->api().request(job->activeRequest).cancel();
			job->activeRequest = 0;
		}
		gActiveSyncJobs.erase(it);
		Engine::Instance().setSyncProgress(accountUserId, SyncProgress{
			.running = false,
			.chatsDone = job->peerIndex,
			.chatsTotal = int(job->peerIds.size()),
			.messagesAdded = job->totalAdded,
			.statusText = u"stopped"_q,
		});
	}
}

bool IsHistorySyncRunning(uint64_t accountUserId) {
	return Engine::Instance().isSyncRunning(accountUserId);
}

rpl::producer<> StatusChanges() {
	return Engine::Instance().statusChanges();
}

} // namespace AiBridge::SearchIndex
