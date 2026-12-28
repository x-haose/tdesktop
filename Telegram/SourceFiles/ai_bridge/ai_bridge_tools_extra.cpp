/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_tools_extra.h"

#include "ai_bridge/ai_bridge_installer.h"
#include "ai_bridge/ai_bridge_markdown.h"
#include "ai_bridge/ai_bridge_media.h"
#include "ai_bridge/ai_bridge_serializer.h"
#include "ai_bridge/ai_bridge_settings.h"
#include "ai_bridge/ai_bridge_tools_common.h"
#include "ai_bridge/ai_bridge_waiter.h"
#include "api/api_editing.h"
#include "api/api_polls.h"
#include "apiwrap.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_chat_filters.h"
#include "data/data_document.h"
#include "data/data_folder.h"
#include "data/data_histories.h"
#include "data/data_media_types.h"
#include "data/data_message_reaction_id.h"
#include "data/data_peer.h"
#include "data/data_poll.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/notify/data_notify_settings.h"
#include "dialogs/dialogs_indexed_list.h"
#include "dialogs/dialogs_key.h"
#include "dialogs/dialogs_main_list.h"
#include "dialogs/dialogs_row.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "main/main_session.h"
#include "ui/text/text_entity.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QRegularExpression>

namespace AiBridge::Detail {
namespace {

[[nodiscard]] QString CleanUsername(QString raw) {
	raw = raw.trimmed();
	static const auto kTmeRe = QRegularExpression(
		uR"(^(?:https?://)?(?:t\.me|telegram\.me)/(@?[^/?#]+))"_q,
		QRegularExpression::CaseInsensitiveOption);
	const auto m = kTmeRe.match(raw);
	if (m.hasMatch()) {
		raw = m.captured(1);
	}
	if (raw.startsWith('@')) {
		raw = raw.mid(1);
	}
	return raw.trimmed();
}

[[nodiscard]] QString ExtractInviteHash(QString raw) {
	raw = raw.trimmed();
	static const auto kPlusRe = QRegularExpression(
		uR"(^(?:https?://)?(?:t\.me|telegram\.me)/\+(\S+?)(?:[/?#].*)?$)"_q,
		QRegularExpression::CaseInsensitiveOption);
	if (const auto m = kPlusRe.match(raw); m.hasMatch()) {
		return m.captured(1);
	}
	static const auto kJoinchatRe = QRegularExpression(
		uR"(^(?:https?://)?(?:t\.me|telegram\.me)/joinchat/(\S+?)(?:[/?#].*)?$)"_q,
		QRegularExpression::CaseInsensitiveOption);
	if (const auto m = kJoinchatRe.match(raw); m.hasMatch()) {
		return m.captured(1);
	}
	if (raw.startsWith('+') && raw.size() > 4) {
		return raw.mid(1);
	}
	return QString();
}

[[nodiscard]] std::vector<not_null<History*>> ResolveHistoryList(
		not_null<Main::Session*> session,
		const QJsonObject &args,
		QJsonArray *notFoundOut = nullptr) {
	auto inputs = std::vector<QJsonValue>();
	if (args.contains(u"chat"_q) && !args.value(u"chat"_q).isNull()) {
		inputs.push_back(args.value(u"chat"_q));
	}
	if (args.value(u"chats"_q).isArray()) {
		for (const auto &v : args.value(u"chats"_q).toArray()) {
			inputs.push_back(v);
		}
	}
	auto result = std::vector<not_null<History*>>();
	auto seen = base::flat_set<PeerId>();
	for (const auto &v : inputs) {
		if (const auto h = ResolveHistory(session, v)) {
			if (!IsPeerExcluded(h->peer) && seen.emplace(h->peer->id).second) {
				result.push_back(not_null{ h });
			}
		} else if (notFoundOut) {
			notFoundOut->append(v);
		}
	}
	return result;
}

[[nodiscard]] QString SanitizeBundleName(const QString &raw) {
	auto out = QString();
	out.reserve(48);
	for (const auto ch : raw) {
		if (out.size() >= 40) {
			break;
		}
		if (ch.isLetterOrNumber() || ch == '_' || ch == '-') {
			out.append(ch);
		} else if (ch.isSpace() && !out.endsWith('_')) {
			out.append('_');
		}
	}
	return out.isEmpty() ? u"chat"_q : out;
}

void HandleCreateChannel(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto title = args.value(u"title"_q).toString().trimmed();
	if (title.isEmpty()) {
		done(Err(u"title is required"_q));
		return;
	}
	const auto about = args.value(u"about"_q).toString().trimmed();
	const auto username = CleanUsername(args.value(u"username"_q).toString());
	const auto megagroup = args.value(u"megagroup"_q).toBool(false);
	const auto session = accounts.front().session;
	if (const auto rateErr = CheckRateLimit(session); !rateErr.isEmpty()) {
		done(Err(rateErr));
		return;
	}
	const auto weakSession = base::make_weak(session.get());
	using Flag = MTPchannels_CreateChannel::Flag;
	const auto flags = megagroup ? Flag::f_megagroup : Flag::f_broadcast;
	session->api().request(MTPchannels_CreateChannel(
		MTP_flags(flags),
		MTP_string(title),
		MTP_string(about),
		MTPInputGeoPoint(),
		MTPstring(),
		MTPint()
	)).done([=](const MTPUpdates &updates) {
		if (!weakSession) {
			done(Err(u"session closed"_q));
			return;
		}
		session->api().applyUpdates(updates);
		ChannelData *created = nullptr;
		auto findChannel = [&](const MTPVector<MTPChat> &chats) {
			for (const auto &c : chats.v) {
				if (c.type() == mtpc_channel) {
					const auto cid = ChannelId(c.c_channel().vid().v);
					if (const auto peer = session->data().channelLoaded(cid)) {
						created = peer;
						break;
					}
				}
			}
		};
		updates.match([&](const MTPDupdates &d) {
			findChannel(d.vchats());
		}, [&](const MTPDupdatesCombined &d) {
			findChannel(d.vchats());
		}, [](const auto &) {
		});
		if (!created) {
			done(OkJson(QJsonObject{
				{ u"ok"_q, true },
				{ u"title"_q, title },
				{ u"note"_q, u"channel created"_q },
			}));
			return;
		}
		const auto finishObj = [created, title](const QString &uname, const QString &unameErr) {
			auto obj = QJsonObject{
				{ u"ok"_q, true },
				{ u"peer_id"_q, QString::number(created->id.value) },
				{ u"chat_id"_q, qint64(PeerExternalId(created)) },
				{ u"title"_q, created->name() },
				{ u"username"_q, uname },
			};
			if (!unameErr.isEmpty()) {
				obj.insert(u"username_error"_q, unameErr);
			}
			return OkJson(obj);
		};
		if (username.isEmpty()) {
			done(finishObj(QString(), QString()));
			return;
		}
		session->api().request(MTPchannels_UpdateUsername(
			created->inputChannel(),
			MTP_string(username)
		)).done([=](const MTPBool &) {
			done(finishObj(username, QString()));
		}).fail([=](const MTP::Error &error) {
			done(finishObj(QString(), error.type()));
		}).send();
	}).fail([=](const MTP::Error &error) {
		if (weakSession) {
			RecordFloodError(session, error);
		}
		done(Err(u"CreateChannel failed: %1"_q.arg(error.type())));
	}).send();
}

void HandleResolveUsername(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto username = CleanUsername(args.value(u"username"_q).toString());
	if (username.isEmpty()) {
		done(Err(u"username is required"_q));
		return;
	}
	const auto session = accounts.front().session;
	if (const auto rateErr = CheckRateLimit(session); !rateErr.isEmpty()) {
		done(Err(rateErr));
		return;
	}
	const auto weakSession = base::make_weak(session.get());
	session->api().request(MTPcontacts_ResolveUsername(
		MTP_flags(0),
		MTP_string(username),
		MTP_string()
	)).done([=](const MTPcontacts_ResolvedPeer &result) {
		if (!weakSession) {
			done(Err(u"session closed"_q));
			return;
		}
		result.match([&](const MTPDcontacts_resolvedPeer &data) {
			session->data().processUsers(data.vusers());
			session->data().processChats(data.vchats());
			const auto peerId = peerFromMTP(data.vpeer());
			const auto peer = peerId
				? session->data().peerLoaded(peerId)
				: nullptr;
			if (!peer) {
				done(Err(u"username resolved to empty peer"_q));
				return;
			}
			if (IsPeerExcluded(peer)) {
				done(Err(u"peer is excluded by privacy settings"_q));
				return;
			}
			const auto history = session->data().history(peer);
			done(OkJson(SerializeChatDetail(history)));
		});
	}).fail([=](const MTP::Error &error) {
		if (weakSession) {
			RecordFloodError(session, error);
		}
		done(Err(u"ResolveUsername failed: %1"_q.arg(error.type())));
	}).send();
}

void HandleGetChatMembers(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
	const auto limit = std::clamp(args.value(u"limit"_q).toInt(50), 1, 200);
	const auto offset = std::max(0, args.value(u"offset"_q).toInt(0));
	const auto filterName = args.value(u"filter"_q).toString(u"recent"_q)
		.trimmed().toLower();
	const auto query = args.value(u"query"_q).toString().trimmed();

	const auto serializeMember = [](
			not_null<UserData*> user,
			const QString &role) {
		auto obj = QJsonObject();
		obj.insert(u"user_id"_q, qint64(peerToUser(user->id).bare));
		obj.insert(u"name"_q, user->name());
		if (!user->username().isEmpty()) {
			obj.insert(u"username"_q, user->username());
		}
		obj.insert(u"is_bot"_q, user->isBot());
		obj.insert(u"is_deleted"_q, user->isInaccessible());
		obj.insert(u"role"_q, role);
		return obj;
	};

	if (const auto chat = history->peer->asChat()) {
		auto arr = QJsonArray();
		const auto qLower = query.toLower();
		for (const auto &user : chat->participants) {
			if (!qLower.isEmpty()
				&& !user->name().toLower().contains(qLower)
				&& !user->username().toLower().contains(qLower)) {
				continue;
			}
			const auto role = (peerToUser(user->id) == chat->creator)
				? u"creator"_q
				: chat->admins.contains(user)
				? u"admin"_q
				: u"member"_q;
			if (filterName == u"admins"_q
				&& role != u"creator"_q
				&& role != u"admin"_q) {
				continue;
			}
			if (filterName == u"bots"_q && !user->isBot()) {
				continue;
			}
			if (arr.size() < limit) {
				arr.append(serializeMember(user, role));
			}
		}
		done(OkJson({
			{ u"chat_title"_q, chat->name() },
			{ u"count"_q, arr.size() },
			{ u"members"_q, arr },
		}));
		return;
	}

	const auto channel = history->peer->asChannel();
	if (!channel) {
		done(Err(u"chat is not a group or channel"_q));
		return;
	}
	if (const auto rateErr = CheckRateLimit(session); !rateErr.isEmpty()) {
		done(Err(rateErr));
		return;
	}
	const auto mtpFilter = [&]() -> MTPChannelParticipantsFilter {
		if (!query.isEmpty()) {
			return MTP_channelParticipantsSearch(MTP_string(query));
		} else if (filterName == u"admins"_q) {
			return MTP_channelParticipantsAdmins();
		} else if (filterName == u"bots"_q) {
			return MTP_channelParticipantsBots();
		} else if (filterName == u"kicked"_q) {
			return MTP_channelParticipantsKicked(MTP_string());
		} else if (filterName == u"banned"_q) {
			return MTP_channelParticipantsBanned(MTP_string());
		}
		return MTP_channelParticipantsRecent();
	}();

	const auto weakSession = base::make_weak(session.get());
	session->api().request(MTPchannels_GetParticipants(
		channel->inputChannel(),
		mtpFilter,
		MTP_int(offset),
		MTP_int(limit),
		MTP_long(0)
	)).done([=](const MTPchannels_ChannelParticipants &result) {
		if (!weakSession) {
			done(Err(u"session closed"_q));
			return;
		}
		auto arr = QJsonArray();
		auto total = 0;
		result.match([&](const MTPDchannels_channelParticipants &data) {
			total = data.vcount().v;
			session->data().processUsers(data.vusers());
			session->data().processChats(data.vchats());
			for (const auto &p : data.vparticipants().v) {
				auto userId = UserId(0);
				auto role = u"member"_q;
				p.match([&](const MTPDchannelParticipant &d) {
					userId = UserId(d.vuser_id().v);
				}, [&](const MTPDchannelParticipantSelf &d) {
					userId = UserId(d.vuser_id().v);
				}, [&](const MTPDchannelParticipantCreator &d) {
					userId = UserId(d.vuser_id().v);
					role = u"creator"_q;
				}, [&](const MTPDchannelParticipantAdmin &d) {
					userId = UserId(d.vuser_id().v);
					role = u"admin"_q;
				}, [&](const MTPDchannelParticipantBanned &d) {
					const auto pid = peerFromMTP(d.vpeer());
					if (peerIsUser(pid)) {
						userId = peerToUser(pid);
					}
					role = u"banned"_q;
				}, [&](const MTPDchannelParticipantLeft &d) {
					const auto pid = peerFromMTP(d.vpeer());
					if (peerIsUser(pid)) {
						userId = peerToUser(pid);
					}
					role = u"left"_q;
				});
				if (userId) {
					if (const auto user = session->data().userLoaded(userId)) {
						arr.append(serializeMember(not_null{ user }, role));
					}
				}
			}
		}, [&](const MTPDchannels_channelParticipantsNotModified &) {
		});
		done(OkJson({
			{ u"chat_title"_q, channel->name() },
			{ u"total_count"_q, total },
			{ u"count"_q, arr.size() },
			{ u"members"_q, arr },
		}));
	}).fail([=](const MTP::Error &error) {
		if (weakSession) {
			RecordFloodError(session, error);
		}
		done(Err(u"GetParticipants failed: %1"_q.arg(error.type())));
	}).send();
}

void HandleEditMessage(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
		done(Err(u"editing messages in this chat is disabled by AI Bridge send policy"_q));
		return;
	}
	const auto msgId = MsgId(args.value(u"msg_id"_q).toInteger(0));
	const auto rawText = args.value(u"text"_q).toString();
	if (!msgId || rawText.trimmed().isEmpty()) {
		done(Err(u"msg_id and non-empty text are required"_q));
		return;
	}
	const auto item = session->data().message(history->peer->id, msgId);
	if (!item) {
		done(Err(u"message not loaded locally; call get_messages around this id first"_q));
		return;
	}
	const auto parseMd = args.value(u"parse_markdown"_q).toBool(true);
	auto entities = TextWithEntities{ rawText, {} };
	if (parseMd) {
		if (auto converted = MarkdownToTelegramText(session, rawText)) {
			entities = TextWithEntities{
				converted->text,
				TextUtilities::ConvertTextTagsToEntities(converted->tags),
			};
		}
	}
	const auto chatSummary = SerializeChatSummary(history);
	auto options = Api::SendOptions();
	Api::EditTextMessage(
		not_null{ item },
		entities,
		Data::WebPageDraft(),
		options,
		[=](mtpRequestId) {
			done(OkJson({
				{ u"edited"_q, true },
				{ u"msg_id"_q, qint64(msgId.bare) },
				{ u"chat"_q, chatSummary },
			}));
		},
		[=](const QString &error, mtpRequestId) {
			done(Err(u"EditMessage failed: %1"_q.arg(error)));
		},
		false);
}

void HandleDeleteMessages(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
	auto ids = MessageIdsList();
	if (const auto single = MsgId(args.value(u"msg_id"_q).toInteger(0)); single) {
		ids.push_back(FullMsgId(history->peer->id, single));
	}
	if (args.value(u"msg_ids"_q).isArray()) {
		for (const auto &v : args.value(u"msg_ids"_q).toArray()) {
			if (const auto m = MsgId(v.toInteger(0)); m) {
				ids.push_back(FullMsgId(history->peer->id, m));
			}
		}
	}
	if (ids.empty()) {
		done(Err(u"msg_id or msg_ids is required"_q));
		return;
	}
	// Allow deleting own outgoing messages or chats permitted by policy.
	if (!CanDeletePeer(history->peer) && !history->peer->isSelf()) {
		for (const auto &id : ids) {
			const auto item = session->data().message(id);
			if (!item || !item->out()) {
				done(Err(u"deleting others' messages requires enabling 'Allow AI Deleting Any Chat' in Settings > Advanced > AI Bridge"_q));
				return;
			}
		}
	}
	const auto revoke = args.value(u"revoke"_q).toBool(true);
	session->data().histories().deleteMessages(ids, revoke);
	done(OkJson({
		{ u"deleted"_q, true },
		{ u"count"_q, int(ids.size()) },
		{ u"revoke"_q, revoke },
		{ u"chat"_q, SerializeChatSummary(history) },
	}));
}

void HandleForwardMessages(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto fromHistory = ResolveHistory(session, args.value(u"from_chat"_q));
	const auto toHistory = ResolveHistory(session, args.value(u"to_chat"_q));
	if (!fromHistory) {
		done(Err(u"from_chat not found"_q));
		return;
	}
	if (!toHistory) {
		done(Err(u"to_chat not found"_q));
		return;
	}
	if (IsPeerExcluded(fromHistory->peer)) {
		done(Err(u"from_chat is excluded by privacy settings"_q));
		return;
	}
	if (!CanSendToPeer(toHistory->peer)) {
		done(Err(u"forwarding to to_chat is disabled by AI Bridge send policy"_q));
		return;
	}
	auto items = HistoryItemsList();
	auto missing = QJsonArray();
	const auto addId = [&](MsgId mid) {
		if (!mid) {
			return;
		}
		if (const auto item = session->data().message(fromHistory->peer->id, mid)) {
			items.push_back(not_null{ item });
		} else {
			missing.append(qint64(mid.bare));
		}
	};
	addId(MsgId(args.value(u"msg_id"_q).toInteger(0)));
	if (args.value(u"msg_ids"_q).isArray()) {
		for (const auto &v : args.value(u"msg_ids"_q).toArray()) {
			addId(MsgId(v.toInteger(0)));
		}
	}
	if (items.empty()) {
		done(Err(u"no loaded messages found to forward (call get_messages first)"_q));
		return;
	}
	const auto dropAuthor = args.value(u"drop_author"_q).toBool(false);
	const auto dropCaptions = args.value(u"drop_captions"_q).toBool(false);
	const auto forwardOpt = dropCaptions
		? Data::ForwardOptions::NoNamesAndCaptions
		: dropAuthor
		? Data::ForwardOptions::NoSenderNames
		: Data::ForwardOptions::PreserveInfo;

	auto action = Api::SendAction(toHistory);
	action.clearDraft = false;
	action.options.silent = args.value(u"silent"_q).toBool(false);
	action.options.scheduled = ParseScheduleDate(args.value(u"schedule_date"_q));
	action.replyTo.topicRootId = MsgId(args.value(u"topic_id"_q).toInteger(0));

	session->api().forwardMessages(
		Data::ResolvedForwardDraft{
			.items = items,
			.options = forwardOpt,
		},
		action,
		[=, count = int(items.size()), done = std::move(done)]() mutable {
			auto out = QJsonObject();
			out.insert(u"forwarded"_q, true);
			out.insert(u"count"_q, count);
			out.insert(u"to_chat"_q, SerializeChatSummary(toHistory));
			if (!missing.isEmpty()) {
				out.insert(u"missing_ids"_q, missing);
			}
			done(OkJson(out));
		});
}

void HandleReactMessage(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
		done(Err(u"message not loaded locally; call get_messages first"_q));
		return;
	}
	const auto emoji = args.value(u"emoji"_q).toString().trimmed();
	const auto remove = args.value(u"remove"_q).toBool(false);
	if (remove && emoji.isEmpty()) {
		// Remove any existing chosen reactions on this message.
		auto removed = 0;
		const auto current = item->reactions();
		for (const auto &r : current) {
			if (r.my) {
				item->toggleReaction(r.id, HistoryReactionSource::Quick);
				++removed;
			}
		}
		done(OkJson({
			{ u"ok"_q, true },
			{ u"removed_count"_q, removed },
		}));
		return;
	}
	if (emoji.isEmpty()) {
		done(Err(u"emoji is required (or set remove=true)"_q));
		return;
	}
	const auto reactionId = Data::ReactionId{ emoji };
	auto alreadyChosen = false;
	for (const auto &r : item->reactions()) {
		if (r.id == reactionId && r.my) {
			alreadyChosen = true;
			break;
		}
	}
	if ((remove && alreadyChosen) || (!remove && !alreadyChosen)) {
		item->toggleReaction(reactionId, HistoryReactionSource::Quick);
	}
	done(OkJson({
		{ u"ok"_q, true },
		{ u"msg_id"_q, qint64(msgId.bare) },
		{ u"emoji"_q, emoji },
		{ u"removed"_q, remove },
	}));
}

