# Telegram Desktop — AI Bridge Custom Fork

A customized fork of [telegramdesktop/tdesktop](https://github.com/telegramdesktop/tdesktop) tailored for power users and AI-assisted workflows on macOS (Apple Silicon).

## Features Added Over Official `tdesktop`

1. **Unlimited Logged-In Accounts** — Removes the default 3-account cap.
2. **No Copy / Save / Select / Screenshot Restrictions** — Allows copying, selecting, and saving content from protected groups/channels while keeping group admin settings intact.
3. **Smart Media-Aware Clipboard Copy** —
   - Copying **mixed multi-message selections** (text + photos/videos/files) preserves all message text and replaces media placeholders with local file paths (keeping original filenames) so AI chatboxes don't drop text.
   - Copying **pure media** (single photo/video/file or captionless album) attaches the image or file URL directly to the clipboard.
4. **Smart Markdown & HTML Paste** — Automatically converts pasted Markdown/HTML into standard free Telegram formatting (with 1-click Undo toast) and smartly unwraps accidental whole-message outer `<blockquote>` wrappers while preserving quotes inside longer documents.
5. **Embedded Single-Binary AI Bridge (MCP Server — 39 Tools)** —
   - Runs natively inside `Telegram.app` on `http://127.0.0.1:27182/mcp` (stateless Streamable HTTP) and also supports `Telegram --mcp-stdio`.
   - **One-Click AI Client Installer** inside **Settings → Advanced → AI Bridge (MCP)** for **Antigravity** (full plugin bundle + Skill + scripts), **Claude Code**, **Cursor**, **Codex**, and **Claude Desktop**.
   - **Zero-Polling Event-Driven Reply Waiting** (`POST /wait`, `wait_for_reply`, `tg-wait`) with 8s debounce + live typing awareness and `notify` / `draft` / `auto` reply modes.
   - **Cross-Session Persistent Watches** (`watch_chat`, `list_watches`, `unwatch_chat`, `tg-watch`) that wake Antigravity automatically via `ConversationService/CreateConversation`.
   - **Owner Tone & Persona Learning** (`get_owner_style_profile`, `set_reply_persona`) with `smart` / `default` / `custom` modes and per-chat style overrides, editable in Telegram Settings or `persona.json`.

## Release & Signing Setup

### GitHub Actions Secrets (for Cloud Release Workflow)

| Secret | Required | Purpose |
| :--- | :--- | :--- |
| `TDESKTOP_API_ID` | Yes | Telegram API ID |
| `TDESKTOP_API_HASH` | Yes | Telegram API Hash |
| `APPLE_CERT_P12_BASE64` | Optional | Base64-encoded `Developer ID Application` `.p12` certificate |
| `APPLE_CERT_PASSWORD` | Optional | Password for `.p12` certificate |
| `APPLE_API_KEY_BASE64` / `APPLE_API_KEY_ID` / `APPLE_API_ISSUER_ID` | Optional | App Store Connect API Key for automatic Apple Notarization |
| *(or)* `APPLE_ID` / `APPLE_TEAM_ID` / `APPLE_APP_SPECIFIC_PASSWORD` | Optional | Alternative Apple ID credentials for automatic Apple Notarization |

When Apple certificate + notarization secrets are present, `.github/workflows/custom-macos-release.yml` automatically signs with Hardened Runtime, submits to Apple Notarization, and staples the ticket before uploading `Telegram-arm64.zip`.

### Fast Local Release (macOS)

```bash
# Ad-hoc or auto-detected local Developer ID certificate:
./scripts/release_macos.sh v7.5.4-ai.1

# With local Apple Notarization profile (one-time setup: xcrun notarytool store-credentials tg-notary ...):
NOTARY_PROFILE=tg-notary ./scripts/release_macos.sh v7.5.4-ai.1
```

### Syncing Upstream Official Updates

- `.github/workflows/sync-upstream.yml` automatically fast-forwards `dev` from `telegramdesktop/tdesktop:dev` weekly (or via manual dispatch) and opens a PR into `custom` whenever upstream has new commits.
- Locally:
  ```bash
  git fetch upstream
  git checkout dev && git merge --ff-only upstream/dev && git push origin dev
  git checkout custom && git merge dev
  ```
