/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_server.h"

#include "ai_bridge/ai_bridge_serializer.h"
#include "ai_bridge/ai_bridge_settings.h"
#include "ai_bridge/ai_bridge_tools.h"
#include "ai_bridge/ai_bridge_updater.h"
#include "ai_bridge/ai_bridge_waiter.h"
#include "base/random.h"
#include "base/timer.h"
#include "core/application.h"
#include "data/data_changes.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtCore/QUrlQuery>
#include <QtCore/QUuid>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

namespace AiBridge {
namespace {

constexpr auto kMaxBodyBytes = 8 * 1024 * 1024;
constexpr auto kSseKeepAliveInterval = crl::time(25000);

struct HttpRequest {
	QString method;
	QString path;
	QString query;
	base::flat_map<QString, QString> headers;
	QByteArray body;
};

[[nodiscard]] bool IsAllowedOrigin(const QString &origin) {
	if (origin.isEmpty()) {
		return true;
	}
	const auto lower = origin.toLower();
	return lower.startsWith(u"http://127.0.0.1"_q)
		|| lower.startsWith(u"http://localhost"_q)
		|| lower.startsWith(u"https://127.0.0.1"_q)
		|| lower.startsWith(u"https://localhost"_q);
}

void WriteHttpResponse(
		QTcpSocket *socket,
		int statusCode,
		const QByteArray &statusText,
		const QByteArray &contentType,
		const QByteArray &body,
		const std::vector<std::pair<QByteArray, QByteArray>> &extraHeaders = {}) {
	if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
		return;
	}
	auto out = QByteArray();
	out.reserve(body.size() + 256);
	out.append("HTTP/1.1 ");
	out.append(QByteArray::number(statusCode));
	out.append(' ');
	out.append(statusText);
	out.append("\r\n");
	if (!contentType.isEmpty()) {
		out.append("Content-Type: ");
		out.append(contentType);
		out.append("\r\n");
	}
	out.append("Content-Length: ");
	out.append(QByteArray::number(body.size()));
	out.append("\r\n");
	out.append("Connection: close\r\n");
	out.append("Cache-Control: no-store\r\n");
	for (const auto &[k, v] : extraHeaders) {
		out.append(k);
		out.append(": ");
		out.append(v);
		out.append("\r\n");
	}
	out.append("\r\n");
	out.append(body);
	socket->write(out);
	socket->flush();
	socket->disconnectFromHost();
}

void WriteJsonResponse(
		QTcpSocket *socket,
		int statusCode,
		const QByteArray &statusText,
		const QJsonObject &obj,
		const std::vector<std::pair<QByteArray, QByteArray>> &extraHeaders = {}) {
	WriteHttpResponse(
		socket,
		statusCode,
		statusText,
		"application/json; charset=utf-8",
		QJsonDocument(obj).toJson(QJsonDocument::Compact),
		extraHeaders);
}

void WriteDiscoveryFile(const QString &path, const QByteArray &content) {
	auto file = QFile(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		return;
	}
	file.write(content);
	file.flush();
	file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
	file.close();
}

class BridgeServer final : public QObject {
public:
	BridgeServer();
	~BridgeServer();

	bool start();
	void stop();
	[[nodiscard]] bool running() const {
		return _server.isListening();
	}
	[[nodiscard]] int port() const {
		return _server.isListening() ? int(_server.serverPort()) : 0;
	}
	[[nodiscard]] rpl::producer<> statusChanges() const {
		return _statusChanges.events();
	}

private:
	struct ConnectionState {
		QByteArray buffer;
		bool headersParsed = false;
		int headerEnd = 0;
		int contentLength = 0;
		HttpRequest request;
	};

