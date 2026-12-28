/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_serializer.h"

#include "api/api_transcribes.h"
#include "apiwrap.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_document.h"
#include "data/data_folder.h"
#include "data/data_forum.h"
#include "data/data_forum_topic.h"
#include "data/data_media_types.h"
#include "data/data_message_reactions.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_poll.h"
#include "data/data_replies_list.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/data_web_page.h"
#include "data/notify/data_notify_settings.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "history/history_item_helpers.h"
#include "history/history_unread_things.h"
#include "iv/iv_rich_page.h"
#include "main/main_account.h"
#include "main/main_session.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>

namespace AiBridge {
namespace {

[[nodiscard]] QString FormatIsoTime(TimeId date) {
	return QDateTime::fromSecsSinceEpoch(date, Qt::UTC).toString(Qt::ISODate);
}

[[nodiscard]] QString FormatLocalTime(TimeId date) {
	return QDateTime::fromSecsSinceEpoch(date).toString(
		u"yyyy-MM-dd HH:mm:ss"_q);
}

[[nodiscard]] QString MessageBodyText(not_null<HistoryItem*> item) {
	if (const auto page = item->richPage()) {
		const auto flattened = Iv::FlattenRichPageToSimpleText(*page).text;
		if (!flattened.isEmpty()) {
			return flattened;
		}
	}
	return item->originalText().text;
}

[[nodiscard]] QString SanitizeSlug(const QString &raw) {
	auto out = QString();
	out.reserve(std::min(int(raw.size()), 48));
	for (const auto ch : raw) {
		if (out.size() >= 48) {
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

[[nodiscard]] QJsonObject SerializeMediaMeta(not_null<HistoryItem*> item) {
	const auto media = item->media();
	if (!media) {
		return {};
	}
	auto result = QJsonObject();
	if (const auto photo = media->photo()) {
		result.insert(u"kind"_q, u"photo"_q);
		result.insert(u"photo_id"_q, QString::number(photo->id));
		const auto &loc = photo->location(Data::PhotoSize::Large);
		if (loc.width() > 0 && loc.height() > 0) {
			result.insert(u"width"_q, loc.width());
			result.insert(u"height"_q, loc.height());
		}
		const auto cachedPath = QDir::tempPath()
			+ u"/tdesktop_ai_media/photo_%1.jpg"_q.arg(photo->id);
		if (QFileInfo::exists(cachedPath)) {
			result.insert(u"local_path"_q, cachedPath);
			result.insert(u"downloaded"_q, true);
		} else {
			result.insert(u"downloaded"_q, false);
		}
	} else if (const auto document = media->document()) {
		const auto kind = document->isVideoFile()
			? u"video"_q
			: document->isVideoMessage()
			? u"video_note"_q
			: document->isAnimation()
			? u"animation"_q
			: document->isVoiceMessage()
			? u"voice"_q
			: document->isAudioFile()
			? u"audio"_q
			: document->sticker()
			? u"sticker"_q
			: document->isImage()
			? u"image_document"_q
			: u"document"_q;
		result.insert(u"kind"_q, kind);
		result.insert(u"document_id"_q, QString::number(document->id));
		if (!document->filename().isEmpty()) {
			result.insert(u"filename"_q, document->filename());
		}
		if (!document->mimeString().isEmpty()) {
			result.insert(u"mime"_q, document->mimeString());
		}
		result.insert(u"size"_q, qint64(document->size));
		if (document->hasDuration()) {
			result.insert(u"duration_ms"_q, qint64(document->duration()));
		}
		if (document->dimensions.isValid()) {
			result.insert(u"width"_q, document->dimensions.width());
			result.insert(u"height"_q, document->dimensions.height());
		}
		const auto path = document->filepath(true);
		result.insert(u"downloaded"_q, !path.isEmpty());
		if (!path.isEmpty()) {
			result.insert(u"local_path"_q, path);
		}
	} else if (const auto webpage = media->webpage()) {
		result.insert(u"kind"_q, u"webpage"_q);
		result.insert(u"url"_q, webpage->url);
		if (!webpage->title.isEmpty()) {
			result.insert(u"title"_q, webpage->title);
		}
		if (!webpage->description.text.isEmpty()) {
			result.insert(
				u"description"_q,
				webpage->description.text.left(300));
		}
	} else if (const auto poll = media->poll()) {
		result.insert(u"kind"_q, u"poll"_q);
		result.insert(u"question"_q, poll->question.text);
		result.insert(u"total_voters"_q, poll->totalVoters);
		result.insert(u"closed"_q, poll->closed());
		auto options = QJsonArray();
		for (const auto &answer : poll->answers) {
			auto opt = QJsonObject();
			opt.insert(u"text"_q, answer.text.text);
			opt.insert(u"votes"_q, answer.votes);
			opt.insert(u"chosen"_q, answer.chosen);
			options.append(opt);
		}
		result.insert(u"options"_q, options);
	} else if (media->location()) {
		result.insert(u"kind"_q, u"location"_q);
	} else {
		result.insert(u"kind"_q, u"other"_q);
	}
	return result;
}

} // namespace

QString PeerTypeString(not_null<PeerData*> peer) {
	if (peer->isSelf()) {
		return u"saved_messages"_q;
	} else if (const auto user = peer->asUser()) {
		return user->isBot() ? u"bot"_q : u"user"_q;
	} else if (peer->isChat()) {
		return u"group"_q;
	} else if (const auto channel = peer->asChannel()) {
		return channel->isMegagroup() ? u"supergroup"_q : u"channel"_q;
	}
	return u"unknown"_q;
}

qint64 PeerExternalId(not_null<PeerData*> peer) {
	if (peer->isUser()) {
		return qint64(peerToUser(peer->id).bare);
	} else if (peer->isChat()) {
		return -qint64(peerToChat(peer->id).bare);
	} else if (peer->isChannel()) {
		return -1000000000000LL - qint64(peerToChannel(peer->id).bare);
	}
	return qint64(peer->id.value);
}

QJsonObject SerializeAccount(
		int index,
		not_null<Main::Account*> account,
		bool isActive) {
	auto result = QJsonObject();
	result.insert(u"index"_q, index);
	result.insert(u"is_active"_q, isActive);
	result.insert(u"logged_in"_q, account->sessionExists());
	if (const auto session = account->maybeSession()) {
		const auto self = session->user();
		result.insert(u"user_id"_q, qint64(peerToUser(self->id).bare));
		result.insert(u"name"_q, self->name());
		if (!self->username().isEmpty()) {
			result.insert(u"username"_q, self->username());
		}
		result.insert(
			u"unread_count"_q,
			session->data().unreadWithMentionsBadge());
		result.insert(u"premium"_q, session->premium());
	}
	return result;
}

QJsonObject SerializeChatSummary(
		not_null<History*> history,
		bool archived) {
	const auto peer = history->peer;
	auto result = QJsonObject();
	result.insert(u"peer_id"_q, QString::number(peer->id.value));
	result.insert(u"chat_id"_q, PeerExternalId(peer));
	result.insert(u"type"_q, PeerTypeString(peer));
	result.insert(u"title"_q, peer->isSelf() ? u"Saved Messages"_q : peer->name());
	if (!peer->username().isEmpty()) {
		result.insert(u"username"_q, peer->username());
	}
	result.insert(u"is_forum"_q, peer->isForum());
	result.insert(u"is_self"_q, peer->isSelf());
	if (const auto user = peer->asUser()) {
		result.insert(u"is_deleted"_q, user->isInaccessible());
		if (user->isScam()) {
			result.insert(u"is_scam"_q, true);
		}
		if (user->isFake()) {
			result.insert(u"is_fake"_q, true);
		}
	}
	result.insert(u"archived"_q, archived || (history->folder() != nullptr));
	result.insert(
		u"muted"_q,
		history->owner().notifySettings().isMuted(peer));
	if (history->unreadCountKnown()) {
		result.insert(u"unread_count"_q, history->unreadCount());
	}
	result.insert(u"unread_mentions"_q, history->unreadMentions().count());
	if (const auto last = history->lastMessage()) {
		result.insert(u"last_message_id"_q, qint64(last->id.bare));
		result.insert(u"last_message_date"_q, qint64(last->date()));
		result.insert(u"last_message_date_iso"_q, FormatIsoTime(last->date()));
		const auto preview = MessageBodyText(last);
		if (!preview.isEmpty()) {
			result.insert(u"last_message_preview"_q, preview.left(160));
		}
	}
	return result;
}

QJsonObject SerializeChatDetail(not_null<History*> history) {
	auto result = SerializeChatSummary(history);
	const auto peer = history->peer;
	if (!peer->about().isEmpty()) {
		result.insert(u"about"_q, peer->about());
	}
	result.insert(u"allows_forwarding"_q, peer->allowsForwarding());
	if (const auto channel = peer->asChannel()) {
		if (channel->membersCountKnown()) {
			result.insert(u"members_count"_q, channel->membersCount());
		}
		result.insert(u"is_broadcast"_q, channel->isBroadcast());
		result.insert(u"is_megagroup"_q, channel->isMegagroup());
		if (const auto linked = channel->discussionLink()) {
			result.insert(
				u"linked_chat_id"_q,
				PeerExternalId(linked));
		}
	} else if (const auto chat = peer->asChat()) {
		result.insert(u"members_count"_q, chat->count);
	} else if (const auto user = peer->asUser()) {
		result.insert(u"is_bot"_q, user->isBot());
		result.insert(u"is_contact"_q, user->isContact());
	}
	return result;
}

QJsonObject SerializeTopic(not_null<Data::ForumTopic*> topic) {
	auto result = QJsonObject();
	result.insert(u"topic_id"_q, qint64(topic->rootId().bare));
	result.insert(u"title"_q, topic->title());
	result.insert(u"closed"_q, topic->closed());
	result.insert(u"pinned"_q, topic->isPinnedDialog(FilterId()));
	if (topic->replies()->unreadCountKnown()) {
		result.insert(u"unread_count"_q, topic->replies()->unreadCountCurrent());
	}
	if (const auto last = topic->lastMessage()) {
		result.insert(u"last_message_id"_q, qint64(last->id.bare));
		result.insert(u"last_message_date"_q, qint64(last->date()));
		result.insert(u"last_message_date_iso"_q, FormatIsoTime(last->date()));
		const auto preview = MessageBodyText(last);
		if (!preview.isEmpty()) {
			result.insert(u"last_message_preview"_q, preview.left(120));
		}
	}
	return result;
}

QJsonObject SerializeMessage(
		not_null<HistoryItem*> item,
		bool includeReplies,
		bool includeMediaMeta) {
	auto result = QJsonObject();
	result.insert(u"id"_q, qint64(item->id.bare));
	result.insert(u"peer_id"_q, QString::number(item->history()->peer->id.value));
	result.insert(u"chat_id"_q, PeerExternalId(item->history()->peer));
	result.insert(u"date"_q, qint64(item->date()));
	result.insert(u"date_iso"_q, FormatIsoTime(item->date()));
	result.insert(u"out"_q, item->out());

	const auto sender = item->displayFrom()
		? not_null{ item->displayFrom() }
		: item->author();
	result.insert(u"sender_id"_q, PeerExternalId(sender));
	result.insert(u"sender_name"_q, sender->name());
	if (!sender->username().isEmpty()) {
		result.insert(u"sender_username"_q, sender->username());
	}

	const auto text = MessageBodyText(item);
	if (!text.isEmpty()) {
		result.insert(u"text"_q, text);
	}
	if (item->isService()) {
		result.insert(u"is_service"_q, true);
	}
	if (const auto groupId = item->groupId(); groupId) {
		result.insert(u"grouped_id"_q, QString::number(groupId.raw()));
	}
	if (const auto topicId = item->topicRootId(); topicId) {
		result.insert(u"topic_id"_q, qint64(topicId.bare));
	}
	if (const auto edited = item->Get<HistoryMessageEdited>()) {
		result.insert(u"edited_date"_q, qint64(edited->date));
	}
	if (const auto forwarded = item->Get<HistoryMessageForwarded>()) {
		auto fwd = QJsonObject();
		if (forwarded->originalSender) {
			fwd.insert(u"sender_name"_q, forwarded->originalSender->name());
			fwd.insert(
				u"sender_id"_q,
				PeerExternalId(forwarded->originalSender));
		} else if (forwarded->originalHiddenSenderInfo) {
			fwd.insert(
				u"sender_name"_q,
				forwarded->originalHiddenSenderInfo->name);
		}
		if (forwarded->originalDate) {
			fwd.insert(u"date"_q, qint64(forwarded->originalDate));
		}
		if (!fwd.isEmpty()) {
			result.insert(u"forwarded_from"_q, fwd);
		}
	}
	if (includeReplies) {
		if (const auto reply = item->Get<HistoryMessageReply>()) {
			auto rep = QJsonObject();
			const auto &fields = reply->fields();
			if (fields.messageId) {
				rep.insert(u"msg_id"_q, qint64(fields.messageId.bare));
			}
			if (!fields.quote.text.isEmpty()) {
				rep.insert(u"quote"_q, fields.quote.text);
			}
			if (const auto target = reply->resolvedMessage.get()) {
				const auto targetSender = target->displayFrom()
					? not_null{ target->displayFrom() }
					: target->author();
				rep.insert(u"sender_name"_q, targetSender->name());
				const auto snippet = MessageBodyText(target).left(200);
				if (!snippet.isEmpty()) {
					rep.insert(u"text_snippet"_q, snippet);
				}
			}
			if (!rep.isEmpty()) {
				result.insert(u"reply_to"_q, rep);
			}
		}
	}
	if (includeMediaMeta && item->media()) {
		const auto mediaObj = SerializeMediaMeta(item);
		if (!mediaObj.isEmpty()) {
			result.insert(u"media"_q, mediaObj);
		}
		if (const auto document = item->media()->document()) {
			if (document->isVoiceMessage() || document->isVideoMessage()) {
				const auto &entry = item->history()->session().api()
					.transcribes().entry(item);
				if (!entry.result.isEmpty()) {
					result.insert(u"transcription"_q, entry.result);
				}
			}
		}
	}
	const auto &reactions = item->reactions();
	if (!reactions.empty()) {
		auto list = QJsonArray();
		for (const auto &r : reactions) {
			auto obj = QJsonObject();
			if (!r.id.emoji().isEmpty()) {
				obj.insert(u"emoji"_q, r.id.emoji());
			} else if (r.id.custom()) {
				obj.insert(
					u"custom_emoji_id"_q,
					QString::number(r.id.custom()));
			} else if (r.id.paid()) {
				obj.insert(u"emoji"_q, u"*"_q);
			}
			obj.insert(u"count"_q, r.count);
			list.append(obj);
		}
		result.insert(u"reactions"_q, list);
	}
	return result;
}

QString FormatMessagesAsMarkdown(
		const QString &title,
		const std::vector<not_null<HistoryItem*>> &items) {
	auto out = QString();
	out.reserve(int(items.size()) * 160 + 128);
	out.append(u"# %1 (%2 messages)\n\n"_q.arg(title).arg(items.size()));
	for (const auto item : items) {
		const auto sender = item->displayFrom()
			? not_null{ item->displayFrom() }
			: item->author();
		out.append(u"### [%1] %2 (id:%3)"_q
			.arg(FormatLocalTime(item->date()))
			.arg(sender->name())
			.arg(item->id.bare));
		if (const auto fwd = item->Get<HistoryMessageForwarded>()) {
			const auto fromName = fwd->originalSender
				? fwd->originalSender->name()
				: (fwd->originalHiddenSenderInfo
					? fwd->originalHiddenSenderInfo->name
					: QString());
			if (!fromName.isEmpty()) {
				out.append(u" [Forwarded from %1]"_q.arg(fromName));
			}
		}
		out.append('\n');

		if (const auto reply = item->Get<HistoryMessageReply>()) {
			if (const auto target = reply->resolvedMessage.get()) {
				const auto tSender = target->displayFrom()
					? not_null{ target->displayFrom() }
					: target->author();
				const auto snippet = MessageBodyText(target)
					.replace('\n', ' ')
					.left(120);
				out.append(u"> Replying to %1 (id:%2): %3\n"_q
					.arg(tSender->name())
					.arg(target->id.bare)
					.arg(snippet));
			} else if (reply->fields().messageId) {
				out.append(u"> Replying to id:%1\n"_q
					.arg(reply->fields().messageId.bare));
			}
		}

		if (item->media()) {
			const auto mediaObj = SerializeMediaMeta(item);
			const auto kind = mediaObj.value(u"kind"_q).toString();
			const auto path = mediaObj.value(u"local_path"_q).toString();
			const auto filename = mediaObj.value(u"filename"_q).toString();
			if (!path.isEmpty()) {
				out.append(u"[%1: %2]\n"_q.arg(kind, path));
			} else if (!filename.isEmpty()) {
				out.append(u"[%1: %2 (use get_media id:%3)]\n"_q
					.arg(kind, filename)
					.arg(item->id.bare));
			} else if (kind == u"webpage"_q) {
				out.append(u"[Link: %1 - %2]\n"_q
					.arg(mediaObj.value(u"title"_q).toString())
					.arg(mediaObj.value(u"url"_q).toString()));
			} else if (kind == u"poll"_q) {
				out.append(u"[Poll: %1 (%2 votes)]\n"_q
					.arg(mediaObj.value(u"question"_q).toString())
					.arg(mediaObj.value(u"total_voters"_q).toInt()));
			} else if (!kind.isEmpty()) {
				out.append(u"[%1 (use get_media id:%2)]\n"_q
					.arg(kind)
					.arg(item->id.bare));
			}
		}

		const auto text = MessageBodyText(item);
		if (!text.isEmpty()) {
			out.append(text).append('\n');
		}
		if (const auto media = item->media()) {
			if (const auto doc = media->document()) {
				if (doc->isVoiceMessage() || doc->isVideoMessage()) {
					const auto &entry = item->history()->session().api()
						.transcribes().entry(item);
					if (!entry.result.isEmpty()) {
						out.append(u"_Transcription:_ %1\n"_q.arg(entry.result));
					}
				}
			}
		}
		const auto &reactions = item->reactions();
		if (!reactions.empty()) {
			auto parts = QStringList();
			for (const auto &r : reactions) {
				if (!r.id.emoji().isEmpty()) {
					parts.push_back(u"%1 %2"_q.arg(r.id.emoji()).arg(r.count));
				}
			}
			if (!parts.isEmpty()) {
				out.append(u"_Reactions:_ %1\n"_q.arg(parts.join(u"  "_q)));
			}
		}
		out.append('\n');
	}
	return out;
}

QString SaveMarkdownContextToFile(
		const QString &slug,
		const QString &markdown) {
	const auto dir = QDir::tempPath() + u"/tdesktop_ai_context"_q;
	QDir().mkpath(dir);
	const auto stamp = QDateTime::currentDateTime().toString(
		u"yyyyMMdd_HHmmss"_q);
	const auto path = dir
		+ u"/%1_%2.md"_q.arg(SanitizeSlug(slug), stamp);
	auto file = QFile(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		return QString();
	}
	file.write(markdown.toUtf8());
	file.close();
	return QFileInfo(path).absoluteFilePath();
}

} // namespace AiBridge
