// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "ApiRpcHandler.h"

#include "AccountManager.h"
#include "AppSettings.h"
#include "Config.h"
#include "DownloadManager.h"
#include "MusicApiService.h"
#include "ipc/IpcProtocol.h"
#include "ipc/IpcServer.h"
#include "platform/media/MediaSession.h"
#include "webdav/WebDavStore.h"

#include <QCborArray>
#include <QCborValue>
#include <QColor>
#include <QList>
#include <QLocalSocket>
#include <QMetaObject>
#include <QMetaType>
#include <QUrl>
#include <QVariantMap>

ApiRpcHandler::ApiRpcHandler(MusicApiService *api,
                             DownloadManager *downloads,
                             AccountManager *account,
                             WebDavStore *webdav,
                             Config *config,
                             IpcServer *server,
                             MediaSession *mediaSession,
                             QObject *parent)
    : QObject(parent)
    , m_api(api)
    , m_downloads(downloads)
    , m_account(account)
    , m_webdav(webdav)
    , m_config(config)
    , m_server(server)
    , m_mediaSession(mediaSession)
{
    if (m_server) {
        connect(m_server, &IpcServer::requestReceived,
                this, &ApiRpcHandler::onRequestReceived);
    }

    wireApiSignals();
    wireDownloadSignals();
    wireAccountSignals();
    wireWebDavSignals();
    wireConfigSignals();
    wireMediaSessionSignals();
}

void ApiRpcHandler::setMediaSession(MediaSession *mediaSession)
{
    if (m_mediaSession == mediaSession)
        return;
    if (m_mediaSession)
        disconnect(m_mediaSession, nullptr, this, nullptr);
    m_mediaSession = mediaSession;
    wireMediaSessionSignals();
}

void ApiRpcHandler::wireApiSignals()
{
    if (!m_api)
        return;

    connect(m_api, &MusicApiService::lyricsDataChanged,
            this, &ApiRpcHandler::scheduleLyricsBroadcast);
    connect(m_api, &MusicApiService::lyricsTranslateChanged,
            this, &ApiRpcHandler::scheduleLyricsBroadcast);
    connect(m_api, &MusicApiService::sourcePluginsChanged, this, [this]() {
        if (!m_server || !m_api || m_server->clientCount() == 0)
            return;
        m_server->broadcastEvent(IpcEvent::ApiSourcePluginsChanged,
                                 m_api->buildSourcePluginsPayload());
    });
}

void ApiRpcHandler::wireDownloadSignals()
{
    if (!m_downloads)
        return;

    connect(m_downloads, &DownloadManager::remoteChangeReady, this,
            [this](const QCborMap &payload) {
                if (!m_server || m_server->clientCount() == 0)
                    return;
                m_server->broadcastEvent(IpcEvent::DownloadChanged, payload);
            });
}

void ApiRpcHandler::wireAccountSignals()
{
    if (!m_account)
        return;

    connect(m_account, &AccountManager::credentialsPersisted, this, [this]() {
        if (!m_server || m_server->clientCount() == 0)
            return;
        m_server->broadcastEvent(IpcEvent::AccountReload);
    });
}

void ApiRpcHandler::wireWebDavSignals()
{
    if (!m_webdav)
        return;

    connect(m_webdav, &WebDavStore::syncChanged, this, [this](const QCborMap &payload) {
        if (!m_server || m_server->clientCount() == 0)
            return;
        m_server->broadcastEvent(IpcEvent::WebDavSync, payload);
    });
}

void ApiRpcHandler::wireConfigSignals()
{
    if (!m_config)
        return;

    connect(m_config, &Config::optionChanged, this,
            [this](const QString &key, const QVariant &value) {
                if (!m_server || m_server->clientCount() == 0)
                    return;
                m_server->broadcastEvent(IpcEvent::ConfigChanged, {
                    {QStringLiteral("key"), key},
                    {QStringLiteral("value"), QCborValue::fromVariant(value)}
                });
            });
}

