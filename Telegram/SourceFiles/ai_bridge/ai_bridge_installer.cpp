/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_installer.h"

#include "ai_bridge/ai_bridge_server.h"
#include "ai_bridge/ai_bridge_settings.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QStandardPaths>

namespace AiBridge {
namespace {

constexpr auto kTomlStartMarker = "# >>> telegram-ai-bridge >>>";
constexpr auto kTomlEndMarker = "# <<< telegram-ai-bridge <<<";

[[nodiscard]] QString HomePath() {
	return QDir::homePath();
}

[[nodiscard]] QString EffectiveMcpUrl() {
	const auto live = ActiveMcpUrl();
	return live.isEmpty()
		? u"http://127.0.0.1:%1/mcp"_q.arg(ConfiguredPort())
		: live;
}

[[nodiscard]] QString AntigravityPluginDir() {
	return HomePath() + u"/.gemini/config/plugins/telegram-bridge"_q;
}

[[nodiscard]] rpl::event_stream<> &GlobalPersonaChanges() {
	static auto stream = rpl::event_stream<>();
	return stream;
}

[[nodiscard]] QByteArray DefaultPersonaJsonContent() {
	const auto obj = QJsonObject{
		{ u"mode"_q, u"smart"_q },
		{ u"combine_custom_with_smart"_q, true },
		{ u"custom_prompt"_q, QString() },
		{ u"per_chat_overrides"_q, QJsonObject() },
	};
	return QJsonDocument(obj).toJson(QJsonDocument::Indented);
}

[[nodiscard]] QString ClaudeCodeConfigPath() {
	return HomePath() + u"/.claude.json"_q;
}

[[nodiscard]] QString CursorConfigPath() {
	return HomePath() + u"/.cursor/mcp.json"_q;
}

[[nodiscard]] QString CodexConfigPath() {
	return HomePath() + u"/.codex/config.toml"_q;
}

[[nodiscard]] QString ClaudeDesktopConfigPath() {
#ifdef Q_OS_MAC
	return HomePath()
		+ u"/Library/Application Support/Claude/claude_desktop_config.json"_q;
#elif defined Q_OS_WIN
	return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
		+ u"/../Claude/claude_desktop_config.json"_q;
#else
	return HomePath() + u"/.config/Claude/claude_desktop_config.json"_q;
#endif
}

[[nodiscard]] bool WriteFileAtomic(
		const QString &path,
		const QByteArray &bytes,
		bool executable = false,
		QString *errorOut = nullptr) {
	const auto info = QFileInfo(path);
	QDir().mkpath(info.absolutePath());
	auto file = QFile(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		if (errorOut) {
			*errorOut = u"Cannot open for write: %1"_q.arg(path);
		}
		return false;
	}
	if (file.write(bytes) != bytes.size() || !file.flush()) {
		if (errorOut) {
			*errorOut = u"Write failed: %1"_q.arg(path);
		}
		return false;
	}
	file.close();
	if (executable) {
		file.setPermissions(
			QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
			| QFileDevice::ReadGroup | QFileDevice::ExeGroup
			| QFileDevice::ReadOther | QFileDevice::ExeOther);
	}
	return true;
}

void BackupOnce(const QString &path) {
	if (!QFileInfo::exists(path)) {
		return;
	}
	const auto bak = path + u".tg-bridge.bak"_q;
	if (!QFileInfo::exists(bak)) {
		QFile::copy(path, bak);
	}
}

[[nodiscard]] bool ReadJsonObjectFile(
		const QString &path,
		QJsonObject &out,
		QString *errorOut = nullptr) {
	if (!QFileInfo::exists(path)) {
		out = QJsonObject();
		return true;
	}
	auto file = QFile(path);
	if (!file.open(QIODevice::ReadOnly)) {
		if (errorOut) {
			*errorOut = u"Cannot read: %1"_q.arg(path);
		}
		return false;
	}
	auto parseErr = QJsonParseError();
	const auto doc = QJsonDocument::fromJson(file.readAll(), &parseErr);
	if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
		if (errorOut) {
			*errorOut = u"Invalid JSON in %1: %2"_q.arg(
				path,
				parseErr.errorString());
		}
		return false;
	}
	out = doc.object();
	return true;
}

[[nodiscard]] bool HasTelegramJsonEntry(const QString &path) {
	auto root = QJsonObject();
	if (!QFileInfo::exists(path) || !ReadJsonObjectFile(path, root)) {
		return false;
	}
	return root.value(u"mcpServers"_q).toObject().contains(u"telegram"_q);
}

[[nodiscard]] QByteArray TelegramLogoSvg() {
	return R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
  <defs>
    <linearGradient id="tg" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0%" stop-color="#37AEE2"/>
      <stop offset="100%" stop-color="#1E96C8"/>
    </linearGradient>
  </defs>
  <circle cx="32" cy="32" r="30" fill="url(#tg)"/>
  <path fill="#FFFFFF" d="M47.2 19.3 41.8 44.8c-.4 1.8-1.5 2.3-3 1.4l-8.3-6.1-4 3.9c-.4.4-.8.8-1.7.8l.6-8.5 15.5-14c.7-.6-.1-.9-1-.3L20.7 34.1l-8.2-2.6c-1.8-.6-1.8-1.8.4-2.6l32.1-12.4c1.5-.5 2.8.4 2.2 2.8z"/>
</svg>
)SVG";
}

