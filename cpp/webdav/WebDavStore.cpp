// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
#include "WebDavStore.h"
#include "WebDavClient.h"
#include "AppSettings.h"
#include "daemon/ProcessMode.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"

#include <QCborArray>
#include <QScopedValueRollback>
#include <QUuid>

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincrypt.h>
#endif

namespace {

#ifdef Q_OS_WIN

// Windows DPAPI：绑当前用户，密文只能在同用户下解开
QString encryptText(const QString &plain)
{
    if (plain.isEmpty())
        return {};
    QByteArray raw = plain.toUtf8();
    DATA_BLOB src{ DWORD(raw.size()), reinterpret_cast<BYTE *>(raw.data()) };
    DATA_BLOB out{ 0, nullptr };
    if (!CryptProtectData(&src, L"QueMusic", nullptr, nullptr, nullptr, 0, &out))
        return {};
    const QByteArray cipher(reinterpret_cast<const char *>(out.pbData), int(out.cbData));
    LocalFree(out.pbData);
    return QString::fromLatin1(cipher.toBase64());
}

QString decryptText(const QString &cipher)
{
    if (cipher.isEmpty())
        return {};
    const QByteArray raw = QByteArray::fromBase64(cipher.toLatin1());
    DATA_BLOB src{ DWORD(raw.size()),
                   reinterpret_cast<BYTE *>(const_cast<char *>(raw.constData())) };
    DATA_BLOB out{ 0, nullptr };
    if (!CryptUnprotectData(&src, nullptr, nullptr, nullptr, nullptr, 0, &out))
        return {};
    const QString plain = QString::fromUtf8(reinterpret_cast<const char *>(out.pbData),
                                            int(out.cbData));
    LocalFree(out.pbData);
    return plain;
}

#else

// 其它平台暂无系统凭据库（Keychain 后续接），这里只是编码，避免明文直读
QString encryptText(const QString &plain)
{
    return plain.isEmpty() ? QString() : QString::fromLatin1(plain.toUtf8().toBase64());
}

QString decryptText(const QString &cipher)
{
    return cipher.isEmpty() ? QString()
                            : QString::fromUtf8(QByteArray::fromBase64(cipher.toLatin1()));
}

#endif

QString field(const QVariantMap &server, const char *key)
{
    return server.value(QLatin1String(key)).toString();
}

// 统一成 "scheme://host/path/"：缺 scheme 补 https，末尾补 '/'（PROPFIND 对目录更稳）
QString normalizeUrl(const QString &url)
{
    QString out = url.trimmed();
    if (out.isEmpty())
        return {};
    if (!out.contains(QStringLiteral("://")))
        out.prepend(QStringLiteral("https://"));
    if (!out.endsWith(QLatin1Char('/')))
        out.append(QLatin1Char('/'));
    return out;
}

// 加密失败必须让调用方中止落盘：以前静默写成空串，等于把密码丢了还当成有效配置
bool encryptPassword(const QString &password, QString *out)
{
    if (password.isEmpty()) {
        out->clear();
        return true;
    }
    const QString cipher = encryptText(password);
    if (cipher.isEmpty()) {
        qWarning() << "[webdav] 密码加密失败，已放弃保存该服务器";
        return false;
    }
    *out = cipher;
    return true;
}

} // namespace

WebDavStore::WebDavStore(QObject *parent)
    : QObject(parent)
{
    load();
    if (isUiClient()) {
        connect(IpcClient::instance(), &IpcClient::eventReceived, this,
                [this](const QString &event, const QCborMap &payload) {
                    if (event == IpcEvent::WebDavSync)
                        applySyncPayload(payload);
                });
    }
}

QVariantList WebDavStore::servers() const
{
    if (!m_publicDirty)
        return m_publicServers;
    m_publicServers = m_servers;
    for (QVariant &item : m_publicServers) {
        QVariantMap server = item.toMap();
        server.remove(QStringLiteral("password"));   // 凭据不进 QML
        item = server;
    }
    m_publicDirty = false;
    return m_publicServers;
}

void WebDavStore::load()
{
    m_servers = AppSettings::value(QStringLiteral("webdav"), QStringLiteral("servers")).toList();
    m_publicDirty = true;
}

void WebDavStore::save()
{
    m_publicDirty = true;                           // 配置变了，脱敏副本要重建
    m_authCacheId.clear();                          // 配置变了，缓存的鉴权头作废
    if (isUiClient()) {
        if (!m_applyingRemote) {
            IpcClient::instance()->notify(
                IpcMethod::WebDavSync,
                {{QStringLiteral("servers"), QCborArray::fromVariantList(m_servers)}});
        }
        return;
    }
    AppSettings::setValue(QStringLiteral("webdav"), QStringLiteral("servers"), m_servers);
    AppSettings::sync();
    if (isDaemon() && !m_applyingRemote) {
        emit syncChanged({{QStringLiteral("servers"), QCborArray::fromVariantList(m_servers)}});
    }
}