	void onNewConnection();
	void handleRequest(QPointer<QTcpSocket> socket, HttpRequest request);
	void handleMcpPost(
		QPointer<QTcpSocket> socket,
		const HttpRequest &request);
	void handleHealth(QPointer<QTcpSocket> socket);
	void handleWait(
		QPointer<QTcpSocket> socket,
		const HttpRequest &request);
	void handleSseStream(
		QPointer<QTcpSocket> socket,
		bool mcpMode,
		const QByteArray &sessionId = {});
	void handleDirectTool(
		QPointer<QTcpSocket> socket,
		const QString &toolName,
		const QByteArray &body);
	void subscribeDomainEvents();
	void broadcastEvent(const QByteArray &eventName, const QJsonObject &data);
	void writeDiscovery();
	void removeDiscovery();

	QTcpServer _server;
	QByteArray _sessionId;
	std::vector<QPointer<QTcpSocket>> _sseClients;
	base::Timer _sseKeepAlive;
	rpl::lifetime _eventsLifetime;
	rpl::event_stream<> _statusChanges;

};

BridgeServer::BridgeServer()
: _sessionId(QUuid::createUuid().toString(QUuid::WithoutBraces).toUtf8())
, _sseKeepAlive([=] {
	auto alive = std::vector<QPointer<QTcpSocket>>();
	for (const auto &client : _sseClients) {
		if (client && client->state() == QAbstractSocket::ConnectedState) {
			client->write(": ping\n\n");
			client->flush();
			alive.push_back(client);
		}
	}
	_sseClients = std::move(alive);
}) {
	QObject::connect(
		&_server,
		&QTcpServer::newConnection,
		this,
		[=] { onNewConnection(); });
}

BridgeServer::~BridgeServer() {
	stop();
}

bool BridgeServer::start() {
	if (_server.isListening()) {
		return true;
	}
	const auto basePort = ConfiguredPort();
	auto bound = false;
	for (auto offset = 0; offset < kPortScanLimit; ++offset) {
		const auto candidate = quint16(basePort + offset);
		if (_server.listen(QHostAddress::LocalHost, candidate)) {
			bound = true;
			break;
		}
	}
	if (!bound) {
		LOG(("AI Bridge Error: failed to bind on 127.0.0.1:%1..%2")
			.arg(basePort)
			.arg(basePort + kPortScanLimit - 1));
		_statusChanges.fire({});
		return false;
	}
	LOG(("AI Bridge Info: listening on http://127.0.0.1:%1/mcp").arg(port()));
	writeDiscovery();
	subscribeDomainEvents();
	_sseKeepAlive.callEach(kSseKeepAliveInterval);
	_statusChanges.fire({});
	return true;
}

void BridgeServer::stop() {
	_sseKeepAlive.cancel();
	_eventsLifetime.destroy();
	for (const auto &client : _sseClients) {
		if (client) {
			client->disconnectFromHost();
		}
	}
	_sseClients.clear();
	if (_server.isListening()) {
		_server.close();
	}
	removeDiscovery();
	_statusChanges.fire({});
}

void BridgeServer::writeDiscovery() {
	auto obj = QJsonObject();
	const auto p = port();
	obj.insert(u"port"_q, p);
	obj.insert(u"pid"_q, qint64(QCoreApplication::applicationPid()));
	obj.insert(u"base_url"_q, u"http://127.0.0.1:%1"_q.arg(p));
	obj.insert(u"url"_q, u"http://127.0.0.1:%1/mcp"_q.arg(p));
	obj.insert(u"workdir"_q, cWorkingDir());
	const auto payload = QJsonDocument(obj).toJson(QJsonDocument::Indented);
	WriteDiscoveryFile(RuntimeDiscoveryPath(), payload);
	WriteDiscoveryFile(GlobalDiscoveryPath(), payload);
}

void BridgeServer::removeDiscovery() {
	QFile::remove(RuntimeDiscoveryPath());
}

void BridgeServer::subscribeDomainEvents() {
	_eventsLifetime.destroy();
	auto &domain = Core::App().domain();
	const auto watchAccount = [=](not_null<Main::Account*> account) {
		account->sessionValue(
		) | rpl::on_next([=](Main::Session *session) {
			if (!session) {
				return;
			}
			session->changes().historyUpdates(
				Data::HistoryUpdate::Flag::MessageSent
					| Data::HistoryUpdate::Flag::UnreadView
			) | rpl::on_next([=](const Data::HistoryUpdate &update) {
				if (_sseClients.empty()
					|| Core::App().passcodeLocked()
					|| IsPeerExcluded(update.history->peer)) {
					return;
				}
				broadcastEvent(
					"history_update",
					SerializeChatSummary(update.history));
			}, _eventsLifetime);
		}, _eventsLifetime);
	};

	const auto rebind = [=] {
		if (!Core::App().domain().started()) {
			return;
		}
		for (const auto &[idx, account] : Core::App().domain().accounts()) {
			watchAccount(account.get());
		}
	};
	rebind();
	domain.accountsChanges() | rpl::on_next([=] {
		subscribeDomainEvents();
	}, _eventsLifetime);
	domain.activeChanges() | rpl::on_next([=](not_null<Main::Account*> acc) {
		if (_sseClients.empty() || Core::App().passcodeLocked()) {
			return;
		}
		broadcastEvent("active_account", SerializeAccount(0, acc, true));
	}, _eventsLifetime);
}

void BridgeServer::broadcastEvent(
		const QByteArray &eventName,
		const QJsonObject &data) {
	if (_sseClients.empty()) {
		return;
	}
	auto frame = QByteArray();
	frame.append("event: ");
	frame.append(eventName);
	frame.append("\ndata: ");
	frame.append(QJsonDocument(data).toJson(QJsonDocument::Compact));
	frame.append("\n\n");
	auto alive = std::vector<QPointer<QTcpSocket>>();
	for (const auto &client : _sseClients) {
		if (client && client->state() == QAbstractSocket::ConnectedState) {
			client->write(frame);
			client->flush();
			alive.push_back(client);
		}
	}
	_sseClients = std::move(alive);
}

void BridgeServer::onNewConnection() {
	while (const auto rawSocket = _server.nextPendingConnection()) {
		const auto socket = QPointer<QTcpSocket>(rawSocket);
		const auto state = std::make_shared<ConnectionState>();

		QObject::connect(
			rawSocket,
			&QTcpSocket::disconnected,
			rawSocket,
			&QObject::deleteLater);

		QObject::connect(
			rawSocket,
			&QTcpSocket::readyRead,
			this,
			[=, state = state] {
				if (!socket) {
					return;
				}
				state->buffer.append(socket->readAll());
				if (state->buffer.size() > kMaxBodyBytes + 65536) {
					WriteHttpResponse(
						socket,
						413,
						"Payload Too Large",
						"text/plain",
						"payload too large");
					return;
				}
				if (!state->headersParsed) {
					const auto idx = state->buffer.indexOf("\r\n\r\n");
					if (idx < 0) {
						return;
					}
					state->headerEnd = idx + 4;
					const auto headerBlock = state->buffer.left(idx);
					const auto lines = headerBlock.split('\n');
					if (lines.isEmpty()) {
						WriteHttpResponse(
							socket,
							400,
							"Bad Request",
							"text/plain",
							"malformed request");
						return;
					}
					const auto first = QString::fromUtf8(lines.front()).trimmed();
					const auto parts = first.split(' ', Qt::SkipEmptyParts);
					if (parts.size() < 2) {
						WriteHttpResponse(
							socket,
							400,
							"Bad Request",
							"text/plain",
							"malformed request line");
						return;
					}
					state->request.method = parts[0].toUpper();
					const auto rawTarget = parts[1];
					const auto qIdx = rawTarget.indexOf('?');
					if (qIdx >= 0) {
						state->request.path = rawTarget.left(qIdx);
						state->request.query = rawTarget.mid(qIdx + 1);
					} else {
						state->request.path = rawTarget;
					}
					for (auto i = 1; i < lines.size(); ++i) {
						const auto line = QString::fromUtf8(lines[i]).trimmed();
						const auto colon = line.indexOf(':');
						if (colon > 0) {
							const auto key = line.left(colon).trimmed().toLower();
							const auto val = line.mid(colon + 1).trimmed();
							state->request.headers[key] = val;
						}
					}
					if (const auto it = state->request.headers.find(u"content-length"_q)
						; it != end(state->request.headers)) {
						state->contentLength = std::max(0, it->second.toInt());
					}
					if (state->contentLength > kMaxBodyBytes) {
						WriteHttpResponse(
							socket,
							413,
							"Payload Too Large",
							"text/plain",
							"payload too large");
						return;
					}
					state->headersParsed = true;
				}
				if (state->buffer.size() < state->headerEnd + state->contentLength) {
					return;
				}
				state->request.body = state->buffer.mid(
					state->headerEnd,
					state->contentLength);
				// Disconnect readyRead so we process one request cleanly.
				QObject::disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
				handleRequest(socket, std::move(state->request));
			});
	}
}

void BridgeServer::handleRequest(
		QPointer<QTcpSocket> socket,
		HttpRequest request) {
	if (!socket) {
		return;
	}
	const auto originIt = request.headers.find(u"origin"_q);
	const auto origin = (originIt != end(request.headers))
		? originIt->second
		: QString();
	if (!IsAllowedOrigin(origin)) {
		WriteJsonResponse(
			socket,
			403,
			"Forbidden",
			{ { u"error"_q, u"forbidden origin"_q } });
		return;
	}

	if (request.method == u"OPTIONS"_q) {
		auto headers = std::vector<std::pair<QByteArray, QByteArray>>{
			{ "Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS" },
			{ "Access-Control-Allow-Headers", "Content-Type, Accept, Mcp-Session-Id, Authorization" },
		};
		if (!origin.isEmpty()) {
			headers.emplace_back("Access-Control-Allow-Origin", origin.toUtf8());
		}
		WriteHttpResponse(socket, 204, "No Content", "", "", headers);
		return;
	}

	if (request.method == u"GET"_q && request.path == u"/health"_q) {
		handleHealth(socket);
		return;
	}
	if ((request.method == u"GET"_q || request.method == u"POST"_q)
		&& request.path == u"/wait"_q) {
		handleWait(socket, request);
		return;
	}
	if (request.method == u"GET"_q && request.path == u"/events"_q) {
		handleSseStream(socket, false);
		return;
	}
	if (request.path == u"/mcp"_q) {
		if (request.method == u"POST"_q) {
			handleMcpPost(socket, request);
			return;
		} else if (request.method == u"GET"_q) {
			const auto acceptIt = request.headers.find(u"accept"_q);
			const auto wantsSse = (acceptIt != end(request.headers))
				&& acceptIt->second.contains(u"text/event-stream"_q, Qt::CaseInsensitive);
			if (wantsSse) {
				const auto sidIt = request.headers.find(u"mcp-session-id"_q);
				const auto sid = (sidIt != end(request.headers))
					? sidIt->second.trimmed().toUtf8()
					: QByteArray();
				handleSseStream(socket, true, sid);
			} else {
				handleHealth(socket);
			}
			return;
		} else if (request.method == u"DELETE"_q) {
			WriteJsonResponse(socket, 200, "OK", { { u"ok"_q, true } });
			return;
		}
	}
	if (request.method == u"POST"_q
		&& request.path.startsWith(u"/tool/"_q)) {
		handleDirectTool(socket, request.path.mid(6), request.body);
		return;
	}

	WriteJsonResponse(
		socket,
		404,
		"Not Found",
		{ { u"error"_q, u"not found"_q } });
}

void BridgeServer::handleHealth(QPointer<QTcpSocket> socket) {
	const auto &domain = Core::App().domain();
	const auto accountsCount = domain.started()
		? int(domain.accounts().size())
		: 0;
	auto obj = QJsonObject();
	obj.insert(u"ok"_q, true);
	obj.insert(u"service"_q, u"telegram-desktop-ai-bridge"_q);
	obj.insert(u"protocol"_q, u"mcp-streamable-http"_q);
	obj.insert(u"port"_q, port());
	obj.insert(u"url"_q, ActiveMcpUrl());
	obj.insert(u"accounts"_q, accountsCount);
	obj.insert(u"locked"_q, Core::App().passcodeLocked());
	obj.insert(u"active_waits"_q, ActiveWaitCount());
	obj.insert(u"active_watches"_q, ActiveWatchCount());
	const auto upd = LatestUpdateInfo();
	obj.insert(u"version"_q, upd.currentTag);
	if (upd.checked) {
		obj.insert(u"latest_version"_q, upd.latestTag);
		obj.insert(u"update_available"_q, upd.updateAvailable);
	}
	WriteJsonResponse(socket, 200, "OK", obj);
}

void BridgeServer::handleWait(
		QPointer<QTcpSocket> socket,
		const HttpRequest &request) {
	if (Core::App().passcodeLocked()) {
		WriteJsonResponse(
			socket,
			423,
			"Locked",
			{ { u"ok"_q, false }, { u"error"_q, u"passcode locked"_q } });
		return;
	}
	auto args = QJsonObject();
	if (request.method == u"POST"_q && !request.body.trimmed().isEmpty()) {
		const auto doc = QJsonDocument::fromJson(request.body);
		if (!doc.isObject()) {
			WriteJsonResponse(
				socket,
				400,
				"Bad Request",
				{ { u"ok"_q, false }, { u"error"_q, u"invalid JSON body"_q } });
			return;
		}
		args = doc.object();
	}
	if (!request.query.isEmpty()) {
		const auto q = QUrlQuery(request.query);
		const auto setStr = [&](const QString &key) {
			if (q.hasQueryItem(key) && !args.contains(key)) {
				args.insert(key, q.queryItemValue(key));
			}
		};
		const auto setInt = [&](const QString &key) {
			if (q.hasQueryItem(key) && !args.contains(key)) {
				args.insert(key, q.queryItemValue(key).toLongLong());
			}
		};
		const auto setBool = [&](const QString &key) {
			if (q.hasQueryItem(key) && !args.contains(key)) {
				const auto v = q.queryItemValue(key).toLower();
				args.insert(key, v == u"1"_q || v == u"true"_q || v == u"yes"_q);
			}
		};
		setStr(u"chat"_q);
		setStr(u"from_user"_q);
		setStr(u"keyword"_q);
		setStr(u"regex"_q);
		setStr(u"account"_q);
		setInt(u"after_msg_id"_q);
		setInt(u"since_ts"_q);
		setInt(u"settle_sec"_q);
		setInt(u"max_settle_sec"_q);
		setInt(u"timeout_sec"_q);
		setBool(u"mentions_only"_q);
		setBool(u"include_outgoing"_q);
	}
	const auto waitIdHolder = std::make_shared<uint64>(0);
	if (socket) {
		QObject::connect(
			socket.data(),
			&QTcpSocket::disconnected,
			this,
			[waitIdHolder] {
				if (*waitIdHolder) {
					const auto id = *waitIdHolder;
					*waitIdHolder = 0;
					CancelWait(id);
				}
			});
	}
	const auto waitId = StartWait(args, [socket, waitIdHolder](QJsonObject res) {
		*waitIdHolder = 0;
		if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
			return;
		}
		const auto status = res.value(u"ok"_q).toBool(true) ? 200 : 400;
		WriteJsonResponse(
			socket,
			status,
			status == 200 ? "OK" : "Bad Request",
			res);
	});
	*waitIdHolder = waitId;
}