void HandlePinMessage(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
	const auto unpin = args.value(u"unpin"_q).toBool(false);
	const auto silent = args.value(u"silent"_q).toBool(true);
	const auto pmOneside = args.value(u"pm_oneside"_q).toBool(false);

	using Flag = MTPmessages_UpdatePinnedMessage::Flag;
	auto flags = MTPmessages_UpdatePinnedMessage::Flags(0);
	if (unpin) {
		flags |= Flag::f_unpin;
	}
	if (silent) {
		flags |= Flag::f_silent;
	}
	if (pmOneside) {
		flags |= Flag::f_pm_oneside;
	}
	const auto weakSession = base::make_weak(session.get());
	session->api().request(MTPmessages_UpdatePinnedMessage(
		MTP_flags(flags),
		history->peer->input(),
		MTP_int(msgId)
	)).done([=](const MTPUpdates &result) {
		if (weakSession) {
			session->api().applyUpdates(result);
		}
		done(OkJson({
			{ u"ok"_q, true },
			{ u"pinned"_q, !unpin },
			{ u"msg_id"_q, qint64(msgId.bare) },
		}));
	}).fail([=](const MTP::Error &error) {
		if (weakSession) {
			RecordFloodError(session, error);
		}
		done(Err(u"UpdatePinnedMessage failed: %1"_q.arg(error.type())));
	}).send();
}

