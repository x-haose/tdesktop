/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_tools.h"

#include "ai_bridge/ai_bridge_markdown.h"
#include "ai_bridge/ai_bridge_media.h"
#include "ai_bridge/ai_bridge_serializer.h"
#include "ai_bridge/ai_bridge_settings.h"
#include "ai_bridge/ai_bridge_tools_common.h"
#include "ai_bridge/ai_bridge_tools_extra.h"
#include "api/api_common.h"
#include "apiwrap.h"
#include "base/timer.h"
#include "core/application.h"
#include "data/data_changes.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_chat_filters.h"
#include "data/data_drafts.h"
#include "data/data_folder.h"
#include "data/data_forum.h"
#include "data/data_forum_topic.h"
#include "data/data_histories.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/notify/data_notify_settings.h"
#include "dialogs/dialogs_indexed_list.h"
#include "dialogs/dialogs_key.h"
#include "dialogs/dialogs_main_list.h"
#include "dialogs/dialogs_row.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_widget.h"
#include "history/view/history_view_element.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "mainwidget.h"
#include "storage/localimageloader.h"
#include "storage/storage_account.h"
#include "storage/storage_media_prepare.h"
#include "ui/chat/attach/attach_prepare.h"
#include "ui/chat/attach/attach_send_files_way.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"

#include "styles/style_boxes.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QTimer>

