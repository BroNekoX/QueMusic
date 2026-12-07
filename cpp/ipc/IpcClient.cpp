// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "IpcClient.h"

#include "IpcServer.h"
#include "SpectrumShm.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QLocalSocket>
#include <QMetaObject>
#include <QRandomGenerator>
#include <QTimer>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

IpcClient::IpcClient(QObject *parent)
    : QObject(parent)
    , m_socket(new QLocalSocket(this))
{
    connect(m_socket, &QLocalSocket::connected, this, &IpcClient::onSocketConnected);
    connect(m_socket, &QLocalSocket::disconnected, this, &IpcClient::onSocketDisconnected);
    connect(m_socket, &QLocalSocket::readyRead, this, &IpcClient::onReadyRead);
    connect(m_socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError err) {
        if (err != QLocalSocket::PeerClosedError && err != QLocalSocket::ServerNotFoundError)
            qWarning() << "[IpcClient] Socket error:" << err << m_socket->errorString();
    });
}

IpcClient::~IpcClient()
{
    failAllPendingCalls(QStringLiteral("IPC client destroyed"));
    if (m_socket) {
        disconnect(m_socket, nullptr, this, nullptr);
        m_socket->abort();
    }
}

IpcClient *IpcClient::instance()
{
    static QPointer<IpcClient> s_instance;
    if (!s_instance)
        s_instance = new IpcClient(QCoreApplication::instance());
    return s_instance;
}

bool IpcClient::connectToServer(const QString &serverName, int timeoutMs)
{
    if (serverName.isEmpty())
        return false;

    if (isConnected() && m_serverName == serverName)
        return true;

    if (m_socket->state() != QLocalSocket::UnconnectedState)
        disconnectFromServer();

    m_readBuffer.clear();
    m_serverName = serverName;
    m_socket->connectToServer(serverName, QIODevice::ReadWrite);

    if (m_socket->state() == QLocalSocket::ConnectedState || m_socket->waitForConnected(timeoutMs)) {
        onSocketConnected();
        return true;
    }

    m_socket->abort();
    m_serverName.clear();
    return false;
}

void IpcClient::disconnectFromServer()
{
    m_readBuffer.clear();
    failAllPendingCalls(QStringLiteral("IPC disconnected"));

    if (m_socket->state() != QLocalSocket::UnconnectedState) {
        m_socket->disconnectFromServer();
        if (m_socket->state() != QLocalSocket::UnconnectedState)
            m_socket->abort();
    }

    onSocketDisconnected();
}

bool IpcClient::isConnected() const
{
    return m_socket != nullptr && m_socket->state() == QLocalSocket::ConnectedState;
}

void IpcClient::notify(const QString &method, const QCborMap &params)
{
    if (!isConnected() || method.isEmpty())
        return;

    const QByteArray frame = encodeFrame(makeNotify(method, params));
    if (frame.isEmpty())
        return;

    m_socket->write(frame);
    m_socket->flush();
}

IpcClient::CallResult IpcClient::call(const QString &method, const QCborMap &params, int timeoutMs)
{
    if (!isConnected())
        return CallResult{false, {}, QStringLiteral("IPC client is not connected")};

    if (method.isEmpty())
        return CallResult{false, {}, QStringLiteral("IPC method is empty")};

    const qint64 id = ++m_nextId;
    const QByteArray frame = encodeFrame(makeRequest(id, method, params));
    if (frame.isEmpty())
        return CallResult{false, {}, QStringLiteral("Failed to encode IPC request")};

    auto pending = std::make_shared<PendingCall>();
    m_pendingCalls.insert(id, pending);

    m_socket->write(frame);
    m_socket->flush();

    if (!pending->finished) {
        QEventLoop loop;
        pending->loop = &loop;

        QTimer timer;
        timer.setSingleShot(true);
        connect(&timer, &QTimer::timeout, &loop, [pending, &loop, method]() {
            if (!pending->finished) {
                pending->finished = true;
                pending->result = CallResult{false, {}, QStringLiteral("IPC call timed out: %1").arg(method)};
            }
            loop.quit();
        });

        QPointer<IpcClient> selfGuard(this);
        const QMetaObject::Connection destroyConn = connect(this, &QObject::destroyed, &loop, [pending, &loop]() {
            if (!pending->finished) {
                pending->finished = true;
                pending->result = CallResult{false, {}, QStringLiteral("IPC client destroyed during call")};
            }
            loop.quit();
        });

        if (timeoutMs > 0)
            timer.start(timeoutMs);

        loop.exec();
        disconnect(destroyConn);
        pending->loop = nullptr;

        if (selfGuard)
            m_pendingCalls.remove(id);
    } else {
        m_pendingCalls.remove(id);
    }

    return pending->result;
}

