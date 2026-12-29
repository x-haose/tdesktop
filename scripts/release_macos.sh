#!/usr/bin/env bash
set -euo pipefail

# Fast local macOS arm64 build, strip, sign (+ optional Apple Notarization),
# and publish directly to GitHub Releases via `gh`.
#
# Usage:
#   ./scripts/release_macos.sh v7.5.4-ai.1
#   ./scripts/release_macos.sh v7.5.4-ai.1 --skip-build
#   NOTARY_PROFILE=tg-notary ./scripts/release_macos.sh v7.5.4-ai.1

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
export PATH="/opt/homebrew/bin:/opt/homebrew/sbin:$PATH"

TAG=""
SKIP_BUILD="false"
IDENTITY="${SIGN_IDENTITY:-}"
NOTARY_PROFILE="${NOTARY_PROFILE:-}"
PUBLISH="true"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --skip-build) SKIP_BUILD="true"; shift ;;
    --identity) IDENTITY="$2"; shift 2 ;;
    --notary-profile) NOTARY_PROFILE="$2"; shift 2 ;;
    --no-publish) PUBLISH="false"; shift ;;
    -h|--help)
      echo "Usage: $0 <tag> [--skip-build] [--identity 'Developer ID Application: ...'] [--notary-profile <keychain-profile>] [--no-publish]"
      exit 0
      ;;
    *)
      if [[ -z "$TAG" ]]; then
        TAG="$1"
      else
        echo "Unexpected arg: $1" >&2
        exit 2
      fi
      shift
      ;;
  esac
done

if [[ -z "$TAG" ]]; then
  echo "Error: release tag is required (e.g. $0 v7.5.4-ai.1)" >&2
  exit 1
fi

cd "$REPO_DIR"

if [[ "$SKIP_BUILD" != "true" ]]; then
  echo "==> Building Release Telegram.app..."
  cmake --build out --config Release --target Telegram --parallel
fi

STAGE="$(mktemp -d /tmp/tg-release-XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT
APP="$STAGE/Telegram.app"
ditto out/Release/Telegram.app "$APP"

APP_ENT="$REPO_DIR/Telegram/Telegram/Telegram.entitlements"
HELPER="$APP/Contents/Helpers/TelegramWidgetHelper"
HELPER_ENT="$REPO_DIR/Telegram/Telegram/TelegramWidgetHelperDirect.entitlements"

echo "==> Stripping debug symbols..."
# TelegramWidgetHelper is already stripped & cdhash-pinned in POST_BUILD; never re-strip.
strip -S -x "$APP/Contents/MacOS/Telegram"

