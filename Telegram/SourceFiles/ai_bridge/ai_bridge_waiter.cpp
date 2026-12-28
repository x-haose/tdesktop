/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_waiter.h"

#include "ai_bridge/ai_bridge_installer.h"
#include "ai_bridge/ai_bridge_serializer.h"
#include "ai_bridge/ai_bridge_settings.h"
#include "ai_bridge/ai_bridge_tools_common.h"
#include "base/timer.h"
#include "base/weak_ptr.h"
#include "core/application.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/view/history_view_send_action.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <algorithm>
#include <deque>
#include <map>

namespace AiBridge {
namespace {

using namespace Detail;

constexpr auto kDefaultSettleSec = 8;
constexpr auto kMaxSettleSec = 60;
constexpr auto kDefaultMaxSettleSec = 30;
constexpr auto kMaxMaxSettleSec = 120;
constexpr auto kTypingExtendMs = crl::time(4000);
constexpr auto kMaxPendingEvents = 50;

struct TargetSpec {
	int accountIndex = 0;
	uint64 sessionUniqueId = 0;
	base::weak_ptr<Main::Session> session;
	PeerId peerId;
	MsgId afterMsgId = 0;
	QString chatTitle;
};

struct MatchFilter {
	std::vector<TargetSpec> targets;
	bool anyChat = false;
	std::vector<uint64> allowedSessionIds;
	bool includeOutgoing = false;
	bool mentionsOnly = false;
	QString fromUser;
	QString keyword;
	QRegularExpression regex;
	TimeId sinceTs = 0;
};

[[nodiscard]] bool MatchesSenderFilter(
		not_null<HistoryItem*> item,
		const QString &filter) {
	if (filter.isEmpty()) {
		return true;
	}
	const auto needle = filter.trimmed().toLower();
	const auto stripped = needle.startsWith('@') ? needle.mid(1) : needle;
	const auto from = item->from();
	if (!from) {
		return false;
	}
	if (QString::number(PeerExternalId(from)) == stripped
		|| QString::number(from->id.value) == stripped) {
		return true;
	}
	if (!from->username().isEmpty()
		&& from->username().toLower() == stripped) {
		return true;
	}
	return from->name().toLower().contains(stripped);
}

[[nodiscard]] bool IsReplyToMe(not_null<HistoryItem*> item) {
	if (item->mentionsMe()) {
		return true;
	}
	if (const auto replyId = item->replyToId()) {
		if (const auto replied = item->history()->owner().message(
				item->history()->peer->id,
				replyId)) {
			if (replied->out()) {
				return true;
			}
		}
	}
	return false;
}

[[nodiscard]] bool ItemMatchesFilter(
		not_null<HistoryItem*> item,
		const MatchFilter &filter,
		const TargetSpec **matchedTarget = nullptr) {
	if (item->isService()) {
		return false;
	}
	const auto history = item->history();
	const auto peer = history->peer;
	if (IsPeerExcluded(peer)) {
		return false;
	}
	if (!filter.includeOutgoing && item->out() && !peer->isSelf()) {
		return false;
	}
	if (filter.sinceTs > 0 && item->date() < filter.sinceTs) {
		return false;
	}
	const auto sid = history->session().uniqueId();
	if (filter.anyChat) {
		if (!filter.allowedSessionIds.empty()
			&& !ranges::contains(filter.allowedSessionIds, sid)) {
			return false;
		}
	} else {
		const TargetSpec *found = nullptr;
		for (const auto &t : filter.targets) {
			if (t.sessionUniqueId == sid && t.peerId == peer->id) {
				if (t.afterMsgId > 0 && item->id <= t.afterMsgId) {
					return false;
				}
				found = &t;
				break;
			}
		}
		if (!found) {
			return false;
		}
		if (matchedTarget) {
			*matchedTarget = found;
		}
	}
	if (filter.mentionsOnly && !IsReplyToMe(item)) {
		return false;
	}
	if (!MatchesSenderFilter(item, filter.fromUser)) {
		return false;
	}
	const auto text = item->originalText().text;
	if (!filter.keyword.isEmpty()
		&& !text.contains(filter.keyword, Qt::CaseInsensitive)) {
		return false;
	}
	if (filter.regex.isValid() && !filter.regex.pattern().isEmpty()) {
		if (!filter.regex.match(text).hasMatch()) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool IsChatTyping(
		base::weak_ptr<Main::Session> weakSession,
		PeerId peerId) {
	const auto session = weakSession.get();
	if (!session) {
		return false;
	}
	const auto history = session->data().historyLoaded(peerId);
	if (!history) {
		return false;
	}
	return !history->sendActionPainter()->actionText().isEmpty();
}

[[nodiscard]] bool ParseMatchFilter(
		const QJsonObject &args,
		MatchFilter &out,
		QString &errorOut) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		errorOut = u"account not found"_q;
		return false;
	}
	for (const auto &acc : accounts) {
		out.allowedSessionIds.push_back(acc.session->uniqueId());
	}

	auto requestedChats = std::vector<QJsonValue>();
	if (args.contains(u"chat"_q)
		&& !args.value(u"chat"_q).isNull()
		&& !(args.value(u"chat"_q).isString()
			&& args.value(u"chat"_q).toString().trimmed().isEmpty())) {
		requestedChats.push_back(args.value(u"chat"_q));
	}
	if (args.value(u"chats"_q).isArray()) {
		for (const auto &v : args.value(u"chats"_q).toArray()) {
			requestedChats.push_back(v);
		}
	}

	const auto explicitAfterId = MsgId(
		args.value(u"after_msg_id"_q).toInteger(0));
	const auto sinceTs = TimeId(args.value(u"since_ts"_q).toInteger(0));

	if (requestedChats.empty()) {
		out.anyChat = true;
	} else {
		const auto &acc = accounts.front();
		auto seen = base::flat_set<PeerId>();
		for (const auto &val : requestedChats) {
			const auto history = ResolveHistory(acc.session, val);
			if (!history) {
				errorOut = u"chat not found: %1"_q.arg(
					val.isString()
						? val.toString()
						: QString::number(val.toInteger()));
				return false;
			}
			if (IsPeerExcluded(history->peer)) {
				errorOut = u"chat is excluded by privacy settings"_q;
				return false;
			}
			if (!seen.emplace(history->peer->id).second) {
				continue;
			}
			auto afterId = explicitAfterId;
			if (!afterId && !sinceTs) {
				if (const auto last = history->lastMessage()) {
					afterId = last->id;
				}
			}
			out.targets.push_back(TargetSpec{
				.accountIndex = acc.index,
				.sessionUniqueId = acc.session->uniqueId(),
				.session = base::make_weak(acc.session.get()),
				.peerId = history->peer->id,
				.afterMsgId = afterId,
				.chatTitle = history->peer->name(),
			});
		}
	}

	out.includeOutgoing = args.value(u"include_outgoing"_q).toBool(false);
	out.mentionsOnly = args.value(u"mentions_only"_q).toBool(false);
	out.fromUser = args.value(u"from_user"_q).toString().trimmed();
	out.keyword = args.value(u"keyword"_q).toString().trimmed();
	out.sinceTs = sinceTs;

	const auto regexStr = args.value(u"regex"_q).toString().trimmed();
	if (!regexStr.isEmpty()) {
		out.regex = QRegularExpression(
			regexStr,
			QRegularExpression::CaseInsensitiveOption);
		if (!out.regex.isValid()) {
			errorOut = u"invalid regex: %1"_q.arg(out.regex.errorString());
			return false;
		}
	}
	return true;
}

struct CollectedBatch {
	base::weak_ptr<Main::Session> session;
	PeerId peerId;
	QJsonObject chatSummary;
	std::vector<MsgId> msgIds;
	QJsonArray messages;
	QString markdown;
	crl::time firstMatchAt = 0;

