/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_cjk.h"

#include "ai_bridge/ai_bridge_cjk_data.h"
#include "ui/text/text_entity.h"

#include <algorithm>
#include <vector>

namespace AiBridge::Cjk {
namespace {

constexpr auto kMaxCjkSuffixPositions = 24;
constexpr auto kMaxFtsTokenChars = 16384;

[[nodiscard]] bool IsCjkPunctuation(ushort u) {
	// CJK Symbols and Punctuation (U+3000..U+303F),
	// General Punctuation (U+2000..U+206F),
	// Halfwidth and Fullwidth punctuation ranges.
	if ((u >= 0x3000 && u <= 0x303F)
		|| (u >= 0x2000 && u <= 0x206F)
		|| (u >= 0xFE30 && u <= 0xFE6F)) {
		return true;
	}
	// Fullwidth ASCII punctuation (excluding 0-9, A-Z, a-z).
	if ((u >= 0xFF01 && u <= 0xFF0F)
		|| (u >= 0xFF1A && u <= 0xFF20)
		|| (u >= 0xFF3B && u <= 0xFF40)
		|| (u >= 0xFF5B && u <= 0xFF65)) {
		return true;
	}
	return false;
}

[[nodiscard]] bool IsAsciiAlnum(QChar ch) {
	const auto u = ch.unicode();
	return (u >= '0' && u <= '9')
		|| (u >= 'a' && u <= 'z')
		|| (u >= 'A' && u <= 'Z');
}

[[nodiscard]] bool IsFtsWordChar(QChar ch) {
	if (IsCjkChar(ch)) {
		return false;
	}
	return ch.isLetterOrNumber();
}

void EmitCjkTokensForRun(
		QStringView run,
		QString &out,
		bool includeUnigrams,
		bool includeBigrams) {
	const auto n = run.size();
	if (n <= 0) {
		return;
	}
	if (includeUnigrams) {
		for (qsizetype i = 0; i < n; ++i) {
			if (out.size() >= kMaxFtsTokenChars) {
				return;
			}
			if (!out.isEmpty()) {
				out.append(QChar(' '));
			}
			out.append(run[i]);
		}
	}
	if (includeBigrams && n >= 2) {
		for (qsizetype i = 0; i + 1 < n; ++i) {
			if (out.size() >= kMaxFtsTokenChars) {
				return;
			}
			if (!out.isEmpty()) {
				out.append(QChar(' '));
			}
			out.append(run[i]);
			out.append(run[i + 1]);
		}
	}
}

[[nodiscard]] QString EscapeFtsPhrase(const QString &token) {
	auto escaped = token;
	escaped.replace(QChar('"'), u"\"\""_q);
	return QChar('"') + escaped + QChar('"');
}

template <typename AddWordFn>
void ExpandSegment(const QString &segment, AddWordFn &&addWord) {
	if (segment.isEmpty()) {
		return;
	}
	addWord(segment);

	if (!ContainsCjk(segment)) {
		return;
	}

	// 1. Add CJK substring suffixes so any middle character starts an index key.
	const auto len = segment.size();
	auto cjkStarts = std::vector<qsizetype>();
	cjkStarts.reserve(std::min<qsizetype>(len, kMaxCjkSuffixPositions));
	for (qsizetype i = 0; i < len; ++i) {
		if (IsCjkChar(segment[i])) {
			if (i > 0 && int(cjkStarts.size()) < kMaxCjkSuffixPositions) {
				addWord(segment.mid(i));
			}
			if (int(cjkStarts.size()) < kMaxCjkSuffixPositions) {
				cjkStarts.push_back(i);
			}
		} else if (i > 0
			&& IsCjkChar(segment[i - 1])
			&& IsAsciiAlnum(segment[i])) {
			// Also allow matching Latin/number part directly after CJK
			// e.g. "项目1" -> "1", "中文API" -> "api".
			addWord(segment.mid(i));
		}
	}

	// 2. Build Pinyin full syllables and initials for the CJK characters in this segment.
	struct PyPart {
		QLatin1String syl;
	};
	auto parts = std::vector<PyPart>();
	parts.reserve(cjkStarts.size());
	for (const auto pos : cjkStarts) {
		const auto syl = PinyinForChar(segment[pos]);
		if (!syl.isEmpty()) {
			parts.push_back({ syl });
		}
	}
	if (parts.empty()) {
		return;
	}

	const auto count = int(parts.size());
	for (auto start = 0; start < count; ++start) {
		auto full = QString();
		auto initials = QString();
		full.reserve((count - start) * 4);
		initials.reserve(count - start);
		for (auto j = start; j < count; ++j) {
			full.append(parts[j].syl);
			initials.append(QChar(parts[j].syl.at(0)));
		}
		if (!full.isEmpty()) {
			addWord(full);
		}
		if (initials.size() >= 2) {
			addWord(initials);
		}
	}
}

} // namespace

bool IsCjkChar(QChar ch) {
	const auto u = ch.unicode();
	return (u >= 0x4E00 && u <= 0x9FFF)
		|| (u >= 0x3400 && u <= 0x4DBF)
		|| (u >= 0xF900 && u <= 0xFAFF);
}

bool ContainsCjk(QStringView text) {
	for (const auto ch : text) {
		if (IsCjkChar(ch)) {
			return true;
		}
	}
	return false;
}

bool IsSearchSeparator(QChar ch) {
	if (ch.isSpace()) {
		return true;
	}
	const auto u = ch.unicode();
	if (IsCjkPunctuation(u)) {
		return true;
	}
	switch (u) {
	case '@': case '-': case '+': case '(': case ')': case '[': case ']':
	case '{': case '}': case '<': case '>': case ',': case '.': case ':':
	case '!': case '_': case ';': case '"': case '\'': case '/': case '\\':
	case '|': case '?': case '*': case '~': case '`': case '^': case '=':
	case 0x0000: case 0x00AB: case 0x00BB:
		return true;
	default:
		return false;
	}
}

QChar ToSimplifiedChar(QChar ch) {
	const auto u = ch.unicode();
	if (u < 0x3400 || u > 0xFAFF) {
		return ch;
	}
	const auto begin = Detail::kTradToSimp;
	const auto end = Detail::kTradToSimp + Detail::kTradToSimpCount;
	const auto it = std::lower_bound(
		begin,
		end,
		u,
		[](const Detail::TradSimpPair &p, uint16_t key) {
			return p.trad < key;
		});
	if (it != end && it->trad == u) {
		return QChar(it->simp);
	}
	return ch;
}

QChar NormalizeChar(QChar ch) {
	const auto u = ch.unicode();
	if (u == 0x3000) {
		return QChar(' ');
	}
	if (u >= 0xFF01 && u <= 0xFF5E) {
		return QChar(u - 0xFEE0).toLower();
	}
	if (IsCjkChar(ch)) {
		return ToSimplifiedChar(ch);
	}
	return ch.toLower();
}

QString NormalizeText(QStringView text) {
	if (text.isEmpty()) {
		return QString();
	}
	auto result = QString();
	result.reserve(text.size());
	for (const auto ch : text) {
		result.append(NormalizeChar(ch));
	}
	return TextUtilities::RemoveAccents(result);
}

QLatin1String PinyinForChar(QChar ch) {
	auto u = ch.unicode();
	if (u < Detail::kPinyinBase || u > Detail::kPinyinEnd) {
		const auto simp = ToSimplifiedChar(ch).unicode();
		if (simp < Detail::kPinyinBase || simp > Detail::kPinyinEnd) {
			return QLatin1String();
		}
		u = simp;
	}
	auto idx = Detail::kCjkPinyinIndex[u - Detail::kPinyinBase];
	if (idx == 0) {
		const auto simp = ToSimplifiedChar(ch).unicode();
		if (simp >= Detail::kPinyinBase && simp <= Detail::kPinyinEnd) {
			idx = Detail::kCjkPinyinIndex[simp - Detail::kPinyinBase];
		}
	}
	if (idx == 0 || idx >= Detail::kPinyinSyllableCount) {
		return QLatin1String();
	}
	return QLatin1String(Detail::kPinyinSyllables[idx]);
}

QStringList PrepareQueryWords(const QString &query) {
	const auto normalized = NormalizeText(query.trimmed());
	auto result = QStringList();
	if (normalized.isEmpty()) {
		return result;
	}
	auto current = QString();
	for (const auto ch : normalized) {
		if (IsSearchSeparator(ch)) {
			if (!current.isEmpty()) {
				result.push_back(current);
				current.clear();
			}
		} else {
			current.append(ch);
		}
	}
	if (!current.isEmpty()) {
		result.push_back(current);
	}
	return result;
}

void AppendIndexWords(
		const QString &rawText,
		base::flat_set<QString> &words,
		base::flat_set<QChar> &firstLetters) {
	const auto segments = PrepareQueryWords(rawText);
	const auto addWord = [&](const QString &w) {
		if (!w.isEmpty()) {
			words.insert(w);
			firstLetters.insert(w[0]);
		}
	};
	for (const auto &seg : segments) {
		ExpandSegment(seg, addWord);
	}
	// Also emit a cross-segment Pinyin initials key for multi-word CJK names
	// separated by punctuation (e.g. "开源 - 项目" -> "kyxm").
	if (segments.size() >= 2 && ContainsCjk(rawText)) {
		auto allInitials = QString();
		for (const auto &seg : segments) {
			for (const auto ch : seg) {
				if (IsCjkChar(ch)) {
					const auto syl = PinyinForChar(ch);
					if (!syl.isEmpty()) {
						allInitials.append(QChar(syl.at(0)));
					}
					if (allInitials.size() >= kMaxCjkSuffixPositions) {
						break;
					}
				}
			}
			if (allInitials.size() >= kMaxCjkSuffixPositions) {
				break;
			}
		}
		if (allInitials.size() >= 2) {
			addWord(allInitials);
		}
	}
}

void AppendIndexWords(const QString &rawText, QStringList &outWords) {
	auto set = base::flat_set<QString>();
	auto letters = base::flat_set<QChar>();
	AppendIndexWords(rawText, set, letters);
	for (const auto &w : set) {
		outWords.push_back(w);
	}
}

QString BuildFtsTokens(QStringView text) {
	if (text.isEmpty()) {
		return QString();
	}
	const auto normalized = NormalizeText(text);
	auto out = QString();
	out.reserve(std::min<qsizetype>(normalized.size() * 3, kMaxFtsTokenChars));

	const auto n = normalized.size();
	qsizetype i = 0;
	while (i < n && out.size() < kMaxFtsTokenChars) {
		const auto ch = normalized[i];
		if (IsCjkChar(ch)) {
			const auto start = i;
			while (i < n && IsCjkChar(normalized[i])) {
				++i;
			}
			EmitCjkTokensForRun(
				QStringView(normalized).mid(start, i - start),
				out,
				true,
				true);
		} else if (IsFtsWordChar(ch)) {
			const auto start = i;
			while (i < n && IsFtsWordChar(normalized[i])) {
				++i;
			}
			if (!out.isEmpty()) {
				out.append(QChar(' '));
			}
			out.append(QStringView(normalized).mid(start, i - start));
		} else {
			++i;
		}
	}
	return out;
}

ParsedFtsQuery BuildFtsQuery(const QString &rawQuery) {
	auto parsed = ParsedFtsQuery();
	const auto trimmed = rawQuery.trimmed();
	if (trimmed.isEmpty()) {
		return parsed;
	}

	// Split by whitespace first so we can detect "-exclude" terms cleanly.
	const auto spaceParts = trimmed.split(
		QRegularExpression(u"\\s+"_q),
		Qt::SkipEmptyParts);
	auto ftsClauses = QStringList();

	for (const auto &rawPart : spaceParts) {
		if (rawPart.size() >= 2 && rawPart[0] == QChar('-')) {
			const auto negWords = PrepareQueryWords(rawPart.mid(1));
			for (const auto &nw : negWords) {
				if (!nw.isEmpty()) {
					parsed.excludedTerms.push_back(nw);
				}
			}
			continue;
		}

		const auto normPart = NormalizeText(rawPart);
		// Extract sub-terms separated by punctuation.
		const auto subWords = PrepareQueryWords(normPart);
		for (const auto &sub : subWords) {
			if (sub.isEmpty()) {
				continue;
			}
			parsed.requiredTerms.push_back(sub);

			// Emit FTS5 MATCH clauses for this sub-term.
			const auto len = sub.size();
			qsizetype i = 0;
			while (i < len) {
				if (IsCjkChar(sub[i])) {
					const auto start = i;
					while (i < len && IsCjkChar(sub[i])) {
						++i;
					}
					const auto runLen = i - start;
					if (runLen == 1) {
						ftsClauses.push_back(
							EscapeFtsPhrase(sub.mid(start, 1)));
					} else {
						for (qsizetype k = start; k + 1 < i; ++k) {
							ftsClauses.push_back(
								EscapeFtsPhrase(sub.mid(k, 2)));
						}
					}
				} else if (IsFtsWordChar(sub[i])) {
					const auto start = i;
					while (i < len && IsFtsWordChar(sub[i])) {
						++i;
					}
					const auto token = sub.mid(start, i - start);
					if (token.size() >= 2) {
						ftsClauses.push_back(
							EscapeFtsPhrase(token) + QChar('*'));
					} else {
						ftsClauses.push_back(EscapeFtsPhrase(token));
					}
				} else {
					++i;
				}
			}
		}
	}

	if (ftsClauses.isEmpty()) {
		return parsed;
	}
	parsed.matchExpr = ftsClauses.join(u" AND "_q);
	parsed.valid = true;
	return parsed;
}

bool MatchesNormalizedText(
		QStringView normalizedHaystack,
		const ParsedFtsQuery &parsed) {
	if (!parsed.valid) {
		return false;
	}
	for (const auto &req : parsed.requiredTerms) {
		if (!normalizedHaystack.contains(req)) {
			return false;
		}
	}
	for (const auto &excl : parsed.excludedTerms) {
		if (normalizedHaystack.contains(excl)) {
			return false;
		}
	}
	return true;
}

} // namespace AiBridge::Cjk