[[nodiscard]] QByteArray PluginJsonContent() {
	const auto obj = QJsonObject{
		{ u"name"_q, u"telegram-bridge"_q },
		{ u"description"_q, u"Local Telegram Desktop AI Bridge: 37 native MCP tools, zero-polling reply waiting (notify/draft/auto modes), and cross-session chat watches."_q },
		{ u"logo"_q, u"assets/logo.svg"_q },
		{ u"suggestedPrompts"_q, QJsonArray{
			u"Check my current active Telegram chat and summarize recent messages"_q,
			u"List all Deleted Account chats in Telegram and preview cleanup"_q,
			u"Send a follow-up in my active Telegram chat and wait for their reply"_q,
		} },
	};
	return QJsonDocument(obj).toJson(QJsonDocument::Indented);
}

[[nodiscard]] QByteArray AntigravityMcpConfigContent() {
	const auto obj = QJsonObject{
		{ u"mcpServers"_q, QJsonObject{
			{ u"telegram"_q, QJsonObject{
				{ u"serverUrl"_q, EffectiveMcpUrl() },
			} },
		} },
	};
	return QJsonDocument(obj).toJson(QJsonDocument::Indented);
}

[[nodiscard]] QByteArray TgWaitScriptContent() {
	return R"SH(#!/usr/bin/env bash
set -euo pipefail

# Zero-polling event-driven Telegram reply waiter for Antigravity / AI agents.
# Connects to Telegram Desktop's local /wait endpoint and blocks at 0% CPU until
# matching incoming replies arrive (+ smart debounce/typing settle) or timeout.

PORT=""
CHAT=""
CHATS_JSON=""
AFTER_ID=""
SINCE_TS=""
FROM_USER=""
KEYWORD=""
REGEX=""
MENTIONS_ONLY="false"
INCLUDE_OUTGOING="false"
SETTLE_SEC="8"
MAX_SETTLE_SEC="30"
TIMEOUT_SEC="1800"
ACCOUNT=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --port) PORT="$2"; shift 2 ;;
    --chat) CHAT="$2"; shift 2 ;;
    --chats) CHATS_JSON="$2"; shift 2 ;;
    --after-id) AFTER_ID="$2"; shift 2 ;;
    --since-ts) SINCE_TS="$2"; shift 2 ;;
    --from) FROM_USER="$2"; shift 2 ;;
    --keyword) KEYWORD="$2"; shift 2 ;;
    --regex) REGEX="$2"; shift 2 ;;
    --mentions-only) MENTIONS_ONLY="true"; shift ;;
    --include-outgoing) INCLUDE_OUTGOING="true"; shift ;;
    --settle) SETTLE_SEC="$2"; shift 2 ;;
    --max-settle) MAX_SETTLE_SEC="$2"; shift 2 ;;
    --timeout) TIMEOUT_SEC="$2"; shift 2 ;;
    --account) ACCOUNT="$2"; shift 2 ;;
    -h|--help)
      cat <<'HELP'
Usage: tg-wait [options]
  --chat <id|@user|title>    Target chat to wait on
  --chats '<json array>'     Multiple target chats (e.g. '["-1001","-1002"]')
  --after-id <msg_id>        Only match messages newer than this msg_id (eliminates race window)
  --since-ts <unix_ts>       Only match messages at or after this Unix timestamp
  --from <id|@user|name>     Filter by specific sender
  --keyword <substring>      Case-insensitive substring filter
  --regex <pattern>          Case-insensitive regex filter
  --mentions-only            Only wake on @mentions or direct replies to you
  --settle <sec>             Debounce window after first reply (default 8)
  --max-settle <sec>         Max debounce window for multi-bubble replies (default 30)
  --timeout <sec>            Max wait duration in seconds (default 1800, max 7200)
  --account <selector>       Optional Telegram account selector
