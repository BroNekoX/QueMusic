// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// WebDAV 服务器配置与凭据：配置写 AppSettings，密码在 Windows 上用 DPAPI 加密后落盘
#pragma once

#include <QCborMap>
#include <QCoreApplication>
#include <QHash>
#include <QJSEngine>
#include <QObject>
#include <QQmlEngine>
#include <QVariantList>
#include <QtQml/qqml.h>

class WebDavStore : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(WebDav)
    QML_SINGLETON
    Q_PROPERTY(QVariantList servers READ servers NOTIFY serversChanged FINAL)

public:
    explicit WebDavStore(QObject *parent);
    static WebDavStore *create(QQmlEngine *, QJSEngine *)
    {
        if (s_instance)
            return s_instance;
        auto *store = new WebDavStore(QCoreApplication::instance());
        QQmlEngine::setObjectOwnership(store, QQmlEngine::CppOwnership);
        s_instance = store;
        return store;
    }
    static WebDavStore *instance() { return s_instance; }

    QVariantList servers() const;

    Q_INVOKABLE void addServer(const QString &name, const QString &url, const QString &user,
                               const QString &password);
    // 密码留空表示沿用原密码
    Q_INVOKABLE void updateServer(const QString &id, const QString &name, const QString &url,
                                  const QString &user, const QString &password);
    Q_INVOKABLE void removeServer(const QString &id);

    Q_INVOKABLE QString authHeader(const QString &id) const;
    // 按远端 URL 找所属服务器（播放时给引擎附鉴权头用）
    Q_INVOKABLE QString authHeaderOfUrl(const QString &url) const;
    // 远端曲目随行的歌词/封面 URL（列目录时记下，播放时随歌缓存）
    Q_INVOKABLE void rememberSidecars(const QString &audioUrl, const QString &lyricsUrl,
                                      const QString &coverUrl);
    Q_INVOKABLE QVariantMap sidecarsOf(const QString &audioUrl) const;
    Q_INVOKABLE QString userOf(const QString &id) const;

    // 测试连接：列一次根目录，结果走 testFinished
    Q_INVOKABLE void testServer(const QString &id);
    // 记住每台服务器上次浏览的目录
    Q_INVOKABLE QString lastDir(const QString &id) const;
    Q_INVOKABLE void rememberDir(const QString &id, const QString &url);

    // 多进程同步：重载磁盘配置、构建与合并同步载荷（服务器列表 / sidecars / 上次目录）
    void reloadFromDisk();
    QCborMap buildSyncPayload() const;
    void applySyncPayload(const QCborMap &payload);

signals:
    void serversChanged();
    void testFinished(const QString &id, bool ok, const QString &message);
    void syncChanged(const QCborMap &payload);

private:
    void load();
    void save();
    int indexOf(const QString &id) const;
    inline static WebDavStore *s_instance = nullptr;
    class WebDavClient *m_client = nullptr;
    QVariantList m_servers;
    // servers() 读得频繁：缓存剥掉密码的副本，配置变更时置脏
    mutable QVariantList m_publicServers;
    mutable bool m_publicDirty = true;
    QHash<QString, QVariantMap> m_sidecars;   // 会话内：音频 URL → {lyricsUrl, coverUrl}
    QHash<QString, QString> m_lastDirs;       // 会话内：服务器 id → 上次目录 URL
    bool m_applyingRemote = false;
    // 解密后的 Basic 头按服务器缓存（配置一变就失效）
    mutable QString m_authCacheId;
    mutable QString m_authCacheHeader;
};
