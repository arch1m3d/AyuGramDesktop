// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2025
#pragma once

#include <QtCore/QObject>
#include <QtCore/QHash>
#include <QtCore/QFile>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include "rpl/lifetime.h"

namespace Main {
class Session;
} // namespace Main

class DocumentData;

namespace AyuFeatures {

struct DownloadTask {
	QString taskId;
	uint64 documentId = 0;
	int64 chatId = 0;
	int64 messageId = 0;
	QString filePath;
	int64 ready = 0;
	int64 total = 0;
	bool completed = false;
	bool failed = false;
	QString error;
};

class DownloadApiServer : public QObject {
	Q_OBJECT

public:
	static void init();
	static DownloadApiServer *instance();

	bool start(int port);
	void stop();
	[[nodiscard]] bool isRunning() const;
	[[nodiscard]] int serverPort() const;

	void setApiKey(const QString &key);
	[[nodiscard]] QString apiKey() const;

	void setLogging(bool enabled, const QString &logPath = QString());

	static QString generateApiKey();

private:
	explicit DownloadApiServer(QObject *parent = nullptr);

	void onNewConnection();
	void onReadyRead();
	void onClientDisconnected();

	void handleRequest(QTcpSocket *socket, const QByteArray &data);
	void sendResponse(QTcpSocket *socket, int statusCode,
		const QByteArray &contentType, const QByteArray &body);
	void sendJsonResponse(QTcpSocket *socket, int statusCode,
		const QByteArray &json);
	void sendFileResponse(QTcpSocket *socket, const QString &filePath);

	bool validateApiKey(const QByteArray &requestData) const;

	// Route handlers
	void handleStatus(QTcpSocket *socket);
	void handleDownload(QTcpSocket *socket, const QByteArray &body);
	void handleDownloadStatus(QTcpSocket *socket, const QString &taskId);
	void handleFile(QTcpSocket *socket, const QString &taskId);
	void handleListTasks(QTcpSocket *socket);

	// Helpers
	Main::Session *activeSession() const;
	void log(const QString &message);
	void onDocumentLoadDone(not_null<DocumentData*> document);
	void onDocumentLoadProgress(not_null<DocumentData*> document);

	QTcpServer *_server = nullptr;
	QString _apiKey;
	bool _logging = false;
	QString _logPath;
	QFile *_logFile = nullptr;

	QHash<QString, DownloadTask> _tasks;
	QHash<uint64, QString> _documentToTask; // documentId -> taskId

	static DownloadApiServer *_instance;

	QHash<QTcpSocket*, QByteArray> _pendingData;
	rpl::lifetime _lifetime;
};

} // namespace AyuFeatures