HELP
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$PORT" ]]; then
  DISC="$HOME/Library/Application Support/Telegram Desktop/ai_bridge_runtime.json"
  if [[ -f "$DISC" ]]; then
    PORT="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("port", 27182))' "$DISC" 2>/dev/null || echo 27182)"
  else
    PORT="27182"
  fi
fi

PAYLOAD="$(python3 - "$CHAT" "$CHATS_JSON" "$AFTER_ID" "$SINCE_TS" "$FROM_USER" "$KEYWORD" "$REGEX" "$MENTIONS_ONLY" "$INCLUDE_OUTGOING" "$SETTLE_SEC" "$MAX_SETTLE_SEC" "$TIMEOUT_SEC" "$ACCOUNT" <<'PY'
import json, sys
chat, chats_json, after_id, since_ts, from_user, keyword, regex, mentions, outgoing, settle, max_settle, timeout, account = sys.argv[1:]
obj = {
    "settle_sec": int(settle),
    "max_settle_sec": int(max_settle),
    "timeout_sec": int(timeout),
    "mentions_only": mentions == "true",
    "include_outgoing": outgoing == "true",
}
if chat:
    obj["chat"] = int(chat) if chat.lstrip("-").isdigit() else chat
if chats_json:
    obj["chats"] = json.loads(chats_json)
if after_id:
    obj["after_msg_id"] = int(after_id)
if since_ts:
    obj["since_ts"] = int(since_ts)
if from_user:
    obj["from_user"] = from_user
if keyword:
    obj["keyword"] = keyword
if regex:
    obj["regex"] = regex
if account:
    obj["account"] = account
print(json.dumps(obj, ensure_ascii=False))
PY
)"

CURL_MAX=$((TIMEOUT_SEC + 30))
exec curl -sS --max-time "$CURL_MAX" -X POST \
  "http://127.0.0.1:${PORT}/wait" \
  -H "Content-Type: application/json" \
  -d "$PAYLOAD"
)SH";
}

[[nodiscard]] QByteArray TgWatchScriptContent() {
	return R"SH(#!/usr/bin/env bash
set -euo pipefail

# Registers a cross-session persistent watch in Telegram Desktop that can
# automatically launch a new Antigravity conversation when matching replies arrive.

PORT=""
CHAT=""
CHATS_JSON=""
MODE="draft"
INSTRUCTION=""
FROM_USER=""
KEYWORD=""
REGEX=""
MENTIONS_ONLY="false"
SETTLE_SEC="8"
COOLDOWN_SEC="60"
TTL_HOURS="24"
ONE_SHOT="false"
MODEL="flash"
ACCOUNT=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --port) PORT="$2"; shift 2 ;;
    --chat) CHAT="$2"; shift 2 ;;
    --chats) CHATS_JSON="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --instruction) INSTRUCTION="$2"; shift 2 ;;
    --from) FROM_USER="$2"; shift 2 ;;
    --keyword) KEYWORD="$2"; shift 2 ;;
    --regex) REGEX="$2"; shift 2 ;;
    --mentions-only) MENTIONS_ONLY="true"; shift ;;
    --settle) SETTLE_SEC="$2"; shift 2 ;;
    --cooldown) COOLDOWN_SEC="$2"; shift 2 ;;
    --ttl-hours) TTL_HOURS="$2"; shift 2 ;;
    --one-shot) ONE_SHOT="true"; shift ;;
    --model) MODEL="$2"; shift 2 ;;
    --account) ACCOUNT="$2"; shift 2 ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$PORT" ]]; then
  DISC="$HOME/Library/Application Support/Telegram Desktop/ai_bridge_runtime.json"
  if [[ -f "$DISC" ]]; then
    PORT="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("port", 27182))' "$DISC" 2>/dev/null || echo 27182)"
  else
    PORT="27182"
  fi
fi