void HandleArchiveChats(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	auto notFound = QJsonArray();
	const auto histories = ResolveHistoryList(session, args, &notFound);
	if (histories.empty()) {
		done(Err(u"no matching chats found"_q));
		return;
	}
	const auto archived = args.value(u"archived"_q).toBool(true);
	auto list = QJsonArray();
	for (const auto h : histories) {
		list.append(SerializeChatSummary(h, archived));
	}
	session->api().toggleHistoriesArchived(
		histories,
		archived,
		[=, done = std::move(done)]() mutable {
			done(OkJson({
				{ u"ok"_q, true },
				{ u"archived"_q, archived },
				{ u"count"_q, list.size() },
				{ u"chats"_q, list },
				{ u"not_found"_q, notFound },
			}));
		});
}

void HandleMuteChats(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	auto notFound = QJsonArray();
	const auto histories = ResolveHistoryList(session, args, &notFound);
	if (histories.empty()) {
		done(Err(u"no matching chats found"_q));
		return;
	}
	const auto muted = args.value(u"muted"_q).toBool(true);
	const auto duration = args.value(u"duration_seconds"_q).toInt(0);
	const auto muteVal = !muted
		? Data::MuteValue{ .unmute = true }
		: (duration > 0)
		? Data::MuteValue{ .period = duration }
		: Data::MuteValue{ .forever = true };
	auto list = QJsonArray();
	for (const auto h : histories) {
		session->data().notifySettings().update(h->peer, muteVal);
		list.append(SerializeChatSummary(h));
	}
	done(OkJson({
		{ u"ok"_q, true },
		{ u"muted"_q, muted },
		{ u"count"_q, list.size() },
		{ u"chats"_q, list },
		{ u"not_found"_q, notFound },
	}));
}

void HandlePinChats(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	auto notFound = QJsonArray();
	const auto histories = ResolveHistoryList(session, args, &notFound);
	if (histories.empty()) {
		done(Err(u"no matching chats found"_q));
		return;
	}
	const auto pinned = args.value(u"pinned"_q).toBool(true);
	auto folders = base::flat_set<Data::Folder*>();
	auto list = QJsonArray();
	for (const auto h : histories) {
		session->data().setChatPinned(Dialogs::Key(h), FilterId(), pinned);
		folders.emplace(h->folder());
		list.append(SerializeChatSummary(h));
	}
	for (const auto folder : folders) {
		session->api().savePinnedOrder(folder);
	}
	done(OkJson({
		{ u"ok"_q, true },
		{ u"pinned"_q, pinned },
		{ u"count"_q, list.size() },
		{ u"chats"_q, list },
		{ u"not_found"_q, notFound },
	}));
}