	void clear() {
		session = nullptr;
		peerId = PeerId();
		chatSummary = QJsonObject();
		msgIds.clear();
		messages = QJsonArray();
		markdown.clear();
		firstMatchAt = 0;
	}

	[[nodiscard]] bool empty() const {
		return messages.isEmpty();
	}

	void addItem(not_null<HistoryItem*> item) {
		if (ranges::contains(msgIds, item->id)) {
			return;
		}
		const auto history = item->history();
		if (empty()) {
			session = base::make_weak(&history->session());
			peerId = history->peer->id;
			chatSummary = SerializeChatSummary(history);
			firstMatchAt = crl::now();
		}
		msgIds.push_back(item->id);
		const auto serialized = SerializeMessage(item, true, true);
		messages.append(serialized);
		const auto sender = serialized.value(u"sender"_q).toObject()
			.value(u"name"_q).toString();
		const auto text = serialized.value(u"text"_q).toString();
		const auto mediaKind = serialized.value(u"media"_q).toObject()
			.value(u"kind"_q).toString();
		auto line = u"[msg:%1] %2: "_q
			.arg(qint64(item->id.bare))
			.arg(sender.isEmpty() ? history->peer->name() : sender);
		if (!mediaKind.isEmpty()) {
			line.append(u"[%1] "_q.arg(mediaKind));
		}
		line.append(text);
		if (!markdown.isEmpty()) {
			markdown.append('\n');
		}
		markdown.append(line);
	}