PAYLOAD="$(python3 - "$CHAT" "$CHATS_JSON" "$MODE" "$INSTRUCTION" "$FROM_USER" "$KEYWORD" "$REGEX" "$MENTIONS_ONLY" "$SETTLE_SEC" "$COOLDOWN_SEC" "$TTL_HOURS" "$ONE_SHOT" "$MODEL" "$ACCOUNT" "${ANTIGRAVITY_LS_ADDRESS:-}" "${ANTIGRAVITY_CSRF_TOKEN:-}" "${ANTIGRAVITY_PROJECT_ID:-}" <<'PY'
import json, sys
(chat, chats_json, mode, instruction, from_user, keyword, regex, mentions,
 settle, cooldown, ttl_hours, one_shot, model, account,
 ls_addr, csrf, proj_id) = sys.argv[1:]
obj = {
    "mode": mode,
    "instruction": instruction,
    "settle_sec": int(settle),
    "cooldown_sec": int(cooldown),
    "ttl_hours": float(ttl_hours),
    "one_shot": one_shot == "true",
    "mentions_only": mentions == "true",
}
if chat:
    obj["chat"] = int(chat) if chat.lstrip("-").isdigit() else chat
if chats_json:
    obj["chats"] = json.loads(chats_json)
if from_user:
    obj["from_user"] = from_user
if keyword:
    obj["keyword"] = keyword
if regex:
    obj["regex"] = regex
if account:
    obj["account"] = account
if ls_addr and csrf:
    ag = {"ls_address": ls_addr, "csrf_token": csrf, "model": model}
    if proj_id:
        ag["project_id"] = proj_id
    obj["antigravity"] = ag
print(json.dumps(obj, ensure_ascii=False))
PY
)"

exec curl -sS -X POST \
  "http://127.0.0.1:${PORT}/tool/watch_chat" \
  -H "Content-Type: application/json" \
  -d "$PAYLOAD"
)SH";
}