int WebDavStore::indexOf(const QString &id) const
{
    for (int i = 0; i < m_servers.size(); ++i) {
        if (field(m_servers.at(i).toMap(), "id") == id)
            return i;
    }
    return -1;
}

void WebDavStore::addServer(const QString &name, const QString &url, const QString &user,
                            const QString &password)
{
    const QString root = normalizeUrl(url);
    if (root.isEmpty())
        return;
    for (const QVariant &item : m_servers) {
        const QVariantMap server = item.toMap();
        if (field(server, "url") == root) {          // 同地址不重复添加
            updateServer(field(server, "id"), name, root, user, password);
            return;
        }
    }
    QVariantMap server;
    server.insert(QStringLiteral("id"), QUuid::createUuid().toString(QUuid::WithoutBraces));
    server.insert(QStringLiteral("name"), name.trimmed());
    server.insert(QStringLiteral("url"), root);
    server.insert(QStringLiteral("user"), user);
    QString cipher;
    if (!encryptPassword(password, &cipher))
        return;
    server.insert(QStringLiteral("password"), cipher);
    m_servers.append(server);
    save();
    emit serversChanged();
}

void WebDavStore::updateServer(const QString &id, const QString &name, const QString &url,
                               const QString &user, const QString &password)
{
    const int index = indexOf(id);
    const QString root = normalizeUrl(url);
    if (index < 0 || root.isEmpty())
        return;
    QVariantMap server = m_servers.at(index).toMap();
    server.insert(QStringLiteral("name"), name.trimmed());
    server.insert(QStringLiteral("url"), root);
    server.insert(QStringLiteral("user"), user);
    if (!password.isEmpty()) {   // 留空表示沿用原密码
        QString cipher;
        if (!encryptPassword(password, &cipher))
            return;
        server.insert(QStringLiteral("password"), cipher);
    }
    m_servers[index] = server;
    save();
    emit serversChanged();
}

void WebDavStore::removeServer(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0)
        return;
    m_servers.removeAt(index);
    save();
    emit serversChanged();
}

QString WebDavStore::authHeader(const QString &id) const
{
    if (!id.isEmpty() && m_authCacheId == id)
        return m_authCacheHeader;                       // 每请求都要用，避免反复 DPAPI 解密
    const int index = indexOf(id);
    if (index < 0)
        return {};
    const QVariantMap server = m_servers.at(index).toMap();
    const QString header = WebDavClient::basicAuth(field(server, "user"),
                                                   decryptText(field(server, "password")));
    m_authCacheId = id;
    m_authCacheHeader = header;
    return header;
}

QString WebDavStore::authHeaderOfUrl(const QString &url) const
{
    const QUrl target(url);
    if (target.host().isEmpty())
        return {};
    // 必须按 QUrl 分段比较：纯字符串前缀会让 dav-attacker/ 也命中 dav/ 的凭据
    const QString targetPath = target.path().isEmpty() ? QStringLiteral("/") : target.path();
    for (const QVariant &item : m_servers) {
        const QVariantMap server = item.toMap();
        const QUrl root(field(server, "url"));
        if (root.host().isEmpty() || root.host().compare(target.host(), Qt::CaseInsensitive) != 0)
            continue;
        const QString rootPath = root.path().isEmpty() ? QStringLiteral("/") : root.path();
        if (targetPath.startsWith(rootPath))
            return authHeader(field(server, "id"));
    }
    return {};
}

void WebDavStore::rememberSidecars(const QString &audioUrl, const QString &lyricsUrl,
                                   const QString &coverUrl)
{
    if (audioUrl.isEmpty())
        return;
    QVariantMap sidecars;
    sidecars.insert(QStringLiteral("lyricsUrl"), lyricsUrl);
    sidecars.insert(QStringLiteral("coverUrl"), coverUrl);
    if (m_sidecars.value(audioUrl) == sidecars)
        return;
    m_sidecars.insert(audioUrl, sidecars);

    if (!m_applyingRemote && (isUiClient() || isDaemon())) {
        QCborMap entries;
        entries.insert(audioUrl, QCborMap::fromVariantMap(sidecars));
        const QCborMap payload{{QStringLiteral("sidecars"), entries}};
        if (isUiClient())
            IpcClient::instance()->notify(IpcMethod::WebDavSync, payload);
        else
            emit syncChanged(payload);
    }
}

QVariantMap WebDavStore::sidecarsOf(const QString &audioUrl) const
{
    return m_sidecars.value(audioUrl);
}

void WebDavStore::testServer(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0) {
        emit testFinished(id, false, QStringLiteral("服务器不存在"));
        return;
    }
    if (!m_client)
        m_client = new WebDavClient(this);
    const QVariantMap server = m_servers.at(index).toMap();
    m_client->listDir(QUrl(field(server, "url")), authHeader(id),
                      [this, id](const QList<WebDavClient::Entry> &entries, const QString &error) {
                          emit testFinished(id, error.isEmpty(),
                                            error.isEmpty()
                                                ? QStringLiteral("连接成功，目录 %1 项").arg(entries.size())
                                                : error);
                      });
}