void HandleJoinChat(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto target = args.value(u"target"_q).toString().trimmed();
	if (target.isEmpty()) {
		done(Err(u"target (@username or invite link) is required"_q));
		return;
	}
	if (const auto rateErr = CheckRateLimit(session); !rateErr.isEmpty()) {
		done(Err(rateErr));
		return;
	}
	const auto weakSession = base::make_weak(session.get());
	const auto hash = ExtractInviteHash(target);
	if (!hash.isEmpty()) {
		session->api().request(MTPmessages_ImportChatInvite(
			MTP_string(hash)
		)).done([=](const MTPmessages_ChatInviteJoinResult &result) {
			auto requiresWebView = false;
			result.match([&](const MTPDmessages_chatInviteJoinResultOk &d) {
				if (weakSession) {
					session->api().applyUpdates(d.vupdates());
				}
			}, [&](const MTPDmessages_chatInviteJoinResultWebView &) {
				requiresWebView = true;
			});
			if (requiresWebView) {
				done(OkJson({
					{ u"joined"_q, false },
					{ u"requires_webview_verification"_q, true },
					{ u"invite_hash"_q, hash },
				}));
			} else {
				done(OkJson({
					{ u"joined"_q, true },
					{ u"invite_hash"_q, hash },
				}));
			}
		}).fail([=](const MTP::Error &error) {
			if (weakSession) {
				RecordFloodError(session, error);
			}
			done(Err(u"ImportChatInvite failed: %1"_q.arg(error.type())));
		}).send();
		return;
	}

	const auto username = CleanUsername(target);
	session->api().request(MTPcontacts_ResolveUsername(
		MTP_flags(0),
		MTP_string(username),
		MTP_string()
	)).done([=](const MTPcontacts_ResolvedPeer &result) {
		if (!weakSession) {
			done(Err(u"session closed"_q));
			return;
		}
		result.match([&](const MTPDcontacts_resolvedPeer &data) {
			session->data().processUsers(data.vusers());
			session->data().processChats(data.vchats());
			const auto peerId = peerFromMTP(data.vpeer());
			const auto peer = peerId
				? session->data().peerLoaded(peerId)
				: nullptr;
			const auto channel = peer ? peer->asChannel() : nullptr;
			if (!channel) {
				done(Err(u"resolved username is not a public channel or supergroup"_q));
				return;
			}
			session->api().joinChannel(
				not_null{ channel },
				ApiWrap::JoinChannelMode::Chats,
				[=, done = std::move(done)]() mutable {
					done(OkJson({
						{ u"joined"_q, true },
						{ u"chat"_q, SerializeChatDetail(
							session->data().history(channel)) },
					}));
				});
		});
	}).fail([=](const MTP::Error &error) {
		if (weakSession) {
			RecordFloodError(session, error);
		}
		done(Err(u"ResolveUsername failed: %1"_q.arg(error.type())));
	}).send();
}

void HandleCreatePoll(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
		done(Err(u"creating polls in this chat is disabled by AI Bridge send policy"_q));
		return;
	}
	const auto question = args.value(u"question"_q).toString().trimmed();
	const auto optionsArr = args.value(u"options"_q).toArray();
	if (question.isEmpty() || optionsArr.size() < 2) {
		done(Err(u"question and at least 2 options are required"_q));
		return;
	}
	auto poll = PollData(&session->data(), 0);
	poll.question = TextWithEntities{ question, {} };
	auto flags = PollData::Flags();
	if (args.value(u"public_votes"_q).toBool(false)) {
		flags |= PollData::Flag::PublicVotes;
	}
	const auto quiz = args.value(u"quiz"_q).toBool(false);
	if (quiz) {
		flags |= PollData::Flag::Quiz;
	} else if (args.value(u"multi_choice"_q).toBool(false)) {
		flags |= PollData::Flag::MultiChoice;
	}
	poll.setFlags(flags);

	const auto correctIdx = args.value(u"correct_option_index"_q).toInt(-1);
	if (quiz && (correctIdx < 0 || correctIdx >= optionsArr.size())) {
		done(Err(u"quiz=true requires a valid 0-based correct_option_index"_q));
		return;
	}
	const auto explanation = args.value(u"explanation"_q).toString().trimmed();
	if (quiz && !explanation.isEmpty()) {
		poll.solution = TextWithEntities{ explanation, {} };
	}

	const auto maxOpts = std::min(int(optionsArr.size()), PollData::kMaxOptions);
	for (auto i = 0; i < maxOpts; ++i) {
		const auto optText = optionsArr[i].toString().trimmed();
		if (optText.isEmpty()) {
			continue;
		}
		auto answer = PollAnswer();
		answer.text = TextWithEntities{ optText, {} };
		answer.option = QByteArray(1, char('0' + i));
		answer.correct = quiz && (i == correctIdx);
		poll.answers.push_back(std::move(answer));
	}
	if (poll.answers.size() < 2) {
		done(Err(u"at least 2 non-empty options are required"_q));
		return;
	}

	auto action = Api::SendAction(history);
	action.clearDraft = false;
	action.options.silent = args.value(u"silent"_q).toBool(false);
	action.options.scheduled = ParseScheduleDate(args.value(u"schedule_date"_q));
	action.replyTo.topicRootId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	if (const auto r = MsgId(args.value(u"reply_to_msg_id"_q).toInteger(0)); r) {
		action.replyTo.messageId = FullMsgId(history->peer->id, r);
	}

	const auto chatSummary = SerializeChatSummary(history);
	session->api().polls().create(
		poll,
		TextWithEntities(),
		action,
		[=]() {
			done(OkJson({
				{ u"created"_q, true },
				{ u"question"_q, question },
				{ u"chat"_q, chatSummary },
			}));
		},
		[=](bool) {
			done(Err(u"failed to create poll"_q));
		});
}

void HandleVotePoll(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
	const auto poll = (item && item->media()) ? item->media()->poll() : nullptr;
	if (!poll) {
		done(Err(u"poll message not found locally; call get_messages first"_q));
		return;
	}
	auto selected = std::vector<QByteArray>();
	if (args.value(u"option_indices"_q).isArray()) {
		for (const auto &v : args.value(u"option_indices"_q).toArray()) {
			const auto idx = v.toInt(-1);
			if (idx >= 0 && idx < int(poll->answers.size())) {
				selected.push_back(poll->answers[idx].option);
			}
		}
	} else if (args.contains(u"option_index"_q)) {
		const auto idx = args.value(u"option_index"_q).toInt(-1);
		if (idx >= 0 && idx < int(poll->answers.size())) {
			selected.push_back(poll->answers[idx].option);
		}
	}
	session->api().polls().sendVotes(item->fullId(), selected);
	done(OkJson({
		{ u"voted"_q, true },
		{ u"retracted"_q, selected.empty() },
		{ u"selected_count"_q, int(selected.size()) },
	}));
}

void HandleManageFolder(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto actionName = args.value(u"action"_q).toString(u"add"_q)
		.trimmed().toLower();
	const auto folderVal = args.value(u"folder"_q);
	auto &filters = session->data().chatsFilters();

	const auto histories = ResolveHistoryList(session, args);

	if (actionName == u"create"_q) {
		const auto title = folderVal.toString().trimmed();
		if (title.isEmpty()) {
			done(Err(u"folder title string is required for action='create'"_q));
			return;
		}
		auto nextId = FilterId(2);
		for (const auto &f : filters.list()) {
			if (f.id() >= nextId) {
				nextId = FilterId(f.id() + 1);
			}
		}
		auto always = base::flat_set<not_null<History*>>();
		for (const auto h : histories) {
			always.emplace(h);
		}
		const auto created = Data::ChatFilter(
			nextId,
			Data::ChatFilterTitle{ TextWithEntities{ title, {} }, false },
			QString(),
			std::nullopt,
			Data::ChatFilter::Flags(),
			std::move(always),
			{},
			{});
		filters.set(created);
		session->api().request(MTPmessages_UpdateDialogFilter(
			MTP_flags(MTPmessages_UpdateDialogFilter::Flag::f_filter),
			MTP_int(created.id()),
			created.tl()
		)).done([=]() {
			done(OkJson({
				{ u"ok"_q, true },
				{ u"action"_q, u"create"_q },
				{ u"folder_id"_q, int(created.id()) },
				{ u"title"_q, title },
				{ u"chats_count"_q, int(histories.size()) },
			}));
		}).fail([=](const MTP::Error &error) {
			done(Err(u"UpdateDialogFilter failed: %1"_q.arg(error.type())));
		}).send();
		return;
	}

	const Data::ChatFilter *found = nullptr;
	for (const auto &f : filters.list()) {
		const auto byId = folderVal.isDouble() && (int(f.id()) == folderVal.toInt());
		const auto byName = folderVal.isString()
			&& (f.title().text.text.toLower()
				== folderVal.toString().trimmed().toLower());
		if (byId || byName) {
			found = &f;
			break;
		}
	}
	if (!found) {
		done(Err(u"folder not found (use list_folders to see IDs/names, or action='create')"_q));
		return;
	}
	if (histories.empty()) {
		done(Err(u"no matching chats provided"_q));
		return;
	}

	auto always = found->always();
	auto pinned = found->pinned();
	auto never = found->never();
	for (const auto h : histories) {
		if (actionName == u"remove"_q) {
			always.remove(h);
			pinned.erase(ranges::remove(pinned, h), pinned.end());
		} else {
			never.remove(h);
			always.emplace(h);
		}
	}
	const auto updated = Data::ChatFilter(
		found->id(),
		found->title(),
		found->iconEmoji(),
		found->colorIndex(),
		found->flags(),
		std::move(always),
		std::move(pinned),
		std::move(never));
	filters.set(updated);
	session->api().request(MTPmessages_UpdateDialogFilter(
		MTP_flags(MTPmessages_UpdateDialogFilter::Flag::f_filter),
		MTP_int(updated.id()),
		updated.tl()
	)).done([=]() {
		done(OkJson({
			{ u"ok"_q, true },
			{ u"action"_q, actionName },
			{ u"folder_id"_q, int(updated.id()) },
			{ u"title"_q, updated.title().text.text },
			{ u"updated_chats"_q, int(histories.size()) },
		}));
	}).fail([=](const MTP::Error &error) {
		done(Err(u"UpdateDialogFilter failed: %1"_q.arg(error.type())));
	}).send();
}