void ApiRpcHandler::wireMediaSessionSignals()
{
    if (!m_mediaSession)
        return;

    connect(m_mediaSession, &MediaSession::availableChanged,
            this, &ApiRpcHandler::broadcastMediaControls);
    connect(m_mediaSession, &MediaSession::enabledChanged,
            this, &ApiRpcHandler::broadcastMediaControls);
}

void ApiRpcHandler::sendSnapshots(QLocalSocket *client)
{
    if (!m_server || !client)
        return;

    if (m_config)
        m_server->sendEvent(client, IpcEvent::ConfigSnapshot, m_config->buildSnapshot());
    if (m_downloads)
        m_server->sendEvent(client, IpcEvent::DownloadSnapshot, m_downloads->buildSnapshot());
    if (m_api) {
        m_server->sendEvent(client, IpcEvent::ApiSourcePluginsChanged,
                            m_api->buildSourcePluginsPayload());
        m_server->sendEvent(client, IpcEvent::ApiLyricsChanged,
                            m_api->buildLyricsPayload());
    }
    if (m_webdav)
        m_server->sendEvent(client, IpcEvent::WebDavSync, m_webdav->buildSyncPayload());
    if (m_mediaSession)
        m_server->sendEvent(client, IpcEvent::AppMediaControlsChanged, buildMediaControlsPayload());
}

void ApiRpcHandler::onRequestReceived(QLocalSocket *client, qint64 id,
                                      const QString &method, const QCborMap &params)
{
    if (method.startsWith(QLatin1String("api."))) {
        handleApiRequest(client, id, method, params);
        return;
    }
    if (method.startsWith(QLatin1String("download."))) {
        handleDownloadRequest(client, id, method, params);
        return;
    }
    if (method.startsWith(QLatin1String("config."))) {
        handleConfigRequest(client, id, method, params);
        return;
    }
    if (method == IpcMethod::AccountReload) {
        if (!m_account) {
            respondError(client, id, QStringLiteral("AccountManager unavailable"));
            return;
        }
        m_account->reloadFromDisk();
        respondOk(client, id);
        return;
    }
    if (method == IpcMethod::WebDavSync) {
        if (!m_webdav) {
            respondError(client, id, QStringLiteral("WebDavStore unavailable"));
            return;
        }
        m_webdav->applySyncPayload(params);
        respondOk(client, id);
        return;
    }
    if (method == IpcMethod::AppSetMediaControlsEnabled) {
        handleMediaControlsRequest(client, id, params);
        return;
    }
}

