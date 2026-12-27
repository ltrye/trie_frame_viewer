#include "OpenHandoff.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QStandardPaths>
#include <QTimer>
#include <windows.h>

namespace tfv {
namespace {
constexpr int MaxRequestBytes = 512 * 1024;

QString endpointName() {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const auto identifier = QDir::homePath().toCaseFolded() + ':' + QString::number(session);
    return "Trie.FrameViewer.open.v1." +
           QString::fromLatin1(
               QCryptographicHash::hash(identifier.toUtf8(), QCryptographicHash::Sha256).toHex());
}
QString lockPath(const QString& endpoint) {
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    QDir().mkpath(directory);
    return QDir(directory).filePath(endpoint + ".lock");
}
} // namespace

OpenHandoff::OpenHandoff() : m_name(endpointName()), m_lock(lockPath(m_name)) {
    m_lock.setStaleLockTime(0);
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        while (auto* client = m_server.nextPendingConnection()) {
            client->setReadBufferSize(MaxRequestBytes + 1);
            connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
            QTimer::singleShot(2000, client, [client] {
                client->abort();
                client->deleteLater();
            });
            const auto readRequest = [this, client] {
                if (!client->canReadLine()) {
                    if (client->bytesAvailable() >= MaxRequestBytes)
                        client->abort();
                    return;
                }
                const auto message = QJsonDocument::fromJson(client->readLine(MaxRequestBytes));
                const auto fields = message.array();
                if (fields.size() != 1 || !fields[0].isString()) {
                    client->abort();
                    return;
                }
                const auto path = fields[0].toString();
                if (!path.isEmpty() && (!QDir::isAbsolutePath(path) || path.contains(QChar::Null))) {
                    client->abort();
                    return;
                }
                client->disconnect(this);
                client->write("OK", 2);
                client->disconnectFromServer();
                emit requested(path.isEmpty() ? QUrl{} : QUrl::fromLocalFile(path));
            };
            connect(client, &QLocalSocket::readyRead, this, readRequest);
            readRequest();
        }
    });
}

OpenHandoff::Result OpenHandoff::start(const QUrl& source) {
    const auto message =
        QJsonDocument(QJsonArray{source.toLocalFile()}).toJson(QJsonDocument::Compact) + '\n';
    if (message.size() >= MaxRequestBytes)
        return Result::Unavailable;
    QElapsedTimer wait;
    wait.start();
    do {
        if (m_lock.tryLock(0))
            return m_server.listen(m_name) ? Result::Listening : Result::Unavailable;
        // The first process may own the lock before its socket is listening.
        QLocalSocket client;
        client.connectToServer(m_name);
        if (!client.waitForConnected(100)) {
            Sleep(20);
            continue;
        }
        ULONG serverPid = 0;
        if (GetNamedPipeServerProcessId(reinterpret_cast<HANDLE>(client.socketDescriptor()), &serverPid))
            AllowSetForegroundWindow(serverPid);
        if (client.write(message) != message.size())
            return Result::Unavailable;
        if (client.bytesToWrite() && !client.waitForBytesWritten(500))
            return Result::Unavailable;
        QByteArray reply;
        QElapsedTimer ack;
        ack.start();
        while (reply.size() < 2 && ack.elapsed() < 2500) {
            reply += client.read(2 - reply.size());
            const int remaining = 2500 - int(ack.elapsed());
            if (reply.size() < 2 && (remaining <= 0 || !client.waitForReadyRead(remaining)))
                break;
        }
        // After sending, do not retry the request and risk opening it twice.
        return reply == "OK" ? Result::Forwarded : Result::Unavailable;
    } while (wait.elapsed() < 1500);
    return Result::Unavailable;
}
} // namespace tfv