if [[ -z "$IDENTITY" ]]; then
  IDENTITY="$(security find-identity -v -p codesigning 2>/dev/null | grep 'Developer ID Application:' | head -n1 | sed -E 's/.*"([^"]+)".*/\1/' || true)"
fi

SIGNED_MODE="ad-hoc"
NOTARIZED="false"

if [[ -n "$IDENTITY" ]]; then
  echo "==> Signing with Developer ID: $IDENTITY"
  if [[ -f "$HELPER" ]]; then
    codesign --force --sign "$IDENTITY" --options runtime --timestamp --preserve-metadata=identifier --entitlements "$HELPER_ENT" "$HELPER"
  fi
  codesign --force --sign "$IDENTITY" --options runtime --timestamp --entitlements "$APP_ENT" "$APP"
  codesign --verify --deep --strict "$APP"
  SIGNED_MODE="Developer ID ($IDENTITY)"

  if [[ -n "$NOTARY_PROFILE" ]]; then
    echo "==> Submitting to Apple Notarization (profile: $NOTARY_PROFILE)..."
    NOTARY_ZIP="$STAGE/notary-upload.zip"
    ditto -c -k --sequesterRsrc --keepParent "$APP" "$NOTARY_ZIP"
    xcrun notarytool submit "$NOTARY_ZIP" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$APP"
    NOTARIZED="true"
  else
    echo "Note: Set NOTARY_PROFILE=<keychain-profile> (created via 'xcrun notarytool store-credentials') to also notarize automatically."
  fi
else
  echo "==> No Developer ID Application cert in keychain; signing ad-hoc..."
  if [[ -f "$HELPER" ]]; then
    codesign --force --sign - --options runtime --preserve-metadata=identifier --entitlements "$HELPER_ENT" "$HELPER"
  fi
  codesign --force --sign - --options runtime --entitlements "$APP_ENT" "$APP"
  codesign --verify --deep --strict "$APP"
fi

OUT_DIR="$(cd "$REPO_DIR/.." && pwd)"
OUT_ZIP="$OUT_DIR/Telegram-macos-arm64.zip"
OUT_SHA="$OUT_DIR/Telegram-macos-arm64.zip.sha256"
rm -f "$OUT_ZIP" "$OUT_SHA"
ditto -c -k --sequesterRsrc --keepParent "$APP" "$OUT_ZIP"
(cd "$OUT_DIR" && shasum -a 256 Telegram-macos-arm64.zip > Telegram-macos-arm64.zip.sha256)
cp -f "$OUT_ZIP" "$OUT_DIR/Telegram-arm64.zip"
ls -lh "$OUT_ZIP" "$OUT_SHA"

if [[ "$PUBLISH" != "true" ]]; then
  echo "==> Built locally (--no-publish): $OUT_ZIP"
  exit 0
fi

NOTES="$STAGE/notes.md"
cat > "$NOTES" <<EOF
## Telegram Desktop AI Edition (${TAG})

- **Platform**: macOS Apple Silicon (\`arm64\`)
- **Signing**: ${SIGNED_MODE} (Notarized: ${NOTARIZED})
- **Key Features**:
  - Unlimited logged-in accounts
  - Copy / save / select / screenshot restrictions removed for protected groups & channels
  - Smart media-aware clipboard copy (mixed text + files preserves full message text with inline local paths; pure media attaches image/file directly)
  - Smart Markdown / HTML paste (auto-formats to standard Telegram formatting & unwraps accidental whole-message outer blockquotes)
  - **Full Chinese Search Engine (Layer 1 + Layer 2)**:
    - Contacts / chats / channels / topics / settings support CJK arbitrary middle-substring matching, fullwidth punctuation splitting, Traditional↔Simplified equivalence, and full Pinyin / initials search
    - Embedded per-account **SQLite 3.54.1 FTS5** local message full-text index (non-blocking background writer, passive auto-indexing, rate-limited background history sync, Trad↔Simp, \`-exclude\`, seamlessly merged into native in-chat/global search & MCP \`search_messages\`)
  - **Native "Version and Updates" section** in **Settings → Advanced** wired to custom GitHub Releases (auto-update toggle, SHA-256 verification, one-click download & relaunch; never overwritten by stock Telegram)
  - Embedded single-binary **AI Bridge MCP Server** (\`http://127.0.0.1:27182/mcp\`, **42 tools**, stateless Streamable HTTP + \`--mcp-stdio\`)
  - Zero-polling event-driven reply waiting (\`/wait\`, \`wait_for_reply\`, \`tg-wait\`) with debounce & typing detection
  - Cross-session persistent chat watches (\`watch_chat\`, \`list_watches\`, \`unwatch_chat\`, \`tg-watch\`) with Antigravity auto-wakeup
  - Owner tone & persona learning (\`get_owner_style_profile\`, \`set_reply_persona\`, \`smart\` / \`default\` / \`custom\` modes)
  - One-click AI client installer in **Settings → Advanced → AI Bridge (MCP)** (Antigravity plugin, Claude Code, Cursor, Codex, Claude Desktop)
EOF

if [[ "$NOTARIZED" != "true" ]]; then
  cat >> "$NOTES" <<'EOF'

> **First Launch on macOS (ad-hoc build)**: If macOS Gatekeeper says the app cannot be opened or is damaged, run once in Terminal:
> ```bash
> xattr -dr com.apple.quarantine /Applications/Telegram.app
> ```
EOF
fi

GH_REPO="${GH_REPO:-$(git remote get-url origin | sed -E 's#^.*github\.com[:/]([^/]+/[^/.]+)(\.git)?$#\1#')}"
echo "==> Publishing GitHub Release ${TAG} to ${GH_REPO}..."
if gh release view "$TAG" --repo "$GH_REPO" >/dev/null 2>&1; then
  gh release upload "$TAG" "$OUT_ZIP" "$OUT_SHA" --repo "$GH_REPO" --clobber
else
  gh release create "$TAG" "$OUT_ZIP" "$OUT_SHA" \
    --repo "$GH_REPO" \
    --target custom \
    --title "Telegram Desktop AI Edition ${TAG}" \
    --notes-file "$NOTES"
fi
echo "==> Done: $(gh release view "$TAG" --repo "$GH_REPO" --json url --jq .url)"

# Optional instant MTProto push announcement to @x_haose_tg_ai (triggers 1-second
# update check & background pre-download on subscribed Telegram Desktop AI clients).
UPDATE_CHANNEL="${UPDATE_CHANNEL:-x_haose_tg_ai}"
RELEASE_URL="$(gh release view "$TAG" --repo "$GH_REPO" --json url --jq .url)"
if [[ "${ANNOUNCE_TG:-true}" == "true" ]]; then
  ANNOUNCE_TEXT="🚀 **Telegram Desktop AI ${TAG} 已发布 / Released**

🔗 ${RELEASE_URL}

已订阅本频道的客户端将在 1 秒内收到推送并在后台静默预下载与 SHA-256 校验，就绪后左下角将亮起「更新 Telegram」按钮，点击即可秒重启升级。"
  if [[ -n "${TELEGRAM_BOT_TOKEN:-}" ]]; then
    curl -sS -X POST "https://api.telegram.org/bot${TELEGRAM_BOT_TOKEN}/sendMessage" \
      -d "chat_id=@${UPDATE_CHANNEL}" \
      --data-urlencode "text=${ANNOUNCE_TEXT}" >/dev/null || true
    echo "==> Announced ${TAG} to @${UPDATE_CHANNEL} via Bot API"
  elif curl -s --max-time 2 http://127.0.0.1:27182/health >/dev/null 2>&1; then
    python3 - "$UPDATE_CHANNEL" "$ANNOUNCE_TEXT" <<'PY' || true
import json, sys, urllib.request
ch, text = sys.argv[1], sys.argv[2]
payload = {
    "jsonrpc": "2.0", "id": 1, "method": "tools/call",
    "params": {"name": "send_message", "arguments": {
        "account": "x_haose", "chat": f"@{ch}", "text": text, "markdown": True
    }}
}
req = urllib.request.Request("http://127.0.0.1:27182/mcp", data=json.dumps(payload).encode(), headers={"Content-Type": "application/json"})
with urllib.request.urlopen(req, timeout=10) as r:
    print("==> Channel push response:", r.read().decode()[:200])
PY
  fi
fi
