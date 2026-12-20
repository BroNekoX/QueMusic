// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "MusicApiService.h"

#include "AppSettings.h"

#include "ApiActions.h"
#include "ApiCommon.h"
#include "ApiResultRouter.h"
#include "platform/BilibiliApi.h"
#include "platform/KugouApi.h"
#include "LocalMedia.h"
#include "MvProxy.h"
#include "LyricTimeline.h"
#include "platform/NeteaseCloudApi.h"
#include "platform/QQMusicApi.h"
#include "platform/SpotifyApi.h"
#include "platform/AppleMusicApi.h"
#include "PlaybackCoordinator.h"
#include "QualityHashCache.h"
#include "SelfCheck.h"
#include "daemon/ProcessMode.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "playback/Playback.h"
#include "sources/ScriptSourceHost.h"

#include "../cpp/AccountManager.h"
#include "Config.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QJSEngine>
#include <QQmlEngine>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QVariant>

#include <algorithm>

namespace {
constexpr int kRequestWatchdogMs = 20000;
constexpr int kLyricTickMs = 320;

QString appConfigPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
           + "/BroNekoX";
}

bool sourceSupportsMv(int source)
{
    return source == ApiSource::Kugou || source == ApiSource::Netease
        || source == ApiSource::Bilibili || source == ApiSource::QQMusic
        || source >= ApiSource::PluginBase;
}
} // namespace

AccountManager *MusicApiService::s_accountManager = nullptr;
MusicApiService *MusicApiService::s_instance = nullptr;

MusicApiService *MusicApiService::create(QQmlEngine *qmlEngine, QJSEngine *jsEngine)
{
    Q_UNUSED(qmlEngine)
    Q_UNUSED(jsEngine)

    if (s_instance)
        return s_instance;

    auto *service = new MusicApiService(QCoreApplication::instance());
    QQmlEngine::setObjectOwnership(service, QQmlEngine::CppOwnership);
    service->setAccountManager(s_accountManager);
    s_instance = service;
    Playback::notifyApiReady(service);
    return service;
}

MusicApiService *MusicApiService::instance()
{
    return s_instance;
}

void MusicApiService::setSharedAccountManager(AccountManager *am)
{
    s_accountManager = am;
}

MusicApiService::MusicApiService(QObject *parent)
    : QObject(parent)
{
    m_qualityCache = std::make_unique<QualityHashCache>(this);
    m_localMedia = std::make_unique<LocalMedia>(this);
    if (!isDaemon())
        m_mvProxy = std::make_unique<MvProxy>(this);
    m_kugou = std::make_unique<KugouApi>(this);
    m_netease = std::make_unique<NeteaseCloudApi>(this);
    m_bilibili = std::make_unique<BilibiliApi>(this);
    m_qq = std::make_unique<QQMusicApi>(this);
    m_spotify = std::make_unique<SpotifyApi>(this);
    m_apple = std::make_unique<AppleMusicApi>(this);
    if (!isUiClient())
        m_scripts = std::make_unique<ScriptSourceHost>(this);

    OnlineModels models;
    models.searchResults = &m_searchSongsResults;
    models.newSongs = &m_newSongs;
    models.recommendSongs = &m_recommendSongs;
    models.musicPlaylists = &m_musicPlaylists;
    models.playlistMenu = &m_allPlaylistMenu;
    models.playlistSongs = &m_playlistSong;
    models.hotPlaylists = &m_hotPlayLists;
    models.recommendPlaylists = &m_recommendPlaylists;
    models.hotlistMenu = &m_getHotlistMenu;
    models.musicToplist = &m_musicToplist;
    models.toplistList = &m_toplistList;
    models.singers = &m_singerList;
    models.personalFm = &m_personalFm;
    models.personalRadar = &m_personalRadar;
    models.comments = &m_comments;
    models.userPlaylists = &m_userPlaylists;
    models.userFavoriteSongs = &m_userFavoriteSongs;
    models.followedArtists = &m_followedArtists;

    m_router = std::make_unique<ApiResultRouter>(models, m_qualityCache.get(), this);
    m_playback = std::make_unique<PlaybackCoordinator>(m_qualityCache.get(), this);

    m_registry.map(ApiSource::Kugou, m_kugou.get());
    m_registry.map(ApiSource::Netease, m_netease.get());
    m_registry.map(ApiSource::Bilibili, m_bilibili.get());
    m_registry.map(ApiSource::QQMusic, m_qq.get());
    m_registry.map(ApiSource::Spotify, m_spotify.get());
    m_registry.map(ApiSource::AppleMusic, m_apple.get());

    connect(m_kugou.get(), &KugouApi::resultReady, this, &MusicApiService::handleResult);
    connect(m_netease.get(), &NeteaseCloudApi::resultReady, this, &MusicApiService::handleResult);
    connect(m_bilibili.get(), &BilibiliApi::resultReady, this, &MusicApiService::handleResult);
    connect(m_qq.get(), &QQMusicApi::resultReady, this, &MusicApiService::handleResult);
    connect(m_spotify.get(), &SpotifyApi::resultReady, this, &MusicApiService::handleResult);
    connect(m_apple.get(), &AppleMusicApi::resultReady, this, &MusicApiService::handleResult);
    if (m_scripts) {
        connect(m_scripts.get(), &ScriptSourceHost::resultReady, this, &MusicApiService::handleResult);
        connect(m_scripts.get(), &ScriptSourceHost::pluginsChanged, this, [this] {
            rebuildSources();
            refreshSourcePlugins();
        });
    }

    connect(m_router.get(), &ApiResultRouter::commentsHasMoreChanged, this,
            &MusicApiService::setCommentsHasMore);
    connect(m_router.get(), &ApiResultRouter::personalFallbackWarning, this,
            [this](const QString &text) { emit warned(text, 2); });
    connect(m_router.get(), &ApiResultRouter::musicInfoReady, m_playback.get(),
            &PlaybackCoordinator::handleMusicInfo);
    connect(m_router.get(), &ApiResultRouter::lyricInfoReady, m_playback.get(),
            &PlaybackCoordinator::handleLyricInfo);
    connect(m_router.get(), &ApiResultRouter::lyricSearchReady, m_playback.get(),
            &PlaybackCoordinator::handleLyricSearchResult);
    connect(m_router.get(), &ApiResultRouter::mvInfoReady, this,
            &MusicApiService::handleMvInfo);
    connect(m_router.get(), &ApiResultRouter::mvCandidatesReady, this,
            &MusicApiService::handleMvCandidates);

    connect(m_playback.get(), &PlaybackCoordinator::urlplay, this, &MusicApiService::urlplay);
    connect(m_playback.get(), &PlaybackCoordinator::playUrlReady, this,
            &MusicApiService::playUrlReady);
    connect(m_playback.get(), &PlaybackCoordinator::playFailed, this,
            &MusicApiService::playFailed);
    connect(m_playback.get(), &PlaybackCoordinator::warned, this, &MusicApiService::warned);
    connect(m_playback.get(), &PlaybackCoordinator::localLyricsReady, this,
            &MusicApiService::localLyricsReady);
    connect(m_playback.get(), &PlaybackCoordinator::localLyricsFailed, this,
            &MusicApiService::localLyricsFailed);
    connect(m_playback.get(), &PlaybackCoordinator::lyricsReady, this,
            [this](const QVariantList &lyrics, const QVariantList &translate) {
                setLyricsData(lyrics);
                setLyricsTranslate(translate);
            });
    connect(m_playback.get(), &PlaybackCoordinator::lyricRequested, this,
            [this](const QString &hash, int duration, int source) {
                send(ApiAction::LyricInfo,
                     QVariantMap{{ApiArg::Hash, hash}, {ApiArg::Duration, duration}},
                     source, false);
            });
    connect(m_playback.get(), &PlaybackCoordinator::searchRequested, this,
            [this](const QString &action, const QVariantMap &args, int source) {
                send(action, args, source, true);
            });
    connect(m_playback.get(), &PlaybackCoordinator::lowQualityRequested, this,
            [this](const QString &hash, int source) {
                requestMusicInfoAtQuality(hash, 0, source, 0, true);
            });
    connect(m_playback.get(), &PlaybackCoordinator::downloadRequested, this,
            [this](const QString &url, const QString &fileName, const QVariantMap &meta) {
                m_downloader.addDownload(url, fileName, meta);
            });

    connect(m_localMedia.get(), &LocalMedia::metadataReady, this,
            &MusicApiService::localMetadataReady);
    connect(m_localMedia.get(), &LocalMedia::metadataSaved, this,
            &MusicApiService::localMetadataSaved);
    connect(&m_downloader, &DownloadManager::downloadPathChanged, this,
            &MusicApiService::downloadPathChanged);
    connect(this, &MusicApiService::songFilterChanged, this,
            [this] { m_router->setSongFilter(m_songFilter); });

    Config *config = Config::instance();
    m_source = config->mainMusicSource();
    m_soundQuality = qBound(0, config->soundQuality(), 3);
    m_downloader.setDownloadPath(config->downloadFolder());
    if (m_playback) {
        m_playback->setDefaultSource(m_source);
        m_playback->setSoundQuality(m_soundQuality);
    }
    connect(config, &Config::mainMusicSourceChanged, this, [this, config] {
        const int source = config->mainMusicSource();
        if (m_source == source)
            return;
        m_source = source;
        if (m_playback)
            m_playback->setDefaultSource(source);
        emit songSourceChanged();
    });
    connect(config, &Config::soundQualityChanged, this, [this, config] {
        const int quality = qBound(0, config->soundQuality(), 3);
        if (m_soundQuality == quality)
            return;
        m_soundQuality = quality;
        if (m_playback)
            m_playback->setSoundQuality(quality);
        refreshCredentials();
        emit soundQualityChanged();
    });
    connect(config, &Config::downloadFolderChanged, this, [this, config] {
        m_downloader.setDownloadPath(config->downloadFolder());
    });

    if (isUiClient()) {
        connect(IpcClient::instance(), &IpcClient::eventReceived, this,
                &MusicApiService::onIpcEvent);
    }

    const QString sourcesDir = appConfigPath() + "/QueMusic/sources";
    m_sourcesDir = sourcesDir;
    QDir().mkpath(sourcesDir);
    if (m_scripts)
        m_scripts->setPluginDir(sourcesDir);
    rebuildSources();
    if (m_scripts)
        m_scripts->reload();
    refreshCredentials();

    m_requestWatchdog.setSingleShot(true);
    m_requestWatchdog.setInterval(kRequestWatchdogMs);
    connect(&m_requestWatchdog, &QTimer::timeout, this, [this] {
        if (m_pendingRequests == 0)
            return;
        qWarning() << "[api]" << m_pendingRequests
                   << "个请求超过" << kRequestWatchdogMs / 1000 << "秒没有回结果，强制结束加载态";
        m_pendingRequests = 0;
        m_pendingByAction.clear();
        setLoadState(false);
    });

    m_lyricTimer.setInterval(kLyricTickMs);
    m_lyricTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_lyricTimer, &QTimer::timeout, this, &MusicApiService::advanceLyricIndex);
}