[[nodiscard]] QByteArray TelegramSkillMdContent() {
	return R"MD(---
name: telegram
description: >-
  Interact with local Telegram Desktop via the embedded AI Bridge MCP server
  (37 tools) plus zero-polling event-driven reply waiting (`tg-wait`) and
  cross-session persistent chat watches (`tg-watch`). Use whenever the user
  mentions Telegram, TG, checking/sending/forwarding/deleting chats or messages,
  waiting for someone's reply, or monitoring a Telegram group.
---

# Telegram Desktop AI Bridge

The local Telegram Desktop app runs an embedded MCP server at `http://127.0.0.1:27182/mcp` (connected automatically by this plugin's `telegram` MCP server).

## Core Workflow Guidelines

1. **Context first**: When the user says "this chat", "that message", "the current group", or "what I selected", call `get_active_context` first to inspect the active window, selected messages, and draft.
2. **Reading & media**: Use `list_chats`, `get_messages`, `search_messages`, `get_media`, `ocr_media`, or `export_chat_bundle`.
3. **Sending permissions**: `send_message` and `send_media` respect Telegram's **Settings → Advanced → AI Bridge (MCP)** policy (Saved Messages allowed by default; other chats require whitelist or "Allow AI Sending to Any Chat"). If blocked, tell the user clearly which setting to enable rather than retrying blindly.
4. **Safe cleanup (e.g. Deleted Accounts)**: Always call `list_chats(deleted_only=true)` or `delete_chats(all_deleted_accounts=true, dry_run=true)` first to show the user what matched before executing actual deletion (`delete_chats` defaults to `revoke: true` two-way delete).

## Zero-Polling Waiting for Replies (DO NOT use cron/polling timers!)

Never set up periodic polling timers to check whether someone replied in Telegram. Instead, use Telegram Desktop's native event-driven waiter:

### A. Same-Session Waiting (Primary — keeps 100% of this conversation's context)

When the user asks you to send a message and wait for the other party's reply (or wait on a chat):

1. Send the message via `send_message` / `send_media` and note the returned `last_msg_id` (or `sent_at` timestamp).
2. Launch `~/.gemini/config/plugins/telegram-bridge/scripts/tg-wait` as a **background task** (`run_command` with `WaitMsBeforeAsync: 500`, `IsDaemon: false`), then **end your turn with no more tool calls**:
   ```bash
   ~/.gemini/config/plugins/telegram-bridge/scripts/tg-wait \
     --chat "<chat_id>" \
     --after-id "<last_msg_id>" \
     --settle 8 \
     --timeout 1800
   ```
   - Optional filters: `--from "<user>"`, `--mentions-only`, `--keyword "<word>"`, `--chats '["-1001","-1002"]'`.
   - **Zero polling, zero tokens while waiting.** Telegram Desktop holds the socket at 0% CPU, bundles consecutive reply bubbles over `--settle` seconds (extending if the sender is still typing), and immediately completes the command when the reply settles — automatically waking this exact conversation up via Reactive Wakeup!
   - If the user says "stop waiting" / "不用等了", cancel the background task with `manage_task(Action="kill")`.
   - For very short synchronous waits (<2 min) in non-Antigravity clients, the MCP tool `wait_for_reply` is also available.

### B. Three Reply Modes (User decides per situation — always respect their choice!)

- **`notify` (Analyze & report only)**: Wake up, summarize/analyze the incoming reply for the user. Do NOT send messages or modify drafts.
- **`draft` (Default when user didn't explicitly authorize auto-sending)**: Wake up, analyze the reply, write the suggested response into the chat's input box via `set_draft(chat=..., text=...)`, and report back so the user can review and press Enter.
- **`auto` (Autonomous follow-up when explicitly requested by the user)**: Wake up, verify the incoming message stays within the user's authorized scope and round limit (default safety cap: ask/confirm if the user didn't specify limits and the topic involves money, pricing, commitments, or ambiguity). If authorized, call `send_message` and immediately arm the next background `tg-wait` with the new `last_msg_id` to continue until resolved.

### C. Cross-Session Persistent Watch (Long-term monitoring even after this conversation closes)

When the user wants to monitor a chat for hours / all day (or after closing the current session), use `tg-watch` (which automatically passes `$ANTIGRAVITY_LS_ADDRESS`, `$ANTIGRAVITY_CSRF_TOKEN`, and `$ANTIGRAVITY_PROJECT_ID` to Telegram Desktop):

```bash
~/.gemini/config/plugins/telegram-bridge/scripts/tg-watch \
  --chat "<chat_id>" \
  --mode "draft" \
  --instruction "Analyze the reply and draft a response about USD channel status" \
  --settle 8 \
  --cooldown 60 \
  --ttl-hours 24
```

- `--mode` supports `notify`, `draft`, or `auto`.
- Optional: `--one-shot`, `--from`, `--keyword`, `--mentions-only`, `--model flash|pro`.
- Manage active watches anytime with MCP tools `list_watches` and `unwatch_chat`.

## Owner Tone, Context & Persona Learning (Sound Like the Account Owner!)

Before drafting (`set_draft`) or sending (`send_message`) a reply on the user's behalf, ALWAYS respect the configured reply persona (`persona.json` in this plugin directory, also editable in Telegram Settings → Advanced → AI Bridge → AI Reply Style & Persona):

1. Call `get_owner_style_profile(chat="<chat>")` first (lightweight, local-only, 0 network RPCs). It returns:
   - The active `persona` config (`mode`: `smart` | `default` | `custom`, `custom_prompt`, `combine_custom_with_smart`, and any `chat_override` for this specific chat).
   - Empirical style metrics from the owner's real outgoing messages (`avg_length`, `space_separator_rate`, `period_rate`, `emoji_rate`, `multi_bubble_rate`).
   - Real recent outgoing message samples in THIS chat (`samples_in_chat`) and across other chats (`samples_global`).
2. Apply the active mode (unless the user explicitly asks for a different tone in the current turn, which always takes priority):
   - **`smart` (default)**: Closely match the owner's actual tone, sentence length, punctuation habits (e.g., spaces instead of periods, casual vs formal depending on the recipient), Simplified/Traditional Chinese preference, and personality from `samples_in_chat` (falling back to `samples_global`). Avoid robotic AI phrasing ("好的，收到！请问还有什么可以帮您").
   - **`default`**: Clear, concise, natural assistant tone without mimicking personal speech quirks.
   - **`custom`**: Follow `custom_prompt` strictly; if `combine_custom_with_smart` is true, blend `custom_prompt` with the per-chat context/relationship from `samples_in_chat`.
   - If `chat_override` is non-empty for this chat, apply it on top.
3. If the user asks to change their default style or set a rule for a specific chat (e.g. "以后在这个群用正式商务语气回" or "切到自定义人设：..."), call `set_reply_persona(...)` to persist it directly into `persona.json`.
)MD";
}