QString WebDavStore::lastDir(const QString &id) const
{
    if (id.isEmpty())
        return {};
    const auto it = m_lastDirs.constFind(id);
    if (it != m_lastDirs.constEnd())
        return it.value();
    return AppSettings::value(QStringLiteral("WebDav"), QStringLiteral("dir_") + id).toString();
}

void WebDavStore::rememberDir(const QString &id, const QString &url)
{
    if (id.isEmpty() || url.isEmpty())
        return;
    if (lastDir(id) == url)
        return;
    m_lastDirs.insert(id, url);
    if (isUiClient()) {
        if (!m_applyingRemote) {
            QCborMap dirs;
            dirs.insert(id, url);
            IpcClient::instance()->notify(IpcMethod::WebDavSync, {{QStringLiteral("dirs"), dirs}});
        }
        return;
    }
    const QString key = QStringLiteral("dir_") + id;
    AppSettings::setValue(QStringLiteral("WebDav"), key, url);
    if (isDaemon() && !m_applyingRemote) {
        QCborMap dirs;
        dirs.insert(id, url);
        emit syncChanged({{QStringLiteral("dirs"), dirs}});
    }
}

void WebDavStore::reloadFromDisk()
{
    const QVariantList prev = m_servers;
    load();
    m_authCacheId.clear();
    m_lastDirs.clear();
    if (m_servers != prev)
        emit serversChanged();
}

QCborMap WebDavStore::buildSyncPayload() const
{
    QCborMap payload;
    payload.insert(QStringLiteral("servers"), QCborArray::fromVariantList(m_servers));

    QCborMap sidecars;
    for (auto it = m_sidecars.cbegin(); it != m_sidecars.cend(); ++it)
        sidecars.insert(it.key(), QCborMap::fromVariantMap(it.value()));
    payload.insert(QStringLiteral("sidecars"), sidecars);

    QCborMap dirs;
    for (const QVariant &item : m_servers) {
        const QString id = field(item.toMap(), "id");
        if (id.isEmpty())
            continue;
        const QString dir = lastDir(id);
        if (!dir.isEmpty())
            dirs.insert(id, dir);
    }
    for (auto it = m_lastDirs.cbegin(); it != m_lastDirs.cend(); ++it) {
        if (!it.value().isEmpty())
            dirs.insert(it.key(), it.value());
    }
    payload.insert(QStringLiteral("dirs"), dirs);
    return payload;
}

void WebDavStore::applySyncPayload(const QCborMap &payload)
{
    const QScopedValueRollback<bool> guard(m_applyingRemote, true);

    if (payload.value(QStringLiteral("reloadFromDisk")).toBool(false))
        reloadFromDisk();

    if (payload.contains(QStringLiteral("servers"))
        && payload.value(QStringLiteral("servers")).isArray()) {
        const QVariantList incoming = payload.value(QStringLiteral("servers")).toArray().toVariantList();
        if (m_servers != incoming) {
            m_servers = incoming;
            m_publicDirty = true;
            m_authCacheId.clear();
            if (!isUiClient()) {
                AppSettings::setValue(QStringLiteral("webdav"), QStringLiteral("servers"), m_servers);
                AppSettings::sync();
            }
            emit serversChanged();
        }
    }

    if (payload.contains(QStringLiteral("sidecars"))
        && payload.value(QStringLiteral("sidecars")).isMap()) {
        if (payload.value(QStringLiteral("replaceSidecars")).toBool(false))
            m_sidecars.clear();
        const QCborMap sidecars = payload.value(QStringLiteral("sidecars")).toMap();
        for (auto it = sidecars.constBegin(); it != sidecars.constEnd(); ++it) {
            const QString audioUrl = it.key().toString();
            if (!audioUrl.isEmpty())
                m_sidecars.insert(audioUrl, it.value().toMap().toVariantMap());
        }
    }

    if (payload.contains(QStringLiteral("dirs"))
        && payload.value(QStringLiteral("dirs")).isMap()) {
        const QCborMap dirs = payload.value(QStringLiteral("dirs")).toMap();
        bool wroteDir = false;
        for (auto it = dirs.constBegin(); it != dirs.constEnd(); ++it) {
            const QString id = it.key().toString();
            const QString dirUrl = it.value().toString();
            if (id.isEmpty() || dirUrl.isEmpty())
                continue;
            m_lastDirs.insert(id, dirUrl);
            if (!isUiClient()) {
                AppSettings::setValue(QStringLiteral("WebDav"), QStringLiteral("dir_") + id, dirUrl);
                wroteDir = true;
            }
        }
        if (wroteDir)
            AppSettings::sync();
    }
}

QString WebDavStore::userOf(const QString &id) const
{
    const int index = indexOf(id);
    return index < 0 ? QString() : field(m_servers.at(index).toMap(), "user");
}