void IpcClient::onSocketConnected()
{
    if (m_isConnected)
        return;
    m_isConnected = true;
    emit connected();
}

void IpcClient::onSocketDisconnected()
{
    m_readBuffer.clear();
    failAllPendingCalls(QStringLiteral("IPC connection closed"));

    if (!m_isConnected)
        return;
    m_isConnected = false;
    emit disconnected();
}

void IpcClient::onReadyRead()
{
    m_readBuffer.append(m_socket->readAll());

    while (true) {
        QCborMap msg;
        bool protoErr = false;
        if (!tryDecodeFrame(m_readBuffer, msg, &protoErr)) {
            if (protoErr) {
                qWarning() << "[IpcClient] Protocol error from server, disconnecting";
                disconnectFromServer();
            }
            return;
        }

        const QString type = msg.value(IpcField::Type).toString();
        if (type == IpcType::Response) {
            const qint64 id = msg.value(IpcField::Id).toInteger(0);
            auto pending = m_pendingCalls.take(id);
            if (pending && !pending->finished) {
                pending->result.ok = msg.value(IpcField::Ok).toBool(false);
                pending->result.payload = msg.value(IpcField::Payload).toMap();
                pending->result.error = msg.value(IpcField::Error).toString();
                pending->finished = true;
                if (pending->loop)
                    pending->loop->quit();
            }
        } else if (type == IpcType::Event) {
            const QString event = msg.value(IpcField::Method).toString();
            const QCborMap payload = msg.value(IpcField::Payload).toMap();
            if (!event.isEmpty()) {
                // 队列化投递事件，防止在同步 call() 或读循环期间重入死锁
                QMetaObject::invokeMethod(
                    this,
                    [this, event, payload]() { emit eventReceived(event, payload); },
                    Qt::QueuedConnection);
            }
        }
    }
}

void IpcClient::failAllPendingCalls(const QString &reason)
{
    if (m_pendingCalls.isEmpty())
        return;

    auto pending = std::move(m_pendingCalls);
    m_pendingCalls.clear();

    for (const auto &entry : pending) {
        if (!entry)
            continue;
        if (!entry->finished) {
            entry->finished = true;
            entry->result = CallResult{false, {}, reason};
        }
        if (entry->loop)
            entry->loop->quit();
    }
}

namespace {

struct EnvVarGuard
{
    QByteArray name;
    bool hadValue = false;
    QByteArray oldValue;

    explicit EnvVarGuard(const char *envName)
        : name(envName)
        , hadValue(qEnvironmentVariableIsSet(envName))
        , oldValue(qgetenv(envName))
    {
    }

    ~EnvVarGuard()
    {
        if (hadValue)
            qputenv(name.constData(), oldValue);
        else
            qunsetenv(name.constData());
    }
};

bool pumpUntil(const std::function<bool()> &predicate, int timeoutMs = 1000)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < timeoutMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return predicate();
}

} // namespace