[[nodiscard]] InstallResult InstallAntigravity() {
	const auto dir = AntigravityPluginDir();
	auto err = QString();
	const auto ok =
		WriteFileAtomic(dir + u"/plugin.json"_q, PluginJsonContent(), false, &err)
		&& WriteFileAtomic(dir + u"/mcp_config.json"_q, AntigravityMcpConfigContent(), false, &err)
		&& WriteFileAtomic(dir + u"/assets/logo.svg"_q, TelegramLogoSvg(), false, &err)
		&& WriteFileAtomic(dir + u"/skills/telegram/SKILL.md"_q, TelegramSkillMdContent(), false, &err)
		&& WriteFileAtomic(dir + u"/scripts/tg-wait"_q, TgWaitScriptContent(), true, &err)
		&& WriteFileAtomic(dir + u"/scripts/tg-watch"_q, TgWatchScriptContent(), true, &err);
	if (ok && !QFileInfo::exists(PersonaConfigPath())) {
		(void)WriteFileAtomic(PersonaConfigPath(), DefaultPersonaJsonContent());
	}
	if (!ok) {
		return { .ok = false, .message = err, .path = dir };
	}
	return {
		.ok = true,
		.message = u"Installed Antigravity plugin (enable in Antigravity Plugins if newly added)"_q,
		.path = dir,
	};
}

[[nodiscard]] InstallResult InstallJsonMcp(
		const QString &path,
		const QJsonObject &serverEntry,
		bool alsoWriteSharedSkill) {
	auto root = QJsonObject();
	auto err = QString();
	if (!ReadJsonObjectFile(path, root, &err)) {
		return { .ok = false, .message = err, .path = path };
	}
	BackupOnce(path);
	auto servers = root.value(u"mcpServers"_q).toObject();
	servers.insert(u"telegram"_q, serverEntry);
	root.insert(u"mcpServers"_q, servers);
	if (!WriteFileAtomic(
			path,
			QJsonDocument(root).toJson(QJsonDocument::Indented),
			false,
			&err)) {
		return { .ok = false, .message = err, .path = path };
	}
	if (alsoWriteSharedSkill) {
		const auto skillDir = HomePath() + u"/.agents/skills/telegram"_q;
		(void)WriteFileAtomic(
			skillDir + u"/SKILL.md"_q,
			TelegramSkillMdContent());
	}
	return { .ok = true, .message = u"Installed"_q, .path = path };
}

[[nodiscard]] InstallResult UninstallJsonMcp(const QString &path) {
	if (!QFileInfo::exists(path)) {
		return { .ok = true, .message = u"Not installed"_q, .path = path };
	}
	auto root = QJsonObject();
	auto err = QString();
	if (!ReadJsonObjectFile(path, root, &err)) {
		return { .ok = false, .message = err, .path = path };
	}
	auto servers = root.value(u"mcpServers"_q).toObject();
	servers.remove(u"telegram"_q);
	root.insert(u"mcpServers"_q, servers);
	if (!WriteFileAtomic(
			path,
			QJsonDocument(root).toJson(QJsonDocument::Indented),
			false,
			&err)) {
		return { .ok = false, .message = err, .path = path };
	}
	return { .ok = true, .message = u"Removed"_q, .path = path };
}

[[nodiscard]] QString StripCodexBlock(QString content) {
	const auto startTag = QString::fromLatin1(kTomlStartMarker);
	const auto endTag = QString::fromLatin1(kTomlEndMarker);
	const auto start = content.indexOf(startTag);
	if (start >= 0) {
		const auto end = content.indexOf(endTag, start);
		if (end >= 0) {
			auto cutEnd = end + endTag.size();
			if (cutEnd < content.size() && content[cutEnd] == '\n') {
				++cutEnd;
			}
			content.remove(start, cutEnd - start);
			return content;
		}
	}
	return content;
}

[[nodiscard]] InstallResult InstallCodex() {
	const auto path = CodexConfigPath();
	auto existing = QString();
	if (QFileInfo::exists(path)) {
		auto file = QFile(path);
		if (!file.open(QIODevice::ReadOnly)) {
			return { .ok = false, .message = u"Cannot read config.toml"_q, .path = path };
		}
		existing = QString::fromUtf8(file.readAll());
		BackupOnce(path);
	}
	existing = StripCodexBlock(std::move(existing));
	if (!existing.isEmpty() && !existing.endsWith('\n')) {
		existing.append('\n');
	}
	if (!existing.isEmpty()) {
		existing.append('\n');
	}
	existing.append(QString::fromLatin1(kTomlStartMarker) + '\n');
	existing.append(u"[mcp_servers.telegram]\n"_q);
	existing.append(u"url = \"%1\"\n"_q.arg(EffectiveMcpUrl()));
	existing.append(QString::fromLatin1(kTomlEndMarker) + '\n');

	auto err = QString();
	if (!WriteFileAtomic(path, existing.toUtf8(), false, &err)) {
		return { .ok = false, .message = err, .path = path };
	}
	return { .ok = true, .message = u"Installed"_q, .path = path };
}