	[[nodiscard]] qint64 maxMsgId() const {
		qint64 best = 0;
		for (const auto id : msgIds) {
			best = std::max(best, qint64(id.bare));
		}
		return best;
	}
};

struct WaiterEntry {
	uint64 id = 0;
	MatchFilter filter;
	int settleSec = kDefaultSettleSec;
	int maxSettleSec = kDefaultMaxSettleSec;
	int timeoutSec = 1800;
	CollectedBatch batch;
	base::Timer settleTimer;
	base::Timer timeoutTimer;
	Fn<void(QJsonObject)> onDone;
	bool done = false;
};

struct WatchEntry {
	QString id;
	MatchFilter filter;
	QString mode = u"draft"_q; // notify | draft | auto
	QString instruction;
	int settleSec = kDefaultSettleSec;
	int maxSettleSec = kDefaultMaxSettleSec;
	int cooldownSec = 60;
	bool oneShot = false;
	qint64 createdAt = 0;
	qint64 expiresAt = 0;
	qint64 lastTriggeredAt = 0;
	int triggerCount = 0;
	QString lastConversationId;
	QString lastError;

	// Antigravity ConversationService target (optional).
	QString agLsAddress;
	QString agCsrfToken;
	QString agProjectId;
	QString agModel = u"flash"_q;

	CollectedBatch batch;
	base::Timer settleTimer;
};

class WaitEngine final {
public:
	WaitEngine() = default;

	void ensureSubscribed() {
		if (_subscribed) {
			return;
		}
		_subscribed = true;
		rebindSessions();
		auto &domain = Core::App().domain();
		domain.accountsChanges(
		) | rpl::on_next([=] {
			rebindSessions();
		}, _domainLifetime);
	}

	[[nodiscard]] uint64 startWait(
			const QJsonObject &args,
			Fn<void(QJsonObject)> onDone) {
		ensureSubscribed();
		auto filter = MatchFilter();
		auto err = QString();
		if (!ParseMatchFilter(args, filter, err)) {
			if (onDone) {
				onDone(QJsonObject{
					{ u"ok"_q, false },
					{ u"matched"_q, false },
					{ u"error"_q, err },
				});
			}
			return 0;
		}

		const auto id = ++_nextWaitId;
		auto entry = std::make_unique<WaiterEntry>();
		entry->id = id;
		entry->filter = std::move(filter);
		entry->settleSec = std::clamp(
			args.value(u"settle_sec"_q).toInt(kDefaultSettleSec),
			0,
			kMaxSettleSec);
		entry->maxSettleSec = std::clamp(
			args.value(u"max_settle_sec"_q).toInt(
				std::max(kDefaultMaxSettleSec, entry->settleSec * 3)),
			std::max(1, entry->settleSec),
			kMaxMaxSettleSec);
		entry->timeoutSec = std::clamp(
			args.value(u"timeout_sec"_q).toInt(1800),
			1,
			7200);
		entry->onDone = std::move(onDone);

		entry->settleTimer.setCallback([this, id] {
			onWaitSettleFired(id);
		});
		entry->timeoutTimer.setCallback([this, id] {
			onWaitTimedOut(id);
		});
		entry->timeoutTimer.callOnce(crl::time(entry->timeoutSec) * 1000);

		auto *raw = entry.get();
		_waiters.emplace(id, std::move(entry));
		notifyChanges();

		// Pre-check already-arrived messages to eliminate race window after
		// send_message when after_msg_id or since_ts is specified.
		const auto hasBackfillAnchor =
			(args.value(u"after_msg_id"_q).toInteger(0) > 0)
			|| (raw->filter.sinceTs > 0);
		if (hasBackfillAnchor && !raw->filter.anyChat) {
			for (const auto &t : raw->filter.targets) {
				const auto session = t.session.get();
				if (!session) {
					continue;
				}
				const auto history = session->data().historyLoaded(t.peerId);
				if (!history) {
					continue;
				}
				const auto items = CollectLocalMessages(
					history,
					0,
					0,
					t.afterMsgId,
					raw->filter.sinceTs,
					0);
				for (const auto item : items) {
					if (ItemMatchesFilter(item, raw->filter)) {
						raw->batch.addItem(item);
					}
				}
				if (!raw->batch.empty()) {
					break;
				}
			}
			if (!raw->batch.empty()) {
				scheduleWaitSettle(*raw);
			}
		}

		return id;
	}

	void cancelWait(uint64 waitId) {
		if (!waitId) {
			return;
		}
		const auto it = _waiters.find(waitId);
		if (it == _waiters.end()) {
			return;
		}
		it->second->done = true;
		it->second->settleTimer.cancel();
		it->second->timeoutTimer.cancel();
		it->second->settleTimer.setCallback(nullptr);
		it->second->timeoutTimer.setCallback(nullptr);
		_waiters.erase(it);
		notifyChanges();
	}