void BridgeServer::handleSseStream(
		QPointer<QTcpSocket> socket,
		bool mcpMode,
		const QByteArray &sessionId) {
	if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
		return;
	}
	auto header = QByteArray(
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: text/event-stream; charset=utf-8\r\n"
		"Cache-Control: no-cache\r\n"
		"Connection: keep-alive\r\n");
	if (mcpMode && !sessionId.isEmpty()) {
		header.append("Mcp-Session-Id: ");
		header.append(sessionId);
		header.append("\r\n");
	}
	header.append("\r\n: connected\n\n");
	socket->write(header);
	socket->flush();
	_sseClients.push_back(socket);
}

void BridgeServer::handleDirectTool(
		QPointer<QTcpSocket> socket,
		const QString &toolName,
		const QByteArray &body) {
	if (Core::App().passcodeLocked()) {
		WriteJsonResponse(
			socket,
			423,
			"Locked",
			{ { u"ok"_q, false }, { u"error"_q, u"passcode locked"_q } });
		return;
	}
	auto args = QJsonObject();
	if (!body.trimmed().isEmpty()) {
		const auto doc = QJsonDocument::fromJson(body);
		if (!doc.isObject()) {
			WriteJsonResponse(
				socket,
				400,
				"Bad Request",
				{ { u"ok"_q, false }, { u"error"_q, u"invalid JSON body"_q } });
			return;
		}
		args = doc.object();
	}
	ExecuteToolAsync(toolName, args, [=](ToolResult res) {
		if (!socket) {
			return;
		}
		if (!res.ok) {
			WriteJsonResponse(
				socket,
				400,
				"Bad Request",
				{ { u"ok"_q, false }, { u"error"_q, res.error } });
			return;
		}
		auto out = QJsonObject();
		out.insert(u"ok"_q, true);
		out.insert(u"text"_q, res.text);
		if (!res.data.isEmpty()) {
			out.insert(u"data"_q, res.data);
		}
		WriteJsonResponse(socket, 200, "OK", out);
	});
}