[[nodiscard]] InstallResult UninstallCodex() {
	const auto path = CodexConfigPath();
	if (!QFileInfo::exists(path)) {
		return { .ok = true, .message = u"Not installed"_q, .path = path };
	}
	auto file = QFile(path);
	if (!file.open(QIODevice::ReadOnly)) {
		return { .ok = false, .message = u"Cannot read config.toml"_q, .path = path };
	}
	const auto updated = StripCodexBlock(QString::fromUtf8(file.readAll()));
	file.close();
	auto err = QString();
	if (!WriteFileAtomic(path, updated.toUtf8(), false, &err)) {
		return { .ok = false, .message = err, .path = path };
	}
	return { .ok = true, .message = u"Removed"_q, .path = path };
}

} // namespace

QString PersonaConfigPath() {
	return AntigravityPluginDir() + u"/persona.json"_q;
}

PersonaConfig ReadPersonaConfig() {
	auto cfg = PersonaConfig();
	auto root = QJsonObject();
	if (!QFileInfo::exists(PersonaConfigPath())
		|| !ReadJsonObjectFile(PersonaConfigPath(), root)) {
		return cfg;
	}
	const auto mode = root.value(u"mode"_q).toString(u"smart"_q).trimmed().toLower();
	if (mode == u"smart"_q || mode == u"default"_q || mode == u"custom"_q) {
		cfg.mode = mode;
	}
	cfg.combineCustomWithSmart = root.value(u"combine_custom_with_smart"_q).toBool(true);
	cfg.customPrompt = root.value(u"custom_prompt"_q).toString();
	cfg.perChatOverrides = root.value(u"per_chat_overrides"_q).toObject();
	return cfg;
}

bool SavePersonaConfig(const PersonaConfig &config) {
	const auto bytes = QJsonDocument(
		SerializePersonaConfig(config)).toJson(QJsonDocument::Indented);
	const auto ok = WriteFileAtomic(PersonaConfigPath(), bytes);
	if (ok) {
		GlobalPersonaChanges().fire({});
	}
	return ok;
}

QJsonObject SerializePersonaConfig(const PersonaConfig &config) {
	return QJsonObject{
		{ u"mode"_q, config.mode },
		{ u"combine_custom_with_smart"_q, config.combineCustomWithSmart },
		{ u"custom_prompt"_q, config.customPrompt },
		{ u"per_chat_overrides"_q, config.perChatOverrides },
	};
}

QString ResolveChatPersonaOverride(
		const PersonaConfig &config,
		qint64 chatId,
		const QString &username,
		const QString &title) {
	const auto &ov = config.perChatOverrides;
	if (ov.isEmpty()) {
		return QString();
	}
	const auto idKey = QString::number(chatId);
	if (ov.contains(idKey)) {
		return ov.value(idKey).toString().trimmed();
	}
	if (!username.isEmpty()) {
		const auto uLower = username.toLower();
		for (auto it = ov.begin(); it != ov.end(); ++it) {
			auto k = it.key().trimmed().toLower();
			if (k.startsWith('@')) {
				k = k.mid(1);
			}
			if (!k.isEmpty() && k == uLower) {
				return it.value().toString().trimmed();
			}
		}
	}
	if (!title.isEmpty()) {
		const auto tLower = title.toLower();
		for (auto it = ov.begin(); it != ov.end(); ++it) {
			const auto k = it.key().trimmed().toLower();
			if (!k.isEmpty() && (tLower == k || tLower.contains(k))) {
				return it.value().toString().trimmed();
			}
		}
	}
	return QString();
}

rpl::producer<> PersonaChanges() {
	return GlobalPersonaChanges().events();
}