	[[nodiscard]] ToolResult createWatch(const QJsonObject &args) {
		ensureSubscribed();
		auto filter = MatchFilter();
		auto err = QString();
		if (!ParseMatchFilter(args, filter, err)) {
			return Err(err);
		}
		const auto mode = args.value(u"mode"_q).toString(u"draft"_q).trimmed().toLower();
		if (mode != u"notify"_q && mode != u"draft"_q && mode != u"auto"_q) {
			return Err(u"mode must be 'notify', 'draft', or 'auto'"_q);
		}

		const auto nowSec = QDateTime::currentSecsSinceEpoch();
		const auto ttlHours = std::clamp(
			args.value(u"ttl_hours"_q).toDouble(24.0),
			0.05,
			168.0);
		const auto id = u"watch_%1"_q.arg(
			QUuid::createUuid().toString(QUuid::WithoutBraces).left(8));

		auto entry = std::make_unique<WatchEntry>();
		entry->id = id;
		entry->filter = std::move(filter);
		entry->mode = mode;
		entry->instruction = args.value(u"instruction"_q).toString().trimmed();
		entry->settleSec = std::clamp(
			args.value(u"settle_sec"_q).toInt(kDefaultSettleSec),
			0,
			kMaxSettleSec);
		entry->maxSettleSec = std::clamp(
			args.value(u"max_settle_sec"_q).toInt(
				std::max(kDefaultMaxSettleSec, entry->settleSec * 3)),
			std::max(1, entry->settleSec),
			kMaxMaxSettleSec);
		entry->cooldownSec = std::clamp(
			args.value(u"cooldown_sec"_q).toInt(60),
			0,
			3600);
		entry->oneShot = args.value(u"one_shot"_q).toBool(false);
		entry->createdAt = nowSec;
		entry->expiresAt = nowSec + qint64(ttlHours * 3600.0);

		const auto ag = args.value(u"antigravity"_q).toObject();
		entry->agLsAddress = ag.value(u"ls_address"_q).toString().trimmed();
		if (entry->agLsAddress.isEmpty()) {
			entry->agLsAddress = args.value(u"ls_address"_q).toString().trimmed();
		}
		entry->agCsrfToken = ag.value(u"csrf_token"_q).toString().trimmed();
		if (entry->agCsrfToken.isEmpty()) {
			entry->agCsrfToken = args.value(u"csrf_token"_q).toString().trimmed();
		}
		entry->agProjectId = ag.value(u"project_id"_q).toString().trimmed();
		if (entry->agProjectId.isEmpty()) {
			entry->agProjectId = args.value(u"project_id"_q).toString().trimmed();
		}
		const auto m = ag.value(u"model"_q).toString(
			args.value(u"model"_q).toString()).trimmed();
		if (!m.isEmpty()) {
			entry->agModel = m;
		}

		entry->settleTimer.setCallback([this, id] {
			onWatchSettleFired(id);
		});

		const auto summary = serializeWatch(*entry);
		_watches.emplace(id, std::move(entry));
		notifyChanges();
		return OkJson(summary);
	}

	[[nodiscard]] QJsonObject listWatches() {
		pruneExpiredWatches();
		auto watchesArr = QJsonArray();
		for (const auto &[_, w] : _watches) {
			watchesArr.append(serializeWatch(*w));
		}
		auto pendingArr = QJsonArray();
		for (const auto &ev : _pendingEvents) {
			pendingArr.append(ev);
		}
		return QJsonObject{
			{ u"active_waits"_q, int(_waiters.size()) },
			{ u"active_watches"_q, int(_watches.size()) },
			{ u"watches"_q, watchesArr },
			{ u"pending_events"_q, pendingArr },
		};
	}

	[[nodiscard]] QJsonObject removeWatch(const QString &watchId) {
		const auto trimmed = watchId.trimmed();
		if (trimmed.isEmpty() || trimmed == u"all"_q || trimmed == u"*"_q) {
			const auto count = int(_watches.size());
			for (auto &[_, w] : _watches) {
				w->settleTimer.cancel();
				w->settleTimer.setCallback(nullptr);
			}
			_watches.clear();
			notifyChanges();
			return QJsonObject{
				{ u"ok"_q, true },
				{ u"removed_count"_q, count },
			};
		}
		const auto it = _watches.find(trimmed);
		if (it == _watches.end()) {
			return QJsonObject{
				{ u"ok"_q, false },
				{ u"error"_q, u"watch not found: %1"_q.arg(trimmed) },
			};
		}
		it->second->settleTimer.cancel();
		it->second->settleTimer.setCallback(nullptr);
		_watches.erase(it);
		notifyChanges();
		return QJsonObject{
			{ u"ok"_q, true },
			{ u"removed_id"_q, trimmed },
		};
	}