void ApiRpcHandler::handleApiRequest(QLocalSocket *client, qint64 id,
                                     const QString &method, const QCborMap &params)
{
    if (!m_api) {
        respondError(client, id, QStringLiteral("MusicApiService unavailable"));
        return;
    }

    if (method == IpcMethod::ApiPlayOnline || method == IpcMethod::ApiDownloadOnline) {
        const QString hashFallback = params.value(QStringLiteral("hash")).toString();
        QString baseHash = params.value(QStringLiteral("baseHash")).toString();
        QString playHash = params.value(QStringLiteral("playHash")).toString();
        if (baseHash.isEmpty())
            baseHash = hashFallback;
        if (playHash.isEmpty())
            playHash = hashFallback;
        const int source = int(params.value(QStringLiteral("source")).toInteger(-1));
        const QVariantMap song = params.value(QStringLiteral("song")).toMap().toVariantMap();

        if (method == IpcMethod::ApiPlayOnline)
            m_api->playOnlineFromRemote(baseHash, playHash, source, song);
        else
            m_api->downloadOnlineFromRemote(baseHash, playHash, source, song);
        respondOk(client, id);
        return;
    }

    if (method == IpcMethod::ApiFindLocalLyrics) {
        const QString filePath = params.value(QStringLiteral("filePath")).toString();
        const QString title = params.value(QStringLiteral("title")).toString();
        const QString artist = params.value(QStringLiteral("artist")).toString();
        const int duration = int(params.value(QStringLiteral("duration")).toInteger(0));
        const int source = int(params.value(QStringLiteral("source")).toInteger(-1));

        if (params.value(QStringLiteral("readLocal")).toBool(false)) {
            const bool allowOnlineSearch = params.value(QStringLiteral("allowOnlineSearch")).toBool(true);
            m_api->readLocalLyricsAsync(filePath, title, artist, duration, allowOnlineSearch);
        } else {
            m_api->findLocalLyrics(filePath, title, artist, duration, source);
        }
        respondOk(client, id);
        return;
    }

    if (method == IpcMethod::ApiSetSourcePluginEnabled) {
        const int pluginId = int(params.value(QStringLiteral("id")).toInteger(0));
        const bool enabled = params.value(QStringLiteral("enabled")).toBool(false);
        m_api->setSourcePluginEnabled(pluginId, enabled);
        respondOk(client, id);
        return;
    }

    if (method == IpcMethod::ApiImportSourcePlugin) {
        const QString localFile = params.value(QStringLiteral("localFile")).toString();
        const QString pathStr = params.value(QStringLiteral("path")).toString();
        const QUrl url = !localFile.isEmpty() ? QUrl::fromLocalFile(localFile) : QUrl(pathStr);
        const QString err = m_api->importSourcePlugin(url);
        respondOk(client, id, {{QStringLiteral("error"), err}});
        return;
    }

    if (method == IpcMethod::ApiRemoveSourcePlugin) {
        const int pluginId = int(params.value(QStringLiteral("id")).toInteger(0));
        const QString err = m_api->removeSourcePlugin(pluginId);
        respondOk(client, id, {{QStringLiteral("error"), err}});
        return;
    }

    if (method == IpcMethod::ApiReloadSources) {
        m_api->reloadSources();
        respondOk(client, id);
        return;
    }

    respondError(client, id, QStringLiteral("Unknown api method: ") + method);
}

void ApiRpcHandler::handleDownloadRequest(QLocalSocket *client, qint64 id,
                                          const QString &method, const QCborMap &params)
{
    if (!m_downloads) {
        respondError(client, id, QStringLiteral("DownloadManager unavailable"));
        return;
    }

    if (method == IpcMethod::DownloadRetryTask) {
        m_downloads->retryTask(int(params.value(QStringLiteral("taskId")).toInteger(-1)));
        respondOk(client, id);
        return;
    }
    if (method == IpcMethod::DownloadRemoveTask) {
        m_downloads->removeTask(int(params.value(QStringLiteral("taskId")).toInteger(-1)));
        respondOk(client, id);
        return;
    }
    if (method == IpcMethod::DownloadSetDownloadPath) {
        m_downloads->setDownloadPath(params.value(QStringLiteral("path")).toString());
        respondOk(client, id);
        return;
    }

    respondError(client, id, QStringLiteral("Unknown download method: ") + method);
}