namespace AiBridge {
namespace Detail {
namespace {

constexpr auto kRpcTimeout = crl::time(20000);
constexpr auto kMaxHistoryLimit = 200;
constexpr auto kMaxSearchLimit = 100;

struct RateLimiterState {
	base::flat_map<uint64, crl::time> floodUntil;
	base::flat_map<uint64, std::deque<crl::time>> recentCalls;
};

[[nodiscard]] RateLimiterState &Limiter() {
	static auto state = RateLimiterState();
	return state;
}

} // namespace

QString CheckRateLimit(not_null<Main::Session*> session) {
	const auto now = crl::now();
	const auto id = session->uniqueId();
	auto &state = Limiter();
	if (const auto it = state.floodUntil.find(id); it != end(state.floodUntil)) {
		if (it->second > now) {
			const auto secs = int((it->second - now + 999) / 1000);
			return u"rate limited by Telegram FLOOD_WAIT (%1s remaining)"_q
				.arg(secs);
		}
	}
	auto &calls = state.recentCalls[id];
	while (!calls.empty() && (now - calls.front()) > 5000) {
		calls.pop_front();
	}
	if (calls.size() >= 12) {
		return u"local rate limit reached (too many server RPCs in 5s)"_q;
	}
	calls.push_back(now);
	return QString();
}

void RecordFloodError(not_null<Main::Session*> session, const MTP::Error &error) {
	const auto type = error.type();
	if (type.startsWith(u"FLOOD_WAIT_"_q)) {
		const auto secs = type.mid(11).toInt();
		if (secs > 0) {
			Limiter().floodUntil[session->uniqueId()] = crl::now()
				+ crl::time(secs) * 1000;
		}
	}
}

ToolResult OkJson(QJsonObject data) {
	return {
		.ok = true,
		.text = QString::fromUtf8(
			QJsonDocument(data).toJson(QJsonDocument::Indented)),
		.data = std::move(data),
	};
}

ToolResult OkText(QString text, QJsonObject data) {
	return {
		.ok = true,
		.text = std::move(text),
		.data = std::move(data),
	};
}

ToolResult Err(QString message) {
	return {
		.ok = false,
		.error = std::move(message),
	};
}

QJsonObject Prop(
		const QString &type,
		const QString &desc,
		const QStringList &enumValues) {
	auto obj = QJsonObject();
	obj.insert(u"type"_q, type);
	obj.insert(u"description"_q, desc);
	if (!enumValues.isEmpty()) {
		auto arr = QJsonArray();
		for (const auto &v : enumValues) {
			arr.append(v);
		}
		obj.insert(u"enum"_q, arr);
	}
	return obj;
}

QJsonObject MakeToolDef(
		const QString &name,
		const QString &description,
		const QJsonObject &properties,
		const QStringList &required) {
	auto schema = QJsonObject();
	schema.insert(u"type"_q, u"object"_q);
	schema.insert(u"properties"_q, properties);
	if (!required.isEmpty()) {
		auto req = QJsonArray();
		for (const auto &r : required) {
			req.append(r);
		}
		schema.insert(u"required"_q, req);
	}
	auto tool = QJsonObject();
	tool.insert(u"name"_q, name);
	tool.insert(u"description"_q, description);
	tool.insert(u"inputSchema"_q, schema);
	return tool;
}

std::vector<ResolvedAccount> ResolveAccounts(
		const QJsonValue &param) {
	auto result = std::vector<ResolvedAccount>();
	const auto &domain = Core::App().domain();
	if (!domain.started()) {
		return result;
	}
	const auto ordered = domain.orderedAccounts();
	const auto active = &domain.active();

	const auto pushIfAuthed = [&](int idx, not_null<Main::Account*> acc) {
		if (const auto session = acc->maybeSession()) {
			result.push_back({ idx, acc, not_null{ session } });
		}
	};

	if (param.isUndefined() || param.isNull()) {
		for (auto i = 0; i < int(ordered.size()); ++i) {
			if (ordered[i] == active) {
				pushIfAuthed(i, ordered[i]);
				return result;
			}
		}
		if (!ordered.empty()) {
			pushIfAuthed(0, ordered.front());
		}
		return result;
	}

	if (param.isDouble()) {
		const auto num = qint64(param.toDouble());
		if (num >= 0 && num < int(ordered.size())) {
			pushIfAuthed(int(num), ordered[int(num)]);
			return result;
		}
		for (auto i = 0; i < int(ordered.size()); ++i) {
			if (const auto session = ordered[i]->maybeSession()) {
				if (qint64(peerToUser(session->userId()).bare) == num) {
					pushIfAuthed(i, ordered[i]);
					return result;
				}
			}
		}
		return result;
	}

	const auto str = param.toString().trimmed();
	const auto lower = str.toLower();
	if (str.isEmpty() || lower == u"active"_q) {
		return ResolveAccounts(QJsonValue());
	}
	if (lower == u"all"_q) {
		for (auto i = 0; i < int(ordered.size()); ++i) {
			pushIfAuthed(i, ordered[i]);
		}
		return result;
	}
	bool ok = false;
	const auto numeric = str.toLongLong(&ok);
	if (ok) {
		if (numeric >= 0 && numeric < int(ordered.size())) {
			pushIfAuthed(int(numeric), ordered[int(numeric)]);
			return result;
		}
		for (auto i = 0; i < int(ordered.size()); ++i) {
			if (const auto session = ordered[i]->maybeSession()) {
				if (qint64(peerToUser(session->userId()).bare) == numeric) {
					pushIfAuthed(i, ordered[i]);
					return result;
				}
			}
		}
	}
	const auto stripped = lower.startsWith('@') ? lower.mid(1) : lower;
	for (auto i = 0; i < int(ordered.size()); ++i) {
		if (const auto session = ordered[i]->maybeSession()) {
			const auto user = session->user();
			if (user->username().toLower() == stripped
				|| user->name().toLower() == lower
				|| user->name().toLower().contains(lower)) {
				pushIfAuthed(i, ordered[i]);
				return result;
			}
		}
	}
	return result;
}

History *ResolveHistory(
		not_null<Main::Session*> session,
		const QJsonValue &chatVal) {
	if (chatVal.isUndefined() || chatVal.isNull()) {
		return nullptr;
	}
	const auto str = chatVal.isDouble()
		? QString::number(qint64(chatVal.toDouble()))
		: chatVal.toString().trimmed();
	if (str.isEmpty()) {
		return nullptr;
	}
	const auto lower = str.toLower();
	if (lower == u"saved"_q || lower == u"me"_q || lower == u"self"_q) {
		return session->data().history(session->user());
	}

	auto checkList = [&](not_null<Dialogs::MainList*> list) -> History* {
		// Exact ID / username match first, then substring match.
		History *partial = nullptr;
		const auto stripped = lower.startsWith('@') ? lower.mid(1) : lower;
		bool ok = false;
		const auto numeric = str.toLongLong(&ok);
		for (const auto &row : list->indexed()->all()) {
			const auto history = row->history();
			if (!history) {
				continue;
			}
			const auto peer = history->peer;
			if (ok) {
				if (uint64(numeric) == peer->id.value
					|| PeerExternalId(peer) == numeric) {
					return history;
				}
				if (peer->isChannel()
					&& qint64(peerToChannel(peer->id).bare) == std::abs(numeric)) {
					return history;
				}
				if (peer->isChat()
					&& qint64(peerToChat(peer->id).bare) == std::abs(numeric)) {
					return history;
				}
				if (peer->isUser()
					&& qint64(peerToUser(peer->id).bare) == numeric) {
					return history;
				}
			}
			if (!peer->username().isEmpty()
				&& peer->username().toLower() == stripped) {
				return history;
			}
			if (peer->name().toLower() == lower) {
				return history;
			}
			if (!partial && peer->name().toLower().contains(lower)) {
				partial = history;
			}
		}
		return partial;
	};

	if (const auto h = checkList(session->data().chatsList())) {
		return h;
	}
	if (const auto folder = session->data().folderLoaded(Data::Folder::kId)) {
		if (const auto h = checkList(folder->chatsList())) {
			return h;
		}
	}
	// Direct peer lookup by raw ID if already loaded in memory.
	bool ok = false;
	const auto numeric = str.toLongLong(&ok);
	if (ok) {
		if (const auto peer = session->data().peerLoaded(PeerId(uint64(numeric)))) {
			return session->data().history(peer);
		}
		if (numeric < -1000000000000LL) {
			const auto bare = uint64(-numeric - 1000000000000LL);
			if (const auto peer = session->data().peerLoaded(peerFromChannel(bare))) {
				return session->data().history(peer);
			}
		} else if (numeric < 0) {
			if (const auto peer = session->data().peerLoaded(peerFromChat(uint64(-numeric)))) {
				return session->data().history(peer);
			}
		} else if (numeric > 0) {
			if (const auto peer = session->data().peerLoaded(peerFromUser(uint64(numeric)))) {
				return session->data().history(peer);
			}
		}
	}
	return nullptr;
}

TimeId ParseScheduleDate(const QJsonValue &val) {
	if (val.isUndefined() || val.isNull()) {
		return 0;
	}
	if (val.isDouble()) {
		return TimeId(std::max<qint64>(0, qint64(val.toDouble())));
	}
	const auto str = val.toString().trimmed().toLower();
	if (str.isEmpty()) {
		return 0;
	}
	if (str == u"when_online"_q || str == u"online"_q) {
		return Api::kScheduledUntilOnlineTimestamp;
	}
	bool ok = false;
	const auto numeric = str.toLongLong(&ok);
	if (ok && numeric > 0) {
		return TimeId(numeric);
	}
	const auto dt = QDateTime::fromString(val.toString().trimmed(), Qt::ISODate);
	if (dt.isValid()) {
		return TimeId(dt.toSecsSinceEpoch());
	}
	return 0;
}

std::vector<not_null<HistoryItem*>> CollectLocalMessages(
		not_null<History*> history,
		MsgId topicRootId,
		MsgId beforeId,
		MsgId afterId,
		TimeId sinceTime,
		TimeId untilTime) {
	auto items = std::vector<not_null<HistoryItem*>>();
	for (const auto &block : history->blocks) {
		for (const auto &view : block->messages) {
			const auto item = view->data();
			if (!item->isRegular()) {
				continue;
			}
			if (topicRootId && item->topicRootId() != topicRootId) {
				continue;
			}
			if (beforeId && item->id >= beforeId) {
				continue;
			}
			if (afterId && item->id <= afterId) {
				continue;
			}
			if (sinceTime && item->date() < sinceTime) {
				continue;
			}
			if (untilTime && item->date() > untilTime) {
				continue;
			}
			items.push_back(item);
		}
	}
	ranges::sort(items, [](not_null<HistoryItem*> a, not_null<HistoryItem*> b) {
		return a->id < b->id;
	});
	return items;
}

std::vector<not_null<HistoryItem*>> ParseMtpMessages(
		not_null<Main::Session*> session,
		const MTPmessages_Messages &data) {
	auto result = std::vector<not_null<HistoryItem*>>();
	data.match([&](const MTPDmessages_messagesNotModified &) {
	}, [&](const auto &d) {
		session->data().processUsers(d.vusers());
		session->data().processChats(d.vchats());
		for (const auto &msg : d.vmessages().v) {
			if (const auto item = session->data().addNewMessage(
					msg,
					MessageFlags(),
					NewMessageType::Existing)) {
				if (!IsPeerExcluded(item->history()->peer)) {
					result.push_back(item);
				}
			}
		}
	});
	return result;
}

} // namespace Detail

namespace {

using namespace Detail;

[[nodiscard]] MTPMessagesFilter ParseMediaFilter(const QString &filter) {
	const auto f = filter.trimmed().toLower();
	if (f == u"photo"_q || f == u"photos"_q) {
		return MTP_inputMessagesFilterPhotos();
	} else if (f == u"video"_q || f == u"videos"_q) {
		return MTP_inputMessagesFilterVideo();
	} else if (f == u"photo_video"_q || f == u"media"_q) {
		return MTP_inputMessagesFilterPhotoVideo();
	} else if (f == u"document"_q || f == u"file"_q || f == u"files"_q) {
		return MTP_inputMessagesFilterDocument();
	} else if (f == u"url"_q || f == u"link"_q || f == u"links"_q) {
		return MTP_inputMessagesFilterUrl();
	} else if (f == u"voice"_q) {
		return MTP_inputMessagesFilterVoice();
	} else if (f == u"audio"_q || f == u"music"_q) {
		return MTP_inputMessagesFilterMusic();
	} else if (f == u"gif"_q || f == u"animation"_q) {
		return MTP_inputMessagesFilterGif();
	} else if (f == u"round_video"_q || f == u"video_note"_q) {
		return MTP_inputMessagesFilterRoundVideo();
	}
	return MTP_inputMessagesFilterEmpty();
}

[[nodiscard]] ToolResult FormatMessagesResult(
		const QString &title,
		const std::vector<not_null<HistoryItem*>> &items,
		const QString &format,
		bool saveToFile,
		QJsonObject extraMeta = {}) {
	if (format == u"markdown"_q || saveToFile) {
		const auto md = FormatMessagesAsMarkdown(title, items);
		if (saveToFile) {
			const auto path = SaveMarkdownContextToFile(title, md);
			auto meta = extraMeta;
			meta.insert(u"title"_q, title);
			meta.insert(u"count"_q, int(items.size()));
			meta.insert(u"file_path"_q, path);
			meta.insert(u"bytes"_q, qint64(md.toUtf8().size()));
			if (!items.empty()) {
				meta.insert(u"oldest_id"_q, qint64(items.front()->id.bare));
				meta.insert(u"newest_id"_q, qint64(items.back()->id.bare));
			}
			return OkJson(meta);
		}
		return OkText(md, extraMeta);
	}
	auto arr = QJsonArray();
	for (const auto item : items) {
		arr.append(SerializeMessage(item, true, true));
	}
	auto out = extraMeta;
	out.insert(u"title"_q, title);
	out.insert(u"count"_q, int(items.size()));
	if (!items.empty()) {
		out.insert(u"oldest_id"_q, qint64(items.front()->id.bare));
		out.insert(u"newest_id"_q, qint64(items.back()->id.bare));
	}
	out.insert(u"messages"_q, arr);
	return OkJson(out);
}

void HandleListAccounts(Fn<void(ToolResult)> done) {
	const auto &domain = Core::App().domain();
	if (!domain.started()) {
		done(Err(u"domain not started"_q));
		return;
	}
	const auto ordered = domain.orderedAccounts();
	const auto active = &domain.active();
	auto list = QJsonArray();
	for (auto i = 0; i < int(ordered.size()); ++i) {
		list.append(SerializeAccount(i, ordered[i], ordered[i] == active));
	}
	auto out = QJsonObject();
	out.insert(u"count"_q, int(ordered.size()));
	out.insert(u"accounts"_q, list);
	done(OkJson(out));
}

void HandleListFolders(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	auto arr = QJsonArray();
	for (const auto &filter : session->data().chatsFilters().list()) {
		auto obj = QJsonObject();
		obj.insert(u"id"_q, int(filter.id()));
		obj.insert(u"title"_q, filter.title().text.text);
		arr.append(obj);
	}
	auto out = QJsonObject();
	out.insert(u"account_index"_q, accounts.front().index);
	out.insert(u"folders"_q, arr);
	done(OkJson(out));
}

void HandleListChats(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto unreadOnly = args.value(u"unread_only"_q).toBool(false);
	const auto deletedOnly = args.value(u"deleted_only"_q).toBool(false);
	const auto includeArchived = args.value(u"archived"_q).toBool(deletedOnly);
	const auto typeFilter = args.value(u"type"_q).toString().trimmed().toLower();
	const auto query = args.value(u"query"_q).toString().trimmed().toLower();
	const auto folderVal = args.value(u"folder"_q);
	const auto limit = std::clamp(args.value(u"limit"_q).toInt(50), 1, 300);

	auto chats = QJsonArray();
	for (const auto &acc : accounts) {
		const auto session = acc.session;
		auto collectFrom = [&](not_null<Dialogs::MainList*> list, bool archived) {
			for (const auto &row : list->indexed()->all()) {
				if (chats.size() >= limit) {
					return;
				}
				const auto history = row->history();
				if (!history) {
					continue;
				}
				const auto peer = history->peer;
				if (IsPeerExcluded(peer)) {
					continue;
				}
				if (deletedOnly) {
					const auto user = peer->asUser();
					if (!user || !user->isInaccessible()) {
						continue;
					}
				}
				if (unreadOnly && (!history->unreadCountKnown()
					|| history->unreadCount() <= 0)) {
					continue;
				}
				if (!typeFilter.isEmpty()
					&& PeerTypeString(peer) != typeFilter) {
					continue;
				}
				if (!query.isEmpty()) {
					const auto title = peer->name().toLower();
					const auto uname = peer->username().toLower();
					if (!title.contains(query) && !uname.contains(query)) {
						continue;
					}
				}
				auto obj = SerializeChatSummary(history, archived);
				if (accounts.size() > 1) {
					obj.insert(u"account_index"_q, acc.index);
					obj.insert(u"account_name"_q, session->user()->name());
				}
				chats.append(obj);
			}
		};

		if (!folderVal.isUndefined() && !folderVal.isNull()) {
			auto matched = false;
			for (const auto &f : session->data().chatsFilters().list()) {
				const auto byId = folderVal.isDouble()
					&& (int(f.id()) == folderVal.toInt());
				const auto byName = folderVal.isString()
					&& (f.title().text.text.toLower()
						== folderVal.toString().trimmed().toLower());
				if (byId || byName) {
					collectFrom(
						session->data().chatsFilters().chatsList(f.id()),
						false);
					matched = true;
					break;
				}
			}
			if (!matched) {
				done(Err(u"folder not found"_q));
				return;
			}
		} else {
			collectFrom(session->data().chatsList(), false);
			if (includeArchived && chats.size() < limit) {
				if (const auto folder = session->data().folderLoaded(
						Data::Folder::kId)) {
					collectFrom(folder->chatsList(), true);
				}
			}
		}
	}
	auto out = QJsonObject();
	out.insert(u"count"_q, chats.size());
	out.insert(u"chats"_q, chats);
	done(OkJson(out));
}

void HandleListTopics(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	const auto forum = history->asForum();
	if (!forum) {
		done(Err(u"chat is not a forum"_q));
		return;
	}
	const auto limit = std::clamp(args.value(u"limit"_q).toInt(50), 1, 200);
	const auto collectTopics = [=] {
		auto arr = QJsonArray();
		forum->enumerateTopics([&](not_null<Data::ForumTopic*> topic) {
			if (arr.size() < limit) {
				arr.append(SerializeTopic(topic));
			}
		});
		auto out = QJsonObject();
		out.insert(u"chat_title"_q, history->peer->name());
		out.insert(u"count"_q, arr.size());
		out.insert(u"topics"_q, arr);
		return out;
	};
	auto initial = collectTopics();
	if (initial.value(u"count"_q).toInt() > 0) {
		done(OkJson(initial));
		return;
	}
	if (const auto rateErr = CheckRateLimit(session); !rateErr.isEmpty()) {
		done(Err(rateErr));
		return;
	}
	struct State {
		rpl::lifetime lifetime;
		base::Timer timeout;
		bool finished = false;
	};
	const auto state = std::make_shared<State>();
	const auto finish = [=](ToolResult res) {
		if (state->finished) {
			return;
		}
		state->finished = true;
		state->timeout.cancel();
		state->timeout.setCallback(nullptr);
		state->lifetime.destroy();
		done(std::move(res));
	};
	state->timeout.setCallback([=] {
		finish(OkJson(collectTopics()));
	});
	state->timeout.callOnce(crl::time(6000));
	forum->chatsListChanges(
	) | rpl::on_next([=] {
		auto res = collectTopics();
		if (res.value(u"count"_q).toInt() > 0) {
			finish(OkJson(res));
		}
	}, state->lifetime);
	forum->requestTopics();
}

void HandleGetChatInfo(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	done(OkJson(SerializeChatDetail(history)));
}

void HandleGetActiveContext(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto window = Core::App().activeWindow()
		? Core::App().activeWindow()
		: Core::App().activePrimaryWindow();
	if (!window) {
		done(Err(u"no active Telegram window"_q));
		return;
	}
	const auto controller = window->sessionController();
	if (!controller) {
		done(Err(u"no active logged-in session"_q));
		return;
	}
	const auto session = &controller->session();
	const auto recentLimit = std::clamp(
		args.value(u"recent_limit"_q).toInt(20),
		0,
		100);
	const auto format = args.value(u"format"_q).toString(u"json"_q).toLower();

	auto out = QJsonObject();
	const auto &domain = Core::App().domain();
	const auto ordered = domain.orderedAccounts();
	auto accIndex = 0;
	for (auto i = 0; i < int(ordered.size()); ++i) {
		if (ordered[i].get() == &session->account()) {
			accIndex = i;
			break;
		}
	}
	out.insert(
		u"account"_q,
		SerializeAccount(accIndex, &session->account(), true));

	const auto activeKey = controller->activeChatCurrent();
	const auto history = activeKey.history();
	if (!history) {
		out.insert(u"active_chat"_q, QJsonValue::Null);
		done(OkJson(out));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"active chat is excluded by privacy settings"_q));
		return;
	}
	out.insert(u"active_chat"_q, SerializeChatDetail(history));