	[[nodiscard]] int activeWaitCount() const {
		return int(_waiters.size());
	}

	[[nodiscard]] int activeWatchCount() {
		pruneExpiredWatches();
		return int(_watches.size());
	}

	void stopAllListeners() {
		auto finishedCallbacks = std::vector<Fn<void(QJsonObject)>>();
		for (auto &[_, w] : _waiters) {
			w->done = true;
			w->settleTimer.cancel();
			w->timeoutTimer.cancel();
			w->settleTimer.setCallback(nullptr);
			w->timeoutTimer.setCallback(nullptr);
			if (w->onDone) {
				finishedCallbacks.push_back(std::move(w->onDone));
			}
		}
		_waiters.clear();
		for (auto &[_, w] : _watches) {
			w->settleTimer.cancel();
			w->settleTimer.setCallback(nullptr);
		}
		_watches.clear();
		notifyChanges();
		for (auto &cb : finishedCallbacks) {
			cb(QJsonObject{
				{ u"ok"_q, true },
				{ u"matched"_q, false },
				{ u"cancelled"_q, true },
				{ u"reason"_q, u"stopped by user"_q },
			});
		}
	}

	[[nodiscard]] rpl::producer<> changes() const {
		return _changes.events();
	}

private:
	void notifyChanges() {
		_changes.fire({});
	}

	void rebindSessions() {
		_sessionsLifetime.destroy();
		if (!Core::App().domain().started()) {
			return;
		}
		for (const auto &[_, account] : Core::App().domain().accounts()) {
			account->sessionValue(
			) | rpl::on_next([=](Main::Session *session) {
				if (!session) {
					return;
				}
				session->data().newItemAdded(
				) | rpl::on_next([=](not_null<HistoryItem*> item) {
					onNewItem(item);
				}, _sessionsLifetime);
			}, _sessionsLifetime);
		}
	}

	void onNewItem(not_null<HistoryItem*> item) {
		if (Core::App().passcodeLocked()) {
			return;
		}
		pruneExpiredWatches();

		// Collect waiter IDs first so callbacks modifying _waiters are safe.
		auto waitIds = std::vector<uint64>();
		waitIds.reserve(_waiters.size());
		for (const auto &[id, _] : _waiters) {
			waitIds.push_back(id);
		}
		for (const auto id : waitIds) {
			const auto it = _waiters.find(id);
			if (it == _waiters.end() || it->second->done) {
				continue;
			}
			auto &w = *it->second;
			if (!w.batch.empty()) {
				// Once we've started settling a matched chat, bundle extra
				// consecutive bubbles from that same chat.
				const auto history = item->history();
				if (history->peer->id == w.batch.peerId
					&& w.batch.session.get() == &history->session()
					&& ItemMatchesFilter(item, w.filter)) {
					w.batch.addItem(item);
					scheduleWaitSettle(w);
				}
				continue;
			}
			if (ItemMatchesFilter(item, w.filter)) {
				w.batch.addItem(item);
				scheduleWaitSettle(w);
			}
		}

		// Notify persistent watches.
		auto watchIds = std::vector<QString>();
		watchIds.reserve(_watches.size());
		for (const auto &[id, _] : _watches) {
			watchIds.push_back(id);
		}
		const auto nowSec = QDateTime::currentSecsSinceEpoch();
		for (const auto &id : watchIds) {
			const auto it = _watches.find(id);
			if (it == _watches.end()) {
				continue;
			}
			auto &w = *it->second;
			if (w.cooldownSec > 0
				&& w.lastTriggeredAt > 0
				&& (nowSec - w.lastTriggeredAt) < w.cooldownSec) {
				continue;
			}
			if (!w.batch.empty()) {
				const auto history = item->history();
				if (history->peer->id == w.batch.peerId
					&& w.batch.session.get() == &history->session()
					&& ItemMatchesFilter(item, w.filter)) {
					w.batch.addItem(item);
					scheduleWatchSettle(w);
				}
				continue;
			}
			if (ItemMatchesFilter(item, w.filter)) {
				w.batch.addItem(item);
				scheduleWatchSettle(w);
			}
		}
	}

	void scheduleWaitSettle(WaiterEntry &w) {
		if (w.settleSec <= 0) {
			finishWait(w.id, true, false);
			return;
		}
		const auto elapsed = crl::now() - w.batch.firstMatchAt;
		const auto maxMs = crl::time(w.maxSettleSec) * 1000;
		const auto remaining = maxMs - elapsed;
		if (remaining <= 0) {
			finishWait(w.id, true, false);
			return;
		}
		const auto delay = std::min(crl::time(w.settleSec) * 1000, remaining);
		w.settleTimer.callOnce(delay);
	}