MusicApiService::~MusicApiService()
{
    if (s_instance == this)
        s_instance = nullptr;
    // 两者持有模型指针，必须先于模型成员析构
    m_router.reset();
    m_playback.reset();
}

void MusicApiService::setAccountManager(AccountManager *am)
{
    if (m_account == am)
        return;
    if (m_account)
        disconnect(m_account, nullptr, this, nullptr);

    m_account = am;
    if (m_account) {
        connect(m_account, &AccountManager::neteaseLoginChanged, this,
                &MusicApiService::refreshAccountState);
        connect(m_account, &AccountManager::kugouLoginChanged, this,
                &MusicApiService::refreshAccountState);
        connect(m_account, &AccountManager::spotifyLoginChanged, this, [this] {
            refreshCredentials();
            if (!m_account->isSpotifyLoggedIn() && m_source == ApiSource::Spotify) setSongSource(ApiSource::Kugou);
        });
        connect(m_account, &AccountManager::appleLoginChanged, this, [this] {
            refreshCredentials();
            if (!m_account->isAppleLoggedIn() && m_source == ApiSource::AppleMusic) setSongSource(ApiSource::Kugou);
        });
        connect(m_account, &AccountManager::bilibiliLoginChanged, this,
                &MusicApiService::refreshCredentials);
        connect(m_account, &AccountManager::qqLoginChanged, this,
                &MusicApiService::refreshCredentials);
    }
    refreshAccountState();
}

void MusicApiService::refreshAccountState()
{
    refreshCredentials();
    if (m_playback)
        m_playback->setKugouLoggedIn(m_account && m_account->isKugouLoggedIn());
}

void MusicApiService::refreshCredentials()
{
    m_credentials.clear();

    if (m_account) {
        SourceCredentials kugou;
        kugou.cookie = m_account->kugouCookie();
        kugou.deviceMid = m_account->kugouMid();
        kugou.deviceDfid = m_account->kugouDfid();
        kugou.loggedIn = m_account->isKugouLoggedIn();
        kugou.quality = m_soundQuality;
        m_credentials.insert(ApiSource::Kugou, kugou);

        SourceCredentials netease;
        netease.cookie = m_account->neteaseApiCookie();
        netease.loggedIn = m_account->isNeteaseLoggedIn();
        netease.quality = m_soundQuality;
        m_credentials.insert(ApiSource::Netease, netease);

        SourceCredentials spotify;
        spotify.cookie = m_account->spotifyCookie();
        spotify.accessToken = m_account->spotifyAccessToken();
        spotify.loggedIn = m_account->isSpotifyLoggedIn();
        spotify.quality = m_soundQuality;
        m_credentials.insert(ApiSource::Spotify, spotify);

        SourceCredentials bilibili;
        bilibili.cookie = m_account->bilibiliCookie();
        bilibili.loggedIn = m_account->isBilibiliLoggedIn();
        bilibili.quality = m_soundQuality;
        m_credentials.insert(ApiSource::Bilibili, bilibili);

        SourceCredentials qq;
        qq.cookie = m_account->qqCookie();
        qq.loggedIn = m_account->isQQLoggedIn();
        qq.quality = m_soundQuality;
        m_credentials.insert(ApiSource::QQMusic, qq);

        SourceCredentials apple;
        apple.cookie = m_account->appleUserToken();
        apple.accessToken = m_account->appleDeveloperToken();
        apple.loggedIn = m_account->isAppleLoggedIn();
        apple.quality = m_soundQuality;
        m_credentials.insert(ApiSource::AppleMusic, apple);
    }

    SourceCredentials fallback;
    fallback.quality = m_soundQuality;

    QSet<MusicSource *> applied;
    for (int id : m_registry.ids()) {
        MusicSource *source = m_registry.source(id);
        if (!source || applied.contains(source))
            continue;
        applied.insert(source);
        source->applyCredentials(m_credentials.value(id, fallback));
    }
}