	auto topicRootId = MsgId();
	if (const auto topic = activeKey.topic()) {
		topicRootId = topic->rootId();
		out.insert(u"active_topic"_q, SerializeTopic(topic));
	}

	if (const auto draft = history->localDraft(topicRootId, PeerId())) {
		if (!draft->textWithTags.text.isEmpty()) {
			out.insert(u"draft_text"_q, draft->textWithTags.text);
		}
	}

	auto selectedArr = QJsonArray();
	auto selectedItems = std::vector<not_null<HistoryItem*>>();
	if (const auto mainWidget = controller->content()) {
		for (const auto &fullId : mainWidget->selectedMessages()) {
			if (const auto item = session->data().message(fullId)) {
				if (!IsPeerExcluded(item->history()->peer)) {
					selectedItems.push_back(item);
					selectedArr.append(SerializeMessage(item, true, true));
				}
			}
		}
	}
	out.insert(u"selected_count"_q, int(selectedItems.size()));
	if (!selectedItems.empty()) {
		out.insert(u"selected_messages"_q, selectedArr);
	}

	auto recentItems = CollectLocalMessages(
		history,
		topicRootId,
		MsgId(),
		MsgId(),
		0,
		0);
	if (int(recentItems.size()) > recentLimit) {
		recentItems.erase(
			recentItems.begin(),
			recentItems.end() - recentLimit);
	}
	if (format == u"markdown"_q) {
		const auto &useItems = !selectedItems.empty()
			? selectedItems
			: recentItems;
		const auto header = !selectedItems.empty()
			? u"%1 (Selected)"_q.arg(history->peer->name())
			: history->peer->name();
		done(OkText(FormatMessagesAsMarkdown(header, useItems), out));
		return;
	}
	auto recentArr = QJsonArray();
	for (const auto item : recentItems) {
		recentArr.append(SerializeMessage(item, true, true));
	}
	out.insert(u"recent_messages"_q, recentArr);
	done(OkJson(out));
}