	void onWaitSettleFired(uint64 id) {
		const auto it = _waiters.find(id);
		if (it == _waiters.end() || it->second->done) {
			return;
		}
		auto &w = *it->second;
		const auto elapsed = crl::now() - w.batch.firstMatchAt;
		const auto maxMs = crl::time(w.maxSettleSec) * 1000;
		const auto remaining = maxMs - elapsed;
		if (remaining > 500
			&& !w.batch.empty()
			&& IsChatTyping(w.batch.session, w.batch.peerId)) {
			w.settleTimer.callOnce(std::min(kTypingExtendMs, remaining));
			return;
		}
		finishWait(id, true, false);
	}

	void onWaitTimedOut(uint64 id) {
		const auto it = _waiters.find(id);
		if (it == _waiters.end() || it->second->done) {
			return;
		}
		const auto hasMatched = !it->second->batch.empty();
		finishWait(id, hasMatched, !hasMatched);
	}

	void finishWait(uint64 id, bool matched, bool timedOut) {
		const auto it = _waiters.find(id);
		if (it == _waiters.end() || it->second->done) {
			return;
		}
		auto entry = std::move(it->second);
		_waiters.erase(it);
		entry->done = true;
		entry->settleTimer.cancel();
		entry->timeoutTimer.cancel();
		entry->settleTimer.setCallback(nullptr);
		entry->timeoutTimer.setCallback(nullptr);

		auto payload = QJsonObject();
		payload.insert(u"ok"_q, true);
		payload.insert(u"matched"_q, matched);
		payload.insert(u"timed_out"_q, timedOut);
		if (matched && !entry->batch.empty()) {
			payload.insert(u"chat"_q, entry->batch.chatSummary);
			payload.insert(u"count"_q, entry->batch.messages.size());
			payload.insert(u"last_msg_id"_q, entry->batch.maxMsgId());
			payload.insert(u"messages"_q, entry->batch.messages);
			payload.insert(u"markdown"_q, entry->batch.markdown);
		} else {
			payload.insert(u"count"_q, 0);
			payload.insert(u"messages"_q, QJsonArray());
		}

		auto cb = std::move(entry->onDone);
		notifyChanges();
		if (cb) {
			cb(std::move(payload));
		}
	}

	void scheduleWatchSettle(WatchEntry &w) {
		if (w.settleSec <= 0) {
			triggerWatch(w.id);
			return;
		}
		const auto elapsed = crl::now() - w.batch.firstMatchAt;
		const auto maxMs = crl::time(w.maxSettleSec) * 1000;
		const auto remaining = maxMs - elapsed;
		if (remaining <= 0) {
			triggerWatch(w.id);
			return;
		}
		const auto delay = std::min(crl::time(w.settleSec) * 1000, remaining);
		w.settleTimer.callOnce(delay);
	}

	void onWatchSettleFired(const QString &id) {
		const auto it = _watches.find(id);
		if (it == _watches.end()) {
			return;
		}
		auto &w = *it->second;
		const auto elapsed = crl::now() - w.batch.firstMatchAt;
		const auto maxMs = crl::time(w.maxSettleSec) * 1000;
		const auto remaining = maxMs - elapsed;
		if (remaining > 500
			&& !w.batch.empty()
			&& IsChatTyping(w.batch.session, w.batch.peerId)) {
			w.settleTimer.callOnce(std::min(kTypingExtendMs, remaining));
			return;
		}
		triggerWatch(id);
	}

	void triggerWatch(const QString &id) {
		const auto it = _watches.find(id);
		if (it == _watches.end()) {
			return;
		}
		auto &w = *it->second;
		if (w.batch.empty()) {
			return;
		}
		const auto nowSec = QDateTime::currentSecsSinceEpoch();
		w.lastTriggeredAt = nowSec;
		++w.triggerCount;

		// Advance afterMsgId for matched target so duplicate triggers can't
		// re-process old items.
		const auto maxId = MsgId(w.batch.maxMsgId());
		for (auto &t : w.filter.targets) {
			if (t.peerId == w.batch.peerId && maxId > t.afterMsgId) {
				t.afterMsgId = maxId;
			}
		}

		const auto chatSummary = w.batch.chatSummary;
		const auto chatTitle = chatSummary.value(u"title"_q).toString();
		const auto chatId = chatSummary.value(u"chat_id"_q).toInteger();
		const auto messages = w.batch.messages;
		const auto markdown = w.batch.markdown;
		const auto mode = w.mode;
		const auto instruction = w.instruction;
		const auto lsAddress = w.agLsAddress;
		const auto csrfToken = w.agCsrfToken;
		const auto projectId = w.agProjectId;
		const auto model = w.agModel;
		const auto oneShot = w.oneShot;
		w.batch.clear();

		auto eventObj = QJsonObject{
			{ u"watch_id"_q, id },
			{ u"triggered_at"_q, nowSec },
			{ u"mode"_q, mode },
			{ u"chat"_q, chatSummary },
			{ u"count"_q, messages.size() },
			{ u"last_msg_id"_q, qint64(maxId.bare) },
			{ u"messages"_q, messages },
			{ u"markdown"_q, markdown },
		};

		if (!lsAddress.isEmpty() && !csrfToken.isEmpty()) {
			dispatchToAntigravity(
				id,
				lsAddress,
				csrfToken,
				projectId,
				model,
				chatTitle,
				chatId,
				mode,
				instruction,
				markdown,
				eventObj);
		} else {
			recordPendingEvent(eventObj);
		}

		if (oneShot) {
			w.settleTimer.cancel();
			w.settleTimer.setCallback(nullptr);
			_watches.erase(it);
		}
		notifyChanges();
	}

