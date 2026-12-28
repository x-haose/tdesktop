# Telegram Desktop — AI Edition (`x-haose/tdesktop`)

[![Latest Release](https://img.shields.io/github/v/release/x-haose/tdesktop?label=Download%20Release&color=2AABEE)](https://github.com/x-haose/tdesktop/releases/latest)
[![Custom Release CI](https://github.com/x-haose/tdesktop/actions/workflows/custom-release.yml/badge.svg)](https://github.com/x-haose/tdesktop/actions/workflows/custom-release.yml)

> **中文簡介**：基於官方 [telegramdesktop/tdesktop](https://github.com/telegramdesktop/tdesktop) 深度客製的 AI 增強版 Telegram Desktop（定期同步官方上游更新）。
> **English**: An AI-native customized fork of official Telegram Desktop with an embedded single-binary MCP Server (41 tools), full Chinese CJK + Pinyin + SQLite FTS5 local search, zero-polling reply waiting, owner tone/persona learning, one-click AI client setup, and native GitHub Releases auto-updater.

### 核心增強功能 / Key Features

- **全方位中文搜尋引擎（第一層＋第二層）**：
  - **聯絡人／群組／頻道／話題／設定**：支援中文任意位置子字串匹配、中文全形標點分詞、簡繁體完全互通、全拼與拼音首字母搜尋（如搜 `開源`、`kaiyuan`、`kyxm`、`項目` 均可命中 `开源项目交流群`）。
  - **聊天訊息本地 SQLite FTS5 全文檢索**：多帳號隔離、獨立背景執行緒無卡頓自動收錄、支援 1 字／2 字／多詞組合與 `-排除詞`、簡繁互通、檔名搜尋，無縫融合進原生群內/全域搜尋框與 MCP `search_messages`（含背景限流歷史補建與設定頁管理面板）。
- **內嵌單檔 AI Bridge（MCP Server，41 個工具）**：開箱即連 `http://127.0.0.1:27182/mcp`（無狀態 Streamable HTTP）與 `--mcp-stdio`，零外部依賴。
- **一鍵接入主流 AI 客戶端**：在 **設定 → 進階 → AI 橋接（MCP）** 一鍵安裝 **Antigravity 插件**（MCP + Skill + 腳本）、**Claude Code**、**Cursor**、**Codex**、**Claude Desktop**。
- **零輪詢事件驅動等回覆 & 跨會話監控**：`POST /wait`、`wait_for_reply`、`tg-wait`（8 秒防抖＋輸入狀態偵測，0 輪詢 0 Token），支援 `notify` / `draft` / `auto` 三種回覆模式與跨會話常駐監控 `watch_chat`。
- **號主語氣／性格智慧學習**：`get_owner_style_profile` + `set_reply_persona`，支援「智慧學習 / 預設 / 自訂」與單會話語氣覆寫。
- **無限制多帳號 & 解除防複製限制**：移除 3 帳號上限，解除受保護群組／頻道的複製、另存與截圖限制。
- **智慧剪貼板與 Markdown 貼上**：多條混合訊息複製自動保留全文並把媒體替換為本機路徑；貼上 Markdown / HTML 自動轉成免費標準格式並智慧剝離誤套的外層引用框。
- **原生「版本與更新」接管（GitHub Releases 自動更新）**：整合於 **設定 → 進階 → 版本與更新**，走自有 GitHub Releases（絕不被官方版覆蓋），支援自動檢查開關、SHA-256 校驗及一鍵下載升級重啟。

👉 **立即下載 / Download**: [GitHub Releases](https://github.com/x-haose/tdesktop/releases/latest)（支援 macOS `arm64`、Windows `x64`、Linux `x64`）
📖 **詳細功能與簽名／發版說明**: [CUSTOM_FEATURES.md](CUSTOM_FEATURES.md)

---

# [Telegram Desktop][telegram_desktop] – Official Messenger

This is the complete source code and the build instructions for the official [Telegram][telegram] messenger desktop client, based on the [Telegram API][telegram_api] and the [MTProto][telegram_proto] secure protocol.

[![Version](https://badge.fury.io/gh/telegramdesktop%2Ftdesktop.svg)](https://github.com/telegramdesktop/tdesktop/releases)
[![Build Status](https://github.com/telegramdesktop/tdesktop/workflows/Windows./badge.svg)](https://github.com/telegramdesktop/tdesktop/actions)
[![Build Status](https://github.com/telegramdesktop/tdesktop/workflows/MacOS./badge.svg)](https://github.com/telegramdesktop/tdesktop/actions)
[![Build Status](https://github.com/telegramdesktop/tdesktop/workflows/Linux./badge.svg)](https://github.com/telegramdesktop/tdesktop/actions)
[![Built with Depot](https://img.shields.io/badge/Built%20with-Depot.dev-46A75A)](https://depot.dev)

[![Preview of Telegram Desktop][preview_image]][preview_image_url]

The source code is published under GPLv3 with OpenSSL exception, the license is available [here][license].

## Supported systems

The latest version is available for

* [Windows 7 and above (64 bit)](https://telegram.org/dl/desktop/win64) ([portable](https://telegram.org/dl/desktop/win64_portable))
* [Windows 7 and above (32 bit)](https://telegram.org/dl/desktop/win) ([portable](https://telegram.org/dl/desktop/win_portable))
* [macOS 10.13 and above](https://telegram.org/dl/desktop/mac)
* [Linux static build for 64 bit](https://telegram.org/dl/desktop/linux)
* [Snap](https://snapcraft.io/telegram-desktop)
* [Flatpak](https://flathub.org/apps/details/org.telegram.desktop)

## Old system versions

Version **4.9.9** was the last that supports older systems

* [macOS 10.12](https://github.com/telegramdesktop/tdesktop/releases/tag/v4.9.9)
* [Linux with glibc < 2.28 static build](https://github.com/telegramdesktop/tdesktop/releases/tag/v4.9.9)

Version **2.4.4** was the last that supports older systems

* [OS X 10.10 and 10.11](https://updates.tdesktop.com/tosx/tsetup-osx.2.4.4.dmg)
* [Linux static build for 32 bit](https://updates.tdesktop.com/tlinux32/tsetup32.2.4.4.tar.xz)

Version **1.8.15** was the last that supports older systems

* [Windows XP and Vista](https://updates.tdesktop.com/tsetup/tsetup.1.8.15.exe) ([portable](https://updates.tdesktop.com/tsetup/tportable.1.8.15.zip))
* [OS X 10.8 and 10.9](https://updates.tdesktop.com/tmac/tsetup.1.8.15.dmg)
* [OS X 10.6 and 10.7](https://updates.tdesktop.com/tmac32/tsetup32.1.8.15.dmg)

## Third-party

* Qt 6 ([LGPL](http://doc.qt.io/qt-6/lgpl.html)) slightly patched
* OpenSSL 3.2.1 ([Apache License 2.0](https://openssl-library.org/source/license/apache-license-2.0.txt))
* WebRTC ([New BSD License](https://github.com/desktop-app/tg_owt/blob/master/LICENSE))
* zlib ([zlib License](http://www.zlib.net/zlib_license.html))
* LZMA SDK 9.20 ([public domain](http://www.7-zip.org/sdk.html))
* liblzma ([public domain](http://tukaani.org/xz/))
* Google Breakpad ([License](https://chromium.googlesource.com/breakpad/breakpad/+/master/LICENSE))
* Google Crashpad ([Apache License 2.0](https://chromium.googlesource.com/crashpad/crashpad/+/master/LICENSE))
* GYP ([BSD License](https://github.com/bnoordhuis/gyp/blob/master/LICENSE))
* Ninja ([Apache License 2.0](https://github.com/ninja-build/ninja/blob/master/COPYING))
* OpenAL Soft ([LGPL](https://github.com/kcat/openal-soft/blob/master/COPYING))
* Opus codec ([BSD License](http://www.opus-codec.org/license/))
* FFmpeg ([LGPL](https://www.ffmpeg.org/legal.html))
* Guideline Support Library ([MIT License](https://github.com/Microsoft/GSL/blob/master/LICENSE))
* Range-v3 ([Boost License](https://github.com/ericniebler/range-v3/blob/master/LICENSE.txt))
* Open Sans font ([Apache License 2.0](http://www.apache.org/licenses/LICENSE-2.0.html))
* Vazirmatn font ([SIL Open Font License 1.1](https://github.com/rastikerdar/vazirmatn/blob/master/OFL.txt))
* Emoji alpha codes ([MIT License](https://github.com/joypixels/emoji-toolkit/blob/master/extras/alpha-codes/LICENSE.md))
* xxHash ([BSD License](https://github.com/Cyan4973/xxHash/blob/dev/LICENSE))
* QR Code generator ([MIT License](https://github.com/nayuki/QR-Code-generator#license))
* CMake ([New BSD License](https://github.com/Kitware/CMake/blob/master/Copyright.txt))
* Hunspell ([LGPL](https://github.com/hunspell/hunspell/blob/master/COPYING.LESSER))
* zxcvbn-c ([MIT License](https://github.com/tsyrogit/zxcvbn-c/blob/master/LICENSE.txt))
* twidget ([BSD 3-Clause License](https://github.com/TelegramMessenger/twidget/blob/main/LICENSE))
* litehtml ([BSD 3-Clause License](https://github.com/litehtml/litehtml/blob/master/LICENSE))
* Gumbo ([Apache License 2.0](https://github.com/google/gumbo-parser/blob/master/COPYING))
* Nova ([Mozilla Public License 2.0](https://github.com/trynova/nova/blob/main/LICENSE.md))
* FrequencyWords by Hermit Dave ([Creative Commons Attribution-ShareAlike 4.0](https://creativecommons.org/licenses/by-sa/4.0/))

## Build instructions

* [Windows][win]
* [macOS][mac]
* [GNU/Linux using Docker][linux]

[//]: # (LINKS)
[telegram]: https://telegram.org
[telegram_desktop]: https://desktop.telegram.org
[telegram_api]: https://core.telegram.org
[telegram_proto]: https://core.telegram.org/mtproto
[license]: LICENSE
[win]: docs/building-win.md
[mac]: docs/building-mac.md
[linux]: docs/building-linux.md
[preview_image]: https://github.com/telegramdesktop/tdesktop/blob/dev/docs/assets/preview.png "Preview of Telegram Desktop"
[preview_image_url]: https://raw.githubusercontent.com/telegramdesktop/tdesktop/dev/docs/assets/preview.png

## Thanks to

<a href="https://depot.dev">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://depot.dev/assets/brand/1693758816/depot-logo-horizontal-on-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="https://depot.dev/assets/brand/1693758816/depot-logo-horizontal-on-light.svg">
    <img alt="Depot" src="https://depot.dev/assets/brand/1693758816/depot-logo-horizontal-on-light.svg" width="150">
  </picture>
</a>

CI infrastructure sponsored by [Depot](https://depot.dev) — fast GitHub Actions runners.