void HandleExportChatBundle(const QJsonObject &args, Fn<void(ToolResult)> done) {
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
	const auto limit = std::clamp(args.value(u"limit"_q).toInt(50), 1, 200);
	const auto maxMedia = std::clamp(args.value(u"max_media"_q).toInt(25), 0, 100);
	const auto downloadMedia = args.value(u"download_media"_q).toBool(true);
	const auto maxSizeMb = args.value(u"max_size_mb"_q).toInt(15);
	const auto topicId = MsgId(args.value(u"topic_id"_q).toInteger(0));
	const auto beforeId = MsgId(args.value(u"before_id"_q).toInteger(0));
	const auto afterId = MsgId(args.value(u"after_id"_q).toInteger(0));
	const auto sinceTime = TimeId(args.value(u"since_time"_q).toInteger(0));
	const auto untilTime = TimeId(args.value(u"until_time"_q).toInteger(0));

	const auto runExport = [=](std::vector<not_null<HistoryItem*>> items) {
		ranges::sort(
			items,
			[](not_null<HistoryItem*> a, not_null<HistoryItem*> b) {
				return a->id < b->id;
			});
		items.erase(ranges::unique(items), items.end());
		if (int(items.size()) > limit) {
			items.erase(items.begin(), items.end() - limit);
		}

		const auto title = history->peer->isSelf()
			? u"Saved Messages"_q
			: history->peer->name();
		const auto stamp = QDateTime::currentDateTime().toString(
			u"yyyyMMdd_HHmmss"_q);
		const auto bundleDir = QDir::tempPath()
			+ u"/tdesktop_ai_bundles/%1_%2"_q.arg(
				SanitizeBundleName(title),
				stamp);
		const auto mediaDir = bundleDir + u"/media"_q;
		QDir().mkpath(mediaDir);

		auto mediaTargets = std::vector<not_null<HistoryItem*>>();
		for (const auto item : items) {
			if (int(mediaTargets.size()) >= maxMedia) {
				break;
			}
			if (const auto m = item->media()) {
				if (m->photo()
					|| (m->document() && !m->document()->sticker())) {
					mediaTargets.push_back(item);
				}
			}
		}

		struct ExportState {
			QString markdown;
			int messagesCount = 0;
			base::flat_map<MsgId, QString> exportedPaths;
			QJsonArray mediaManifest;
			int remaining = 0;
			bool finished = false;
		};
		const auto st = std::make_shared<ExportState>();
		st->markdown = FormatMessagesAsMarkdown(title, items);
		st->messagesCount = int(items.size());
		st->remaining = int(mediaTargets.size());

		const auto finalize = [=] {
			if (st->finished) {
				return;
			}
			st->finished = true;
			auto md = st->markdown;
			if (!st->mediaManifest.isEmpty()) {
				md.append(u"\n---\n## Exported Media Files\n\n"_q);
				for (const auto &v : st->mediaManifest) {
					const auto o = v.toObject();
					md.append(u"- msg id:%1 (%2): `%3`\n"_q
						.arg(o.value(u"msg_id"_q).toInteger())
						.arg(o.value(u"kind"_q).toString())
						.arg(o.value(u"path"_q).toString()));
				}
			}
			const auto mdPath = bundleDir + u"/chat.md"_q;
			auto f = QFile(mdPath);
			if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
				f.write(md.toUtf8());
				f.close();
			}
			done(OkJson({
				{ u"bundle_dir"_q, bundleDir },
				{ u"markdown_path"_q, mdPath },
				{ u"messages_count"_q, st->messagesCount },
				{ u"media_count"_q, st->mediaManifest.size() },
				{ u"media_files"_q, st->mediaManifest },
			}));
		};

		if (mediaTargets.empty()) {
			finalize();
			return;
		}

		for (const auto item : mediaTargets) {
			const auto mid = item->id;
			ResolveMediaAsync(
				session,
				item,
				downloadMedia,
				maxSizeMb,
				false,
				[=](MediaExportResult res) {
					if (res.ok && !res.path.isEmpty()) {
						const auto srcInfo = QFileInfo(res.path);
						const auto dest = mediaDir
							+ u"/msg_%1_%2"_q.arg(mid.bare).arg(srcInfo.fileName());
						QFile::remove(dest);
						const auto finalPath = QFile::copy(res.path, dest)
							? QFileInfo(dest).absoluteFilePath()
							: res.path;
						st->exportedPaths[mid] = finalPath;
						st->mediaManifest.append(QJsonObject{
							{ u"msg_id"_q, qint64(mid.bare) },
							{ u"kind"_q, res.kind },
							{ u"mime"_q, res.mime },
							{ u"size"_q, res.size },
							{ u"path"_q, finalPath },
						});
					}
					if (--st->remaining <= 0) {
						finalize();
					}
				});
		}
	};

	auto local = CollectLocalMessages(
		history,
		topicId,
		beforeId,
		afterId,
		sinceTime,
		untilTime);
	if (int(local.size()) >= limit || !CheckRateLimit(session).isEmpty()) {
		runExport(std::move(local));
		return;
	}
	const auto weakSession = base::make_weak(session.get());
	session->api().request(MTPmessages_GetHistory(
		history->peer->input(),
		MTP_int(beforeId),
		MTP_int(untilTime),
		MTP_int(0),
		MTP_int(std::min(limit, 100)),
		MTP_int(0),
		MTP_int(afterId),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		if (!weakSession) {
			done(Err(u"session closed"_q));
			return;
		}
		auto items = ParseMtpMessages(session, result);
		items.insert(items.end(), local.begin(), local.end());
		runExport(std::move(items));
	}).fail([=](const MTP::Error &error) {
		if (!weakSession) {
			done(Err(u"session closed"_q));
			return;
		}
		RecordFloodError(session, error);
		runExport(local);
	}).send();
}