	void dispatchToAntigravity(
			const QString &watchId,
			const QString &lsAddress,
			const QString &csrfToken,
			const QString &projectId,
			const QString &model,
			const QString &chatTitle,
			qint64 chatId,
			const QString &mode,
			const QString &instruction,
			const QString &markdown,
			const QJsonObject &fallbackEvent) {
		const auto modeGuide = (mode == u"auto"_q)
			? u"Mode: AUTO-REPLY. Follow the user instruction below. If the reply falls within the user's stated authorization, send the reply using Telegram MCP send_message (chat=%1) and continue waiting if appropriate; otherwise stop and ask the user."_q.arg(chatId)
			: (mode == u"draft"_q)
			? u"Mode: DRAFT-FOR-CONFIRMATION. Analyze the incoming Telegram messages and draft a suggested reply into the Telegram chat input box using set_draft(chat=%1, text=...), then summarize for the user. Do NOT send automatically."_q.arg(chatId)
			: u"Mode: NOTIFY-ONLY. Summarize and analyze the incoming Telegram messages for the user. Do NOT send messages or edit drafts."_q;

		auto promptText = u"[Telegram Watch Triggered: %1]\n"
			"Chat: %2 (chat_id=%3)\n"
			"%4\n"_q
			.arg(watchId, chatTitle)
			.arg(chatId)
			.arg(modeGuide);
		const auto persona = ReadPersonaConfig();
		const auto chatOv = ResolveChatPersonaOverride(
			persona,
			chatId,
			QString(),
			chatTitle);
		if (mode != u"notify"_q) {
			promptText.append(u"Reply persona mode: %1"_q.arg(persona.mode));
			if (persona.mode == u"smart"_q
				|| (persona.mode == u"custom"_q && persona.combineCustomWithSmart)) {
				promptText.append(u" (call get_owner_style_profile(chat=%1) first to match the owner's tone and style in this chat)"_q.arg(chatId));
			}
			promptText.append('\n');
			if (!persona.customPrompt.trimmed().isEmpty()
				&& persona.mode == u"custom"_q) {
				promptText.append(u"Custom persona prompt: %1\n"_q.arg(
					persona.customPrompt.trimmed()));
			}
			if (!chatOv.isEmpty()) {
				promptText.append(u"Per-chat style override: %1\n"_q.arg(chatOv));
			}
		}
		if (!instruction.isEmpty()) {
			promptText.append(u"User instruction: %1\n"_q.arg(instruction));
		}
		promptText.append(u"\nIncoming messages:\n%1\n"_q.arg(markdown));

		auto body = QJsonObject();
		body.insert(
			u"title"_q,
			u"TG: %1"_q.arg(chatTitle.isEmpty()
				? QString::number(chatId)
				: chatTitle));
		if (!projectId.isEmpty()) {
			body.insert(u"projectId"_q, projectId);
		}
		body.insert(u"model"_q, model.isEmpty() ? u"flash"_q : model);
		body.insert(u"tags"_q, QJsonArray{ u"telegram-watch"_q });
		body.insert(
			u"prompt"_q,
			QJsonArray{ QJsonObject{ { u"text"_q, promptText } } });

		const auto urlStr = lsAddress.startsWith(u"http"_q)
			? u"%1/product.v1.ConversationService/CreateConversation"_q.arg(lsAddress)
			: u"http://%1/product.v1.ConversationService/CreateConversation"_q.arg(lsAddress);

		auto req = QNetworkRequest(QUrl(urlStr));
		req.setHeader(QNetworkRequest::ContentTypeHeader, u"application/json"_q);
		req.setRawHeader("Connect-Protocol-Version", "1");
		req.setRawHeader("x-antigravity-csrf-token", csrfToken.toUtf8());
		req.setTransferTimeout(10000);

		const auto reply = _nam.post(
			req,
			QJsonDocument(body).toJson(QJsonDocument::Compact));
		QObject::connect(
			reply,
			&QNetworkReply::finished,
			reply,
			[this, reply, watchId, fallbackEvent] {
				const auto raw = reply->readAll();
				const auto err = reply->error();
				const auto errStr = reply->errorString();
				reply->deleteLater();

				const auto it = _watches.find(watchId);
				if (err != QNetworkReply::NoError) {
					if (it != _watches.end()) {
						it->second->lastError = errStr;
					}
					auto ev = fallbackEvent;
					ev.insert(u"dispatch_error"_q, errStr);
					recordPendingEvent(ev);
					return;
				}
				const auto doc = QJsonDocument::fromJson(raw);
				const auto convId = doc.object()
					.value(u"conversation"_q).toObject()
					.value(u"id"_q).toString();
				if (it != _watches.end()) {
					it->second->lastConversationId = convId;
					it->second->lastError.clear();
				}
			});
	}

