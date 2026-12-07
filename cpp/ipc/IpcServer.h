// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// Daemon 侧本地 IPC 服务端：基于 QLocalServer + CBOR 长度前缀分帧。
#pragma once

#include "IpcProtocol.h"

#include <QByteArray>
#include <QCborMap>
#include <QHash>
#include <QLatin1StringView>
#include <QObject>
#include <QString>

class QLocalServer;
class QLocalSocket;

class IpcServer : public QObject
{
    Q_OBJECT
public:
    explicit IpcServer(QObject *parent = nullptr);
    ~IpcServer() override;

    bool start(const QString &serverName = ipcServerName());
    void stop();

    bool isListening() const;
    QString serverName() const { return m_serverName; }
    int clientCount() const { return static_cast<int>(m_clients.size()); }

    void sendResponse(QLocalSocket *client,
                      qint64 id,
                      bool ok,
                      const QCborMap &payload = {},
                      const QString &error = {});
    void sendEvent(QLocalSocket *client, const QString &event, const QCborMap &payload = {});
    void broadcastEvent(const QString &event, const QCborMap &payload = {});

    inline void sendEvent(QLocalSocket *client, QLatin1StringView event, const QCborMap &payload = {})
    {
        sendEvent(client, QString(event), payload);
    }

    inline void broadcastEvent(QLatin1StringView event, const QCborMap &payload = {})
    {
        broadcastEvent(QString(event), payload);
    }

signals:
    void clientConnected(QLocalSocket *client);
    void clientDisconnected(QLocalSocket *client);
    void requestReceived(QLocalSocket *client, qint64 id, const QString &method, const QCborMap &params);

private:
    void onNewConnection();
    void onClientReadyRead(QLocalSocket *client);
    void onClientDisconnected(QLocalSocket *client);
    void writeFrame(QLocalSocket *client, const QByteArray &frame);

    QLocalServer *m_server = nullptr;
    QString m_serverName;
    QHash<QLocalSocket *, QByteArray> m_clients;
};