void HandleGetOwnerStyleProfile(const QJsonObject &args, Fn<void(ToolResult)> done) {
	const auto accounts = ResolveAccounts(args.value(u"account"_q));
	if (accounts.empty()) {
		done(Err(u"account not found"_q));
		return;
	}
	const auto session = accounts.front().session;
	const auto maxChatSamples = std::clamp(
		args.value(u"chat_samples"_q).toInt(20),
		1,
		50);
	const auto maxGlobalSamples = std::clamp(
		args.value(u"global_samples"_q).toInt(20),
		0,
		50);

	History *targetHistory = nullptr;
	if (args.contains(u"chat"_q)
		&& !args.value(u"chat"_q).isNull()
		&& !(args.value(u"chat"_q).isString()
			&& args.value(u"chat"_q).toString().trimmed().isEmpty())) {
		targetHistory = ResolveHistory(session, args.value(u"chat"_q));
		if (targetHistory && IsPeerExcluded(targetHistory->peer)) {
			done(Err(u"chat is excluded by privacy settings"_q));
			return;
		}
	}

	struct SampleItem {
		QString text;
		TimeId date = 0;
		QString chatTitle;
	};
	auto collectOutgoing = [](not_null<History*> history, int limit) {
		auto out = std::vector<SampleItem>();
		if (IsPeerExcluded(history->peer) || history->peer->isSelf()) {
			return out;
		}
		const auto items = CollectLocalMessages(history, 0, 0, 0, 0, 0);
		for (auto i = int(items.size()); i-- > 0 && int(out.size()) < limit;) {
			const auto item = items[i];
			if (!item->out()
				|| item->isService()
				|| item->Get<HistoryMessageForwarded>()) {
				continue;
			}
			const auto text = item->originalText().text.trimmed();
			if (text.isEmpty() || text.size() > 500) {
				continue;
			}
			out.push_back({ text, item->date(), history->peer->name() });
		}
		std::reverse(out.begin(), out.end());
		return out;
	};

	auto chatSamples = targetHistory
		? collectOutgoing(not_null{ targetHistory }, maxChatSamples)
		: std::vector<SampleItem>();

	auto globalSamples = std::vector<SampleItem>();
	if (maxGlobalSamples > 0) {
		const auto list = session->data().chatsList();
		for (const auto &row : list->indexed()->all()) {
			if (int(globalSamples.size()) >= maxGlobalSamples) {
				break;
			}
			const auto h = row->history();
			if (!h || h == targetHistory || h->peer->isSelf()
				|| h->peer->isBroadcast() || IsPeerExcluded(h->peer)) {
				continue;
			}
			auto part = collectOutgoing(not_null{ h }, 4);
			for (auto &s : part) {
				if (int(globalSamples.size()) >= maxGlobalSamples) {
					break;
				}
				globalSamples.push_back(std::move(s));
			}
		}
	}

	// Compute empirical style metrics across collected samples.
	auto allSamples = std::vector<const SampleItem*>();
	for (const auto &s : chatSamples) {
		allSamples.push_back(&s);
	}
	for (const auto &s : globalSamples) {
		allSamples.push_back(&s);
	}
	auto totalChars = 0;
	auto withPeriod = 0;
	auto withSpaceSep = 0;
	auto withEmoji = 0;
	auto multiBubblePairs = 0;
	auto totalPairs = 0;
	for (auto i = 0; i < int(allSamples.size()); ++i) {
		const auto &t = allSamples[i]->text;
		totalChars += int(t.size());
		if (t.endsWith(QChar(0x3002)) || t.endsWith('.')) {
			++withPeriod;
		}
		if (t.contains(QChar(' ')) && !t.contains(QChar(0xFF0C))) {
			++withSpaceSep;
		}
		auto hasEmoji = false;
		for (auto k = 0; k < t.size(); ++k) {
			if (t[k].isHighSurrogate()) {
				hasEmoji = true;
				break;
			}
		}
		if (hasEmoji) {
			++withEmoji;
		}
		if (i > 0 && allSamples[i]->chatTitle == allSamples[i - 1]->chatTitle) {
			++totalPairs;
			const auto dt = std::abs(allSamples[i]->date - allSamples[i - 1]->date);
			if (dt <= 20) {
				++multiBubblePairs;
			}
		}
	}

	const auto n = std::max(1, int(allSamples.size()));
	const auto metrics = QJsonObject{
		{ u"sample_count"_q, int(allSamples.size()) },
		{ u"avg_length_chars"_q, double(totalChars) / n },
		{ u"ends_with_period_rate"_q, double(withPeriod) / n },
		{ u"space_as_pause_rate"_q, double(withSpaceSep) / n },
		{ u"emoji_rate"_q, double(withEmoji) / n },
		{ u"multi_bubble_rate"_q, totalPairs > 0 ? double(multiBubblePairs) / totalPairs : 0.0 },
	};

	auto toJsonArr = [](const std::vector<SampleItem> &vec) {
		auto arr = QJsonArray();
		for (const auto &s : vec) {
			arr.append(QJsonObject{
				{ u"text"_q, s.text },
				{ u"date"_q, qint64(s.date) },
				{ u"chat"_q, s.chatTitle },
			});
		}
		return arr;
	};

	const auto persona = ReadPersonaConfig();
	auto chatOverride = QString();
	if (targetHistory) {
		chatOverride = ResolveChatPersonaOverride(
			persona,
			PeerExternalId(targetHistory->peer),
			targetHistory->peer->username(),
			targetHistory->peer->name());
	}

	auto out = QJsonObject{
		{ u"owner_name"_q, session->user()->name() },
		{ u"owner_username"_q, session->user()->username() },
		{ u"persona_config_path"_q, PersonaConfigPath() },
		{ u"persona"_q, SerializePersonaConfig(persona) },
		{ u"chat_override"_q, chatOverride },
		{ u"style_metrics"_q, metrics },
		{ u"samples_in_chat"_q, toJsonArr(chatSamples) },
		{ u"samples_global"_q, toJsonArr(globalSamples) },
	};
	if (targetHistory) {
		out.insert(u"target_chat"_q, SerializeChatSummary(targetHistory));
	}
	done(OkJson(std::move(out)));
}

void HandleSetReplyPersona(const QJsonObject &args, Fn<void(ToolResult)> done) {
	auto cfg = ReadPersonaConfig();
	if (args.contains(u"mode"_q) && args.value(u"mode"_q).isString()) {
		const auto m = args.value(u"mode"_q).toString().trimmed().toLower();
		if (m != u"smart"_q && m != u"default"_q && m != u"custom"_q) {
			done(Err(u"mode must be 'smart', 'default', or 'custom'"_q));
			return;
		}
		cfg.mode = m;
	}
	if (args.contains(u"combine_custom_with_smart"_q)) {
		cfg.combineCustomWithSmart =
			args.value(u"combine_custom_with_smart"_q).toBool(true);
	}
	if (args.contains(u"custom_prompt"_q)) {
		cfg.customPrompt = args.value(u"custom_prompt"_q).toString().trimmed();
	}
	if (args.contains(u"chat_override_key"_q)) {
		const auto key = args.value(u"chat_override_key"_q).toString().trimmed();
		const auto val = args.value(u"chat_override_prompt"_q).toString().trimmed();
		if (!key.isEmpty()) {
			if (val.isEmpty()) {
				cfg.perChatOverrides.remove(key);
			} else {
				cfg.perChatOverrides.insert(key, val);
			}
		}
	}
	if (!SavePersonaConfig(cfg)) {
		done(Err(u"failed to save persona config to %1"_q.arg(PersonaConfigPath())));
		return;
	}
	done(OkJson({
		{ u"saved"_q, true },
		{ u"path"_q, PersonaConfigPath() },
		{ u"persona"_q, SerializePersonaConfig(cfg) },
	}));
}

} // namespace