bool runIpcSelfTest()
{
    auto fail = [](const char *step) {
        qWarning() << "[IpcSelfTest] FAILED:" << step;
        return false;
    };

    // 1. 分帧、半包、多帧粘包与异常帧拦截
    {
        const QCborMap m1 = makeRequest(1, IpcMethod::AppHello, {{QStringLiteral("ver"), kProtocolVersion}});
        const QCborMap m2 = makeNotify(IpcMethod::PlaybackTogglePlay, {{QStringLiteral("src"), QStringLiteral("test")}});
        const QCborMap m3 = makeEvent(IpcEvent::AudioPositionTick, {{QStringLiteral("pos"), 12345}});

        const QByteArray stream = encodeFrame(m1) + encodeFrame(m2) + encodeFrame(m3);
        if (stream.isEmpty())
            return fail("encodeFrame returned empty");

        QByteArray recvBuf;
        QList<QCborMap> decoded;
        // 逐字节喂入以覆盖任意半包边界
        for (qsizetype i = 0; i < stream.size(); ++i) {
            recvBuf.append(stream.at(i));
            while (true) {
                QCborMap out;
                bool protoErr = false;
                if (!tryDecodeFrame(recvBuf, out, &protoErr)) {
                    if (protoErr)
                        return fail("unexpected protocolError on valid stream");
                    break;
                }
                decoded.append(out);
            }
        }
        if (decoded.size() != 3 || !recvBuf.isEmpty())
            return fail("multi-frame decode count mismatch");
        if (decoded[0].value(IpcField::Id).toInteger() != 1
            || decoded[0].value(IpcField::Method).toString() != IpcMethod::AppHello
            || decoded[1].value(IpcField::Method).toString() != IpcMethod::PlaybackTogglePlay
            || decoded[2].value(IpcField::Method).toString() != IpcEvent::AudioPositionTick
            || decoded[2].value(IpcField::Payload).toMap().value(QStringLiteral("pos")).toInteger() != 12345) {
            return fail("decoded frame contents mismatch");
        }

        // 超长帧必须被拒
        QByteArray oversized(4, '\0');
        qToBigEndian<quint32>(kMaxFrameBytes + 1u, oversized.data());
        QCborMap dummy;
        bool protoErr = false;
        if (tryDecodeFrame(oversized, dummy, &protoErr) || !protoErr)
            return fail("oversized frame was not rejected");

        // 零长度帧必须被拒
        QByteArray zeroLen(4, '\0');
        qToBigEndian<quint32>(0u, zeroLen.data());
        protoErr = false;
        if (tryDecodeFrame(zeroLen, dummy, &protoErr) || !protoErr)
            return fail("zero-length frame was not rejected");

        // 非法 CBOR 必须被拒
        QByteArray badCbor(6, '\0');
        qToBigEndian<quint32>(2u, badCbor.data());
        badCbor[4] = static_cast<char>(0xFF);
        badCbor[5] = static_cast<char>(0xFF);
        protoErr = false;
        if (tryDecodeFrame(badCbor, dummy, &protoErr) || !protoErr)
            return fail("corrupt CBOR frame was not rejected");
    }

    // 2. 隔离环境命名与路径长度检查
    EnvVarGuard envGuard("QUEMUSIC_IPC_NAME");
    const QString uniqueTag = QStringLiteral("selftest-%1-%2")
                                  .arg(QCoreApplication::applicationPid())
                                  .arg(QRandomGenerator::global()->generate(), 0, 16);
    qputenv("QUEMUSIC_IPC_NAME", uniqueTag.toUtf8());

    const QString testServerName = ipcServerName();
    const QString testShmKey = spectrumShmKey();
    if (testServerName.isEmpty() || testShmKey.isEmpty())
        return fail("empty ipcServerName or spectrumShmKey");
#if defined(Q_OS_UNIX)
    if (testServerName.toUtf8().size() >= 104)
        return fail("unix socket path exceeds 104-byte sun_path limit");
#endif

    // 3. IpcServer + IpcClient 通信测试（call / notify / broadcastEvent / 防抢占）
    {
        IpcServer server;
        if (!server.start(testServerName))
            return fail("IpcServer::start failed");

        // 第二个服务端不能抢占活跃服务端
        IpcServer rival;
        if (rival.start(testServerName))
            return fail("rival IpcServer stole active server");

        bool gotNotify = false;
        QString notifyMethod;
        qint64 notifyId = -1;
        qint64 notifyVal = 0;

        QObject::connect(
            &server,
            &IpcServer::requestReceived,
            &server,
            [&](QLocalSocket *client, qint64 id, const QString &method, const QCborMap &params) {
                if (method == IpcMethod::AppPing) {
                    // 在响应 call 的同时广播事件，验证队列化分发不死锁
                    server.broadcastEvent(IpcEvent::AppRaise, {{QStringLiteral("duringCall"), true}});
                    server.sendResponse(client, id, true, {{QStringLiteral("pong"), params.value(QStringLiteral("n"))}});
                } else if (method == QLatin1StringView("test.fail")) {
                    server.sendResponse(client, id, false, {}, QStringLiteral("expected error"));
                } else if (id == 0) {
                    gotNotify = true;
                    notifyId = id;
                    notifyMethod = method;
                    notifyVal = params.value(QStringLiteral("v")).toInteger();
                }
            });

        IpcClient client;
        bool clientConnectedFlag = false;
        bool clientDisconnectedFlag = false;
        QList<QPair<QString, QCborMap>> receivedEvents;

        QObject::connect(&client, &IpcClient::connected, &client, [&]() { clientConnectedFlag = true; });
        QObject::connect(&client, &IpcClient::disconnected, &client, [&]() { clientDisconnectedFlag = true; });
        QObject::connect(&client, &IpcClient::eventReceived, &client, [&](const QString &ev, const QCborMap &p) {
            receivedEvents.append({ev, p});
        });

        if (!client.connectToServer(testServerName, 1000) || !client.isConnected() || !clientConnectedFlag)
            return fail("IpcClient::connectToServer failed");

        if (!pumpUntil([&]() { return server.clientCount() == 1; }, 1000))
            return fail("server did not observe client connection");

        // call 成功 + 同步期内收到广播事件
        const auto resOk = client.call(IpcMethod::AppPing, {{QStringLiteral("n"), 42}}, 2000);
        if (!resOk.ok || resOk.payload.value(QStringLiteral("pong")).toInteger() != 42)
            return fail("IpcClient::call success round-trip failed");

        // call 失败路径
        const auto resErr = client.call(QStringLiteral("test.fail"), {}, 2000);
        if (resErr.ok || resErr.error != QLatin1StringView("expected error"))
            return fail("IpcClient::call error path failed");

        // notify 单向送达
        client.notify(IpcMethod::PlaybackSetVolume, {{QStringLiteral("v"), 77}});
        if (!pumpUntil([&]() { return gotNotify; }, 1000))
            return fail("IpcClient::notify was not delivered");
        if (notifyId != 0 || notifyMethod != IpcMethod::PlaybackSetVolume || notifyVal != 77)
            return fail("IpcClient::notify payload mismatch");

        // 主动广播事件
        server.broadcastEvent(IpcEvent::PlaybackStateChanged, {{QStringLiteral("playing"), true}});
        if (!pumpUntil([&]() { return receivedEvents.size() >= 2; }, 1000))
            return fail("broadcastEvent delivery failed");

        bool sawDuringCall = false;
        bool sawPlaybackEvt = false;
        for (const auto &entry : receivedEvents) {
            if (entry.first == IpcEvent::AppRaise && entry.second.value(QStringLiteral("duringCall")).toBool())
                sawDuringCall = true;
            if (entry.first == IpcEvent::PlaybackStateChanged
                && entry.second.value(QStringLiteral("playing")).toBool())
                sawPlaybackEvt = true;
        }
        if (!sawDuringCall || !sawPlaybackEvt)
            return fail("expected broadcast events missing");

        client.disconnectFromServer();
        if (!clientDisconnectedFlag)
            return fail("disconnected signal not emitted");
        server.stop();
    }

    // 4. SpectrumShm 无锁读写与环回绕测试
    {
        SpectrumShm producer;
        if (!producer.create(testShmKey))
            return fail("SpectrumShm::create failed");
        if (producer.hasSubscribers())
            return fail("SpectrumShm should start with zero subscribers");

        {
            SpectrumShm consumer;
            if (!consumer.attach(testShmKey))
                return fail("SpectrumShm::attach failed");

            // 重复 setSubscribed(true) 不得泄漏引用计数
            consumer.setSubscribed(true);
            consumer.setSubscribed(true);
            if (!producer.hasSubscribers())
                return fail("SpectrumShm::hasSubscribers should be true");

            // 写入超过 kCapacity 的样本以验证回绕正确性
            constexpr int kTotal = SpectrumShm::kCapacity + 5000;
            constexpr int kChunk = 733; // 故意用非 2 的幂分块
            std::vector<float> chunk(kChunk);
            int written = 0;
            while (written < kTotal) {
                const int n = std::min(kChunk, kTotal - written);
                for (int i = 0; i < n; ++i)
                    chunk[static_cast<size_t>(i)] = static_cast<float>(written + i);
                producer.writeMono(chunk.data(), n, 48000);
                written += n;
            }

            constexpr int kWindow = 4096;
            std::vector<float> latest(kWindow, -1.0f);
            int outRate = 0;
            const int got = consumer.readLatest(latest.data(), kWindow, &outRate);
            if (got != kWindow || outRate != 48000)
                return fail("SpectrumShm::readLatest count or sampleRate mismatch");

            const int expectedFirst = kTotal - kWindow;
            for (int i = 0; i < kWindow; ++i) {
                const float expected = static_cast<float>(expectedFirst + i);
                if (std::fabs(latest[static_cast<size_t>(i)] - expected) > 1e-4f)
                    return fail("SpectrumShm wraparound sample value mismatch");
            }

            // 单次取消订阅即可归零，证明前面重复 true 未重复加计数
            consumer.setSubscribed(false);
            if (producer.hasSubscribers())
                return fail("SpectrumShm duplicate setSubscribed leaked refcount");

            // 再次订阅后依赖析构自动退订
            consumer.setSubscribed(true);
            if (!producer.hasSubscribers())
                return fail("SpectrumShm re-subscribe failed");
        }

        if (producer.hasSubscribers())
            return fail("SpectrumShm destructor did not auto-unsubscribe");

        producer.destroy();
    }

    qInfo() << "[IpcSelfTest] All IPC & SpectrumShm checks passed";
    return true;
}
