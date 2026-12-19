// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "IpcServer.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>

namespace {
constexpr int kActiveServerProbeTimeoutMs = 120;
} // namespace

IpcServer::IpcServer(QObject *parent)
    : QObject(parent)
{
}

IpcServer::~IpcServer()
{
    stop();
}

bool IpcServer::start(const QString &serverName)
{
    if (serverName.isEmpty()) {
        qWarning() << "[IpcServer] Empty server name";
        return false;
    }

    if (m_server && m_server->isListening()) {
        if (m_serverName == serverName)
            return true;
        stop();
    }

    // 探测是否已有活跃 Daemon 在监听，绝不抢占在线实例
    {
        QLocalSocket probe;
        probe.connectToServer(serverName, QIODevice::ReadWrite);
        const bool alive = probe.waitForConnected(kActiveServerProbeTimeoutMs);
        probe.abort();
        if (alive) {
            qDebug() << "[IpcServer] Active server already listening on" << serverName;
            return false;
        }
    }

#if defined(Q_OS_UNIX)
    if (serverName.startsWith(QLatin1Char('/'))) {
        const QFileInfo fi(serverName);
        fi.absoluteDir().mkpath(QStringLiteral("."));
    }
#endif

    // 清理崩溃遗留的过期 socket 文件
    QLocalServer::removeServer(serverName);

    if (!m_server) {
        m_server = new QLocalServer(this);
        connect(m_server, &QLocalServer::newConnection, this, &IpcServer::onNewConnection);
    }

    // 仅允许当前用户连接（Unix 0700 / Windows DACL）
    m_server->setSocketOptions(QLocalServer::UserAccessOption);

    if (!m_server->listen(serverName)) {
        qWarning() << "[IpcServer] Failed to listen on" << serverName << ":" << m_server->errorString();
        return false;
    }

    m_serverName = serverName;
    return true;
}

void IpcServer::stop()
{
    const auto clients = m_clients.keys();
    m_clients.clear();

    for (QLocalSocket *client : clients) {
        if (!client)
            continue;
        disconnect(client, nullptr, this, nullptr);
        client->abort();
        client->deleteLater();
    }

    if (m_server) {
        const bool wasListening = m_server->isListening();
        m_server->close();
        if (wasListening && !m_serverName.isEmpty())
            QLocalServer::removeServer(m_serverName);
    }

    m_serverName.clear();
}

bool IpcServer::isListening() const
{
    return m_server != nullptr && m_server->isListening();
}

void IpcServer::sendResponse(QLocalSocket *client,
                             qint64 id,
                             bool ok,
                             const QCborMap &payload,
                             const QString &error)
{
    if (!client || !m_clients.contains(client))
        return;
    const QByteArray frame = encodeFrame(makeResponse(id, ok, payload, error));
    writeFrame(client, frame);
}

void IpcServer::sendEvent(QLocalSocket *client, const QString &event, const QCborMap &payload)
{
    if (!client || !m_clients.contains(client))
        return;
    const QByteArray frame = encodeFrame(makeEvent(event, payload));
    writeFrame(client, frame);
}

void IpcServer::broadcastEvent(const QString &event, const QCborMap &payload)
{
    if (m_clients.isEmpty())
        return;
    const QByteArray frame = encodeFrame(makeEvent(event, payload));
    if (frame.isEmpty())
        return;

    const auto clients = m_clients.keys();
    for (QLocalSocket *client : clients) {
        if (client && m_clients.contains(client))
            writeFrame(client, frame);
    }
}

void IpcServer::onNewConnection()
{
    while (m_server && m_server->hasPendingConnections()) {
        QLocalSocket *client = m_server->nextPendingConnection();
        if (!client)
            continue;

        if (client->state() == QLocalSocket::UnconnectedState) {
            client->deleteLater();
            continue;
        }

        m_clients.insert(client, QByteArray{});

        connect(client, &QLocalSocket::readyRead, this, [this, client]() {
            onClientReadyRead(client);
        });
        connect(client, &QLocalSocket::disconnected, this, [this, client]() {
            onClientDisconnected(client);
        });
        connect(client, &QLocalSocket::errorOccurred, this, [client](QLocalSocket::LocalSocketError err) {
            if (err != QLocalSocket::PeerClosedError)
                qWarning() << "[IpcServer] Client socket error:" << err << client->errorString();
        });

        emit clientConnected(client);

        // 若在连接瞬间已有数据到达，立即消费
        if (m_clients.contains(client) && client->bytesAvailable() > 0)
            onClientReadyRead(client);
    }
}

void IpcServer::onClientReadyRead(QLocalSocket *client)
{
    auto it = m_clients.find(client);
    if (it == m_clients.end())
        return;

    it.value().append(client->readAll());

    QPointer<QLocalSocket> guard(client);
    while (guard) {
        it = m_clients.find(client);
        if (it == m_clients.end())
            return;

        QCborMap msg;
        bool protoErr = false;
        if (!tryDecodeFrame(it.value(), msg, &protoErr)) {
            if (protoErr) {
                qWarning() << "[IpcServer] Protocol error from client, closing connection";
                client->disconnectFromServer();
                if (guard && client->state() != QLocalSocket::UnconnectedState)
                    client->abort();
            }
            return;
        }

        const QString type = msg.value(IpcField::Type).toString();
        if (type == IpcType::Request) {
            const qint64 id = msg.value(IpcField::Id).toInteger(0);
            const QString method = msg.value(IpcField::Method).toString();
            const QCborMap params = msg.value(IpcField::Payload).toMap();
            if (!method.isEmpty())
                emit requestReceived(client, id, method, params);
        }
    }
}

void IpcServer::onClientDisconnected(QLocalSocket *client)
{
    if (!m_clients.remove(client))
        return;

    emit clientDisconnected(client);
    client->deleteLater();
}

void IpcServer::writeFrame(QLocalSocket *client, const QByteArray &frame)
{
    if (!client || frame.isEmpty() || client->state() != QLocalSocket::ConnectedState)
        return;
    client->write(frame);
    client->flush();
}