void HandleOpenChat(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto acc = accounts.front();
	const auto history = ResolveHistory(acc.session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	const auto topicId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	const auto msgId = MsgId(args.value(u"msg_id"_q).toInteger(0));

	Core::App().domain().activate(acc.account);
	const auto window = Core::App().activeWindow()
		? Core::App().activeWindow()
		: Core::App().activePrimaryWindow();
	if (!window || !window->sessionController()) {
		done(Err(u"no active window to open chat"_q));
		return;
	}
	window->activate();
	const auto controller = window->sessionController();
	if (topicId) {
		if (const auto forum = history->asForum()) {
			if (const auto topic = forum->topicFor(topicId)) {
				controller->showThread(
					topic,
					msgId,
					Window::SectionShow::Way::ClearStack);
			} else {
				controller->showPeerHistory(
					history->peer->id,
					Window::SectionShow::Way::ClearStack,
					msgId ? msgId : topicId);
			}
		} else {
			controller->showPeerHistory(
				history->peer->id,
				Window::SectionShow::Way::ClearStack,
				msgId ? msgId : topicId);
		}
	} else {
		controller->showPeerHistory(
			history->peer->id,
			Window::SectionShow::Way::ClearStack,
			msgId);
	}
	auto out = QJsonObject();
	out.insert(u"opened"_q, true);
	out.insert(u"chat"_q, SerializeChatSummary(history));
	if (msgId) {
		out.insert(u"msg_id"_q, qint64(msgId.bare));
	}
	done(OkJson(out));
}

void HandleGetMessages(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	const auto limit = std::clamp(
		args.value(u"limit"_q).toInt(30),
		1,
		kMaxHistoryLimit);
	const auto topicId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	const auto beforeId = MsgId(args.value(u"before_id"_q).toInteger(0));
	const auto afterId = MsgId(args.value(u"after_id"_q).toInteger(0));
	const auto aroundId = MsgId(args.value(u"around_id"_q).toInteger(0));
	const auto sinceTime = TimeId(args.value(u"since_time"_q).toInteger(0));
	const auto untilTime = TimeId(args.value(u"until_time"_q).toInteger(0));
	const auto format = args.value(u"format"_q).toString(u"markdown"_q).toLower();
	const auto saveToFile = args.value(u"save_to_file"_q).toBool(false);
	const auto forceFetch = args.value(u"fetch_from_server"_q).toBool(true);

	auto local = CollectLocalMessages(
		history,
		topicId,
		beforeId,
		afterId,
		sinceTime,
		untilTime);

	const auto title = history->peer->isSelf()
		? u"Saved Messages"_q
		: history->peer->name();

	const auto needRemote = forceFetch
		&& (aroundId
			|| int(local.size()) < limit
			|| (beforeId && local.empty()));

	if (!needRemote) {
		if (int(local.size()) > limit) {
			local.erase(local.begin(), local.end() - limit);
		}
		done(FormatMessagesResult(title, local, format, saveToFile));
		return;
	}

	if (const auto rateErr = CheckRateLimit(session); !rateErr.isEmpty()) {
		// Fall back to whatever local messages we already have if any.
		if (!local.empty()) {
			if (int(local.size()) > limit) {
				local.erase(local.begin(), local.end() - limit);
			}
			auto meta = QJsonObject();
			meta.insert(u"warning"_q, rateErr);
			done(FormatMessagesResult(title, local, format, saveToFile, meta));
			return;
		}
		done(Err(rateErr));
		return;
	}

	const auto weakSession = base::make_weak(session.get());
	const auto peerId = history->peer->id;

	const auto finishWithItems = [=](std::vector<not_null<HistoryItem*>> items) {
		auto filtered = std::vector<not_null<HistoryItem*>>();
		filtered.reserve(items.size());
		for (const auto item : items) {
			if (topicId && item->topicRootId() != topicId) {
				continue;
			}
			if (beforeId && item->id >= beforeId) {
				continue;
			}
			if (afterId && item->id <= afterId) {
				continue;
			}
			if (sinceTime && item->date() < sinceTime) {
				continue;
			}
			if (untilTime && item->date() > untilTime) {
				continue;
			}
			filtered.push_back(item);
		}
		ranges::sort(
			filtered,
			[](not_null<HistoryItem*> a, not_null<HistoryItem*> b) {
				return a->id < b->id;
			});
		filtered.erase(
			ranges::unique(filtered),
			filtered.end());
		if (int(filtered.size()) > limit) {
			filtered.erase(filtered.begin(), filtered.end() - limit);
		}
		done(FormatMessagesResult(title, filtered, format, saveToFile));
	};

	const auto offsetId = aroundId
		? aroundId
		: beforeId
		? beforeId
		: MsgId(0);
	const auto addOffset = aroundId ? (-limit / 2) : 0;
	const auto reqLimit = std::min(limit, 100);

	if (topicId) {
		session->api().request(MTPmessages_GetReplies(
			history->peer->input(),
			MTP_int(topicId),
			MTP_int(offsetId),
			MTP_int(0),
			MTP_int(addOffset),
			MTP_int(reqLimit),
			MTP_int(0),
			MTP_int(afterId),
			MTP_long(0)
		)).done([=](const MTPmessages_Messages &result) {
			if (!weakSession) {
				done(Err(u"session closed"_q));
				return;
			}
			auto items = ParseMtpMessages(session, result);
			finishWithItems(std::move(items));
		}).fail([=](const MTP::Error &error) {
			if (weakSession) {
				RecordFloodError(session, error);
			}
			done(Err(u"GetReplies failed: %1"_q.arg(error.type())));
		}).send();
		return;
	}

	session->api().request(MTPmessages_GetHistory(
		history->peer->input(),
		MTP_int(offsetId),
		MTP_int(untilTime),
		MTP_int(addOffset),
		MTP_int(reqLimit),
		MTP_int(0),
		MTP_int(afterId),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		if (!weakSession) {
			done(Err(u"session closed"_q));
			return;
		}
		auto items = ParseMtpMessages(session, result);
		// Merge with local if limit > 100 and local has extra.
		if (const auto h = session->data().historyLoaded(peerId)) {
			auto merged = CollectLocalMessages(
				h,
				topicId,
				beforeId,
				afterId,
				sinceTime,
				untilTime);
			items.insert(items.end(), merged.begin(), merged.end());
		}
		finishWithItems(std::move(items));
	}).fail([=](const MTP::Error &error) {
		if (weakSession) {
			RecordFloodError(session, error);
		}
		done(Err(u"GetHistory failed: %1"_q.arg(error.type())));
	}).send();
}

void HandleGetThread(const QJsonObject &args, Fn<void(ToolResult)> done) {
	auto forwarded = args;
	const auto rootId = args.value(u"root_msg_id"_q).toInteger(0);
	if (rootId <= 0) {
		done(Err(u"root_msg_id is required"_q));
		return;
	}
	forwarded.insert(u"topic_id"_q, rootId);
	HandleGetMessages(forwarded, std::move(done));
}

void HandleGetUnreadSummary(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(
		args.contains(u"account"_q)
			? args.value(u"account"_q)
			: QJsonValue(u"all"_q));
	if (accounts.empty()) {
		done(Err(u"no logged-in accounts"_q));
		return;
	}
	const auto includeMuted = args.value(u"include_muted"_q).toBool(false);
	const auto maxChats = std::clamp(args.value(u"max_chats"_q).toInt(20), 1, 100);
	const auto perChat = std::clamp(
		args.value(u"messages_per_chat"_q).toInt(15),
		1,
		50);
	const auto format = args.value(u"format"_q).toString(u"markdown"_q).toLower();

	struct UnreadTarget {
		int accountIndex = 0;
		not_null<Main::Session*> session;
		not_null<History*> history;
		int unreadCount = 0;
	};
	auto targets = std::vector<UnreadTarget>();
	for (const auto &acc : accounts) {
		const auto session = acc.session;
		for (const auto &row : session->data().chatsList()->indexed()->all()) {
			if (int(targets.size()) >= maxChats) {
				break;
			}
			const auto history = row->history();
			if (!history || IsPeerExcluded(history->peer)) {
				continue;
			}
			if (!history->unreadCountKnown() || history->unreadCount() <= 0) {
				continue;
			}
			if (!includeMuted
				&& session->data().notifySettings().isMuted(history->peer)) {
				continue;
			}
			targets.push_back({
				acc.index,
				session,
				history,
				history->unreadCount(),
			});
		}
	}

	if (targets.empty()) {
		done(OkJson({ { u"unread_chats"_q, 0 }, { u"chats"_q, QJsonArray() } }));
		return;
	}

	struct Aggregate {
		std::vector<QJsonObject> results;
		QString markdown;
		int remaining = 0;
		bool finished = false;
	};
	const auto agg = std::make_shared<Aggregate>();
	agg->results.resize(targets.size());
	agg->remaining = int(targets.size());

	const auto maybeDone = [=] {
		if (agg->finished || agg->remaining > 0) {
			return;
		}
		agg->finished = true;
		if (format == u"markdown"_q) {
			done(OkText(agg->markdown));
			return;
		}
		auto arr = QJsonArray();
		for (const auto &r : agg->results) {
			if (!r.isEmpty()) {
				arr.append(r);
			}
		}
		done(OkJson({
			{ u"unread_chats"_q, arr.size() },
			{ u"chats"_q, arr },
		}));
	};

	for (auto i = 0; i < int(targets.size()); ++i) {
		const auto target = targets[i];
		const auto want = std::min(target.unreadCount, perChat);
		auto local = CollectLocalMessages(
			target.history,
			MsgId(),
			MsgId(),
			MsgId(),
			0,
			0);
		const auto recordChat = [=](std::vector<not_null<HistoryItem*>> items) {
			if (int(items.size()) > want) {
				items.erase(items.begin(), items.end() - want);
			}
			auto obj = SerializeChatSummary(target.history);
			obj.insert(u"account_index"_q, target.accountIndex);
			auto msgs = QJsonArray();
			for (const auto item : items) {
				msgs.append(SerializeMessage(item, true, true));
			}
			obj.insert(u"messages"_q, msgs);
			agg->results[i] = obj;
			agg->markdown.append(FormatMessagesAsMarkdown(
				u"%1 (unread: %2)"_q
					.arg(target.history->peer->name())
					.arg(target.unreadCount),
				items));
			agg->markdown.append(u"---\n\n"_q);
			--agg->remaining;
			maybeDone();
		};

		if (int(local.size()) >= want
			|| !CheckRateLimit(target.session).isEmpty()) {
			recordChat(std::move(local));
			continue;
		}
		const auto weakSession = base::make_weak(target.session.get());
		target.session->api().request(MTPmessages_GetHistory(
			target.history->peer->input(),
			MTP_int(0),
			MTP_int(0),
			MTP_int(0),
			MTP_int(want),
			MTP_int(0),
			MTP_int(0),
			MTP_long(0)
		)).done([=](const MTPmessages_Messages &result) {
			if (!weakSession) {
				recordChat({});
				return;
			}
			recordChat(ParseMtpMessages(target.session, result));
		}).fail([=](const MTP::Error &error) {
			if (weakSession) {
				RecordFloodError(target.session, error);
			}
			recordChat(local);
		}).send();
	}
}

void HandleSearchMessages(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto query = args.value(u"query"_q).toString().trimmed();
	const auto mediaFilterStr = args.value(u"media_filter"_q).toString();
	const auto filter = ParseMediaFilter(mediaFilterStr);
	if (query.isEmpty() && filter.type() == mtpc_inputMessagesFilterEmpty) {
		done(Err(u"query or media_filter is required"_q));
		return;
	}
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto limit = std::clamp(
		args.value(u"limit"_q).toInt(30),
		1,
		kMaxSearchLimit);
	const auto sinceTime = TimeId(args.value(u"since_time"_q).toInteger(0));
	const auto untilTime = TimeId(args.value(u"until_time"_q).toInteger(0));
	const auto topicId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	const auto format = args.value(u"format"_q).toString(u"markdown"_q).toLower();
	const auto saveToFile = args.value(u"save_to_file"_q).toBool(false);

	// Single-chat search when `chat` is specified.
	if (args.contains(u"chat"_q) && !args.value(u"chat"_q).isNull()) {
		const auto session = accounts.front().session;
		const auto history = ResolveHistory(session, args.value(u"chat"_q));
		if (!history) {
			done(Err(u"chat not found"_q));
			return;
		}
		if (IsPeerExcluded(history->peer)) {
			done(Err(u"chat is excluded by privacy settings"_q));
			return;
		}
		if (const auto rateErr = CheckRateLimit(session); !rateErr.isEmpty()) {
			done(Err(rateErr));
			return;
		}
		PeerData *fromPeer = nullptr;
		if (args.contains(u"from_user"_q)) {
			if (const auto fh = ResolveHistory(
					session,
					args.value(u"from_user"_q))) {
				fromPeer = fh->peer;
			}
		}
		using Flag = MTPmessages_Search::Flag;
		const auto weakSession = base::make_weak(session.get());
		session->api().request(MTPmessages_Search(
			MTP_flags((fromPeer ? Flag::f_from_id : Flag())
				| (topicId ? Flag::f_top_msg_id : Flag())),
			history->peer->input(),
			MTP_string(query),
			fromPeer ? fromPeer->input() : MTP_inputPeerEmpty(),
			MTP_inputPeerEmpty(),
			MTP_vector<MTPReaction>(0),
			MTP_int(topicId),
			filter,
			MTP_int(sinceTime),
			MTP_int(untilTime),
			MTP_int(0),
			MTP_int(0),
			MTP_int(limit),
			MTP_int(0),
			MTP_int(0),
			MTP_long(0)
		)).done([=](const MTPmessages_Messages &result) {
			if (!weakSession) {
				done(Err(u"session closed"_q));
				return;
			}
			auto items = ParseMtpMessages(session, result);
			ranges::sort(
				items,
				[](not_null<HistoryItem*> a, not_null<HistoryItem*> b) {
					return a->date() < b->date();
				});
			done(FormatMessagesResult(
				u"Search '%1' in %2"_q.arg(query, history->peer->name()),
				items,
				format,
				saveToFile));
		}).fail([=](const MTP::Error &error) {
			if (weakSession) {
				RecordFloodError(session, error);
			}
			done(Err(u"Search failed: %1"_q.arg(error.type())));
		}).send();
		return;
	}

	// Global search across 1 or all resolved accounts.
	struct GlobalAgg {
		std::vector<not_null<HistoryItem*>> items;
		int remaining = 0;
		bool finished = false;
	};
	const auto agg = std::make_shared<GlobalAgg>();
	agg->remaining = int(accounts.size());

	const auto maybeFinish = [=] {
		if (agg->finished || agg->remaining > 0) {
			return;
		}
		agg->finished = true;
		ranges::sort(
			agg->items,
			[](not_null<HistoryItem*> a, not_null<HistoryItem*> b) {
				return a->date() < b->date();
			});
		if (int(agg->items.size()) > limit) {
			agg->items.erase(agg->items.begin(), agg->items.end() - limit);
		}
		done(FormatMessagesResult(
			u"Global search '%1'"_q.arg(query),
			agg->items,
			format,
			saveToFile));
	};

	for (const auto &acc : accounts) {
		const auto session = acc.session;
		if (!CheckRateLimit(session).isEmpty()) {
			--agg->remaining;
			maybeFinish();
			continue;
		}
		const auto weakSession = base::make_weak(session.get());
		session->api().request(MTPmessages_SearchGlobal(
			MTP_flags(MTPmessages_SearchGlobal::Flags(0)),
			MTP_int(0),
			MTPInputChannel(),
			MTP_string(query),
			filter,
			MTP_int(sinceTime),
			MTP_int(untilTime),
			MTP_int(0),
			MTP_inputPeerEmpty(),
			MTP_int(0),
			MTP_int(limit)
		)).done([=](const MTPmessages_Messages &result) {
			if (weakSession) {
				auto items = ParseMtpMessages(session, result);
				agg->items.insert(
					agg->items.end(),
					items.begin(),
					items.end());
			}
			--agg->remaining;
			maybeFinish();
		}).fail([=](const MTP::Error &error) {
			if (weakSession) {
				RecordFloodError(session, error);
			}
			--agg->remaining;
			maybeFinish();
		}).send();
	}
}

void HandleGetMedia(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	const auto msgId = MsgId(args.value(u"msg_id"_q).toInteger(0));
	if (!msgId) {
		done(Err(u"msg_id is required"_q));
		return;
	}
	const auto item = session->data().message(history->peer->id, msgId);
	if (!item) {
		done(Err(u"message not loaded locally; call get_messages around this id first"_q));
		return;
	}
	const auto downloadIfNeeded = args.value(u"download_if_needed"_q).toBool(true);
	const auto maxSizeMb = args.value(u"max_size_mb"_q).toInt(25);
	const auto inlineImage = args.value(u"inline_image"_q).toBool(true);

	ResolveMediaAsync(
		session,
		not_null{ item },
		downloadIfNeeded,
		maxSizeMb,
		inlineImage,
		[done = std::move(done)](MediaExportResult res) mutable {
			if (!res.ok) {
				done(Err(res.error));
				return;
			}
			auto obj = QJsonObject();
			obj.insert(u"kind"_q, res.kind);
			obj.insert(u"path"_q, res.path);
			obj.insert(u"mime"_q, res.mime);
			obj.insert(u"size"_q, res.size);
			auto toolRes = OkJson(obj);
			toolRes.inlineImageBase64 = std::move(res.inlineImageBase64);
			toolRes.inlineImageMime = std::move(res.inlineImageMime);
			done(std::move(toolRes));
		});
}

void HandleOcrMedia(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	const auto msgId = MsgId(args.value(u"msg_id"_q).toInteger(0));
	const auto item = msgId
		? session->data().message(history->peer->id, msgId)
		: nullptr;
	if (!item) {
		done(Err(u"message not found locally; call get_messages first"_q));
		return;
	}
	OcrMediaAsync(
		session,
		not_null{ item },
		[done = std::move(done)](OcrResult res) mutable {
			if (!res.ok) {
				done(Err(res.error));
				return;
			}
			done(OkJson({
				{ u"text"_q, res.text },
				{ u"path"_q, res.path },
			}));
		});
}

void HandleSetDraft(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto acc = accounts.front();
	const auto history = ResolveHistory(acc.session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	const auto rawText = args.value(u"text"_q).toString();
	const auto topicId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	const auto replyToMsgId = MsgId(args.value(u"reply_to_msg_id"_q).toInteger(0));
	const auto parseMd = args.value(u"parse_markdown"_q).toBool(true);
	const auto shouldOpen = args.value(u"open_chat"_q).toBool(false);

	auto textWithTags = TextWithTags{ rawText, {} };
	if (parseMd && !rawText.isEmpty()) {
		if (auto converted = MarkdownToTelegramText(acc.session, rawText)) {
			textWithTags = std::move(*converted);
		}
	}
	auto reply = FullReplyTo{
		.messageId = replyToMsgId
			? FullMsgId(history->peer->id, replyToMsgId)
			: FullMsgId(),
		.topicRootId = topicId,
	};
	const auto cursorPos = int(textWithTags.text.size());
	history->setLocalDraft(std::make_unique<Data::Draft>(
		textWithTags,
		reply,
		SuggestOptions(),
		MessageCursor{ cursorPos, cursorPos, Ui::kQFixedMax },
		Data::WebPageDraft()));
	history->clearLocalEditDraft(topicId, PeerId());
	acc.session->changes().entryUpdated(
		history,
		Data::EntryUpdate::Flag::LocalDraftSet);
	acc.session->local().writeDrafts(history);

	if (shouldOpen) {
		HandleOpenChat(args, [=](ToolResult) {
			done(OkJson({
				{ u"ok"_q, true },
				{ u"chat"_q, SerializeChatSummary(history) },
				{ u"draft_length"_q, int(textWithTags.text.size()) },
				{ u"opened"_q, true },
			}));
		});
		return;
	}
	done(OkJson({
		{ u"ok"_q, true },
		{ u"chat"_q, SerializeChatSummary(history) },
		{ u"draft_length"_q, int(textWithTags.text.size()) },
	}));
}

void HandleMarkRead(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (IsPeerExcluded(history->peer)) {
		done(Err(u"chat is excluded by privacy settings"_q));
		return;
	}
	const auto maxId = MsgId(args.value(u"max_id"_q).toInteger(0));
	if (maxId) {
		session->data().histories().readInboxTill(history, maxId);
	} else {
		session->data().histories().readInbox(history);
	}
	done(OkJson({
		{ u"ok"_q, true },
		{ u"chat"_q, SerializeChatSummary(history) },
	}));
}

void HandleSendMessage(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (!CanSendToPeer(history->peer)) {
		done(Err(u"sending to this chat is disabled by AI Bridge policy "
			u"(use set_draft instead, or enable send permission in Settings > Advanced > AI Bridge)"_q));
		return;
	}
	const auto rawText = args.value(u"text"_q).toString();
	if (rawText.trimmed().isEmpty()) {
		done(Err(u"text is required"_q));
		return;
	}
	const auto topicId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	const auto replyToMsgId = MsgId(args.value(u"reply_to_msg_id"_q).toInteger(0));
	const auto parseMd = args.value(u"parse_markdown"_q).toBool(true);
	const auto silent = args.value(u"silent"_q).toBool(false);

	auto textWithTags = TextWithTags{ rawText, {} };
	if (parseMd) {
		if (auto converted = MarkdownToTelegramText(session, rawText)) {
			textWithTags = std::move(*converted);
		}
	}

	auto action = Api::SendAction(history);
	action.clearDraft = false;
	action.options.silent = silent;
	action.options.scheduled = ParseScheduleDate(args.value(u"schedule_date"_q));
	action.replyTo.topicRootId = topicId;
	if (replyToMsgId) {
		action.replyTo.messageId = FullMsgId(history->peer->id, replyToMsgId);
	}
	auto message = Api::MessageToSend(std::move(action));
	message.textWithTags = std::move(textWithTags);

	const auto weakSession = base::make_weak(session.get());
	const auto peerId = history->peer->id;
	const auto sentAt = QDateTime::currentSecsSinceEpoch();
	session->api().sendMessage(
		std::move(message),
		std::nullopt,
		[=, done = std::move(done)](bool success) mutable {
			if (!success) {
				done(Err(u"failed to send message"_q));
				return;
			}
			qint64 lastMsgId = 0;
			auto chatObj = QJsonObject();
			if (const auto s = weakSession.get()) {
				if (const auto h = s->data().historyLoaded(peerId)) {
					chatObj = SerializeChatSummary(h);
					if (const auto last = h->lastMessage()) {
						lastMsgId = qint64(last->id.bare);
					}
				}
			}
			done(OkJson({
				{ u"sent"_q, true },
				{ u"sent_at"_q, sentAt },
				{ u"last_msg_id"_q, lastMsgId },
				{ u"chat"_q, chatObj },
			}));
		});
}

void HandleSendMedia(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto history = ResolveHistory(session, args.value(u"chat"_q));
	if (!history) {
		done(Err(u"chat not found"_q));
		return;
	}
	if (!CanSendToPeer(history->peer)) {
		done(Err(u"sending to this chat is disabled by AI Bridge policy "
			u"(enable send permission in Settings > Advanced > AI Bridge)"_q));
		return;
	}

	auto filePaths = QStringList();
	if (const auto single = args.value(u"path"_q).toString().trimmed()
		; !single.isEmpty()) {
		filePaths.push_back(single);
	}
	if (args.value(u"paths"_q).isArray()) {
		for (const auto &v : args.value(u"paths"_q).toArray()) {
			const auto p = v.toString().trimmed();
			if (!p.isEmpty()) {
				filePaths.push_back(p);
			}
		}
	}
	if (filePaths.isEmpty()) {
		done(Err(u"path or paths is required"_q));
		return;
	}

	auto resolvedPaths = QStringList();
	for (const auto &raw : filePaths) {
		const auto info = QFileInfo(raw);
		if (!info.exists()) {
			done(Err(u"file does not exist: %1"_q.arg(raw)));
			return;
		}
		if (!info.isFile()) {
			done(Err(u"path is not a regular file: %1"_q.arg(raw)));
			return;
		}
		if (info.size() <= 0) {
			done(Err(u"file is empty: %1"_q.arg(raw)));
			return;
		}
		resolvedPaths.push_back(info.absoluteFilePath());
	}

	const auto rawCaption = args.value(u"caption"_q).toString();
	const auto parseMd = args.value(u"parse_markdown"_q).toBool(true);
	const auto asFile = args.value(u"as_file"_q).toBool(false);
	const auto groupAsAlbum = args.value(u"group_as_album"_q).toBool(true);
	const auto spoiler = args.value(u"spoiler"_q).toBool(false);
	const auto silent = args.value(u"silent"_q).toBool(false);
	const auto topicId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	const auto replyToMsgId = MsgId(args.value(u"reply_to_msg_id"_q).toInteger(0));

	auto caption = TextWithTags();
	if (!rawCaption.isEmpty()) {
		caption = TextWithTags{ rawCaption, {} };
		if (parseMd) {
			if (auto converted = MarkdownToTelegramText(session, rawCaption)) {
				caption = std::move(*converted);
			}
		}
	}

	const auto chunkSize = std::max(1, Ui::MaxAlbumItems());
	auto preparedChunks = std::vector<Ui::PreparedList>();
	for (auto offset = 0; offset < resolvedPaths.size(); offset += chunkSize) {
		const auto slice = resolvedPaths.mid(offset, chunkSize);
		auto list = Storage::PrepareMediaList(
			slice,
			st::sendMediaPreviewSize,
			session->premium());
		if (list.error != Ui::PreparedList::Error::None) {
			const auto reason = [&] {
				switch (list.error) {
				case Ui::PreparedList::Error::Directory:
					return u"path is a directory"_q;
				case Ui::PreparedList::Error::EmptyFile:
					return u"file is empty"_q;
				case Ui::PreparedList::Error::TooLargeFile:
					return u"file exceeds Telegram size limit"_q;
				case Ui::PreparedList::Error::NonLocalUrl:
					return u"non-local file URL"_q;
				case Ui::PreparedList::Error::None:
					break;
				}
				return u"failed to prepare media"_q;
			}();
			done(Err(u"%1: %2"_q.arg(reason, list.errorData)));
			return;
		}
		if (list.files.empty()) {
			done(Err(u"no valid files prepared"_q));
			return;
		}
		preparedChunks.push_back(std::move(list));
	}

	auto action = Api::SendAction(history);
	action.clearDraft = false;
	action.options.silent = silent;
	action.options.scheduled = ParseScheduleDate(args.value(u"schedule_date"_q));
	action.replyTo.topicRootId = topicId;
	if (replyToMsgId) {
		action.replyTo.messageId = FullMsgId(history->peer->id, replyToMsgId);
	}

	auto way = Ui::SendFilesWay();
	way.setSendImagesAsPhotos(!asFile);
	way.setGroupFiles(groupAsAlbum);
	const auto sendType = asFile ? SendMediaType::File : SendMediaType::Photo;

	auto captionApplied = false;
	auto sentFiles = QJsonArray();
	for (auto &chunk : preparedChunks) {
		for (auto &file : chunk.files) {
			file.spoiler = spoiler;
			sentFiles.append(file.path);
		}
		if (!captionApplied && !caption.text.isEmpty() && !chunk.files.empty()) {
			chunk.files.front().caption = caption;
			captionApplied = true;
		}
		auto groups = Ui::DivideByGroups(std::move(chunk), way, false);
		for (auto &group : groups) {
			const auto album = (group.type != Ui::AlbumType::None)
				? std::make_shared<SendingAlbum>()
				: nullptr;
			session->api().sendFiles(
				std::move(group.list),
				sendType,
				album,
				action);
		}
	}

	qint64 lastMsgId = 0;
	if (const auto last = history->lastMessage()) {
		lastMsgId = qint64(last->id.bare);
	}
	done(OkJson({
		{ u"queued"_q, true },
		{ u"sent_at"_q, QDateTime::currentSecsSinceEpoch() },
		{ u"last_msg_id"_q, lastMsgId },
		{ u"count"_q, sentFiles.size() },
		{ u"files"_q, sentFiles },
		{ u"as_file"_q, asFile },
		{ u"chat"_q, SerializeChatSummary(history) },
	}));
}

void HandleDeleteChats(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto allDeleted = args.value(u"all_deleted_accounts"_q).toBool(false);
	const auto includeArchived = args.value(u"include_archived"_q).toBool(allDeleted);
	const auto revoke = args.value(u"revoke"_q).toBool(true);
	const auto dryRun = args.value(u"dry_run"_q).toBool(false);
	const auto maxCount = std::clamp(args.value(u"limit"_q).toInt(100), 1, 200);

	const auto accounts = ResolveAccounts(
		args.contains(u"account"_q)
			? args.value(u"account"_q)
			: (allDeleted ? QJsonValue(u"active"_q) : QJsonValue()));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}

	struct Target {
		int accountIndex = 0;
		not_null<Main::Session*> session;
		not_null<History*> history;
	};
	auto targets = std::vector<Target>();
	auto skipped = QJsonArray();
	auto seen = base::flat_set<std::pair<uint64, PeerId>>();

	const auto tryAdd = [&](
			int accIndex,
			not_null<Main::Session*> session,
			not_null<History*> history) {
		if (int(targets.size()) >= maxCount) {
			return;
		}
		if (!seen.emplace(session->uniqueId(), history->peer->id).second) {
			return;
		}
		if (!CanDeletePeer(history->peer)) {
			auto item = SerializeChatSummary(history);
			item.insert(u"account_index"_q, accIndex);
			item.insert(
				u"reason"_q,
				u"blocked by AI Bridge delete policy (only deleted accounts allowed by default)"_q);
			skipped.append(item);
			return;
		}
		targets.push_back({ accIndex, session, history });
	};

	if (allDeleted) {
		for (const auto &acc : accounts) {
			const auto session = acc.session;
			auto scanList = [&](not_null<Dialogs::MainList*> list) {
				for (const auto &row : list->indexed()->all()) {
					if (int(targets.size()) >= maxCount) {
						return;
					}
					const auto history = row->history();
					if (!history) {
						continue;
					}
					if (const auto user = history->peer->asUser()
						; user && user->isInaccessible()) {
						tryAdd(acc.index, session, history);
					}
				}
			};
			scanList(session->data().chatsList());
			if (includeArchived && int(targets.size()) < maxCount) {
				if (const auto folder = session->data().folderLoaded(
						Data::Folder::kId)) {
					scanList(folder->chatsList());
				}
			}
		}
	} else {
		auto requested = std::vector<QJsonValue>();
		if (args.contains(u"chat"_q) && !args.value(u"chat"_q).isNull()) {
			requested.push_back(args.value(u"chat"_q));
		}
		if (args.value(u"chats"_q).isArray()) {
			for (const auto &v : args.value(u"chats"_q).toArray()) {
				requested.push_back(v);
			}
		}
		if (requested.empty()) {
			done(Err(u"provide 'chat', 'chats', or set all_deleted_accounts=true"_q));
			return;
		}
		const auto acc = accounts.front();
		for (const auto &val : requested) {
			if (const auto history = ResolveHistory(acc.session, val)) {
				tryAdd(acc.index, acc.session, history);
			} else {
				skipped.append(QJsonObject{
					{ u"input"_q, val },
					{ u"reason"_q, u"chat not found"_q },
				});
			}
		}
	}

	auto summaryList = QJsonArray();
	for (const auto &t : targets) {
		auto obj = SerializeChatSummary(t.history);
		obj.insert(u"account_index"_q, t.accountIndex);
		summaryList.append(obj);
	}

	if (dryRun || targets.empty()) {
		done(OkJson({
			{ u"dry_run"_q, dryRun },
			{ u"matched_count"_q, int(targets.size()) },
			{ u"deleted_count"_q, 0 },
			{ u"chats"_q, summaryList },
			{ u"skipped"_q, skipped },
		}));
		return;
	}

	// Pace deletions gently (150ms apart) to avoid Telegram FLOOD_WAIT.
	struct BatchItem {
		int accountIndex = 0;
		base::weak_ptr<Main::Session> session;
		PeerId peerId;
	};
	struct BatchState {
		std::vector<BatchItem> queue;
		QJsonArray deleted;
		QJsonArray skipped;
		Fn<void(ToolResult)> done;
		bool revoke = false;
		size_t cursor = 0;
	};
	struct Runner {
		static void Step(std::shared_ptr<BatchState> state) {
			if (!state) {
				return;
			}
			if (state->cursor >= state->queue.size()) {
				auto finish = std::move(state->done);
				const auto payload = QJsonObject{
					{ u"dry_run"_q, false },
					{ u"deleted_count"_q, state->deleted.size() },
					{ u"deleted"_q, state->deleted },
					{ u"skipped"_q, state->skipped },
				};
				if (finish) {
					finish(OkJson(payload));
				}
				return;
			}
			const auto item = state->queue[state->cursor++];
			if (const auto session = item.session.get()) {
				if (const auto history = session->data().historyLoaded(item.peerId)) {
					const auto peer = history->peer;
					auto obj = SerializeChatSummary(history);
					obj.insert(u"account_index"_q, item.accountIndex);
					AuditLog(u"delete_chat"_q, {
						{ u"peer_id"_q, QString::number(peer->id.value) },
						{ u"title"_q, peer->name() },
					});
					if (const auto channel = peer->asChannel()) {
						session->api().leaveChannel(channel);
					} else {
						session->api().deleteConversation(peer, state->revoke);
					}
					state->deleted.append(obj);
				}
			}
			if (state->cursor < state->queue.size()) {
				QTimer::singleShot(
					150,
					QCoreApplication::instance(),
					[state = std::move(state)]() mutable {
						Runner::Step(std::move(state));
					});
			} else {
				Runner::Step(std::move(state));
			}
		}
	};
	const auto state = std::make_shared<BatchState>();
	state->queue.reserve(targets.size());
	for (const auto &t : targets) {
		state->queue.push_back({
			t.accountIndex,
			base::make_weak(t.session.get()),
			t.history->peer->id,
		});
	}
	state->skipped = std::move(skipped);
	state->done = std::move(done);
	state->revoke = revoke;
	Runner::Step(state);
}

} // namespace