void ApiRpcHandler::handleConfigRequest(QLocalSocket *client, qint64 id,
                                        const QString &method, const QCborMap &params)
{
    if (!m_config) {
        respondError(client, id, QStringLiteral("Config unavailable"));
        return;
    }

    if (method == IpcMethod::ConfigSet) {
        const QString group = params.value(QStringLiteral("group")).toString();
        const QString key = params.value(QStringLiteral("key")).toString();
        if (key.isEmpty()) {
            respondError(client, id, QStringLiteral("Empty config key"));
            return;
        }
        // 非 Options 分组（如 Style / Plugins）：由 Daemon 独占写 QueMusic.ini，避免多进程写冲突
        if (!group.isEmpty() && group != QLatin1String("Options")) {
            if (params.value(QStringLiteral("remove")).toBool(false)) {
                AppSettings::remove(group, key);
                AppSettings::sync();
                if (group == QLatin1String("Style"))
                    emit styleOptionChanged(key);
                respondOk(client, id);
                return;
            }
            if (group == QLatin1String("Style") && key == QLatin1String("colorList")) {
                qRegisterMetaType<QList<QColor>>("QList<QColor>");
                QList<QColor> colors;
                const QCborArray arr = params.value(QStringLiteral("value")).toArray();
                colors.reserve(arr.size());
                for (const QCborValue &entry : arr) {
                    const QColor color(entry.toString());
                    if (color.isValid())
                        colors.append(color);
                }
                AppSettings::setValue(group, key, QVariant::fromValue(colors));
                AppSettings::sync();
                emit styleOptionChanged(key);
                respondOk(client, id);
                return;
            }
            AppSettings::setValue(group, key, params.value(QStringLiteral("value")).toVariant());
            AppSettings::sync();
            if (group == QLatin1String("Style"))
                emit styleOptionChanged(key);
            respondOk(client, id);
            return;
        }
        const bool applied = m_config->applyRemoteValue(key, params.value(QStringLiteral("value")).toVariant());
        if (!applied) {
            respondError(client, id, QStringLiteral("Unknown config key: ") + key);
            return;
        }
        respondOk(client, id);
        return;
    }

    if (method == IpcMethod::ConfigBatchSet) {
        const QCborMap values = params.value(QStringLiteral("values")).toMap();
        for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
            const QString key = it.key().toString();
            if (!key.isEmpty())
                m_config->applyRemoteValue(key, it.value().toVariant());
        }
        respondOk(client, id);
        return;
    }

    respondError(client, id, QStringLiteral("Unknown config method: ") + method);
}

void ApiRpcHandler::handleMediaControlsRequest(QLocalSocket *client, qint64 id, const QCborMap &params)
{
    if (!m_mediaSession) {
        respondError(client, id, QStringLiteral("MediaSession unavailable"));
        return;
    }

    const bool enabled = params.contains(QStringLiteral("enabled"))
                             ? params.value(QStringLiteral("enabled")).toBool(true)
                             : params.value(QStringLiteral("on")).toBool(true);
    m_mediaSession->setEnabled(enabled);
    respondOk(client, id, buildMediaControlsPayload());
}

void ApiRpcHandler::scheduleLyricsBroadcast()
{
    if (!m_server || !m_api || m_lyricsDirty)
        return;
    m_lyricsDirty = true;
    QMetaObject::invokeMethod(this, &ApiRpcHandler::flushLyricsBroadcast, Qt::QueuedConnection);
}

void ApiRpcHandler::flushLyricsBroadcast()
{
    m_lyricsDirty = false;
    if (!m_server || !m_api || m_server->clientCount() == 0)
        return;
    m_server->broadcastEvent(IpcEvent::ApiLyricsChanged, m_api->buildLyricsPayload());
}

QCborMap ApiRpcHandler::buildMediaControlsPayload() const
{
    if (!m_mediaSession)
        return {};
    return {
        {QStringLiteral("available"), m_mediaSession->available()},
        {QStringLiteral("enabled"), m_mediaSession->enabled()},
        {QStringLiteral("backendName"), m_mediaSession->backendName()}
    };
}

void ApiRpcHandler::broadcastMediaControls()
{
    if (!m_server || !m_mediaSession || m_server->clientCount() == 0)
        return;
    m_server->broadcastEvent(IpcEvent::AppMediaControlsChanged, buildMediaControlsPayload());
}

void ApiRpcHandler::respondOk(QLocalSocket *client, qint64 id, const QCborMap &payload)
{
    if (m_server && id != 0)
        m_server->sendResponse(client, id, true, payload);
}

void ApiRpcHandler::respondError(QLocalSocket *client, qint64 id, const QString &error)
{
    if (m_server && id != 0)
        m_server->sendResponse(client, id, false, {}, error);
}
