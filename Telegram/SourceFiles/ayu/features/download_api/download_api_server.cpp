// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2025
#include "download_api_server.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMimeDatabase>
#include <QtCore/QUuid>
#include <QtCore/QFileInfo>
#include <QtCore/QDir>

#include "core/application.h"
#include "data/data_document.h"
#include "data/data_session.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "data/data_media_types.h"
#include "data/data_file_origin.h"
#include "data/data_peer_id.h"
#include "storage/file_download.h"

#include "ayu/ayu_settings.h"

#include "rpl/filter.h"
#include "rpl/lifetime.h"

namespace AyuFeatures {

DownloadApiServer *DownloadApiServer::_instance = nullptr;

DownloadApiServer::DownloadApiServer(QObject *parent)
: QObject(parent) {
}

void DownloadApiServer::init() {
	if (_instance) {
		return;
	}
	_instance = new DownloadApiServer(QCoreApplication::instance());
}

DownloadApiServer *DownloadApiServer::instance() {
	return _instance;
}

QString DownloadApiServer::generateApiKey() {
	return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool DownloadApiServer::start(int port) {
	if (_server && _server->isListening()) {
		stop();
	}

	_server = new QTcpServer(this);
	connect(_server, &QTcpServer::newConnection,
		this, &DownloadApiServer::onNewConnection);

	if (!_server->listen(QHostAddress::LocalHost, port)) {
		log(QString("Failed to start Download API server on port %1: %2")
			.arg(port)
			.arg(_server->errorString()));
		delete _server;
		_server = nullptr;
		return false;
	}

	log(QString("Download API server started on port %1").arg(port));
	return true;
}

void DownloadApiServer::stop() {
	_lifetime.destroy();
	if (_server) {
		_server->close();
		delete _server;
		_server = nullptr;
		log("Download API server stopped");
	}
	if (_logFile) {
		_logFile->close();
		delete _logFile;
		_logFile = nullptr;
	}
}

bool DownloadApiServer::isRunning() const {
	return _server && _server->isListening();
}

int DownloadApiServer::serverPort() const {
	return _server ? _server->serverPort() : 0;
}

void DownloadApiServer::setApiKey(const QString &key) {
	_apiKey = key;
}

QString DownloadApiServer::apiKey() const {
	return _apiKey;
}

void DownloadApiServer::setLogging(bool enabled, const QString &logPath) {
	_logging = enabled;
	_logPath = logPath;

	if (_logFile) {
		_logFile->close();
		delete _logFile;
		_logFile = nullptr;
	}

	if (_logging && !_logPath.isEmpty()) {
		QDir().mkpath(QFileInfo(_logPath).absolutePath());
		_logFile = new QFile(_logPath, this);
		if (!_logFile->open(QIODevice::Append | QIODevice::Text)) {
			delete _logFile;
			_logFile = nullptr;
		}
	}
}

void DownloadApiServer::log(const QString &message) {
	const auto timestamp = QDateTime::currentDateTime().toString(Qt::ISODate);
	const auto line = QString("[%1] DownloadAPI: %2").arg(timestamp, message);
	LOG((line.toStdString().c_str()));

	if (_logging && _logFile && _logFile->isOpen()) {
		_logFile->write((line + "\n").toUtf8());
		_logFile->flush();
	}
}

void DownloadApiServer::onNewConnection() {
	while (auto *socket = _server->nextPendingConnection()) {
		connect(socket, &QTcpSocket::readyRead,
			this, &DownloadApiServer::onReadyRead);
		connect(socket, &QTcpSocket::disconnected,
			this, &DownloadApiServer::onClientDisconnected);
	}
}

void DownloadApiServer::onReadyRead() {
	auto *socket = qobject_cast<QTcpSocket*>(sender());
	if (!socket) return;

	_pendingData[socket].append(socket->readAll());

	const auto &data = _pendingData[socket];

	// Check if we have the full headers (ends with \r\n\r\n)
	const int headerEnd = data.indexOf("\r\n\r\n");
	if (headerEnd < 0) {
		return; // Wait for more data
	}

	// Check Content-Length for body
	const auto headers = data.left(headerEnd);
	int contentLength = 0;
	const auto clPos = headers.toLower().indexOf("content-length:");
	if (clPos >= 0) {
		const auto clEnd = headers.indexOf("\r\n", clPos);
		const auto clVal = headers.mid(clPos + 15,
			(clEnd >= 0 ? clEnd : headers.size()) - (clPos + 15));
		contentLength = clVal.trimmed().toInt();
	}

	const int totalExpected = headerEnd + 4 + contentLength;
	if (data.size() < totalExpected) {
		return; // Wait for body
	}

	const auto requestData = _pendingData.take(socket);
	handleRequest(socket, requestData);
}

void DownloadApiServer::onClientDisconnected() {
	auto *socket = qobject_cast<QTcpSocket*>(sender());
	if (socket) {
		_pendingData.remove(socket);
		socket->deleteLater();
	}
}

bool DownloadApiServer::validateApiKey(const QByteArray &requestData) const {
	if (_apiKey.isEmpty()) {
		return true;
	}

	// Check X-API-Key header
	const auto headerPrefix = QByteArray("x-api-key:");
	const auto lower = requestData.toLower();
	const auto pos = lower.indexOf(headerPrefix);
	if (pos >= 0) {
		const auto lineEnd = requestData.indexOf("\r\n", pos);
		const auto value = requestData.mid(
			pos + headerPrefix.size(),
			(lineEnd >= 0 ? lineEnd : requestData.size()) - (pos + headerPrefix.size())
		).trimmed();
		if (QString::fromUtf8(value) == _apiKey) {
			return true;
		}
	}

	// Check api_key query parameter
	const auto firstLine = requestData.left(requestData.indexOf("\r\n"));
	const auto queryStart = firstLine.indexOf('?');
	if (queryStart >= 0) {
		const auto pathEnd = firstLine.indexOf(' ', queryStart);
		const auto query = firstLine.mid(queryStart + 1,
			(pathEnd >= 0 ? pathEnd : firstLine.size()) - (queryStart + 1));
		const auto params = query.split('&');
		for (const auto &param : params) {
			const auto eq = param.indexOf('=');
			if (eq >= 0) {
				const auto key = param.left(eq);
				const auto val = param.mid(eq + 1);
				if (key == "api_key" && QString::fromUtf8(val) == _apiKey) {
					return true;
				}
			}
		}
	}

	return false;
}

void DownloadApiServer::handleRequest(QTcpSocket *socket, const QByteArray &data) {
	const auto firstLine = data.left(data.indexOf("\r\n"));
	const auto parts = firstLine.split(' ');
	if (parts.size() < 2) {
		sendJsonResponse(socket, 400,
			R"({"error":"Bad request"})");
		return;
	}

	const auto method = parts[0];
	auto rawPath = parts[1];
	// Strip query string for path matching
	const auto qIdx = rawPath.indexOf('?');
	const auto path = (qIdx >= 0) ? rawPath.left(qIdx) : rawPath;

	log(QString("Request: %1 %2").arg(
		QString::fromUtf8(method),
		QString::fromUtf8(path)));

	// CORS headers handled in sendResponse

	if (!validateApiKey(data)) {
		sendJsonResponse(socket, 401,
			R"({"error":"Unauthorized: invalid or missing API key"})");
		return;
	}

	// Route matching
	if (method == "GET" && path == "/api/status") {
		handleStatus(socket);
	} else if (method == "POST" && path == "/api/download") {
		const auto headerEnd = data.indexOf("\r\n\r\n");
		const auto body = (headerEnd >= 0) ? data.mid(headerEnd + 4) : QByteArray();
		handleDownload(socket, body);
	} else if (method == "GET" && path.startsWith("/api/download/")) {
		const auto taskId = QString::fromUtf8(path.mid(14)); // after "/api/download/"
		handleDownloadStatus(socket, taskId);
	} else if (method == "GET" && path.startsWith("/api/file/")) {
		const auto taskId = QString::fromUtf8(path.mid(10)); // after "/api/file/"
		handleFile(socket, taskId);
	} else if (method == "GET" && path == "/api/tasks") {
		handleListTasks(socket);
	} else {
		sendJsonResponse(socket, 404,
			R"({"error":"Not found"})");
	}
}

void DownloadApiServer::sendResponse(
	QTcpSocket *socket,
	int statusCode,
	const QByteArray &contentType,
	const QByteArray &body)
{
	static const QHash<int, QByteArray> statusTexts = {
		{200, "OK"},
		{400, "Bad Request"},
		{401, "Unauthorized"},
		{404, "Not Found"},
		{500, "Internal Server Error"},
	};

	QByteArray response;
	response.append("HTTP/1.1 ");
	response.append(QByteArray::number(statusCode));
	response.append(" ");
	response.append(statusTexts.value(statusCode, "Unknown"));
	response.append("\r\n");
	response.append("Content-Type: ");
	response.append(contentType);
	response.append("\r\n");
	response.append("Content-Length: ");
	response.append(QByteArray::number(body.size()));
	response.append("\r\n");
	response.append("Access-Control-Allow-Origin: *\r\n");
	response.append("Connection: close\r\n");
	response.append("\r\n");
	response.append(body);

	socket->write(response);
	socket->flush();
	socket->disconnectFromHost();
}

void DownloadApiServer::sendJsonResponse(
	QTcpSocket *socket,
	int statusCode,
	const QByteArray &json)
{
	sendResponse(socket, statusCode, "application/json", json);
}

void DownloadApiServer::sendFileResponse(
	QTcpSocket *socket,
	const QString &filePath)
{
	QFile file(filePath);
	if (!file.open(QIODevice::ReadOnly)) {
		sendJsonResponse(socket, 500,
			R"({"error":"Failed to open file"})");
		return;
	}

	const auto fileInfo = QFileInfo(filePath);
	QMimeDatabase mimeDb;
	const auto mimeType = mimeDb.mimeTypeForFile(fileInfo);

	QByteArray header;
	header.append("HTTP/1.1 200 OK\r\n");
	header.append("Content-Type: ");
	header.append(mimeType.name().toUtf8());
	header.append("\r\n");
	header.append("Content-Length: ");
	header.append(QByteArray::number(file.size()));
	header.append("\r\n");
	header.append("Content-Disposition: attachment; filename=\"");
	header.append(fileInfo.fileName().toUtf8());
	header.append("\"\r\n");
	header.append("Access-Control-Allow-Origin: *\r\n");
	header.append("Connection: close\r\n");
	header.append("\r\n");

	socket->write(header);

	// Stream the file in chunks
	constexpr int kChunkSize = 64 * 1024;
	while (!file.atEnd()) {
		const auto chunk = file.read(kChunkSize);
		socket->write(chunk);
		socket->waitForBytesWritten(5000);
	}

	file.close();
	socket->flush();
	socket->disconnectFromHost();
}

Main::Session *DownloadApiServer::activeSession() const {
	if (!Core::IsAppLaunched()) {
		return nullptr;
	}
	const auto &domain = Core::App().domain();
	const auto &accounts = domain.accounts();
	for (const auto &[index, account] : accounts) {
		if (account->sessionExists()) {
			return &account->session();
		}
	}
	return nullptr;
}

void DownloadApiServer::handleStatus(QTcpSocket *socket) {
	const auto session = activeSession();
	QJsonObject obj;
	obj["status"] = "running";
	obj["port"] = serverPort();
	obj["session_active"] = (session != nullptr);
	obj["active_tasks"] = static_cast<int>(_tasks.size());

	sendJsonResponse(socket, 200,
		QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

void DownloadApiServer::handleDownload(QTcpSocket *socket, const QByteArray &body) {
	auto *session = activeSession();
	if (!session) {
		sendJsonResponse(socket, 500,
			R"({"error":"No active Telegram session"})");
		return;
	}

	QJsonParseError err;
	const auto doc = QJsonDocument::fromJson(body, &err);
	if (err.error != QJsonParseError::NoError || !doc.isObject()) {
		sendJsonResponse(socket, 400,
			R"({"error":"Invalid JSON body"})");
		return;
	}

	const auto obj = doc.object();
	const auto chatId = obj.value("chat_id").toVariant().toLongLong();
	const auto messageId = obj.value("message_id").toVariant().toLongLong();
	const auto documentId = obj.value("document_id").toVariant().toULongLong();
	const auto savePath = obj.value("save_path").toString();

	if (messageId <= 0 && documentId == 0) {
		sendJsonResponse(socket, 400,
			R"({"error":"Either message_id (with chat_id) or document_id is required"})");
		return;
	}

	DocumentData *doc_data = nullptr;
	Data::FileOrigin origin;

	if (messageId > 0 && chatId != 0) {
		// Look up by message
		// Bot API ID format: positive = user, negative > -1000000000000 = basic group,
		// negative <= -1000000000000 = channel/supergroup (strip -100 prefix)
		PeerId peerId;
		if (chatId > 0) {
			peerId = peerFromUser(UserId(chatId));
		} else {
			const auto positiveId = -chatId;
			if (positiveId > 1000000000000LL) {
				peerId = peerFromChannel(ChannelId(positiveId - 1000000000000LL));
			} else {
				peerId = peerFromChat(ChatId(positiveId));
			}
		}
		const auto history = session->data().historyLoaded(peerId);
		if (!history) {
			sendJsonResponse(socket, 404,
				R"({"error":"Chat not found in local data"})");
			return;
		}

		const auto fullId = FullMsgId(peerId, MsgId(messageId));
		const auto item = session->data().message(fullId);
		if (!item) {
			sendJsonResponse(socket, 404,
				R"({"error":"Message not found in local data"})");
			return;
		}

		if (const auto media = item->media()) {
			doc_data = media->document();
		}

		if (!doc_data) {
			sendJsonResponse(socket, 404,
				R"({"error":"Message has no document attachment"})");
			return;
		}

		origin = Data::FileOrigin(FullMsgId(peerId, MsgId(messageId)));
	} else if (documentId > 0) {
		doc_data = session->data().document(DocumentId(documentId)).get();
		if (!doc_data || !doc_data->size) {
			sendJsonResponse(socket, 404,
				R"({"error":"Document not found or not loaded"})");
			return;
		}
		origin = Data::FileOrigin();
	}

	// Check if already downloaded
	const auto existingPath = doc_data->filepath(true);
	if (!existingPath.isEmpty() && QFile::exists(existingPath)) {
		const auto taskId = generateApiKey().left(8);
		DownloadTask task;
		task.taskId = taskId;
		task.documentId = doc_data->id;
		task.chatId = chatId;
		task.messageId = messageId;
		task.filePath = existingPath;
		task.ready = doc_data->size;
		task.total = doc_data->size;
		task.completed = true;
		_tasks[taskId] = task;

		QJsonObject response;
		response["task_id"] = taskId;
		response["status"] = "completed";
		response["file_path"] = existingPath;
		response["size"] = doc_data->size;
		sendJsonResponse(socket, 200,
			QJsonDocument(response).toJson(QJsonDocument::Compact));
		log(QString("Document %1 already downloaded at %2")
			.arg(doc_data->id)
			.arg(existingPath));
		return;
	}

	// Create download task
	const auto taskId = generateApiKey().left(8);
	DownloadTask task;
	task.taskId = taskId;
	task.documentId = doc_data->id;
	task.chatId = chatId;
	task.messageId = messageId;
	task.total = doc_data->size;
	_tasks[taskId] = task;
	_documentToTask[doc_data->id] = taskId;

	// Connect to progress and completion signals
	session->data().documentLoadProgress(
	) | rpl::filter([docId = doc_data->id](not_null<DocumentData*> d) {
		return d->id == docId;
	}) | rpl::on_next([this](not_null<DocumentData*> d) {
		onDocumentLoadProgress(d);
	}, _lifetime);

	// Trigger download
	const auto targetPath = savePath.isEmpty() ? QString() : savePath;
	doc_data->save(origin, targetPath, LoadFromCloudOrLocal, false);

	log(QString("Started download task %1 for document %2 (size: %3)")
		.arg(taskId)
		.arg(doc_data->id)
		.arg(doc_data->size));

	QJsonObject response;
	response["task_id"] = taskId;
	response["status"] = "downloading";
	response["document_id"] = QString::number(doc_data->id);
	response["size"] = doc_data->size;
	sendJsonResponse(socket, 200,
		QJsonDocument(response).toJson(QJsonDocument::Compact));
}

void DownloadApiServer::handleDownloadStatus(QTcpSocket *socket, const QString &taskId) {
	if (!_tasks.contains(taskId)) {
		sendJsonResponse(socket, 404,
			R"({"error":"Task not found"})");
		return;
	}

	const auto &task = _tasks[taskId];

	// Update progress from document if still downloading
	if (!task.completed && !task.failed) {
		auto *session = activeSession();
		if (session) {
			auto *doc = session->data().document(DocumentId(task.documentId)).get();
			if (doc) {
				auto &mutableTask = _tasks[taskId];
				if (doc->loading()) {
					mutableTask.ready = doc->loadOffset();
				}
				const auto path = doc->filepath(true);
				if (!path.isEmpty() && QFile::exists(path)) {
					mutableTask.completed = true;
					mutableTask.filePath = path;
					mutableTask.ready = mutableTask.total;
				}
			}
		}
	}

	const auto &updatedTask = _tasks[taskId];
	QJsonObject response;
	response["task_id"] = updatedTask.taskId;
	response["document_id"] = QString::number(updatedTask.documentId);
	response["status"] = updatedTask.completed ? "completed"
		: updatedTask.failed ? "failed"
		: "downloading";
	response["ready"] = updatedTask.ready;
	response["total"] = updatedTask.total;
	if (updatedTask.total > 0) {
		response["progress"] = static_cast<double>(updatedTask.ready) / updatedTask.total;
	}
	if (!updatedTask.filePath.isEmpty()) {
		response["file_path"] = updatedTask.filePath;
	}
	if (!updatedTask.error.isEmpty()) {
		response["error"] = updatedTask.error;
	}

	sendJsonResponse(socket, 200,
		QJsonDocument(response).toJson(QJsonDocument::Compact));
}

void DownloadApiServer::handleFile(QTcpSocket *socket, const QString &taskId) {
	if (!_tasks.contains(taskId)) {
		sendJsonResponse(socket, 404,
			R"({"error":"Task not found"})");
		return;
	}

	auto &task = _tasks[taskId];

	// Check completion
	if (!task.completed) {
		auto *session = activeSession();
		if (session) {
			auto *doc = session->data().document(DocumentId(task.documentId)).get();
			if (doc) {
				const auto path = doc->filepath(true);
				if (!path.isEmpty() && QFile::exists(path)) {
					task.completed = true;
					task.filePath = path;
					task.ready = task.total;
				}
			}
		}
	}

	if (!task.completed || task.filePath.isEmpty()) {
		sendJsonResponse(socket, 400,
			R"({"error":"Download not yet completed"})");
		return;
	}

	if (!QFile::exists(task.filePath)) {
		sendJsonResponse(socket, 404,
			R"({"error":"Downloaded file not found on disk"})");
		return;
	}

	log(QString("Serving file %1 for task %2").arg(task.filePath, taskId));
	sendFileResponse(socket, task.filePath);
}

void DownloadApiServer::handleListTasks(QTcpSocket *socket) {
	QJsonArray arr;
	for (auto it = _tasks.constBegin(); it != _tasks.constEnd(); ++it) {
		const auto &task = it.value();
		QJsonObject obj;
		obj["task_id"] = task.taskId;
		obj["document_id"] = QString::number(task.documentId);
		obj["status"] = task.completed ? "completed"
			: task.failed ? "failed"
			: "downloading";
		obj["ready"] = task.ready;
		obj["total"] = task.total;
		if (!task.filePath.isEmpty()) {
			obj["file_path"] = task.filePath;
		}
		arr.append(obj);
	}

	QJsonObject response;
	response["tasks"] = arr;
	response["count"] = arr.size();

	sendJsonResponse(socket, 200,
		QJsonDocument(response).toJson(QJsonDocument::Compact));
}

void DownloadApiServer::onDocumentLoadProgress(not_null<DocumentData*> document) {
	const auto it = _documentToTask.find(document->id);
	if (it == _documentToTask.end()) {
		return;
	}

	const auto taskId = it.value();
	if (!_tasks.contains(taskId)) {
		return;
	}

	auto &task = _tasks[taskId];
	task.ready = document->loadOffset();

	const auto path = document->filepath(true);
	if (!path.isEmpty() && QFile::exists(path)) {
		task.completed = true;
		task.filePath = path;
		task.ready = task.total;
		_documentToTask.remove(document->id);
		log(QString("Download completed for task %1, path: %2")
			.arg(taskId, path));
	}
}

void DownloadApiServer::onDocumentLoadDone(not_null<DocumentData*> document) {
	const auto it = _documentToTask.find(document->id);
	if (it == _documentToTask.end()) {
		return;
	}

	const auto taskId = it.value();
	if (!_tasks.contains(taskId)) {
		return;
	}

	auto &task = _tasks[taskId];
	task.completed = true;
	task.ready = task.total;
	task.filePath = document->filepath(true);
	_documentToTask.remove(document->id);

	log(QString("Download done for task %1, file: %2")
		.arg(taskId, task.filePath));
}

} // namespace AyuFeatures