QJsonArray ToolsListJson() {
	auto tools = QJsonArray();

	tools.append(MakeToolDef(
		u"get_active_context"_q,
		u"Get the currently open chat/topic, currently selected messages, recent visible messages, and current input draft from the active Telegram Desktop window."_q,
		{
			{ u"recent_limit"_q, Prop(u"integer"_q, u"Max recent messages to include (0-100, default 20)."_q) },
			{ u"format"_q, Prop(u"string"_q, u"Output format."_q, { u"json"_q, u"markdown"_q }) },
		}));

	tools.append(MakeToolDef(
		u"open_chat"_q,
		u"Activate the Telegram Desktop window and jump to a specific chat, forum topic, and/or message ID."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, peer_id, @username, 'saved', or title substring."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic root message ID."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Optional message ID to scroll to."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account index, user_id, @username, or 'active'."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"list_accounts"_q,
		u"List all logged-in Telegram accounts in this Telegram Desktop instance with unread counts and active status."_q,
		{}));

	tools.append(MakeToolDef(
		u"list_folders"_q,
		u"List chat folders (filters) configured for an account."_q,
		{
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector (default 'active')."_q) },
		}));

	tools.append(MakeToolDef(
		u"list_chats"_q,
		u"List or filter chats across one or all accounts. Supports folder, archived, unread_only, type, and title/username query."_q,
		{
			{ u"account"_q, Prop(u"string"_q, u"Account selector: 'active', 'all', index, user_id, or @username."_q) },
			{ u"folder"_q, Prop(u"string"_q, u"Optional folder name or ID."_q) },
			{ u"archived"_q, Prop(u"boolean"_q, u"Include archived chats (default false; true when deleted_only=true)."_q) },
			{ u"unread_only"_q, Prop(u"boolean"_q, u"Only return chats with unread messages."_q) },
			{ u"deleted_only"_q, Prop(u"boolean"_q, u"Only return chats with Deleted Accounts (inaccessible users)."_q) },
			{ u"type"_q, Prop(u"string"_q, u"Filter by chat type."_q, { u"user"_q, u"bot"_q, u"group"_q, u"supergroup"_q, u"channel"_q, u"saved_messages"_q }) },
			{ u"query"_q, Prop(u"string"_q, u"Substring match against chat title or username."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Max chats to return (default 50, max 300)."_q) },
		}));

	tools.append(MakeToolDef(
		u"list_topics"_q,
		u"List forum topics in a forum supergroup."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Forum chat ID, @username, or title."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Max topics (default 50)."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"get_chat_info"_q,
		u"Get detailed metadata for a chat, channel, group, or user."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"get_messages"_q,
		u"Fetch messages from a chat or forum topic (automatically loads history from Telegram servers when needed). Preserves replies, forwards, polls, reactions, media info, and transcriptions."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic root ID."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Number of messages (default 30, max 200)."_q) },
			{ u"before_id"_q, Prop(u"integer"_q, u"Return messages strictly older than this msg_id (for pagination)."_q) },
			{ u"after_id"_q, Prop(u"integer"_q, u"Return messages strictly newer than this msg_id."_q) },
			{ u"around_id"_q, Prop(u"integer"_q, u"Center fetched messages around this msg_id."_q) },
			{ u"since_time"_q, Prop(u"integer"_q, u"Unix timestamp lower bound."_q) },
			{ u"until_time"_q, Prop(u"integer"_q, u"Unix timestamp upper bound."_q) },
			{ u"format"_q, Prop(u"string"_q, u"Output format (default 'markdown')."_q, { u"markdown"_q, u"json"_q }) },
			{ u"save_to_file"_q, Prop(u"boolean"_q, u"Write formatted Markdown to a temp file and return its path instead of full inline text."_q) },
			{ u"fetch_from_server"_q, Prop(u"boolean"_q, u"Fetch missing history from Telegram servers (default true)."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"get_thread"_q,
		u"Fetch discussion comments or reply thread for a specific root message ID."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, or title."_q) },
			{ u"root_msg_id"_q, Prop(u"integer"_q, u"Root message ID of the thread/post."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Max messages (default 30)."_q) },
			{ u"format"_q, Prop(u"string"_q, u"Output format."_q, { u"markdown"_q, u"json"_q }) },
		},
		{ u"chat"_q, u"root_msg_id"_q }));

	tools.append(MakeToolDef(
		u"get_unread_summary"_q,
		u"Collect unread messages across unread chats (supports 'all' accounts by default) for quick AI digests."_q,
		{
			{ u"account"_q, Prop(u"string"_q, u"Account selector (default 'all')."_q) },
			{ u"include_muted"_q, Prop(u"boolean"_q, u"Include muted chats (default false)."_q) },
			{ u"max_chats"_q, Prop(u"integer"_q, u"Max unread chats to include (default 20)."_q) },
			{ u"messages_per_chat"_q, Prop(u"integer"_q, u"Max unread messages per chat (default 15)."_q) },
			{ u"format"_q, Prop(u"string"_q, u"Output format (default 'markdown')."_q, { u"markdown"_q, u"json"_q }) },
		}));

	tools.append(MakeToolDef(
		u"search_messages"_q,
		u"Server-side search for messages in a specific chat or globally across one or all accounts."_q,
		{
			{ u"query"_q, Prop(u"string"_q, u"Search text query."_q) },
			{ u"chat"_q, Prop(u"string"_q, u"Optional chat to restrict search to (omit for global search)."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic ID."_q) },
			{ u"from_user"_q, Prop(u"string"_q, u"Optional sender filter (in-chat search only)."_q) },
			{ u"media_filter"_q, Prop(u"string"_q, u"Optional media type filter."_q, { u"photo"_q, u"video"_q, u"photo_video"_q, u"document"_q, u"url"_q, u"voice"_q, u"audio"_q, u"gif"_q, u"round_video"_q }) },
			{ u"since_time"_q, Prop(u"integer"_q, u"Unix timestamp lower bound."_q) },
			{ u"until_time"_q, Prop(u"integer"_q, u"Unix timestamp upper bound."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Account selector: 'active', 'all', index, user_id, or @username."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Max results (default 30, max 100)."_q) },
			{ u"format"_q, Prop(u"string"_q, u"Output format (default 'markdown')."_q, { u"markdown"_q, u"json"_q }) },
			{ u"save_to_file"_q, Prop(u"boolean"_q, u"Save results to a Markdown file."_q) },
		}));

	tools.append(MakeToolDef(
		u"get_media"_q,
		u"Export a message's photo, video, or file to a local path (reusing Telegram's cache or downloading on demand) and optionally return an inline image block for multimodal AI."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Message ID containing the media."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
			{ u"download_if_needed"_q, Prop(u"boolean"_q, u"Download from Telegram if not cached locally (default true)."_q) },
			{ u"max_size_mb"_q, Prop(u"integer"_q, u"Max file size in MB to auto-download (default 25)."_q) },
			{ u"inline_image"_q, Prop(u"boolean"_q, u"Return MCP image content block for photos/images (default true)."_q) },
		},
		{ u"chat"_q, u"msg_id"_q }));

	tools.append(MakeToolDef(
		u"ocr_media"_q,
		u"Run local on-device OCR (macOS Vision) on a photo message to extract text without uploading the image."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Message ID containing the photo."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"msg_id"_q }));

	tools.append(MakeToolDef(
		u"set_draft"_q,
		u"Write an AI-prepared reply (auto-converting Markdown to Telegram formatting) into a chat's input draft box so the user can review and send."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"text"_q, Prop(u"string"_q, u"Draft text (supports Markdown)."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic ID."_q) },
			{ u"reply_to_msg_id"_q, Prop(u"integer"_q, u"Optional message ID to reply to."_q) },
			{ u"parse_markdown"_q, Prop(u"boolean"_q, u"Convert Markdown to Telegram formatting (default true)."_q) },
			{ u"open_chat"_q, Prop(u"boolean"_q, u"Jump Telegram window to this chat after setting draft (default false)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"text"_q }));

	tools.append(MakeToolDef(
		u"mark_read"_q,
		u"Mark a chat as read (optionally up to max_id)."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, or title."_q) },
			{ u"max_id"_q, Prop(u"integer"_q, u"Optional max message ID to mark read."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"send_message"_q,
		u"Send a text message (auto-converting Markdown). Allowed for Saved Messages by default; other chats require enabling in Settings > Advanced > AI Bridge."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"text"_q, Prop(u"string"_q, u"Message text (supports Markdown)."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic ID."_q) },
			{ u"reply_to_msg_id"_q, Prop(u"integer"_q, u"Optional message ID to reply to."_q) },
			{ u"parse_markdown"_q, Prop(u"boolean"_q, u"Convert Markdown to Telegram formatting (default true)."_q) },
			{ u"silent"_q, Prop(u"boolean"_q, u"Send silently without notification (default false)."_q) },
			{ u"schedule_date"_q, Prop(u"string"_q, u"Optional Unix timestamp, ISO-8601 time, or 'when_online' for scheduled sending."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"text"_q }));

	tools.append(MakeToolDef(
		u"send_media"_q,
		u"Send local image(s), video(s), audio, or arbitrary file(s) to a chat (supports albums, optional Markdown caption, spoiler, scheduling, and uncompressed file mode). Follows the same send permission policy as send_message."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"path"_q, Prop(u"string"_q, u"Single local file path to send."_q) },
			{ u"paths"_q, Prop(u"array"_q, u"Array of local file paths to send (grouped as album by default for photos/videos)."_q) },
			{ u"caption"_q, Prop(u"string"_q, u"Optional caption text (supports Markdown)."_q) },
			{ u"as_file"_q, Prop(u"boolean"_q, u"Send uncompressed as raw document file instead of compressed photo/video (default false)."_q) },
			{ u"group_as_album"_q, Prop(u"boolean"_q, u"Group multiple photos/videos into an album (default true)."_q) },
			{ u"spoiler"_q, Prop(u"boolean"_q, u"Apply spoiler overlay to photos/videos (default false)."_q) },
			{ u"parse_markdown"_q, Prop(u"boolean"_q, u"Convert Markdown in caption to Telegram formatting (default true)."_q) },
			{ u"silent"_q, Prop(u"boolean"_q, u"Send silently without notification (default false)."_q) },
			{ u"schedule_date"_q, Prop(u"string"_q, u"Optional Unix timestamp, ISO-8601 time, or 'when_online' for scheduled sending."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic ID."_q) },
			{ u"reply_to_msg_id"_q, Prop(u"integer"_q, u"Optional message ID to reply to."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"delete_chats"_q,
		u"Delete one or multiple conversations (or batch-delete all Deleted Accounts with all_deleted_accounts=true). By default, deleting Deleted Account chats is allowed while deleting normal chats requires enabling in Settings > Advanced > AI Bridge. Supports dry_run=true to preview before deleting."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Single chat ID, peer_id, @username, or title to delete."_q) },
			{ u"chats"_q, Prop(u"array"_q, u"Array of chat IDs, peer_ids, @usernames, or titles to batch-delete."_q) },
			{ u"all_deleted_accounts"_q, Prop(u"boolean"_q, u"Batch-delete all conversations with Deleted Accounts (default false)."_q) },
			{ u"include_archived"_q, Prop(u"boolean"_q, u"Include archived chats when all_deleted_accounts=true (default true)."_q) },
			{ u"revoke"_q, Prop(u"boolean"_q, u"Delete for both sides if supported (default true)."_q) },
			{ u"dry_run"_q, Prop(u"boolean"_q, u"Preview matched chats without deleting (default false)."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Max chats to delete in one batch (default 100, max 200)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Account selector: 'active', 'all', index, user_id, or @username."_q) },
		}));

	Detail::AppendExtraToolsList(tools);
	return tools;
}

void ExecuteToolAsync(
		const QString &name,
		const QJsonObject &arguments,
		Fn<void(ToolResult)> rawDone) {
	const auto once = std::make_shared<Fn<void(ToolResult)>>(
		std::move(rawDone));
	Fn<void(ToolResult)> done = [once](ToolResult result) {
		if (auto cb = base::take(*once)) {
			cb(std::move(result));
		}
	};
	if (Core::App().passcodeLocked()) {
		done(Err(u"Telegram Desktop is passcode-locked"_q));
		return;
	}
	AuditLog(u"tool:"_q + name, {
		{ u"chat"_q, arguments.value(u"chat"_q) },
		{ u"account"_q, arguments.value(u"account"_q) },
	});

	if (name == u"get_active_context"_q) {
		HandleGetActiveContext(arguments, std::move(done));
	} else if (name == u"open_chat"_q) {
		HandleOpenChat(arguments, std::move(done));
	} else if (name == u"list_accounts"_q) {
		HandleListAccounts(std::move(done));
	} else if (name == u"list_folders"_q) {
		HandleListFolders(arguments, std::move(done));
	} else if (name == u"list_chats"_q) {
		HandleListChats(arguments, std::move(done));
	} else if (name == u"list_topics"_q) {
		HandleListTopics(arguments, std::move(done));
	} else if (name == u"get_chat_info"_q) {
		HandleGetChatInfo(arguments, std::move(done));
	} else if (name == u"get_messages"_q) {
		HandleGetMessages(arguments, std::move(done));
	} else if (name == u"get_thread"_q) {
		HandleGetThread(arguments, std::move(done));
	} else if (name == u"get_unread_summary"_q) {
		HandleGetUnreadSummary(arguments, std::move(done));
	} else if (name == u"search_messages"_q) {
		HandleSearchMessages(arguments, std::move(done));
	} else if (name == u"get_media"_q) {
		HandleGetMedia(arguments, std::move(done));
	} else if (name == u"ocr_media"_q) {
		HandleOcrMedia(arguments, std::move(done));
	} else if (name == u"set_draft"_q) {
		HandleSetDraft(arguments, std::move(done));
	} else if (name == u"mark_read"_q) {
		HandleMarkRead(arguments, std::move(done));
	} else if (name == u"send_message"_q) {
		HandleSendMessage(arguments, std::move(done));
	} else if (name == u"send_media"_q) {
		HandleSendMedia(arguments, std::move(done));
	} else if (name == u"delete_chats"_q) {
		HandleDeleteChats(arguments, std::move(done));
	} else if (Detail::TryExecuteExtraTool(name, arguments, done)) {
		return;
	} else {
		done(Err(u"unknown tool: %1"_q.arg(name)));
	}
}

} // namespace AiBridge
