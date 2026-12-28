/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_markdown.h"

#include "iv/editor/iv_editor_clipboard_import.h"
#include "iv/iv_rich_page.h"
#include "main/main_session.h"
#include "ui/text/text_entity.h"

#include <QtCore/QMimeData>

namespace AiBridge {
namespace {

[[nodiscard]] TextWithTags EntitiesToTags(TextWithEntities &&text) {
	std::stable_sort(
		text.entities.begin(),
		text.entities.end(),
		[](const EntityInText &a, const EntityInText &b) {
			return (a.offset() != b.offset())
				? (a.offset() < b.offset())
				: (a.length() > b.length());
		});
	return {
		std::move(text.text),
		TextUtilities::ConvertEntitiesToTextTags(text.entities),
	};
}

[[nodiscard]] bool QuoteHasComplexInnerStructure(
		const Iv::RichPage::Block &quote) {
	auto paragraphs = 0;
	if (!quote.text.text.empty()) {
		++paragraphs;
	}
	for (const auto &child : quote.blocks) {
		if (child.kind != Iv::RichPage::BlockKind::Paragraph) {
			return true;
		}
		if (!child.text.text.empty()) {
			++paragraphs;
		}
	}
	if (!quote.caption.text.empty()) {
		++paragraphs;
	}
	return (paragraphs >= 2);
}

// When the ENTIRE pasted content is wrapped in a single outer blockquote
// (e.g. copying a drafted reply from an AI chatbox's `> ...` quote block or
// dragging across text inside a webpage `<blockquote>`), unwrap the outer
// quote so the whole message doesn't turn into a giant pink quote box.
// Quotes inside a longer multi-block document (blocks.size() >= 2), or a
// short standalone plain-text Markdown `> quote`, are preserved as quotes.
[[nodiscard]] bool UnwrapOuterSingleQuoteIfNeeded(
		std::vector<Iv::RichPage::Block> &blocks,
		bool fromHtml) {
	auto unwrappedAny = false;
	while (blocks.size() == 1
		&& blocks.front().kind == Iv::RichPage::BlockKind::Quote) {
		const auto &quote = blocks.front();
		if (!fromHtml && !QuoteHasComplexInnerStructure(quote)) {
			break;
		}
		auto inner = std::vector<Iv::RichPage::Block>();
		if (!quote.text.text.empty()) {
			auto p = Iv::RichPage::Block();
			p.kind = Iv::RichPage::BlockKind::Paragraph;
			p.text = quote.text;
			inner.push_back(std::move(p));
		}
		for (auto &child : blocks.front().blocks) {
			inner.push_back(std::move(child));
		}
		if (!quote.caption.text.empty()) {
			auto p = Iv::RichPage::Block();
			p.kind = Iv::RichPage::BlockKind::Paragraph;
			p.text = quote.caption;
			inner.push_back(std::move(p));
		}
		if (inner.empty()) {
			break;
		}
		blocks = std::move(inner);
		unwrappedAny = true;
	}
	return unwrappedAny;
}

} // namespace

std::optional<TextWithTags> MarkdownToTelegramText(
		not_null<Main::Session*> session,
		const QString &text) {
	if (text.trimmed().isEmpty()) {
		return std::nullopt;
	}
	const auto limits = Iv::ResolveRichMessageLimits(session);
	auto beyondComposeField = false;
	auto imported = Iv::Editor::BlocksFromMarkdown(
		text,
		limits,
		0,
		&beyondComposeField);
	if (!imported || imported->blocks.empty()) {
		return std::nullopt;
	}
	const auto hasStructure = beyondComposeField
		|| Iv::Editor::RichBlocksCarryStructure(imported->blocks);
	const auto unwrappedQuote = UnwrapOuterSingleQuoteIfNeeded(
		imported->blocks,
		false);
	if (!hasStructure && !unwrappedQuote) {
		return std::nullopt;
	}
	auto page = Iv::RichPage();
	page.blocks = std::move(imported->blocks);
	auto flattened = Iv::FlattenRichPageToSimpleText(page);
	if (flattened.text.isEmpty()
		|| (flattened.text == text && flattened.entities.empty())) {
		return std::nullopt;
	}
	return EntitiesToTags(std::move(flattened));
}

std::optional<TextWithTags> PasteMimeToTelegramText(
		not_null<Main::Session*> session,
		not_null<const QMimeData*> data) {
	if (!data->hasText() && !data->hasHtml()) {
		return std::nullopt;
	}
	// Preserve native Telegram-to-Telegram rich copies untouched.
	if (data->hasFormat(TextUtilities::TagsTextMimeType())
		&& data->hasFormat(TextUtilities::TagsMimeType())) {
		return std::nullopt;
	}
	if (data->hasText() && !data->hasHtml()) {
		return MarkdownToTelegramText(session, data->text());
	}
	const auto limits = Iv::ResolveRichMessageLimits(session);
	if (auto imported = Iv::Editor::BlocksFromMimeData(
			session,
			data,
			limits,
			0)) {
		if (!imported->blocks.empty() && imported->localMedia.empty()) {
			const auto hasRichStructure = Iv::Editor::RichBlocksCarryStructure(
				imported->blocks);
			const auto unwrappedQuote = UnwrapOuterSingleQuoteIfNeeded(
				imported->blocks,
				true);
			if (hasRichStructure || unwrappedQuote) {
				auto page = Iv::RichPage();
				page.blocks = std::move(imported->blocks);
				auto flattened = Iv::FlattenRichPageToSimpleText(page);
				if (!flattened.text.isEmpty()) {
					return EntitiesToTags(std::move(flattened));
				}
			}
		}
	}
	if (data->hasText()) {
		return MarkdownToTelegramText(session, data->text());
	}
	return std::nullopt;
}

} // namespace AiBridge