void MusicApiService::setSongSource(int source)
{
    if (source == ApiSource::Spotify && (!m_account || !m_account->isSpotifyLoggedIn())) {
        emit warned("请先登录 Spotify", 2);
        return;
    }
    if (source == ApiSource::AppleMusic && (!m_account || !m_account->isAppleLoggedIn())) {
        emit warned("请先登录 Apple Music", 2);
        return;
    }
    if (source < ApiSource::PluginBase && !m_registry.contains(source)) {
        qWarning() << "[api] 无效音源，回退酷狗:" << source;
        source = ApiSource::Kugou;
    }
    if (m_source != source) {
        m_source = source;
        Config::instance()->set_mainMusicSource(source);
        if (m_playback)
            m_playback->setDefaultSource(source);
        emit songSourceChanged();
    }
}

void MusicApiService::setDownloadPath(const QString &path)
{
    Config::instance()->set_downloadFolder(path);
}

void MusicApiService::setSoundQuality(int quality)
{
    const int bounded = qBound(0, quality, 3);
    if (m_soundQuality != bounded) {
        m_soundQuality = bounded;
        Config::instance()->set_soundQuality(bounded);
        m_playback->setSoundQuality(bounded);
        refreshCredentials();
        emit soundQualityChanged();
    }
}

int MusicApiService::resolveSource(int source) const
{
    return source < 0 ? m_source : source;
}

int MusicApiService::sourceIdAt(int index) const
{
    return index >= 0 && index < m_sourceIds.size() ? m_sourceIds.at(index).toInt() : m_source;
}

QString MusicApiService::sourceNameOf(int source) const
{
    const int index = m_sourceIds.indexOf(QVariant(source));
    return index >= 0 && index < m_sourceNames.size() ? m_sourceNames.at(index) : QString();
}

QVariantMap MusicApiService::selfCheck() const
{
    SelfCheckContext context;
    context.sources = m_sourceList;
    context.sourceIds = m_sourceIds;
    context.sourceNames = m_sourceNames;
    context.plugins = m_scripts ? m_scripts->plugins() : m_remoteSourcePlugins;
    context.registry = &m_registry;
    context.qualityCache = m_qualityCache.get();
    context.currentSource = m_source;
    context.pendingRequests = m_pendingRequests;
    context.lyricTimesSorted = std::is_sorted(m_lyricTimes.cbegin(), m_lyricTimes.cend());
    return ApiSelfCheck::run(context);
}

void MusicApiService::rebuildSources()
{
    rebuildPluginMappings();

    auto builtin = [](int id, const QString &name) {
        return QVariantMap{{"id", id}, {"name", name}, {"plugin", false}};
    };
    QVariantList list{builtin(ApiSource::Kugou, QStringLiteral("酷狗音乐")),
                      builtin(ApiSource::Netease, QStringLiteral("网易云音乐")),
                      builtin(ApiSource::Bilibili, QStringLiteral("哔哩哔哩")),
                      builtin(ApiSource::QQMusic, QStringLiteral("QQ音乐")),
                      builtin(ApiSource::Spotify, "Spotify"),
                      builtin(ApiSource::AppleMusic, "Apple Music")};

    m_sourceList = list;
    m_sourceNames.clear();
    m_sourceIds.clear();
    m_sourceNames.reserve(list.size());
    m_sourceIds.reserve(list.size());
    for (const QVariant &entry : list) {
        const QVariantMap info = entry.toMap();
        m_sourceNames.append(info.value("name").toString());
        m_sourceIds.append(info.value("id").toInt());
    }

    refreshCredentials();
    emit sourcesChanged();
}

void MusicApiService::rebuildPluginMappings()
{
    for (int id : std::as_const(m_pluginSourceIds))
        m_registry.unmap(id);
    m_pluginSourceIds.clear();

    if (!m_scripts)
        return;

    const QVariantList plugins = m_scripts->plugins();
    m_pluginSourceIds.reserve(plugins.size());
    for (const QVariant &entry : plugins) {
        const int id = entry.toMap().value("id").toInt();
        if (id <= 0) continue;
        m_registry.map(id, m_scripts.get());
        m_pluginSourceIds.append(id);
    }
}

void MusicApiService::reloadSources()
{
    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::ApiReloadSources);
        return;
    }
    if (m_scripts)
        m_scripts->reload();
}

void MusicApiService::send(const QString &action, const QVariantMap &args, int source,
                           bool tracked)
{
    sendResolved(action, args, resolveSource(source), tracked);
}

void MusicApiService::sendResolved(const QString &action, const QVariantMap &args,
                                   int resolvedSource, bool tracked)
{
    if (tracked)
        beginRequest(action);

    if (ApiAction::isAccountAction(action) && ApiSource::isBuiltin(resolvedSource)
        && !m_credentials.value(resolvedSource).loggedIn) {
        emit warned(QStringLiteral("请先登录%1").arg(sourceNameOf(resolvedSource)), 2);
        m_router->route(action, ApiCommon::listResult({}), resolvedSource);
        if (tracked)
            endRequest(action);
        return;
    }

    MusicSource *provider = m_registry.source(resolvedSource);
    if (!provider) {
        qWarning() << "[api] 音源不可用:" << resolvedSource << "action:" << action;
        if (tracked) endRequest(action);
        return;
    }

    // 同一请求在途时丢弃重复（页面反复进出、滚动抖动）
    const QString prefix = action + QLatin1Char('|') + QString::number(resolvedSource) + QLatin1Char('|');
    QStringList argParts;
    for (auto it = args.cbegin(); it != args.cend(); ++it)
        argParts << it.key() + QLatin1Char('=') + it.value().toString();
    argParts.sort();
    const QString key = prefix + QString::number(qHash(argParts.join(QLatin1Char('&'))));
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_inflight.value(key, 0) > now - 3000) {
        if (tracked)
            endRequest(action);
        return;
    }
    if (m_inflight.size() > 64)
        m_inflight.clear();
    m_inflight.insert(key, now);

    provider->request(resolvedSource, action, args);
}