std::vector<AiClientStatus> DetectAiClients() {
	const auto home = HomePath();
	auto list = std::vector<AiClientStatus>();

	// 1. Antigravity
	const auto agDir = AntigravityPluginDir();
	list.push_back({
		.kind = AiClientKind::Antigravity,
		.name = u"Antigravity (Plugin + Skill)"_q,
		.targetPath = agDir,
		.appDetected = QDir(home + u"/.gemini/antigravity"_q).exists()
			|| QDir(home + u"/.gemini/config/plugins"_q).exists()
			|| QFileInfo::exists(u"/Applications/Antigravity.app"_q),
		.installed = QFileInfo::exists(agDir + u"/plugin.json"_q),
	});

	// 2. Claude Code
	const auto ccPath = ClaudeCodeConfigPath();
	list.push_back({
		.kind = AiClientKind::ClaudeCode,
		.name = u"Claude Code"_q,
		.targetPath = ccPath,
		.appDetected = QFileInfo::exists(ccPath)
			|| QDir(home + u"/.claude"_q).exists(),
		.installed = HasTelegramJsonEntry(ccPath),
	});

	// 3. Cursor
	const auto cursorPath = CursorConfigPath();
	list.push_back({
		.kind = AiClientKind::Cursor,
		.name = u"Cursor"_q,
		.targetPath = cursorPath,
		.appDetected = QDir(home + u"/.cursor"_q).exists()
			|| QFileInfo::exists(u"/Applications/Cursor.app"_q),
		.installed = HasTelegramJsonEntry(cursorPath),
	});

	// 4. Codex
	const auto codexPath = CodexConfigPath();
	auto codexInstalled = false;
	if (QFileInfo::exists(codexPath)) {
		auto f = QFile(codexPath);
		if (f.open(QIODevice::ReadOnly)) {
			const auto raw = QString::fromUtf8(f.readAll());
			codexInstalled = raw.contains(u"[mcp_servers.telegram]"_q);
		}
	}
	list.push_back({
		.kind = AiClientKind::Codex,
		.name = u"Codex"_q,
		.targetPath = codexPath,
		.appDetected = QDir(home + u"/.codex"_q).exists(),
		.installed = codexInstalled,
	});

	// 5. Claude Desktop
	const auto cdPath = ClaudeDesktopConfigPath();
	list.push_back({
		.kind = AiClientKind::ClaudeDesktop,
		.name = u"Claude Desktop"_q,
		.targetPath = cdPath,
		.appDetected = QFileInfo(cdPath).dir().exists()
			|| QFileInfo::exists(u"/Applications/Claude.app"_q),
		.installed = HasTelegramJsonEntry(cdPath),
	});

	return list;
}

InstallResult InstallForClient(AiClientKind kind) {
	switch (kind) {
	case AiClientKind::Antigravity:
		return InstallAntigravity();
	case AiClientKind::ClaudeCode:
		return InstallJsonMcp(
			ClaudeCodeConfigPath(),
			QJsonObject{
				{ u"type"_q, u"http"_q },
				{ u"url"_q, EffectiveMcpUrl() },
			},
			true);
	case AiClientKind::Cursor:
		return InstallJsonMcp(
			CursorConfigPath(),
			QJsonObject{
				{ u"url"_q, EffectiveMcpUrl() },
			},
			false);
	case AiClientKind::Codex:
		return InstallCodex();
	case AiClientKind::ClaudeDesktop:
		return InstallJsonMcp(
			ClaudeDesktopConfigPath(),
			QJsonObject{
				{ u"command"_q, QCoreApplication::applicationFilePath() },
				{ u"args"_q, QJsonArray{ u"--mcp-stdio"_q } },
			},
			false);
	}
	return { .ok = false, .message = u"Unknown client"_q };
}

InstallResult UninstallForClient(AiClientKind kind) {
	switch (kind) {
	case AiClientKind::Antigravity: {
		const auto dir = AntigravityPluginDir();
		if (!QDir(dir).exists()) {
			return { .ok = true, .message = u"Not installed"_q, .path = dir };
		}
		if (!QDir(dir).removeRecursively()) {
			return { .ok = false, .message = u"Failed to remove plugin directory"_q, .path = dir };
		}
		return { .ok = true, .message = u"Removed"_q, .path = dir };
	}
	case AiClientKind::ClaudeCode:
		return UninstallJsonMcp(ClaudeCodeConfigPath());
	case AiClientKind::Cursor:
		return UninstallJsonMcp(CursorConfigPath());
	case AiClientKind::Codex:
		return UninstallCodex();
	case AiClientKind::ClaudeDesktop:
		return UninstallJsonMcp(ClaudeDesktopConfigPath());
	}
	return { .ok = false, .message = u"Unknown client"_q };
}

} // namespace AiBridge