void AppendExtraToolsList(QJsonArray &tools) {
	tools.append(MakeToolDef(
		u"resolve_username"_q,
		u"Resolve any public @username or t.me link (even if not in your chat list yet) and load the peer into Telegram Desktop so other tools can read or interact with it."_q,
		{
			{ u"username"_q, Prop(u"string"_q, u"Public @username or t.me/username link."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"username"_q }));

	tools.append(MakeToolDef(
		u"get_chat_members"_q,
		u"List members or admins of a group, supergroup, or channel (supports search query and role filter)."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Group or channel ID, @username, or title."_q) },
			{ u"filter"_q, Prop(u"string"_q, u"Participant filter (default 'recent')."_q, { u"recent"_q, u"admins"_q, u"bots"_q, u"kicked"_q, u"banned"_q }) },
			{ u"query"_q, Prop(u"string"_q, u"Optional member name/username search query."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Max members to return (default 50, max 200)."_q) },
			{ u"offset"_q, Prop(u"integer"_q, u"Pagination offset (default 0)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"edit_message"_q,
		u"Edit an already sent message's text (auto-converting Markdown). Follows AI Bridge send policy."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"ID of the message to edit."_q) },
			{ u"text"_q, Prop(u"string"_q, u"New message text (supports Markdown)."_q) },
			{ u"parse_markdown"_q, Prop(u"boolean"_q, u"Convert Markdown to Telegram formatting (default true)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"msg_id"_q, u"text"_q }));

	tools.append(MakeToolDef(
		u"delete_messages"_q,
		u"Delete one or multiple specific messages by ID (two-way delete by default). Own outgoing messages can always be deleted; deleting others' messages requires enabling delete-any permission."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Single message ID to delete."_q) },
			{ u"msg_ids"_q, Prop(u"array"_q, u"Array of message IDs to delete."_q) },
			{ u"revoke"_q, Prop(u"boolean"_q, u"Delete for both sides (default true)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"forward_messages"_q,
		u"Forward one or multiple messages from one chat to another (supports hiding original author, scheduling, and Saved Messages)."_q,
		{
			{ u"from_chat"_q, Prop(u"string"_q, u"Source chat ID, @username, or title."_q) },
			{ u"to_chat"_q, Prop(u"string"_q, u"Destination chat ID, @username, 'saved', or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Single message ID to forward."_q) },
			{ u"msg_ids"_q, Prop(u"array"_q, u"Array of message IDs to forward."_q) },
			{ u"drop_author"_q, Prop(u"boolean"_q, u"Hide original sender name (default false)."_q) },
			{ u"drop_captions"_q, Prop(u"boolean"_q, u"Hide sender name and media captions (default false)."_q) },
			{ u"silent"_q, Prop(u"boolean"_q, u"Send silently (default false)."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional destination forum topic ID."_q) },
			{ u"schedule_date"_q, Prop(u"string"_q, u"Optional Unix timestamp or 'when_online' for scheduled forward."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"from_chat"_q, u"to_chat"_q }));

	tools.append(MakeToolDef(
		u"react_message"_q,
		u"Add or remove an emoji reaction (e.g. 👍, ❤️, 🔥) on a message."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Target message ID."_q) },
			{ u"emoji"_q, Prop(u"string"_q, u"Reaction emoji (e.g. '👍'). Omit with remove=true to clear your reactions."_q) },
			{ u"remove"_q, Prop(u"boolean"_q, u"Remove reaction instead of adding (default false)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"msg_id"_q }));

	tools.append(MakeToolDef(
		u"pin_message"_q,
		u"Pin or unpin a message in a chat."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Message ID to pin or unpin."_q) },
			{ u"unpin"_q, Prop(u"boolean"_q, u"Unpin instead of pinning (default false)."_q) },
			{ u"silent"_q, Prop(u"boolean"_q, u"Pin silently without notification (default true)."_q) },
			{ u"pm_oneside"_q, Prop(u"boolean"_q, u"In private chats, pin only for yourself (default false)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"msg_id"_q }));

	tools.append(MakeToolDef(
		u"archive_chats"_q,
		u"Archive or unarchive one or multiple chats in batch."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Single chat ID, @username, or title."_q) },
			{ u"chats"_q, Prop(u"array"_q, u"Array of chats to archive/unarchive."_q) },
			{ u"archived"_q, Prop(u"boolean"_q, u"true to archive, false to unarchive (default true)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		}));

	tools.append(MakeToolDef(
		u"mute_chats"_q,
		u"Mute or unmute notifications for one or multiple chats in batch."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Single chat ID, @username, or title."_q) },
			{ u"chats"_q, Prop(u"array"_q, u"Array of chats to mute/unmute."_q) },
			{ u"muted"_q, Prop(u"boolean"_q, u"true to mute, false to unmute (default true)."_q) },
			{ u"duration_seconds"_q, Prop(u"integer"_q, u"Mute duration in seconds (0 = forever, default 0)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		}));

	tools.append(MakeToolDef(
		u"pin_chats"_q,
		u"Pin or unpin one or multiple chats in the chat list."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Single chat ID, @username, or title."_q) },
			{ u"chats"_q, Prop(u"array"_q, u"Array of chats to pin/unpin."_q) },
			{ u"pinned"_q, Prop(u"boolean"_q, u"true to pin, false to unpin (default true)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		}));

	tools.append(MakeToolDef(
		u"join_chat"_q,
		u"Join a public channel/supergroup by @username or a private group/channel by invite link (t.me/+...)."_q,
		{
			{ u"target"_q, Prop(u"string"_q, u"Public @username, t.me/username, or t.me/+invite_hash."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"target"_q }));

	tools.append(MakeToolDef(
		u"create_poll"_q,
		u"Create a poll or quiz in a chat. Follows AI Bridge send policy."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"question"_q, Prop(u"string"_q, u"Poll question."_q) },
			{ u"options"_q, Prop(u"array"_q, u"Array of 2-12 answer option strings."_q) },
			{ u"public_votes"_q, Prop(u"boolean"_q, u"Show who voted (default false = anonymous)."_q) },
			{ u"multi_choice"_q, Prop(u"boolean"_q, u"Allow selecting multiple answers (default false)."_q) },
			{ u"quiz"_q, Prop(u"boolean"_q, u"Quiz mode with a single correct answer (default false)."_q) },
			{ u"correct_option_index"_q, Prop(u"integer"_q, u"0-based correct option index (required when quiz=true)."_q) },
			{ u"explanation"_q, Prop(u"string"_q, u"Optional quiz explanation text."_q) },
			{ u"silent"_q, Prop(u"boolean"_q, u"Send silently (default false)."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic ID."_q) },
			{ u"reply_to_msg_id"_q, Prop(u"integer"_q, u"Optional message ID to reply to."_q) },
			{ u"schedule_date"_q, Prop(u"string"_q, u"Optional Unix timestamp or 'when_online'."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"question"_q, u"options"_q }));

	tools.append(MakeToolDef(
		u"vote_poll"_q,
		u"Vote on a poll message by 0-based option index(es), or pass empty option_indices to retract your vote."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, or title."_q) },
			{ u"msg_id"_q, Prop(u"integer"_q, u"Poll message ID."_q) },
			{ u"option_index"_q, Prop(u"integer"_q, u"Single 0-based option index."_q) },
			{ u"option_indices"_q, Prop(u"array"_q, u"Array of 0-based option indices (empty to retract)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q, u"msg_id"_q }));

	tools.append(MakeToolDef(
		u"manage_folder"_q,
		u"Add or remove chats from an existing Telegram Chat Folder, or create a new folder with specified chats."_q,
		{
			{ u"action"_q, Prop(u"string"_q, u"Operation to perform (default 'add')."_q, { u"add"_q, u"remove"_q, u"create"_q }) },
			{ u"folder"_q, Prop(u"string"_q, u"Folder name or ID (new folder title when action='create')."_q) },
			{ u"chat"_q, Prop(u"string"_q, u"Single chat to include/remove."_q) },
			{ u"chats"_q, Prop(u"array"_q, u"Array of chats to include/remove."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"folder"_q }));

	tools.append(MakeToolDef(
		u"export_chat_bundle"_q,
		u"Export a chat's recent/filtered messages together with all attached photos/files into one local directory (chat.md + media/) for deep AI analysis."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Chat ID, @username, 'saved', or title."_q) },
			{ u"topic_id"_q, Prop(u"integer"_q, u"Optional forum topic ID."_q) },
			{ u"limit"_q, Prop(u"integer"_q, u"Max messages to export (default 50, max 200)."_q) },
			{ u"before_id"_q, Prop(u"integer"_q, u"Messages strictly older than this msg_id."_q) },
			{ u"after_id"_q, Prop(u"integer"_q, u"Messages strictly newer than this msg_id."_q) },
			{ u"since_time"_q, Prop(u"integer"_q, u"Unix timestamp lower bound."_q) },
			{ u"until_time"_q, Prop(u"integer"_q, u"Unix timestamp upper bound."_q) },
			{ u"max_media"_q, Prop(u"integer"_q, u"Max media items to export (default 25, max 100)."_q) },
			{ u"download_media"_q, Prop(u"boolean"_q, u"Download uncached media items up to max_size_mb (default true)."_q) },
			{ u"max_size_mb"_q, Prop(u"integer"_q, u"Max per-file download size in MB (default 15)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"chat"_q }));

	tools.append(MakeToolDef(
		u"wait_for_reply"_q,
		u"Event-driven zero-polling wait for incoming reply messages in one or more chats, with smart debounce/typing settle to bundle consecutive messages into one response."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Single target chat ID, @username, or title."_q) },
			{ u"chats"_q, Prop(u"array"_q, u"Optional array of target chats (wakes on whichever replies first)."_q) },
			{ u"after_msg_id"_q, Prop(u"integer"_q, u"Only match messages newer than this msg_id (pass last_msg_id from send_message to avoid race conditions)."_q) },
			{ u"since_ts"_q, Prop(u"integer"_q, u"Optional Unix timestamp lower bound."_q) },
			{ u"from_user"_q, Prop(u"string"_q, u"Optional sender filter (user ID, @username, or name substring)."_q) },
			{ u"mentions_only"_q, Prop(u"boolean"_q, u"Only match @mentions or direct replies to your messages (default false)."_q) },
			{ u"keyword"_q, Prop(u"string"_q, u"Optional case-insensitive substring filter."_q) },
			{ u"regex"_q, Prop(u"string"_q, u"Optional case-insensitive regex filter."_q) },
			{ u"settle_sec"_q, Prop(u"integer"_q, u"Debounce seconds after first reply to bundle consecutive bubbles (default 8, range 0-60)."_q) },
			{ u"max_settle_sec"_q, Prop(u"integer"_q, u"Max debounce window seconds (default 30)."_q) },
			{ u"timeout_sec"_q, Prop(u"integer"_q, u"Max wait seconds (default 120 for MCP tool, max 7200)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		}));

	tools.append(MakeToolDef(
		u"watch_chat"_q,
		u"Register a cross-session persistent watch on one or more Telegram chats. When matching replies arrive (after debounce), triggers an Antigravity conversation (if antigravity endpoint is provided) or records the event in the watch inbox."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Target chat ID, @username, or title."_q) },
			{ u"chats"_q, Prop(u"array"_q, u"Optional array of target chats."_q) },
			{ u"mode"_q, Prop(u"string"_q, u"Action mode on trigger (default 'draft')."_q, { u"notify"_q, u"draft"_q, u"auto"_q }) },
			{ u"instruction"_q, Prop(u"string"_q, u"Instructions for the awakened AI when a reply arrives."_q) },
			{ u"from_user"_q, Prop(u"string"_q, u"Optional sender filter."_q) },
			{ u"mentions_only"_q, Prop(u"boolean"_q, u"Only trigger on @mentions or replies to you (default false)."_q) },
			{ u"keyword"_q, Prop(u"string"_q, u"Optional keyword filter."_q) },
			{ u"regex"_q, Prop(u"string"_q, u"Optional regex filter."_q) },
			{ u"settle_sec"_q, Prop(u"integer"_q, u"Debounce seconds (default 8)."_q) },
			{ u"cooldown_sec"_q, Prop(u"integer"_q, u"Minimum seconds between triggers (default 60)."_q) },
			{ u"ttl_hours"_q, Prop(u"number"_q, u"Auto-expire duration in hours (default 24, max 168)."_q) },
			{ u"one_shot"_q, Prop(u"boolean"_q, u"Automatically remove watch after first trigger (default false)."_q) },
			{ u"antigravity"_q, Prop(u"object"_q, u"Optional Antigravity ConversationService target: {ls_address, csrf_token, project_id?, model?}."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		}));

	tools.append(MakeToolDef(
		u"list_watches"_q,
		u"List active zero-polling waits, active cross-session chat watches, and any pending watch events."_q,
		{}));

	tools.append(MakeToolDef(
		u"unwatch_chat"_q,
		u"Remove a specific watch by watch_id, or pass 'all' to remove all active watches."_q,
		{
			{ u"watch_id"_q, Prop(u"string"_q, u"Watch ID from watch_chat/list_watches, or 'all'."_q) },
		}));

	tools.append(MakeToolDef(
		u"get_owner_style_profile"_q,
		u"Analyze the account owner's recent outgoing messages (in the target chat + across chats) and read the active persona.json configuration so AI can naturally match the owner's tone, brevity, punctuation, and personality when drafting or replying."_q,
		{
			{ u"chat"_q, Prop(u"string"_q, u"Optional target chat ID, @username, or title to pull per-chat outgoing samples and overrides."_q) },
			{ u"chat_samples"_q, Prop(u"integer"_q, u"Max outgoing samples from target chat (default 20, max 50)."_q) },
			{ u"global_samples"_q, Prop(u"integer"_q, u"Max outgoing samples from other chats as fallback (default 20, max 50)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		}));

	tools.append(MakeToolDef(
		u"set_reply_persona"_q,
		u"Update the persistent reply persona configuration (persona.json): switch between 'smart' (auto-learn owner style), 'default' (standard AI), and 'custom' (custom persona prompt), or set/clear per-chat style overrides."_q,
		{
			{ u"mode"_q, Prop(u"string"_q, u"Persona mode."_q, { u"smart"_q, u"default"_q, u"custom"_q }) },
			{ u"custom_prompt"_q, Prop(u"string"_q, u"Custom tone/personality instructions used in 'custom' mode."_q) },
			{ u"combine_custom_with_smart"_q, Prop(u"boolean"_q, u"Whether 'custom' mode also blends per-chat smart context learning (default true)."_q) },
			{ u"chat_override_key"_q, Prop(u"string"_q, u"Optional chat_id, @username, or chat title key for a per-chat style override."_q) },
			{ u"chat_override_prompt"_q, Prop(u"string"_q, u"Style override note for chat_override_key (pass empty string to remove override)."_q) },
		}));

	tools.append(MakeToolDef(
		u"create_channel"_q,
		u"Create a new broadcast channel or supergroup and optionally assign a public @username."_q,
		{
			{ u"title"_q, Prop(u"string"_q, u"Channel title."_q) },
			{ u"about"_q, Prop(u"string"_q, u"Optional channel description."_q) },
			{ u"username"_q, Prop(u"string"_q, u"Optional public @username to claim."_q) },
			{ u"megagroup"_q, Prop(u"boolean"_q, u"Create a supergroup instead of a broadcast channel (default false)."_q) },
			{ u"account"_q, Prop(u"string"_q, u"Optional account selector."_q) },
		},
		{ u"title"_q }));
}

bool TryExecuteExtraTool(
		const QString &name,
		const QJsonObject &arguments,
		Fn<void(ToolResult)> &done) {
	if (name == u"resolve_username"_q) {
		HandleResolveUsername(arguments, std::move(done));
		return true;
	} else if (name == u"get_chat_members"_q) {
		HandleGetChatMembers(arguments, std::move(done));
		return true;
	} else if (name == u"edit_message"_q) {
		HandleEditMessage(arguments, std::move(done));
		return true;
	} else if (name == u"delete_messages"_q) {
		HandleDeleteMessages(arguments, std::move(done));
		return true;
	} else if (name == u"forward_messages"_q) {
		HandleForwardMessages(arguments, std::move(done));
		return true;
	} else if (name == u"react_message"_q) {
		HandleReactMessage(arguments, std::move(done));
		return true;
	} else if (name == u"pin_message"_q) {
		HandlePinMessage(arguments, std::move(done));
		return true;
	} else if (name == u"archive_chats"_q) {
		HandleArchiveChats(arguments, std::move(done));
		return true;
	} else if (name == u"mute_chats"_q) {
		HandleMuteChats(arguments, std::move(done));
		return true;
	} else if (name == u"pin_chats"_q) {
		HandlePinChats(arguments, std::move(done));
		return true;
	} else if (name == u"join_chat"_q) {
		HandleJoinChat(arguments, std::move(done));
		return true;
	} else if (name == u"create_poll"_q) {
		HandleCreatePoll(arguments, std::move(done));
		return true;
	} else if (name == u"vote_poll"_q) {
		HandleVotePoll(arguments, std::move(done));
		return true;
	} else if (name == u"manage_folder"_q) {
		HandleManageFolder(arguments, std::move(done));
		return true;
	} else if (name == u"export_chat_bundle"_q) {
		HandleExportChatBundle(arguments, std::move(done));
		return true;
	} else if (name == u"wait_for_reply"_q) {
		auto waitArgs = arguments;
		if (!waitArgs.contains(u"timeout_sec"_q)) {
			waitArgs.insert(u"timeout_sec"_q, 120);
		}
		auto cb = std::move(done);
		(void)StartWait(waitArgs, [cb = std::move(cb)](QJsonObject res) {
			if (!res.value(u"ok"_q).toBool(true)) {
				cb(Err(res.value(u"error"_q).toString(u"wait failed"_q)));
			} else {
				cb(OkJson(std::move(res)));
			}
		});
		return true;
	} else if (name == u"watch_chat"_q) {
		done(CreateWatch(arguments));
		return true;
	} else if (name == u"list_watches"_q) {
		done(OkJson(ListWatches()));
		return true;
	} else if (name == u"unwatch_chat"_q) {
		done(OkJson(RemoveWatch(arguments.value(u"watch_id"_q).toString())));
		return true;
	} else if (name == u"get_owner_style_profile"_q) {
		HandleGetOwnerStyleProfile(arguments, std::move(done));
		return true;
	} else if (name == u"set_reply_persona"_q) {
		HandleSetReplyPersona(arguments, std::move(done));
		return true;
	} else if (name == u"create_channel"_q) {
		HandleCreateChannel(arguments, std::move(done));
		return true;
	}
	return false;
}

} // namespace AiBridge::Detail