void MusicApiService::search(const QString &action, const QVariantMap &args, int source)
{
    if (const auto request = m_searchRequests.submit(action, args, source))
        dispatchSearch(*request);
}

void MusicApiService::dispatchSearch(const SearchRequests::Request &request)
{
    beginRequest(request.action);
    if (MusicSource *provider = m_registry.source(request.source))
        provider->request(request.source, request.action, request.args);
    else
        handleResult(request.action, ApiCommon::listResult({}), request.source);
}

void MusicApiService::searchSongs(const QString &keyword, int type, int page, int pageSize,
                                  int source)
{
    search(ApiAction::SearchSongs, {{ApiArg::Keyword, keyword}, {ApiArg::Type, type},
           {ApiArg::Page, qMax(1, page)}, {ApiArg::PageSize, pageSize}}, resolveSource(source));
}

void MusicApiService::searchMvs(const QString &keyword, int page, int pageSize, int source)
{
    const int resolved = resolveSource(source);
    if (keyword.trimmed().isEmpty() || !sourceSupportsMv(resolved)) {
        if (page <= 1)
            m_searchRequests.invalidate();
        if (keyword.trimmed().isEmpty())
            return;
        emit warned(QStringLiteral("%1 暂不支持 MV，试试酷狗 / 网易云 / QQ音乐 / 哔哩哔哩")
                        .arg(sourceNameOf(resolved)),
                    2);
        return;
    }
    search(ApiAction::SearchMvs,
           {{ApiArg::Keyword, keyword}, {ApiArg::Page, qMax(1, page)},
            {ApiArg::PageSize, qBound(1, pageSize, 50)}}, resolved);
}

QVariantMap MusicApiService::pickBestMv(const QVariantList &items, const QString &title,
                                        const QString &artist)
{
    if (items.isEmpty())
        return {};

    static const QRegularExpression separators(QStringLiteral("[/、,，&;；]"));
    const QString wantTitle = title.trimmed().toLower();
    const QString wantArtist = artist.split(separators).first().trimmed().toLower();

    QVariantMap best;
    int bestScore = -1;
    for (const QVariant &entry : items) {
        const QVariantMap item = entry.toMap();
        if (item.value(ApiCommon::kHash).toString().isEmpty())
            continue;
        const QString itemTitle = item.value(ApiCommon::kTitle).toString().trimmed().toLower();
        const QString itemArtist = item.value(ApiCommon::kArtist).toString().trimmed().toLower();
        int score = 0;
        if (!wantTitle.isEmpty() && !itemTitle.isEmpty()) {
            if (itemTitle == wantTitle)
                score += 8;
            else if (itemTitle.contains(wantTitle) || wantTitle.contains(itemTitle))
                score += 5;
        }
        if (!wantArtist.isEmpty() && !itemArtist.isEmpty()) {
            if (itemArtist == wantArtist)
                score += 6;
            else if (itemArtist.contains(wantArtist) || wantArtist.contains(itemArtist))
                score += 3;
        }
        if (score > bestScore) {
            bestScore = score;
            best = item;
        }
    }
    return best;
}

void MusicApiService::setMv(const QVariantMap &mv, int source)
{
    m_mvCurrent = mv;
    m_mvSource = source;
    m_mvTitle = mv.value(ApiCommon::kTitle).toString();
    m_mvArtist = mv.value(ApiCommon::kArtist).toString();
    m_mvCover = ApiCommon::httpsUrl(mv.value(ApiCommon::kCover).toString())
                    .replace(QLatin1String("{size}"), QStringLiteral("480"));
    emit mvMetaChanged();
}

bool MusicApiService::playMv(const QVariantMap &mv, int source)
{
    if (mv.isEmpty())
        return false;

    const QVariant itemSource = mv.value(QStringLiteral("source"));
    int resolved = source >= 0 ? source
                               : (itemSource.isValid() ? itemSource.toInt() : m_source);
    if (resolved < 0)
        resolved = m_source;
    if (!m_registry.contains(resolved)) {
        emit warned(QStringLiteral("音源不可用"), 2);
        return false;
    }

    if (source < 0)
        m_mvSwitching = false;
    if (!m_mvSwitching) {
        m_mvSearchTitle = mv.value(ApiCommon::kTitle).toString();
        m_mvSearchArtist = mv.value(ApiCommon::kArtist).toString();
    }

    setMv(mv, resolved);
    m_mvUrl.clear();
    m_mvError.clear();
    emit mvUrlChanged();
    emit mvErrorChanged();
    emit mvReady();

    if (!sourceSupportsMv(resolved)) {
        failMv(QStringLiteral("%1 暂不支持 MV 播放").arg(sourceNameOf(resolved)));
        return true;
    }

    if (itemSource.isValid() && itemSource.toInt() == resolved) {
        resolveMv();
        return true;
    }

    m_mvSwitching = true;
    m_mvLoading = true;
    emit mvLoadingChanged();
    send(ApiAction::SearchMvsCandidates,
         {{ApiArg::Keyword, (m_mvSearchTitle + QLatin1Char(' ')
                             + m_mvSearchArtist).trimmed()},
          {ApiArg::Page, 1}, {ApiArg::PageSize, 20}},
         resolved, true);
    return true;
}

void MusicApiService::resolveMv()
{
    const QString id = m_mvCurrent.value(ApiCommon::kHash).toString();
    if (id.isEmpty()) {
        failMv(QStringLiteral("这个平台没有返回可播放的 MV 标识"));
        return;
    }
    m_mvSwitching = false;
    m_mvLoading = true;
    emit mvLoadingChanged();
    send(ApiAction::MvInfo, {{ApiArg::Hash, id}, {ApiArg::Id, id}}, m_mvSource, true);
}

void MusicApiService::switchMvSource(int source)
{
    if (m_mvCurrent.isEmpty()) {
        emit warned(QStringLiteral("还没有在播放的 MV"), 2);
        return;
    }
    if (source == m_mvSource) {
        retryMv();
        return;
    }
    m_mvSwitching = true;
    playMv(m_mvCurrent, source);
}

void MusicApiService::retryMv()
{
    if (m_mvCurrent.isEmpty())
        return;
    for (auto it = m_inflight.begin(); it != m_inflight.end();) {
        if (it.key().startsWith(ApiAction::MvInfo + QLatin1Char('|')))
            it = m_inflight.erase(it);
        else
            ++it;
    }
    if (!m_mvUrl.isEmpty()) {
        m_mvUrl.clear();
        emit mvUrlChanged();
    }
    resolveMv();
}

void MusicApiService::failMv(const QString &message)
{
    m_mvLoading = false;
    m_mvSwitching = false;
    m_mvUrl.clear();
    m_mvError = message.isEmpty()
        ? QStringLiteral("这个平台暂时拿不到 MV 地址，可以切换到别的平台试试")
        : message;
    emit mvUrlChanged();
    emit mvLoadingChanged();
    emit mvErrorChanged();
}

