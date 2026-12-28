/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_stdio.h"

#include "ai_bridge/ai_bridge_settings.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QUrl>

#include <cstring>
#include <iostream>
#include <string>

#ifdef Q_OS_WIN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else // Q_OS_WIN
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif // Q_OS_WIN

namespace AiBridge {
namespace {

struct TargetEndpoint {
	std::string host = "127.0.0.1";
	int port = kDefaultPort;
	std::string path = "/mcp";
};

[[nodiscard]] TargetEndpoint DiscoverEndpoint(const QString &overrideUrl) {
	auto ep = TargetEndpoint();
	auto urlStr = overrideUrl;
	if (urlStr.isEmpty()) {
		urlStr = qEnvironmentVariable("TG_AI_BRIDGE_URL");
	}
	if (urlStr.isEmpty()) {
		const auto runtimePath = QDir::homePath()
			+ u"/.config/tg-ai-bridge/runtime.json"_q;
		auto f = QFile(runtimePath);
		if (f.open(QIODevice::ReadOnly)) {
			const auto doc = QJsonDocument::fromJson(f.readAll());
			if (doc.isObject()) {
				urlStr = doc.object().value(u"url"_q).toString();
			}
		}
	}
	if (!urlStr.isEmpty()) {
		const auto parsed = QUrl(urlStr);
		if (parsed.isValid()) {
			if (!parsed.host().isEmpty()) {
				ep.host = parsed.host().toStdString();
			}
			if (parsed.port() > 0) {
				ep.port = parsed.port();
			}
			if (!parsed.path().isEmpty()) {
				ep.path = parsed.path().toStdString();
			}
		}
	}
	return ep;
}

struct HttpResult {
	bool connected = false;
	int status = 0;
	std::string body;
};

[[nodiscard]] HttpResult PostJson(
		const TargetEndpoint &ep,
		const std::string &payload) {
	auto res = HttpResult();
#ifdef Q_OS_WIN
	const auto fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (fd == INVALID_SOCKET) {
		return res;
	}
	const DWORD timeoutMs = 30000;
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
	::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
	const auto closeSocket = [&](SOCKET s) { ::closesocket(s); };
#else // Q_OS_WIN
	const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return res;
	}
	struct timeval tv;
	tv.tv_sec = 30;
	tv.tv_usec = 0;
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	const auto closeSocket = [&](int s) { ::close(s); };
#endif // Q_OS_WIN

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(uint16_t(ep.port));
	::inet_pton(AF_INET, ep.host.c_str(), &addr.sin_addr);

	if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
		closeSocket(fd);
		return res;
	}
	res.connected = true;

	std::string req;
	req.reserve(payload.size() + 256);
	req += "POST " + ep.path + " HTTP/1.1\r\n";
	req += "Host: " + ep.host + ":" + std::to_string(ep.port) + "\r\n";
	req += "Content-Type: application/json\r\n";
	req += "Accept: application/json\r\n";
	req += "Content-Length: " + std::to_string(payload.size()) + "\r\n";
	req += "Connection: close\r\n\r\n";
	req += payload;

	size_t sent = 0;
	while (sent < req.size()) {
		const auto n = ::send(
			fd,
			req.data() + sent,
			int(req.size() - sent),
			0);
		if (n <= 0) {
			closeSocket(fd);
			res.connected = false;
			return res;
		}
		sent += size_t(n);
	}

	std::string raw;
	char buf[8192];
	while (true) {
		const auto n = ::recv(fd, buf, int(sizeof(buf)), 0);
		if (n <= 0) {
			break;
		}
		raw.append(buf, size_t(n));
	}
	closeSocket(fd);

	const auto sep = raw.find("\r\n\r\n");
	if (sep == std::string::npos) {
		return res;
	}
	const auto firstLineEnd = raw.find("\r\n");
	if (firstLineEnd != std::string::npos) {
		const auto sp1 = raw.find(' ');
		if (sp1 != std::string::npos && sp1 < firstLineEnd) {
			res.status = std::atoi(raw.c_str() + sp1 + 1);
		}
	}
	res.body = raw.substr(sep + 4);
	return res;
}

} // namespace

std::optional<int> MaybeRunMcpStdio(int argc, char *argv[]) {
	auto isStdio = false;
	auto overrideUrl = QString();
	for (auto i = 1; i < argc; ++i) {
		if (std::strcmp(argv[i], "--mcp-stdio") == 0) {
			isStdio = true;
		} else if (std::strcmp(argv[i], "--url") == 0 && i + 1 < argc) {
			overrideUrl = QString::fromLocal8Bit(argv[++i]);
		}
	}
	if (!isStdio) {
		return std::nullopt;
	}

#ifdef Q_OS_WIN
	WSADATA wsaData{};
	if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
		return 1;
	}
#endif // Q_OS_WIN

	std::string line;
	while (std::getline(std::cin, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		if (line.empty()) {
			continue;
		}
		// Re-discover endpoint on each message so Telegram restarts work seamlessly.
		const auto ep = DiscoverEndpoint(overrideUrl);
		const auto res = PostJson(ep, line);
		if (!res.connected) {
			const auto doc = QJsonDocument::fromJson(
				QByteArray::fromStdString(line));
			if (doc.isObject() && doc.object().contains(u"id"_q)) {
				auto errObj = QJsonObject();
				errObj.insert(u"jsonrpc"_q, u"2.0"_q);
				errObj.insert(u"id"_q, doc.object().value(u"id"_q));
				errObj.insert(u"error"_q, QJsonObject{
					{ u"code"_q, -32000 },
					{ u"message"_q, u"Telegram Desktop is not running or AI Bridge is disabled (expected %1:%2)"_q
						.arg(QString::fromStdString(ep.host))
						.arg(ep.port) },
				});
				const auto out = QJsonDocument(errObj)
					.toJson(QJsonDocument::Compact);
				std::cout << out.toStdString() << '\n' << std::flush;
			}
			continue;
		}
		if (res.status == 202 || res.body.empty()) {
			continue;
		}
		std::cout << res.body << '\n' << std::flush;
	}
#ifdef Q_OS_WIN
	::WSACleanup();
#endif // Q_OS_WIN
	return 0;
}

} // namespace AiBridge