void BridgeServer::handleMcpPost(
		QPointer<QTcpSocket> socket,
		const HttpRequest &request) {
	const auto doc = QJsonDocument::fromJson(request.body);
	if (!doc.isObject()) {
		WriteJsonResponse(socket, 400, "Bad Request", {
			{ u"jsonrpc"_q, u"2.0"_q },
			{ u"id"_q, QJsonValue::Null },
			{ u"error"_q, QJsonObject{
				{ u"code"_q, -32700 },
				{ u"message"_q, u"Parse error"_q },
			} },
		});
		return;
	}
	const auto obj = doc.object();
	const auto hasId = obj.contains(u"id"_q) && !obj.value(u"id"_q).isNull();
	const auto id = obj.value(u"id"_q);
	const auto method = obj.value(u"method"_q).toString();
	const auto params = obj.value(u"params"_q).toObject();
	// Operate in stateless Streamable HTTP mode so Telegram Desktop restarts
	// never invalidate active MCP clients with mismatching session IDs.
	// If an existing client already holds an older Mcp-Session-Id, echo it
	// back seamlessly so it never hits a session mismatch error.
	auto extraHeaders = std::vector<std::pair<QByteArray, QByteArray>>();
	const auto sidIt = request.headers.find(u"mcp-session-id"_q);
	if (sidIt != end(request.headers)) {
		const auto incomingSid = sidIt->second.trimmed().toUtf8();
		if (!incomingSid.isEmpty()) {
			extraHeaders.emplace_back("Mcp-Session-Id", incomingSid);
		}
	}

	const auto replyResult = [=](const QJsonObject &result) {
		auto resp = QJsonObject();
		resp.insert(u"jsonrpc"_q, u"2.0"_q);
		resp.insert(u"id"_q, id);
		resp.insert(u"result"_q, result);
		WriteJsonResponse(socket, 200, "OK", resp, extraHeaders);
	};
	const auto replyError = [=](int code, const QString &message) {
		auto resp = QJsonObject();
		resp.insert(u"jsonrpc"_q, u"2.0"_q);
		resp.insert(u"id"_q, id);
		resp.insert(u"error"_q, QJsonObject{
			{ u"code"_q, code },
			{ u"message"_q, message },
		});
		WriteJsonResponse(socket, 200, "OK", resp, extraHeaders);
	};

	// Notifications (no id) get 202 Accepted per MCP Streamable HTTP spec.
	if (!hasId || method.startsWith(u"notifications/"_q)) {
		WriteHttpResponse(socket, 202, "Accepted", "", "", extraHeaders);
		return;
	}

	if (method == u"initialize"_q) {
		const auto clientVersion = params.value(u"protocolVersion"_q).toString();
		const auto protocolVersion = clientVersion.isEmpty()
			? u"2025-03-26"_q
			: clientVersion;
		auto caps = QJsonObject();
		caps.insert(u"tools"_q, QJsonObject{ { u"listChanged"_q, false } });
		auto serverInfo = QJsonObject();
		serverInfo.insert(u"name"_q, u"telegram-desktop"_q);
		serverInfo.insert(u"version"_q, u"1.0.0"_q);
		replyResult({
			{ u"protocolVersion"_q, protocolVersion },
			{ u"capabilities"_q, caps },
			{ u"serverInfo"_q, serverInfo },
		});
		return;
	}

	if (method == u"ping"_q) {
		replyResult(QJsonObject());
		return;
	}

	if (method == u"tools/list"_q) {
		replyResult({ { u"tools"_q, ToolsListJson() } });
		return;
	}

	if (method == u"tools/call"_q) {
		const auto toolName = params.value(u"name"_q).toString();
		const auto toolArgs = params.value(u"arguments"_q).toObject();
		if (toolName.isEmpty()) {
			replyError(-32602, u"Missing tool name"_q);
			return;
		}
		ExecuteToolAsync(toolName, toolArgs, [=](ToolResult res) {
			if (!socket) {
				return;
			}
			auto content = QJsonArray();
			if (!res.ok) {
				content.append(QJsonObject{
					{ u"type"_q, u"text"_q },
					{ u"text"_q, u"Error: %1"_q.arg(res.error) },
				});
				replyResult({
					{ u"content"_q, content },
					{ u"isError"_q, true },
				});
				return;
			}
			content.append(QJsonObject{
				{ u"type"_q, u"text"_q },
				{ u"text"_q, res.text },
			});
			if (!res.inlineImageBase64.isEmpty()
				&& !res.inlineImageMime.isEmpty()) {
				content.append(QJsonObject{
					{ u"type"_q, u"image"_q },
					{ u"data"_q, QString::fromLatin1(res.inlineImageBase64) },
					{ u"mimeType"_q, res.inlineImageMime },
				});
			}
			replyResult({
				{ u"content"_q, content },
				{ u"isError"_q, false },
			});
		});
		return;
	}

	replyError(-32601, u"Method not found: %1"_q.arg(method));
}