void MusicApiService::handleMvInfo(const QVariantMap &message, int source)
{
    Q_UNUSED(source)
    const QString url = message.value(QStringLiteral("url")).toString();
    if (url.isEmpty() || message.contains(QStringLiteral("error"))) {
        failMv(message.value(QStringLiteral("message")).toString());
        return;
    }
    m_mvUrl = url;
    if (source == ApiSource::Bilibili && m_mvProxy)
        m_mvUrl = m_mvProxy->playableUrl(url, QStringLiteral("https://www.bilibili.com/"));
    m_mvLoading = false;
    m_mvSwitching = false;
    m_mvError.clear();
    emit mvUrlChanged();
    emit mvLoadingChanged();
    emit mvErrorChanged();
}

void MusicApiService::handleMvCandidates(const QVariantList &items, int source)
{
    if (!m_mvSwitching || source != m_mvSource)
        return;
    const QVariantMap best = pickBestMv(items, m_mvSearchTitle, m_mvSearchArtist);
    if (best.isEmpty()) {
        failMv(QStringLiteral("%1 没有找到这个 MV，换一个平台再试试")
                   .arg(sourceNameOf(source)));
        return;
    }
    setMv(best, source);
    resolveMv();
}

void MusicApiService::getPlaylistMenu(int type, int source)
{
    m_allPlaylistMenu.clear();
    m_musicPlaylists.clear();
    send(ApiAction::PlaylistMenu, QVariantMap{{ApiArg::Type, type}}, source);
}