	void recordPendingEvent(const QJsonObject &ev) {
		_pendingEvents.push_back(ev);
		while (_pendingEvents.size() > kMaxPendingEvents) {
			_pendingEvents.pop_front();
		}
	}

	void pruneExpiredWatches() {
		const auto nowSec = QDateTime::currentSecsSinceEpoch();
		auto removed = false;
		for (auto it = _watches.begin(); it != _watches.end();) {
			if (it->second->expiresAt > 0 && nowSec >= it->second->expiresAt) {
				it->second->settleTimer.cancel();
				it->second->settleTimer.setCallback(nullptr);
				it = _watches.erase(it);
				removed = true;
			} else {
				++it;
			}
		}
		if (removed) {
			notifyChanges();
		}
	}

	[[nodiscard]] QJsonObject serializeWatch(const WatchEntry &w) const {
		auto targetsArr = QJsonArray();
		for (const auto &t : w.filter.targets) {
			targetsArr.append(QJsonObject{
				{ u"peer_id"_q, QString::number(t.peerId.value) },
				{ u"title"_q, t.chatTitle },
				{ u"after_msg_id"_q, qint64(t.afterMsgId.bare) },
			});
		}
		auto obj = QJsonObject{
			{ u"watch_id"_q, w.id },
			{ u"mode"_q, w.mode },
			{ u"instruction"_q, w.instruction },
			{ u"any_chat"_q, w.filter.anyChat },
			{ u"targets"_q, targetsArr },
			{ u"from_user"_q, w.filter.fromUser },
			{ u"mentions_only"_q, w.filter.mentionsOnly },
			{ u"keyword"_q, w.filter.keyword },
			{ u"settle_sec"_q, w.settleSec },
			{ u"cooldown_sec"_q, w.cooldownSec },
			{ u"one_shot"_q, w.oneShot },
			{ u"antigravity_connected"_q, !w.agLsAddress.isEmpty() && !w.agCsrfToken.isEmpty() },
			{ u"created_at"_q, w.createdAt },
			{ u"expires_at"_q, w.expiresAt },
			{ u"trigger_count"_q, w.triggerCount },
		};
		if (!w.lastConversationId.isEmpty()) {
			obj.insert(u"last_conversation_id"_q, w.lastConversationId);
		}
		if (!w.lastError.isEmpty()) {
			obj.insert(u"last_error"_q, w.lastError);
		}
		return obj;
	}

	bool _subscribed = false;
	uint64 _nextWaitId = 0;
	std::map<uint64, std::unique_ptr<WaiterEntry>> _waiters;
	std::map<QString, std::unique_ptr<WatchEntry>> _watches;
	std::deque<QJsonObject> _pendingEvents;
	QNetworkAccessManager _nam;
	rpl::lifetime _domainLifetime;
	rpl::lifetime _sessionsLifetime;
	rpl::event_stream<> _changes;
};

[[nodiscard]] WaitEngine &Engine() {
	static auto instance = WaitEngine();
	return instance;
}

} // namespace

uint64 StartWait(
		const QJsonObject &args,
		Fn<void(QJsonObject)> onDone) {
	return Engine().startWait(args, std::move(onDone));
}

void CancelWait(uint64 waitId) {
	Engine().cancelWait(waitId);
}

ToolResult CreateWatch(const QJsonObject &args) {
	return Engine().createWatch(args);
}

QJsonObject ListWatches() {
	return Engine().listWatches();
}

QJsonObject RemoveWatch(const QString &watchId) {
	return Engine().removeWatch(watchId);
}

int ActiveWaitCount() {
	return Engine().activeWaitCount();
}

int ActiveWatchCount() {
	return Engine().activeWatchCount();
}

void StopAllListeners() {
	Engine().stopAllListeners();
}

rpl::producer<> ListenerChanges() {
	return Engine().changes();
}

} // namespace AiBridge
