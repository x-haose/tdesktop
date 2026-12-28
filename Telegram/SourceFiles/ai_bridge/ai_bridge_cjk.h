/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/flat_set.h"

#include <QtCore/QLatin1String>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QStringView>

namespace AiBridge::Cjk {

struct ParsedFtsQuery {
	QString matchExpr;
	QStringList requiredTerms;
	QStringList excludedTerms;
	bool valid = false;
};

[[nodiscard]] bool IsCjkChar(QChar ch);
[[nodiscard]] bool ContainsCjk(QStringView text);
[[nodiscard]] bool IsSearchSeparator(QChar ch);

[[nodiscard]] QChar ToSimplifiedChar(QChar ch);
[[nodiscard]] QChar NormalizeChar(QChar ch);
[[nodiscard]] QString NormalizeText(QStringView text);

[[nodiscard]] QLatin1String PinyinForChar(QChar ch);

// Splits and normalizes a user search query (ASCII + CJK punctuation,
// fullwidth -> halfwidth, Traditional -> Simplified, lowercase).
[[nodiscard]] QStringList PrepareQueryWords(const QString &query);

// Expands indexable terms for Layer 1 local peer/topic/settings search:
// - Normalized segments (Trad->Simp, fullwidth->halfwidth, CJK punctuation split)
// - CJK substring suffixes (so searching middle of a Chinese name matches)
// - Mandarin Pinyin full & initial suffixes (so "zhongwen" / "zw" matches "中文")
void AppendIndexWords(
	const QString &rawText,
	base::flat_set<QString> &words,
	base::flat_set<QChar> &firstLetters);

// Overload for QStringList-based indexers (e.g. Settings::Search).
void AppendIndexWords(const QString &rawText, QStringList &outWords);

// Layer 2 FTS5 tokenizer: emits normalized Latin/digit tokens + CJK unigrams
// and bigrams so 1-char, 2-char, and N-char Chinese queries are all instant.
[[nodiscard]] QString BuildFtsTokens(QStringView text);

// Parses a user search query into an FTS5 MATCH expression plus exact
// normalized post-filter terms (supports multi-term AND and -exclude).
[[nodiscard]] ParsedFtsQuery BuildFtsQuery(const QString &rawQuery);

// Exact post-filter check against a normalized haystack.
[[nodiscard]] bool MatchesNormalizedText(
	QStringView normalizedHaystack,
	const ParsedFtsQuery &parsed);

} // namespace AiBridge::Cjk
