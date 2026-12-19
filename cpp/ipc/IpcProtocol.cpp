// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "IpcProtocol.h"

#include <QCborError>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QStandardPaths>
#include <QtEndian>
#include <cstring>

#if defined(Q_OS_UNIX)
#include <unistd.h>
#endif

namespace {

constexpr qsizetype kFrameHeaderBytes = 4;

#if defined(Q_OS_UNIX)
// macOS sockaddr_un.sun_path 上限 104 字节（含 NUL），留出安全余量
constexpr qsizetype kMaxUnixSocketPathBytes = 96;
#endif

QString shortHashHex(const QString &input, int hexChars = 12)
{
    const QByteArray digest = QCryptographicHash::hash(input.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QString::fromLatin1(digest.left(hexChars));
}

QString sanitizeToken(const QString &raw)
{
    QString out;
    out.reserve(raw.size());
    for (const QChar ch : raw) {
        if ((ch >= QLatin1Char('a') && ch <= QLatin1Char('z'))
            || (ch >= QLatin1Char('A') && ch <= QLatin1Char('Z'))
            || (ch >= QLatin1Char('0') && ch <= QLatin1Char('9'))
            || ch == QLatin1Char('-') || ch == QLatin1Char('_') || ch == QLatin1Char('.')) {
            out.append(ch);
        } else {
            out.append(QLatin1Char('_'));
        }
    }
    return out;
}

QString perUserId()
{
#if defined(Q_OS_WIN)
    const QString user = qEnvironmentVariable("USERNAME");
    const QString domain = qEnvironmentVariable("USERDOMAIN");
    QString identity = domain + QLatin1Char('/') + user;
    if (user.isEmpty())
        identity += QLatin1Char('/') + QDir::homePath();
    return shortHashHex(identity, 16);
#elif defined(Q_OS_UNIX)
    return QString::number(static_cast<qulonglong>(::getuid()));
#else
    return shortHashHex(QDir::homePath(), 12);
#endif
}

#if defined(Q_OS_UNIX)
QString unixRuntimeDir()
{
    QString dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (!dir.isEmpty()) {
        // 去掉尾部斜杠避免双斜杠占字节数
        while (dir.size() > 1 && dir.endsWith(QLatin1Char('/')))
            dir.chop(1);
        if (QDir(dir).exists() || QDir().mkpath(dir))
            return dir;
    }
    return QStringLiteral("/tmp");
}
#endif

} // namespace

QString ipcServerName()
{
    const QString overrideName = qEnvironmentVariable("QUEMUSIC_IPC_NAME").trimmed();

#if defined(Q_OS_WIN)
    if (!overrideName.isEmpty()) {
        QString token = sanitizeToken(overrideName);
        if (token.size() > 48)
            token = shortHashHex(overrideName, 16);
        return QStringLiteral("quemusic-daemon-%1").arg(token);
    }
    return QStringLiteral("quemusic-daemon-%1").arg(perUserId());
#elif defined(Q_OS_UNIX)
    if (!overrideName.isEmpty() && overrideName.startsWith(QLatin1Char('/'))) {
        if (overrideName.toUtf8().size() <= kMaxUnixSocketPathBytes)
            return overrideName;
        return QStringLiteral("/tmp/qm-%1.sock").arg(shortHashHex(overrideName, 12));
    }

    const QString tag = overrideName.isEmpty() ? perUserId() : sanitizeToken(overrideName);
    const QString fileName = QStringLiteral("qm-%1.sock").arg(tag);

    const QString runtimeDir = unixRuntimeDir();
    const QString candidate = runtimeDir + QLatin1Char('/') + fileName;
    if (candidate.toUtf8().size() <= kMaxUnixSocketPathBytes)
        return candidate;

    const QString tmpCandidate = QStringLiteral("/tmp/") + fileName;
    if (tmpCandidate.toUtf8().size() <= kMaxUnixSocketPathBytes)
        return tmpCandidate;

    return QStringLiteral("/tmp/qm-%1.sock").arg(shortHashHex(tag, 12));
#else
    const QString tag = overrideName.isEmpty() ? perUserId() : sanitizeToken(overrideName);
    return QStringLiteral("quemusic-daemon-%1").arg(tag);
#endif
}

QString spectrumShmKey()
{
    const QString overrideName = qEnvironmentVariable("QUEMUSIC_IPC_NAME").trimmed();
    const QString base = QStringLiteral("qm-spec-%1").arg(perUserId());
    if (overrideName.isEmpty())
        return base;
    // 用短哈希作后缀，避免路径分隔符与平台共享内存键长度限制
    return QStringLiteral("%1-%2").arg(base, shortHashHex(overrideName, 12));
}

QByteArray encodeFrame(const QCborMap &msg)
{
    const QByteArray payload = QCborValue(msg).toCbor();
    if (payload.isEmpty() || static_cast<quint64>(payload.size()) > kMaxFrameBytes) {
        qWarning() << "[IpcProtocol] Refusing to encode frame of invalid size:" << payload.size();
        return {};
    }

    QByteArray frame;
    frame.resize(kFrameHeaderBytes + payload.size());
    qToBigEndian<quint32>(static_cast<quint32>(payload.size()), frame.data());
    std::memcpy(frame.data() + kFrameHeaderBytes, payload.constData(), static_cast<size_t>(payload.size()));
    return frame;
}

bool tryDecodeFrame(QByteArray &buffer, QCborMap &out, bool *protocolError)
{
    if (protocolError)
        *protocolError = false;

    if (buffer.size() < kFrameHeaderBytes)
        return false;

    const quint32 frameLen = qFromBigEndian<quint32>(buffer.constData());
    if (frameLen == 0 || frameLen > kMaxFrameBytes) {
        if (protocolError)
            *protocolError = true;
        buffer.clear();
        return false;
    }

    const qsizetype totalLen = kFrameHeaderBytes + static_cast<qsizetype>(frameLen);
    if (buffer.size() < totalLen)
        return false;

    QCborParserError parseError{};
    const QCborValue value = QCborValue::fromCbor(
        buffer.constData() + kFrameHeaderBytes,
        static_cast<qsizetype>(frameLen),
        &parseError);
    buffer.remove(0, totalLen);

    if (parseError.error != QCborError::NoError || !value.isMap()) {
        if (protocolError)
            *protocolError = true;
        return false;
    }

    out = value.toMap();
    return true;
}

QCborMap makeRequest(qint64 id, const QString &method, const QCborMap &params)
{
    QCborMap msg;
    msg.insert(IpcField::Type, IpcType::Request);
    msg.insert(IpcField::Id, id);
    msg.insert(IpcField::Method, method);
    msg.insert(IpcField::Payload, params);
    return msg;
}

QCborMap makeNotify(const QString &method, const QCborMap &params)
{
    QCborMap msg;
    msg.insert(IpcField::Type, IpcType::Request);
    msg.insert(IpcField::Method, method);
    msg.insert(IpcField::Payload, params);
    return msg;
}

QCborMap makeResponse(qint64 id, bool ok, const QCborMap &payload, const QString &err)
{
    QCborMap msg;
    msg.insert(IpcField::Type, IpcType::Response);
    msg.insert(IpcField::Id, id);
    msg.insert(IpcField::Ok, ok);
    msg.insert(IpcField::Payload, payload);
    if (!err.isEmpty())
        msg.insert(IpcField::Error, err);
    return msg;
}

QCborMap makeEvent(const QString &event, const QCborMap &payload)
{
    QCborMap msg;
    msg.insert(IpcField::Type, IpcType::Event);
    msg.insert(IpcField::Method, event);
    msg.insert(IpcField::Payload, payload);
    return msg;
}