void MusicApiService::getMusicPlaylists(const QString &tagid, int page, int pageSize, int source)
{
    send(ApiAction::MusicPlaylists, {{ApiArg::TagId, tagid}, {ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getCategoryPlaylists(const QString &id, int page, int pageSize, int source)
{
    send(ApiAction::CategoryPlaylists, {{ApiArg::Id, id}, {ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getPlaylistSongs(const QString &listid, int page, int pageSize, int source)
{
    send(ApiAction::PlaylistSongs, {{ApiArg::ListId, listid}, {ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getRecommendSongs(int page, int pageSize, int source)
{
    send(ApiAction::RecommendSongs, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getUserPlaylists(int page, int pageSize, int source)
{
    send(ApiAction::UserPlaylists, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getUserFavoriteSongs(int page, int pageSize, int source)
{
    send(ApiAction::UserFavoriteSongs, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getFollowedArtists(int page, int pageSize, int source)
{
    send(ApiAction::FollowedArtists, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

int MusicApiService::playlistBulkLimit(int source) const
{
    // 各音源一次请求最多能返回多少首歌单曲目。未列出的按界面分页大小（20）走，
    // 这样「播放整个歌单」在最坏情况下也只是一页一页拉，不会拿没验证的上限去请求。
    switch (resolveSource(source)) {
    case ApiSource::Netease:
        // /api/v3/song/detail 实测一次 1000 个 id 能过（2124 报 400），留一半余量。
        return 500;
    default:
        return 20;
    }
}

void MusicApiService::getHotPlaylistMenu(int type, int source)
{
    send(ApiAction::HotPlaylistMenu, QVariantMap{{ApiArg::Type, type}}, source);
}

void MusicApiService::getHotPlaylists(int page, int pageSize, int source)
{
    send(ApiAction::HotPlaylists, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getRecommendPlaylists(int page, int pageSize, int source)
{
    send(ApiAction::RecommendPlaylists, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getNewSongs(int type, int page, int pageSize, int source)
{
    send(ApiAction::NewSongs, {{ApiArg::Type, type}, {ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getAllToplist(int source)
{
    m_toplistList.clear();
    send(ApiAction::AllToplist, {}, source);
}

void MusicApiService::getMusicToplist(int page, int pageSize, int rankid, int source)
{
    send(ApiAction::MusicToplist, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}, {ApiArg::RankId, rankid}}, source);
}

void MusicApiService::getHotSingers(int page, int pageSize, int source)
{
    send(ApiAction::HotSingers, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getSingerCategory(int area, int page, int pageSize, int source)
{
    send(ApiAction::SingerCategory, {{ApiArg::Area, area}, {ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getSingerSongs(const QString &singerid, int page, int pageSize, int source)
{
    send(ApiAction::SingerSongs, {{ApiArg::SingerId, singerid}, {ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getMusicInfo(const QString &hash, int type, int source)
{
    const int resolved = resolveSource(source);
    const QString playHash = resolved == ApiSource::Kugou ? m_qualityCache->resolve(hash, m_soundQuality) : hash;

    if (isUiClient()) {
        if (type == 0 || type == 1) {
            const QString baseHash = m_qualityCache->baseOf(hash, resolved);
            QCborMap params;
            params.insert(QStringLiteral("hash"), hash);
            params.insert(QStringLiteral("baseHash"), baseHash);
            params.insert(QStringLiteral("playHash"), playHash);
            params.insert(QStringLiteral("source"), resolved);
            IpcClient::instance()->notify(
                type == 0 ? IpcMethod::ApiPlayOnline : IpcMethod::ApiDownloadOnline,
                params);
        }
        return;
    }

    QVariantMap args{{ApiArg::Hash, playHash}, {ApiArg::Id, playHash}, {ApiArg::Type, type}};
    if (type == 0) {
        const int request = m_playback->beginPlay(playHash, resolved);
        if (resolved >= ApiSource::PluginBase)
            args.insert(ApiArg::PlayRequest, request);
    }

    sendResolved(ApiAction::MusicInfo, args, resolved, type != 2);
}

QVariantList MusicApiService::sourcePlugins() const
{
    return isUiClient() ? m_remoteSourcePlugins : m_sourcePluginList;
}

void MusicApiService::refreshSourcePlugins()
{
    m_sourcePluginList.clear();
    QList<int> ids;
    const QVariantList plugins = m_scripts ? m_scripts->plugins() : QVariantList();
    m_sourcePluginList.reserve(plugins.size());
    for (const QVariant &entry : plugins) {
        QVariantMap map = entry.toMap();
        const int id = map.value("id").toInt();
        const bool enabled = AppSettings::value("Plugins/source", QString::number(id), true).toBool();
        map.insert("enabled", enabled);
        m_sourcePluginList << map;
        if (enabled && id > 0)
            ids << id;
    }
    m_playback->setSourcePlugins(ids);
    emit sourcePluginsChanged();
}

void MusicApiService::setSourcePluginEnabled(int id, bool on)
{
    if (isUiClient()) {
        for (QVariant &entry : m_remoteSourcePlugins) {
            QVariantMap map = entry.toMap();
            if (map.value(QStringLiteral("id")).toInt() == id) {
                map.insert(QStringLiteral("enabled"), on);
                entry = map;
                emit sourcePluginsChanged();
                break;
            }
        }
        IpcClient::instance()->notify(
            IpcMethod::ApiSetSourcePluginEnabled,
            {{QStringLiteral("id"), id}, {QStringLiteral("enabled"), on}});
        return;
    }

    AppSettings::setValue(QStringLiteral("Plugins/source"), QString::number(id), on);
    refreshSourcePlugins();
}

QString MusicApiService::importSourcePlugin(const QUrl &path)
{
    if (isUiClient()) {
        const auto res = IpcClient::instance()->call(
            IpcMethod::ApiImportSourcePlugin,
            {{QStringLiteral("path"), path.toString()},
             {QStringLiteral("localFile"), path.toLocalFile()}});
        if (!res.ok)
            return res.error.isEmpty() ? QStringLiteral("导入失败") : res.error;
        return res.payload.value(QStringLiteral("error")).toString();
    }

    const QFileInfo info(path.toLocalFile());
    if (!info.exists() || info.suffix().compare(QLatin1String("js"), Qt::CaseInsensitive) != 0)
        return QStringLiteral("只能导入 .js 音源文件");
    const QString dest = m_sourcesDir + QLatin1Char('/') + info.fileName();
    QFile::remove(dest);
    if (!QFile::copy(info.absoluteFilePath(), dest))
        return QStringLiteral("导入失败");
    if (m_scripts)
        m_scripts->reload();
    return QString();
}

QString MusicApiService::removeSourcePlugin(int id)
{
    if (isUiClient()) {
        const auto res = IpcClient::instance()->call(
            IpcMethod::ApiRemoveSourcePlugin,
            {{QStringLiteral("id"), id}});
        if (!res.ok)
            return res.error.isEmpty() ? QStringLiteral("删除失败") : res.error;
        return res.payload.value(QStringLiteral("error")).toString();
    }

    const QVariantList plugins = m_scripts ? m_scripts->plugins() : QVariantList();
    for (const QVariant &entry : plugins) {
        const QVariantMap map = entry.toMap();
        if (map.value("id").toInt() != id)
            continue;
        const QString file = m_sourcesDir + QLatin1Char('/') + map.value("file").toString();
        if (!QFile::remove(file))
            return QStringLiteral("删除失败");
        AppSettings::remove(QStringLiteral("Plugins/source"), QString::number(id));
        if (m_scripts)
            m_scripts->reload();
        return QString();
    }
    return QStringLiteral("插件不存在");
}

void MusicApiService::revealSourcePlugins()
{
    if (!m_sourcesDir.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_sourcesDir));
}

// 注意：不能在 QML 里直接 Qt.openUrlExternally(裸路径)，QML 会把不带 scheme 的字符串
// 按文档 base URL 解析成 qrc:/...，macOS/LaunchServices 无法识别该协议
void MusicApiService::revealInFileManager(const QString &path)
{
    const QUrl url(path);
    const QString local = url.isLocalFile() ? url.toLocalFile() : path;
    if (local.isEmpty())
        return;
    const QFileInfo info(local);
    // 文件路径打开其所在目录，目录路径直接打开
    const QString dir = info.isDir() ? local : info.absolutePath();
    if (!dir.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void MusicApiService::getMusicInfoAtQuality(const QString &hash, int type, int source,
                                            int quality)
{
    requestMusicInfoAtQuality(hash, type, source, quality, false);
}

void MusicApiService::requestMusicInfoAtQuality(const QString &hash, int type, int source,
                                               int quality, bool retry)
{
    const int resolved = resolveSource(source);
    const int bounded = qBound(0, quality, 3);
    SourceCredentials credentials = m_credentials.value(resolved);
    credentials.quality = bounded;
    if (MusicSource *provider = m_registry.source(resolved))
        provider->applyCredentials(credentials);

    const QString playHash = resolved == ApiSource::Kugou
                                 ? m_qualityCache->resolve(hash, bounded)
                                 : hash;
    QVariantMap args{{ApiArg::Hash, playHash}, {ApiArg::Id, playHash}, {ApiArg::Type, type}};
    if (type == 0 && retry) {
        m_playback->expectPlayHash(playHash);
    } else if (type == 0) {
        const int request = m_playback->beginPlay(playHash, resolved);
        if (resolved >= ApiSource::PluginBase)
            args.insert(ApiArg::PlayRequest, request);
    }
    sendResolved(ApiAction::MusicInfo, args, resolved, type != 2);

    if (MusicSource *provider = m_registry.source(resolved))
        provider->applyCredentials(m_credentials.value(resolved));
}

void MusicApiService::prefetchMusicInfo(const QString &hash, int source)
{
    if (hash.isEmpty()) return;

    const int resolved = resolveSource(source);
    MusicSource *provider = m_registry.source(resolved);
    if (!provider || provider->isPlugin()) return;

    const QString playHash = resolved == ApiSource::Kugou ? m_qualityCache->resolve(hash, m_soundQuality) : hash;
    sendResolved(ApiAction::MusicInfo, {{ApiArg::Hash, playHash}, {ApiArg::Id, playHash}, {ApiArg::Type, 2}}, resolved, false);
}

void MusicApiService::invalidatePlayRequest()
{
    m_playback->invalidate();
}

void MusicApiService::getLyricInfo(const QString &hash, int duration, int source)
{
    const int resolved = resolveSource(source);
    m_playback->expectPlaybackLyrics(hash, resolved);
    send(ApiAction::LyricInfo, {{ApiArg::Hash, hash}, {ApiArg::Duration, duration}}, resolved, false);
}

void MusicApiService::getPersonalFm(int page, int pageSize, int source)
{
    send(ApiAction::PersonalFm, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getPersonalRadar(int page, int pageSize, int source)
{
    send(ApiAction::PersonalRadar, {{ApiArg::Page, page}, {ApiArg::PageSize, pageSize}}, source);
}

void MusicApiService::getComments(const QString &hash, int page, int pageSize, int source)
{
    if (hash.isEmpty()) return;
    send(ApiAction::Comments, {{ApiArg::Hash, hash}, {ApiArg::Page, qMax(1, page)}, {ApiArg::PageSize, qBound(1, pageSize, 50)}}, source);
}

QString MusicApiService::qualityHashFor(const QVariantMap &song) const
{
    QString base = song.value(ApiCommon::kHash).toString();
    if (base.isEmpty()) base = song.value("songId").toString();
    if (base.isEmpty()) base = song.value("id").toString();
    if (m_soundQuality >= 2) {
        const QString sq = song.value(ApiCommon::kHashSq).toString();
        return sq.isEmpty() ? base : sq;
    }
    if (m_soundQuality == 1) {
        const QString hq = song.value(ApiCommon::kHashHq).toString();
        return hq.isEmpty() ? base : hq;
    }
    return base;
}

bool MusicApiService::playSong(const QVariantMap &song, int source)
{
    const QVariant itemSource = song.value("source");
    int resolved = source >= 0 ? source : itemSource.isValid() ? itemSource.toInt() : m_source;
    if (resolved < 0) resolved = m_source;

    if (isUiClient()) {
        QString baseHash = song.value(ApiCommon::kHash).toString();
        if (baseHash.isEmpty()) baseHash = song.value(QStringLiteral("songId")).toString();
        if (baseHash.isEmpty()) baseHash = song.value(QStringLiteral("id")).toString();

        QString playHash = qualityHashFor(song);
        if (resolved == ApiSource::Kugou && !playHash.isEmpty())
            playHash = m_qualityCache->resolve(playHash, m_soundQuality);
        if (baseHash.isEmpty())
            baseHash = playHash;
        if (playHash.isEmpty() || (!m_registry.contains(resolved) && resolved < ApiSource::PluginBase))
            return false;

        QCborMap params;
        params.insert(QStringLiteral("baseHash"), baseHash);
        params.insert(QStringLiteral("playHash"), playHash);
        params.insert(QStringLiteral("source"), resolved);
        params.insert(QStringLiteral("song"), QCborMap::fromVariantMap(song));
        IpcClient::instance()->notify(IpcMethod::ApiPlayOnline, params);
        return true;
    }

    const QString hash = qualityHashFor(song);
    if (hash.isEmpty() || !m_registry.contains(resolved)) return false;
    getMusicInfo(hash, 0, resolved);
    return true;
}

bool MusicApiService::downloadSong(const QVariantMap &song, int source)
{
    const QVariant itemSource = song.value("source");
    int resolved = source >= 0 ? source : itemSource.isValid() ? itemSource.toInt() : m_source;
    if (resolved < 0) resolved = m_source;

    if (isUiClient()) {
        QString baseHash = song.value(ApiCommon::kHash).toString();
        if (baseHash.isEmpty()) baseHash = song.value(QStringLiteral("songId")).toString();
        if (baseHash.isEmpty()) baseHash = song.value(QStringLiteral("id")).toString();

        QString playHash = qualityHashFor(song);
        if (resolved == ApiSource::Kugou && !playHash.isEmpty())
            playHash = m_qualityCache->resolve(playHash, m_soundQuality);
        if (baseHash.isEmpty())
            baseHash = playHash;
        if (playHash.isEmpty() || (!m_registry.contains(resolved) && resolved < ApiSource::PluginBase))
            return false;

        QCborMap params;
        params.insert(QStringLiteral("baseHash"), baseHash);
        params.insert(QStringLiteral("playHash"), playHash);
        params.insert(QStringLiteral("source"), resolved);
        params.insert(QStringLiteral("song"), QCborMap::fromVariantMap(song));
        IpcClient::instance()->notify(IpcMethod::ApiDownloadOnline, params);
        return true;
    }

    const QString hash = qualityHashFor(song);
    if (hash.isEmpty() || !m_registry.contains(resolved)) return false;
    getMusicInfo(hash, 1, resolved);
    return true;
}

void MusicApiService::seedQualityCacheFromRemote(const QString &baseHash,
                                                 const QString &playHash,
                                                 const QVariantMap &song)
{
    QVariantMap seed = song;
    if (!baseHash.isEmpty())
        seed.insert(ApiCommon::kHash, baseHash);
    if (!playHash.isEmpty() && !baseHash.isEmpty() && playHash != baseHash) {
        if (m_soundQuality >= 2) {
            if (seed.value(ApiCommon::kHashSq).toString().isEmpty())
                seed.insert(ApiCommon::kHashSq, playHash);
        } else if (m_soundQuality == 1) {
            if (seed.value(ApiCommon::kHashHq).toString().isEmpty())
                seed.insert(ApiCommon::kHashHq, playHash);
        }
    }
    if (!seed.value(ApiCommon::kHash).toString().isEmpty())
        m_qualityCache->remember({seed});
}

void MusicApiService::playOnlineFromRemote(const QString &baseHash, const QString &playHash,
                                           int source, const QVariantMap &song)
{
    int resolved = source;
    if (resolved < 0 && song.value(QStringLiteral("source")).isValid())
        resolved = song.value(QStringLiteral("source")).toInt();
    resolved = resolveSource(resolved);
    if (resolved == ApiSource::Kugou)
        seedQualityCacheFromRemote(baseHash, playHash, song);

    const QString targetHash = !playHash.isEmpty() ? playHash : baseHash;
    if (targetHash.isEmpty()) {
        if (!song.isEmpty())
            playSong(song, resolved);
        return;
    }
    if (!m_registry.contains(resolved)) {
        qWarning() << "[api] playOnlineFromRemote: 音源不可用:" << resolved;
        return;
    }
    getMusicInfo(targetHash, 0, resolved);
}

void MusicApiService::downloadOnlineFromRemote(const QString &baseHash, const QString &playHash,
                                               int source, const QVariantMap &song)
{
    int resolved = source;
    if (resolved < 0 && song.value(QStringLiteral("source")).isValid())
        resolved = song.value(QStringLiteral("source")).toInt();
    resolved = resolveSource(resolved);
    if (resolved == ApiSource::Kugou)
        seedQualityCacheFromRemote(baseHash, playHash, song);

    const QString targetHash = !playHash.isEmpty() ? playHash : baseHash;
    if (targetHash.isEmpty()) {
        if (!song.isEmpty())
            downloadSong(song, resolved);
        return;
    }
    if (!m_registry.contains(resolved)) {
        qWarning() << "[api] downloadOnlineFromRemote: 音源不可用:" << resolved;
        return;
    }
    getMusicInfo(targetHash, 1, resolved);
}

QCborMap MusicApiService::buildLyricsPayload() const
{
    QCborMap map;
    map.insert(QStringLiteral("lyrics"), QCborArray::fromVariantList(m_lyricsData));
    map.insert(QStringLiteral("translate"), QCborArray::fromVariantList(m_lyricsTranslate));
    return map;
}

QCborMap MusicApiService::buildSourcePluginsPayload() const
{
    QCborMap map;
    map.insert(QStringLiteral("plugins"), QCborArray::fromVariantList(m_sourcePluginList));
    return map;
}

void MusicApiService::onIpcEvent(const QString &event, const QCborMap &payload)
{
    if (event == IpcEvent::ApiLyricsChanged) {
        const QVariantList lyrics = payload.value(QStringLiteral("lyrics")).toArray().toVariantList();
        const QVariantList translate = payload.value(QStringLiteral("translate")).toArray().toVariantList();
        setLyricsData(lyrics);
        setLyricsTranslate(translate);
    } else if (event == IpcEvent::ApiSourcePluginsChanged) {
        const QVariantList plugins = payload.value(QStringLiteral("plugins")).toArray().toVariantList();
        if (m_remoteSourcePlugins != plugins) {
            m_remoteSourcePlugins = plugins;
            emit sourcePluginsChanged();
        }
    }
}

void MusicApiService::handleResult(const QString &action, const QVariant &data, int source)
{
    std::optional<SearchRequests::Request> followUp;
    if (action == ApiAction::SearchSongs || action == ApiAction::SearchMvs) {
        const auto search = m_searchRequests.complete(action, source);
        if (!search)
            return;
        followUp = search->followUp;
        if (!search->current) {
            endRequest(action);
            if (followUp)
                dispatchSearch(*followUp);
            return;
        }
    }

    const QString prefix = action + QLatin1Char('|') + QString::number(source) + QLatin1Char('|');
    for (auto it = m_inflight.begin(); it != m_inflight.end();) {
        if (it.key().startsWith(prefix))
            it = m_inflight.erase(it);
        else
            ++it;
    }

    const QVariantMap message = data.toMap();
    const bool prefetch = action == ApiAction::MusicInfo
                          && message.value(ApiArg::Type).toInt() == 2;
    if (!prefetch)
        endRequest(action);

    if (message.contains("error") && message.value("error").toInt() != 0) {
        qWarning() << "[api] 请求失败:" << action
                   << "error:" << message.value("error").toInt()
                   << "source:" << source;
        const QString text = message.value("message").toString();
        if (!text.isEmpty()) emit warned(text, 2);
    }

    if (!m_router->route(action, data, source))
        qWarning() << "MusicApiService: 未知消息类型:" << action;
    if (followUp)
        dispatchSearch(*followUp);
}

void MusicApiService::setLocalLyrics()
{
    setLyricsData({QVariantMap{{"time", 0},
                               {"text", QStringLiteral("纯音乐，请欣赏")}}});
    setLyricsTranslate({});
}

void MusicApiService::readLocalMetadataAsync(const QString &filePath)
{
    m_localMedia->readMetadataAsync(filePath);
}

QString MusicApiService::readLocalCoverHint(const QString &filePath)
{
    return m_localMedia->coverHint(filePath);
}

QVariantMap MusicApiService::readLocalAudioInfo(const QString &filePath)
{
    return LocalMedia::readAudioInfo(filePath);
}

QString MusicApiService::readLocalLyricsText(const QString &filePath)
{
    return LocalMedia::readLyricsText(filePath);
}

void MusicApiService::writeLocalMetadata(const QString &filePath, const QVariantMap &meta)
{
    m_localMedia->writeMetadataAsync(filePath, meta);
}

void MusicApiService::readLocalLyricsAsync(const QString &filePath, const QString &title,
                                           const QString &artist, int duration,
                                           bool allowOnlineSearch)
{
    if (isUiClient()) {
        QCborMap params;
        params.insert(QStringLiteral("filePath"), filePath);
        params.insert(QStringLiteral("title"), title);
        params.insert(QStringLiteral("artist"), artist);
        params.insert(QStringLiteral("duration"), duration);
        params.insert(QStringLiteral("source"), m_source);
        params.insert(QStringLiteral("readLocal"), true);
        params.insert(QStringLiteral("allowOnlineSearch"), allowOnlineSearch);
        IpcClient::instance()->notify(IpcMethod::ApiFindLocalLyrics, params);
        return;
    }
    m_playback->readLocalLyricsAsync(filePath, title, artist, duration, allowOnlineSearch);
}

void MusicApiService::findLocalLyrics(const QString &filePath, const QString &title,
                                      const QString &artist, int duration, int source)
{
    if (isUiClient()) {
        QCborMap params;
        params.insert(QStringLiteral("filePath"), filePath);
        params.insert(QStringLiteral("title"), title);
        params.insert(QStringLiteral("artist"), artist);
        params.insert(QStringLiteral("duration"), duration);
        params.insert(QStringLiteral("source"), resolveSource(source));
        IpcClient::instance()->notify(IpcMethod::ApiFindLocalLyrics, params);
        return;
    }
    m_playback->findLocalLyrics(filePath, title, artist, duration, source);
}

void MusicApiService::setLyricsData(const QVariantList &data)
{
    if (m_lyricsData == data)
        return;
    m_lyricsData = data;
    rebuildLyricTimes(data);
    setLyricIndex(0);
    emit lyricsDataChanged();
}

void MusicApiService::setLyricsTranslate(const QVariantList &translate)
{
    if (m_lyricsTranslate == translate)
        return;
    m_lyricsTranslate = translate;
    emit lyricsTranslateChanged();
}

void MusicApiService::rebuildLyricTimes(const QVariantList &list)
{
    m_lyricTimes.clear();
    m_lyricTimes.reserve(list.size());
    for (const QVariant &item : list)
        m_lyricTimes.append(item.toMap().value("time").toLongLong());
}

void MusicApiService::setLyricIndex(int index)
{
    if (m_lyricIndex != index) {
        m_lyricIndex = index;
        emit lyricIndexChanged();
    }
    emit lyricFuncted();
}

void MusicApiService::setCommentsHasMore(bool hasMore)
{
    if (m_commentsHasMore != hasMore) {
        m_commentsHasMore = hasMore;
        emit commentsHasMoreChanged();
    }
}

void MusicApiService::advanceLyricIndex()
{
    if (m_lyricTimes.isEmpty()) {
        setLyricIndex(0);
        return;
    }

    const qlonglong position = m_lyricPositionMs + m_lyricOffsetMs + kLyricTickMs;
    setLyricIndex(LyricTimeline::indexAt(m_lyricTimes, position));
}

void MusicApiService::setLyricFollowActive(bool active)
{
    if (m_lyricFollowActive == active)
        return;
    m_lyricFollowActive = active;
    if (active) {
        m_lyricTimer.start();
        advanceLyricIndex();
    } else {
        m_lyricTimer.stop();
    }
    emit lyricFollowActiveChanged();
}

void MusicApiService::setLyricPositionMs(qlonglong ms)
{
    if (m_lyricPositionMs == ms)
        return;
    m_lyricPositionMs = ms;
    emit lyricPositionMsChanged();
}

void MusicApiService::setLyricOffsetMs(int ms)
{
    if (m_lyricOffsetMs == ms)
        return;
    m_lyricOffsetMs = ms;
    emit lyricOffsetMsChanged();
}

void MusicApiService::setLoadState(bool state)
{
    if (m_loadState == state)
        return;
    m_loadState = state;
    emit loadStateChanged();
    if (state)
        emit loaded();
    else
        emit finished();
}

void MusicApiService::beginRequest(const QString &action)
{
    ++m_pendingRequests;
    ++m_pendingByAction[action];
    m_requestWatchdog.start();
    setLoadState(true);
}

void MusicApiService::endRequest(const QString &action)
{
    auto it = m_pendingByAction.find(action);
    if (it == m_pendingByAction.end())
        return;
    if (--it.value() <= 0)
        m_pendingByAction.erase(it);

    if (m_pendingRequests > 0)
        --m_pendingRequests;
    if (m_pendingRequests == 0) {
        m_requestWatchdog.stop();
        setLoadState(false);
    } else {
        m_requestWatchdog.start();
    }
}

void MusicApiService::setGlobalid(const QVariant &value)
{
    if (m_globalid == value)
        return;
    m_globalid = value;
    emit globalidChanged();
}

void MusicApiService::setGlobaltagid(const QVariant &value)
{
    if (m_globaltagid == value)
        return;
    m_globaltagid = value;
    emit globaltagidChanged();
}

void MusicApiService::setGlobalinfo(const QVariant &value)
{
    if (m_globalinfo == value)
        return;
    m_globalinfo = value;
    emit globalinfoChanged();
}

void MusicApiService::setNowIndex(int index)
{
    if (m_nowIndex == index)
        return;
    m_nowIndex = index;
    emit nowIndexChanged();
}
