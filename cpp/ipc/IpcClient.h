// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// UI / 控制侧本地 IPC 客户端：基于 QLocalSocket，支持单向 notify、同步 call 与异步事件分发。
#pragma once

#include "IpcProtocol.h"

#include <QByteArray>
#include <QCborMap>
#include <QHash>
#include <QLatin1StringView>
#include <QObject>
#include <QPointer>
#include <QString>
#include <memory>

class QEventLoop;
class QLocalSocket;

class IpcClient : public QObject
{
    Q_OBJECT
public:
    struct CallResult
    {
        bool ok = false;
        QCborMap payload;
        QString error;
    };

    explicit IpcClient(QObject *parent = nullptr);
    ~IpcClient() override;

    static IpcClient *instance();

    bool connectToServer(const QString &serverName = ipcServerName(), int timeoutMs = 1000);
    void disconnectFromServer();
    bool isConnected() const;
    QString serverName() const { return m_serverName; }

    void notify(const QString &method, const QCborMap &params = {});
    CallResult call(const QString &method, const QCborMap &params = {}, int timeoutMs = 3000);

    inline void notify(QLatin1StringView method, const QCborMap &params = {})
    {
        notify(QString(method), params);
    }

    inline CallResult call(QLatin1StringView method, const QCborMap &params = {}, int timeoutMs = 3000)
    {
        return call(QString(method), params, timeoutMs);
    }

signals:
    void connected();
    void disconnected();
    void eventReceived(const QString &event, const QCborMap &payload);

private:
    struct PendingCall
    {
        bool finished = false;
        CallResult result;
        QPointer<QEventLoop> loop;
    };

    void onSocketConnected();
    void onSocketDisconnected();
    void onReadyRead();
    void failAllPendingCalls(const QString &reason);

    QLocalSocket *m_socket = nullptr;
    QString m_serverName;
    QByteArray m_readBuffer;
    qint64 m_nextId = 0;
    bool m_isConnected = false;
    QHash<qint64, std::shared_ptr<PendingCall>> m_pendingCalls;
};