std::unique_ptr<BridgeServer> &GlobalServer() {
	static auto instance = std::unique_ptr<BridgeServer>();
	return instance;
}

rpl::event_stream<> &GlobalStatusChanges() {
	static auto stream = rpl::event_stream<>();
	return stream;
}

} // namespace

void Start() {
	if (!Enabled()) {
		Stop();
		return;
	}
	auto &server = GlobalServer();
	if (!server) {
		server = std::make_unique<BridgeServer>();
	}
	server->start();
	GlobalStatusChanges().fire({});
}

void Stop() {
	if (auto &server = GlobalServer()) {
		server->stop();
		server.reset();
	}
	GlobalStatusChanges().fire({});
}

void Reload() {
	Stop();
	if (Enabled()) {
		Start();
	}
}

bool IsRunning() {
	const auto &server = GlobalServer();
	return server && server->running();
}

int ActivePort() {
	const auto &server = GlobalServer();
	return (server && server->running()) ? server->port() : 0;
}

QString ActiveBaseUrl() {
	const auto p = ActivePort();
	return p ? u"http://127.0.0.1:%1"_q.arg(p) : QString();
}

QString ActiveMcpUrl() {
	const auto p = ActivePort();
	return p ? u"http://127.0.0.1:%1/mcp"_q.arg(p) : QString();
}

rpl::producer<> StatusChanges() {
	return GlobalStatusChanges().events();
}

} // namespace AiBridge
