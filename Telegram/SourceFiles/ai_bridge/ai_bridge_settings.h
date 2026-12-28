/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QJsonObject>
#include <QtCore/QString>

class PeerData;

namespace AiBridge {

inline constexpr auto kDefaultPort = 27182;
inline constexpr auto kPortScanLimit = 20;

[[nodiscard]] bool Enabled();
void SetEnabled(bool enabled);

[[nodiscard]] int ConfiguredPort();
void SetConfiguredPort(int port);

[[nodiscard]] bool ProtectOtpPeer();
void SetProtectOtpPeer(bool protect);

[[nodiscard]] bool AllowSendSavedMessages();
void SetAllowSendSavedMessages(bool allow);

[[nodiscard]] bool AllowSendAnyPeer();
void SetAllowSendAnyPeer(bool allow);

[[nodiscard]] bool AllowDeleteDeletedAccounts();
void SetAllowDeleteDeletedAccounts(bool allow);

[[nodiscard]] bool AllowDeleteAnyChat();
void SetAllowDeleteAnyChat(bool allow);

[[nodiscard]] QString SendWhitelistRaw();
void SetSendWhitelistRaw(const QString &value);

[[nodiscard]] QString ExcludedPeersRaw();
void SetExcludedPeersRaw(const QString &value);

[[nodiscard]] bool AutoMarkdownPasteEnabled();
void SetAutoMarkdownPasteEnabled(bool enabled);

[[nodiscard]] bool LocalSearchIndexEnabled();
void SetLocalSearchIndexEnabled(bool enabled);

[[nodiscard]] bool IsPeerExcluded(not_null<PeerData*> peer);
[[nodiscard]] bool CanSendToPeer(not_null<PeerData*> peer);
[[nodiscard]] bool CanDeletePeer(not_null<PeerData*> peer);

void AuditLog(const QString &action, const QJsonObject &meta = {});

[[nodiscard]] QString RuntimeDiscoveryPath();
[[nodiscard]] QString GlobalDiscoveryPath();
[[nodiscard]] QString BuildMcpConfigJson(const QString &url);
[[nodiscard]] QString BuildStdioConfigJson();

} // namespace AiBridge
