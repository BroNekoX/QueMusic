// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "Playback.h"

#include "AppSettings.h"
#include "Config.h"
#include "MusicApiService.h"
#include "daemon/ProcessMode.h"
#include "proxy/PlaybackRemote.h"
#include "webdav/WebDavCache.h"
#include "webdav/WebDavStore.h"

#include <QCborValue>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QQmlEngine>

namespace {

QString localFile(const QString &path)
{
    if (path.startsWith(QLatin1String("file://"), Qt::CaseInsensitive)) {
        const QUrl url(path);
        if (url.isLocalFile())
            return url.toLocalFile();
    }
    return path;
}

}

Playback::Playback(QObject *parent)
    : QObject(parent)
{
    Config *config = Config::instance();
    m_volume = qBound(0.0, config->musicVolume(), 1.0);
    m_muted = config->muted();
    m_cycle = qBound(0, config->cycleIndex(), 3);
    m_volumeStepPercent = qBound(1, config->volumeStep(), 50);

    m_cover = new CoverHelper(this);
    QQmlEngine::setObjectOwnership(m_cover, QQmlEngine::CppOwnership);
    if (!config->cacheUrl().isEmpty())
        m_cover->setCacheDir(config->cacheUrl());
    connect(config, &Config::cacheUrlChanged, this, [this, config] {
        m_cover->setCacheDir(config->cacheUrl());
    });
    connect(&m_queue, &QueueModel::countChanged, this, &Playback::countChanged);

    if (isUiClient()) {
        connect(&m_engine, &AudioEngine::loadedChanged, this, [this] {
            const bool loaded = m_engine.loaded();
            const bool loading = m_inplay && !loaded;
            if (m_remoteLoaded != loaded || m_remoteLoading != loading) {
                m_remoteLoaded = loaded;
                m_remoteLoading = loading;
                emit isLoadedChanged();
            }
        });
        m_remote = new PlaybackRemote(this, this);
        return;
    }

    m_fadeEnabled = config->fadeEnabled();
    m_fadeMs = qBound(0, config->fadeMs(), 2000);
    m_shuffleAvoid = qMax(0, config->shuffleAvoid());
    m_historyLimit = qMax(20, config->historyLimit());

    m_history.setLimit(m_historyLimit);
    m_history.load();
    m_cursor.setTracks(m_queue.tracks());
    m_cursor.setCycle(m_cycle);
    m_cursor.setAvoid(m_shuffleAvoid);
    m_engine.setVolume(outVolume());

    connect(config, &Config::musicVolumeChanged, this, [this, config] {
        const qreal volume = qBound(0.0, config->musicVolume(), 1.0);
        if (qFuzzyCompare(m_volume, volume))
            return;
        m_volume = volume;
        updateVolume();
        emit volumeChanged();
    });
    connect(config, &Config::mutedChanged, this, [this, config] {
        if (m_muted == config->muted())
            return;
        m_muted = config->muted();
        updateVolume();
        emit mutedChanged();
        emit volumeChanged();
    });
    connect(config, &Config::cycleIndexChanged, this, [this, config] {
        const int cycle = qBound(0, config->cycleIndex(), 3);
        if (m_cycle == cycle)
            return;
        m_cycle = cycle;
        m_cursor.setCycle(cycle);
        emit cycleIndexChanged();
        prepareNext();
    });
    connect(config, &Config::volumeStepChanged, this, [this, config] {
        const int step = qBound(1, config->volumeStep(), 50);
        if (m_volumeStepPercent == step)
            return;
        m_volumeStepPercent = step;
        emit volumeStepChanged();
    });
    connect(config, &Config::fadeEnabledChanged, this, [this, config] {
        m_fadeEnabled = config->fadeEnabled();
    });
    connect(config, &Config::fadeMsChanged, this, [this, config] {
        m_fadeMs = qBound(0, config->fadeMs(), 2000);
    });
    connect(config, &Config::shuffleAvoidChanged, this, [this, config] {
        m_shuffleAvoid = qMax(0, config->shuffleAvoid());
        m_cursor.setAvoid(m_shuffleAvoid);
    });
    connect(config, &Config::historyLimitChanged, this, [this, config] {
        m_historyLimit = qMax(20, config->historyLimit());
        m_history.setLimit(m_historyLimit);
    });

    // 在线流缓存：目录/上限跟随 Config；开关是否生效由各起播路径即时读取
    // （中途关闭不打断当前曲目，下一源起走直连）
    m_streamCache = new StreamCacheManager(this);
    {
        const QString cacheDir = config->streamCacheDir();
        if (!cacheDir.isEmpty()) {
            QDir().mkpath(cacheDir);
            m_streamCache->setCacheDir(cacheDir);
        }
        m_streamCache->setLimitBytes(qint64(config->streamCacheLimitMb()) * 1024 * 1024);
    }
    connect(config, &Config::streamCacheDirChanged, this, [this, config] {
        const QString dir = config->streamCacheDir();
        if (dir.isEmpty())
            return;
        QDir().mkpath(dir);
        m_streamCache->setCacheDir(dir);
    });
    connect(config, &Config::streamCacheLimitMbChanged, this, [this, config] {
        m_streamCache->setLimitBytes(qint64(config->streamCacheLimitMb()) * 1024 * 1024);
    });

    connect(m_cover, &CoverHelper::localCoverReady, this, &Playback::onLocalCoverReady);

    connect(&m_queue, &QueueModel::contentsChanged, this, &Playback::onQueueChanged);
    connect(&m_engine, &AudioEngine::mediaStatusChanged, this, &Playback::onEngineMediaStatusChanged);
    connect(&m_engine, &AudioEngine::positionChanged, this, &Playback::onEnginePositionChanged);
    connect(&m_engine, &AudioEngine::errorOccurred, this, &Playback::onEngineError);
    connect(&m_engine, &AudioEngine::sourceChanged, this, &Playback::clearAb);
    connect(&m_engine, &AudioEngine::metaDataChanged, this, &Playback::onEngineMetaDataChanged);
    connect(&m_engine, &AudioEngine::loadedChanged, this, &Playback::isLoadedChanged);

    m_engine.setTrackAdvancedCallback([this] { onTrackAdvanced(); });
    QTimer::singleShot(0, this, &Playback::loadQueue);

    m_sleepTimer.setInterval(1000);
    connect(&m_sleepTimer, &QTimer::timeout, this, [this] {
        if (m_sleepMode != 1 || m_sleepRemain <= 0)
            return;
        if (--m_sleepRemain <= 0)
            sleepEnd();
        else
            emit sleepChanged();
    });
    m_pauseTimer.setSingleShot(true);
    connect(&m_pauseTimer, &QTimer::timeout, this, [this] {
        if (!m_inplay)
            m_engine.pause();
    });
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(2000);
    connect(&m_saveTimer, &QTimer::timeout, &m_history, &PlaybackHistory::save);

    bindApi();
}

Playback::~Playback()
{
    if (s_instance == this)
        s_instance = nullptr;
    if (isUiClient())
        return;
    releaseStreamSession();
    saveQueue();
    m_engine.stop();
    m_engine.setTrackAdvancedCallback({});
    m_history.save();
    AppSettings::sync();
}

Playback *Playback::create(QQmlEngine *, QJSEngine *)
{
    if (!s_instance) {
        s_instance = new Playback(QCoreApplication::instance());
        QQmlEngine::setObjectOwnership(s_instance, QQmlEngine::CppOwnership);
    }
    return s_instance;
}

void Playback::notifyApiReady(MusicApiService *api)
{
    Q_UNUSED(api);
    if (s_instance && !isUiClient())
        s_instance->bindApi();
}

void Playback::bindWebDav()
{
    auto *cache = WebDavCache::instance();
    if (!cache)
        cache = WebDavCache::create(nullptr, nullptr);
    if (cache && !m_webDavBound) {
        connect(cache, &WebDavCache::cached, this, &Playback::onWebDavCached);
        m_webDavBound = true;
    }
    if (!WebDavStore::instance())
        WebDavStore::create(nullptr, nullptr);
}

void Playback::bindApi()
{
    auto *api = MusicApiService::instance();
    if (api == m_api)
        return;
    if (m_api)
        disconnect(m_api, nullptr, this, nullptr);
    m_api = api;
    if (!api)
        return;
    connect(api, &MusicApiService::urlplay, this, &Playback::onUrlplay);
    connect(api, &MusicApiService::playUrlReady, this, &Playback::onPlayUrlReady);
    connect(api, &MusicApiService::playFailed, this, &Playback::onPlayFailed);
    connect(api, &MusicApiService::localMetadataReady, this, &Playback::onLocalMetadataReady);
    connect(api, &MusicApiService::localLyricsReady, this, &Playback::onLocalLyricsReady);
    connect(api, &MusicApiService::localLyricsFailed, this, &Playback::onLocalLyricsFailed);
    connect(api, &MusicApiService::warned, this, &Playback::warned);
}

void Playback::setVolume(qreal value)
{
    const qreal clamped = qBound(0.0, value, 1.0);
    if (qFuzzyCompare(m_volume, clamped))
        return;
    m_volume = clamped;
    if (m_remote) {
        emit volumeChanged();
        m_remote->setVolume(clamped);
        return;
    }
    updateVolume();
    Config::instance()->set_musicVolume(m_volume);
    emit volumeChanged();
}

void Playback::updateVolume()
{
    m_engine.setVolume(outVolume());
}

void Playback::stepVolume(qreal delta)
{
    if (m_remote) {
        const qreal clamped = qBound(0.0, m_volume + delta, 1.0);
        if (!qFuzzyCompare(m_volume, clamped)) {
            m_volume = clamped;
            emit volumeChanged();
        }
        m_remote->stepVolume(delta);
        return;
    }
    setVolume(m_volume + delta);
}

void Playback::setMuted(bool muted)
{
    if (m_muted == muted)
        return;
    m_muted = muted;
    if (m_remote) {
        emit mutedChanged();
        emit volumeChanged();
        m_remote->setMuted(muted);
        return;
    }
    updateVolume();
    Config::instance()->set_muted(m_muted);
    emit mutedChanged();
    emit volumeChanged();
}

void Playback::toggleMute()
{
    if (m_remote) {
        m_muted = !m_muted;
        emit mutedChanged();
        emit volumeChanged();
        m_remote->toggleMute();
        return;
    }
    setMuted(!m_muted);
}

void Playback::playIndex(int index)
{
    if (m_remote) {
        m_remote->playIndex(index);
        return;
    }
    if (index < 0 || index >= m_queue.count())
        return;
    const QueueTrack track = m_queue.trackAt(index);
    if (track.path.isEmpty())
        return;
    // 切歌：归还上一在线源的缓存会话并清掉引擎里的一次性流提示
    releaseStreamSession();
    m_pauseTimer.stop();
    setInplay(true);
    m_current = track;
    m_queue.setPlayListIndex(index);
    m_cursor.setIndex(index);
    m_cursor.note(index);
    m_audioIndex.store(index, std::memory_order_release);
    setMusicTitle(track.name);
    setMusicArtist(track.songer);
    setMusicHash(track.path);
    setMusicSource(track.source);
    setLocalLyricsRequestPath(track.source < 0 ? localFile(track.path) : QString());
    m_engine.setNoTitle(track.name);
    m_jsonCover.clear();
    m_next = {};

    if (track.source < 0) {
        openLocal(track, track.path);
    } else if (track.source == kSourceWebDav()) {
        openWebDav(track);
    } else {
        openOnline(track);
    }
}

void Playback::openLocal(const QueueTrack &track, const QString &localPath)
{
    if (localPath.isEmpty())
        return;
    const QString path = localFile(localPath);
    if (m_api) {
        m_api->invalidatePlayRequest();
        m_api->setLyricsData({});
        m_api->setLyricsTranslate({});
    }
    m_onlinePending = false;
    setLocalLyricsRequestPath(path);
    // 列表里已提取过的封面直接复用，避免等异步元数据才有图
    const QString cachedCover = m_cover->cachedCover(path);
    m_engine.setUrlStr(cachedCover.isEmpty()
                           ? QStringLiteral("qrc:/QueMusic/resources/app/musicpic.png")
                           : cachedCover);
    m_engine.playSource(QUrl::fromLocalFile(path), {}, m_fadeEnabled ? m_fadeMs : 0);
    if (m_api)
        m_api->readLocalMetadataAsync(path);
    recordHistory();
    prepareNext();
}

void Playback::openOnline(const QueueTrack &track)
{
    if (track.path.isEmpty())
        return;
    if (!m_api) {
        setInplay(false);
        emit warned(QStringLiteral("在线音源尚未就绪"), 2);
        return;
    }
    m_onlinePending = true;
    m_engine.clearNextSource();
    m_engine.setSourceHeaders({});
    m_engine.beginLoading();
    m_api->setLyricsData({});
    m_api->setLyricsTranslate({});
    m_api->getMusicInfo(track.path, 0, track.source);
}

void Playback::openWebDav(const QueueTrack &track)
{
    if (track.path.isEmpty())
        return;
    bindWebDav();
    if (m_api) {
        m_api->invalidatePlayRequest();
        m_api->setLyricsData({});
        m_api->setLyricsTranslate({});
    }
    m_onlinePending = false;
    const QString cached = WebDavCache::cachedAudioFor(track.path);
    if (!cached.isEmpty()) {
        setLocalLyricsRequestPath(cached);
        m_engine.setUrlStr(QStringLiteral("qrc:/QueMusic/resources/app/musicpic.png"));
        m_engine.playSource(QUrl::fromLocalFile(cached), {}, m_fadeEnabled ? m_fadeMs : 0);
        if (m_api)
            m_api->readLocalMetadataAsync(cached);
        recordHistory();
        prepareNext();
        return;
    }

    auto *store = WebDavStore::instance();
    auto *cache = WebDavCache::instance();
    const QString auth = store ? store->authHeaderOfUrl(track.path) : QString();
    QString lyricsUrl;
    QString coverUrl;
    if (store) {
        const QVariantMap sidecars = store->sidecarsOf(track.path);
        lyricsUrl = sidecars.value(QStringLiteral("lyricsUrl")).toString();
        coverUrl = sidecars.value(QStringLiteral("coverUrl")).toString();
    }
    if (cache)
        cache->cache(track.path, auth, lyricsUrl, coverUrl);

    setLocalLyricsRequestPath(QString());
    m_engine.setUrlStr(coverUrl.isEmpty()
                           ? QStringLiteral("qrc:/QueMusic/resources/app/musicpic.png")
                           : coverUrl);
    const QVariantMap headers = auth.isEmpty()
        ? QVariantMap()
        : QVariantMap{{QStringLiteral("Authorization"), auth}};
    // 开关开启时优先走流缓存三策略起播（WebDAV 无 API 时长，expectedDurationMs 恒为 0，
    // MP3 靠 totalBytes 缩放）；会话失败自动回退下方等价的直连 http 播放
    if (m_streamCache && Config::instance()->streamCacheEnabled()) {
        openStreamSession(QUrl(track.path), headers,
                          [this](const QUrl &source, const QVariantMap &h) {
                              m_pauseTimer.stop();
                              setInplay(true);
                              m_engine.playSource(source, h, m_fadeEnabled ? m_fadeMs : 0);
                          });
        recordHistory();
        prepareNext();
        return;
    }
    m_engine.playSource(QUrl(track.path), headers, m_fadeEnabled ? m_fadeMs : 0);
    recordHistory();
    prepareNext();
}

// 归还当前在线流缓存会话并清引擎提示。切歌（playIndex/adoptAuto）、析构时调用；
// release 与 obtain 严格配对，引用归零后 manager 停网络、保 .part 供下次续传。
void Playback::releaseStreamSession()
{
    m_engine.setStreamingHints(0, 0, {});
    if (m_streamSession) {
        // 先断开本对象在该会话上的全部回调，再归还引用：
        // 同 URL 会话对象会被 manager 复用，残留连接可能在 A→B→A 后触发过期起播
        disconnect(m_streamSession.data(), nullptr, this, nullptr);
        if (m_streamCache)
            m_streamCache->release(m_streamSession.data());
        m_streamSession = nullptr;
    }
}

// 经流缓存起播在线 URL：manager 探测后按三策略回调（ready 都会补发，不会错过）：
//   Direct          → ready 时 localPath 即完整文件，无提示直接播
//   Streamed        → ready 时 localPath 为 .part，带 totalBytes + 供数探针边下边播
//   WaitForComplete → 下载转正完成后 ready，localPath 为完整文件，无提示直接播
// failed 只发一次：归还引用并回退直连。所有回调先校验「仍是当前会话 + 当前曲目」，
// 防切歌竞态（含同 URL 会话被复用的 A→B→A 场景，用自增代数甄别）。
void Playback::openStreamSession(const QUrl &remoteUrl, const QVariantMap &headers,
                                 const std::function<void(const QUrl &source, const QVariantMap &headers)> &start)
{
    if (!m_streamCache) {
        // 无 manager（UiClient 理论不可达）：退化为直连
        m_engine.setStreamingHints(0, 0, {});
        start(remoteUrl, headers);
        return;
    }
    StreamCacheSession *session = m_streamCache->obtain(remoteUrl, headers);
    if (!session) {
        // 空/非 http(s) URL 拿不到会话：与开关关闭等价，直接直连
        m_engine.setStreamingHints(0, 0, {});
        start(remoteUrl, headers);
        return;
    }
    m_streamSession = session;
    const int gen = ++m_streamSessionGen;
    const QPointer<StreamCacheSession> guard(session);
    const QString hash = m_current.path;
    connect(session, &StreamCacheSession::ready, this, [this, gen, hash, guard, start] {
        if (guard.isNull() || gen != m_streamSessionGen || guard != m_streamSession
            || hash != m_current.path)
            return; // 已切歌/已回退：过期回调丢弃
        const QString path = guard->localPath();
        if (path.isEmpty())
            return;
        if (guard->strategy() == StreamCacheSession::Strategy::Streamed) {
            // 边下边播：expectedDurationMs 本期不接（在线 API 时长不经 onUrlplay 链路传递，
            // WebDAV 亦无 API 时长），MP3 靠 totalBytes 等比缩放时长；探针判空防悬挂
            m_engine.setStreamingHints(0, guard->totalBytes(),
                                       [g = guard] { return g && g->isFeeding(); });
        } else {
            // Direct / WaitForComplete：完整文件无需任何提示
            m_engine.setStreamingHints(0, 0, {});
        }
        start(QUrl::fromLocalFile(path), QVariantMap());
        // 起播此刻 engine.source() 才就位：补一次预取（与直连路径在 playSource 后预取对齐）
        prepareNext();
    });
    connect(session, &StreamCacheSession::failed, this,
            [this, gen, hash, guard, remoteUrl, headers, start] {
                if (guard.isNull() || gen != m_streamSessionGen || guard != m_streamSession
                    || hash != m_current.path)
                    return; // 已切歌：过期失败事件丢弃（会话引用已由切歌路径归还）
                if (m_streamCache)
                    m_streamCache->release(guard.data());
                m_streamSession = nullptr;
                // 回退直连：提示清零后按原始 URL/头走与开关关闭完全相同的路径
                m_engine.setStreamingHints(0, 0, {});
                start(remoteUrl, headers);
                prepareNext();
            });
}

void Playback::prepareNext()
{
    m_next = {};
    if (!m_inplay) {
        m_engine.clearNextSource();
        return;
    }
    if (m_engine.source().isEmpty()) {
        m_engine.clearNextSource();
        return;
    }
    const int index = m_cursor.peekAuto();
    if (index < 0) {
        m_engine.clearNextSource();
        return;
    }
    const QueueTrack track = m_cursor.track(index);
    if (track.path.isEmpty()) {
        m_engine.clearNextSource();
        return;
    }

    QUrl url;
    if (track.source < 0) {
        url = QUrl::fromLocalFile(localFile(track.path));
    } else if (track.source == kSourceWebDav()) {
        const QString cached = WebDavCache::cachedAudioFor(track.path);
        if (!cached.isEmpty())
            url = QUrl::fromLocalFile(cached);
    }

    if (!url.isEmpty()) {
        m_next.index = index;
        m_next.track = track;
        m_next.url = url;
        m_engine.prepareNextSource(url);
        return;
    }

    m_engine.clearNextSource();
    if (track.source > 0 && track.source != kSourceWebDav()) {
        m_next.index = index;
        m_next.track = track;
        bindApi();
        if (m_api)
            m_api->prefetchMusicInfo(track.path, track.source);
    }
}

void Playback::onTrackAdvanced()
{
    const int index = m_cursor.takeAuto();
    if (index < 0)
        return;
    m_audioIndex.store(index, std::memory_order_release);
    const QueueTrack track = m_cursor.track(index);
    const int following = m_cursor.peekAuto();
    QUrl nextUrl;
    if (following >= 0) {
        const QueueTrack next = m_cursor.track(following);
        if (next.source < 0)
            nextUrl = QUrl::fromLocalFile(localFile(next.path));
    }
    if (nextUrl.isEmpty())
        m_engine.clearNextSource();
    else
        m_engine.prepareNextSource(nextUrl);

    QMetaObject::invokeMethod(this, [this, index, path = track.path] {
        adoptAuto(index, path);
    }, Qt::QueuedConnection);
}

void Playback::adoptAuto(int index, const QString &path)
{
    if (m_audioIndex.load(std::memory_order_acquire) != index)
        return;
    const int row = rowFor(index, path);
    if (row < 0)
        return;
    // 自动切歌：归还上一在线源的缓存会话并清引擎提示（新源已由解码线程直开，无流提示）
    releaseStreamSession();
    const QueueTrack track = m_queue.trackAt(row);
    const bool ready = m_next.index == index && m_next.track.path == track.path;
    const QString title = ready && !m_next.title.isEmpty() ? m_next.title : track.name;
    const QString artist = ready && !m_next.artist.isEmpty() ? m_next.artist : track.songer;
    const QString cover = ready ? m_next.cover : QString();

    m_current = track;
    m_cursor.setIndex(row);
    m_audioIndex.store(row, std::memory_order_release);
    m_queue.setPlayListIndex(row);
    setMusicTitle(title);
    setMusicArtist(artist);
    setMusicHash(track.path);
    setMusicSource(track.source);
    m_engine.setNoTitle(title);
    QString autoCover = cover;
    if (autoCover.isEmpty() && track.source < 0)
        autoCover = m_cover->cachedCover(localFile(track.path));
    m_engine.setUrlStr(autoCover.isEmpty()
                           ? QStringLiteral("qrc:/QueMusic/resources/app/musicpic.png")
                           : autoCover);
    m_engine.setSourceHeaders({});

    if (ready && !m_next.url.isEmpty()) {
        m_engine.adoptSource(m_next.url);
    } else if (track.source < 0) {
        m_engine.adoptSource(QUrl::fromLocalFile(localFile(track.path)));
    }

    if (m_api) {
        m_api->setLyricsData({});
        m_api->setLyricsTranslate({});
    }
    m_jsonCover.clear();
    if (track.source < 0) {
        const QString localPath = localFile(track.path);
        setLocalLyricsRequestPath(localPath);
        if (m_api)
            m_api->readLocalMetadataAsync(localPath);
    } else if (track.source == kSourceWebDav()) {
        const QString cached = WebDavCache::cachedAudioFor(track.path);
        if (!cached.isEmpty()) {
            setLocalLyricsRequestPath(cached);
            if (m_api)
                m_api->readLocalMetadataAsync(cached);
        }
    } else {
        bindApi();
        if (m_api)
            m_api->getLyricInfo(track.path, ready ? m_next.duration : 0, track.source);
    }

    m_next = {};
    recordHistory();
    prepareNext();
}

void Playback::recordHistory()
{
    if (m_current.path.isEmpty() || m_title.isEmpty())
        return;
    HistoryEntry entry;
    entry.title = m_title;
    entry.artist = m_artist;
    entry.path = m_current.path;
    entry.source = m_current.source;
    entry.cover = m_engine.urlStr();
    entry.duration = int(m_engine.duration() / 1000);
    entry.time = QDateTime::currentMSecsSinceEpoch();
    m_history.add(entry);
    m_saveTimer.start();
}

void Playback::next(bool random)
{
    if (m_remote) {
        m_remote->next(random);
        return;
    }
    const int index = m_cursor.takeManual(random);
    if (index >= 0)
        playIndex(index);
}

void Playback::previous()
{
    if (m_remote) {
        m_remote->previous();
        return;
    }
    const int index = m_cursor.takePrevious();
    if (index >= 0)
        playIndex(index);
}

bool Playback::enqueue(const QString &name, const QString &path,
                       const QString &songer, int source)
{
    const QString itemPath = source < 0 ? localFile(path) : path;
    if (itemPath.isEmpty() || m_queue.indexOfPath(itemPath) >= 0)
        return false;
    QueueTrack track;
    track.name = name;
    track.path = itemPath;
    track.songer = songer;
    track.source = source;
    if (m_remote) {
        m_queue.applyOptimisticAppend(track);
        m_remote->enqueue(name, path, songer, source);
        return true;
    }
    m_queue.appendTrack(track);
    return true;
}

void Playback::playNext(const QString &name, const QString &path,
                        const QString &songer, int source)
{
    if (m_remote) {
        m_remote->playNext(name, path, songer, source);
        return;
    }
    const QString itemPath = source < 0 ? localFile(path) : path;
    if (itemPath.isEmpty())
        return;
    const int existing = m_queue.indexOfPath(itemPath);
    if (existing >= 0) {
        m_queue.moveTo(existing, m_queue.playListIndex() + 1);
        return;
    }
    QueueTrack track;
    track.name = name;
    track.path = itemPath;
    track.songer = songer;
    track.source = source;
    const int at = m_queue.playListIndex() + 1;
    m_queue.insertTrack(at, track);
}

void Playback::playItem(const QString &name, const QString &path,
                        const QString &songer, int source)
{
    if (m_remote) {
        m_remote->playItem(name, path, songer, source);
        return;
    }
    const QString itemPath = source < 0 ? localFile(path) : path;
    if (itemPath.isEmpty())
        return;
    int index = m_queue.indexOfPath(itemPath);
    if (index < 0) {
        QueueTrack track;
        track.name = name;
        track.path = itemPath;
        track.songer = songer;
        track.source = source;
        m_queue.appendTrack(track);
        index = m_queue.count() - 1;
    }
    playIndex(index);
}

void Playback::playLocalSong(const QString &path, const QString &name)
{
    if (m_remote) {
        m_remote->playLocalSong(path, name);
        return;
    }
    if (path.isEmpty())
        return;
    const QString localPath = localFile(path);
    if (localPath.isEmpty())
        return;
    m_pauseTimer.stop();
    setInplay(true);
    const int index = m_queue.indexOfPath(localPath);
    if (index >= 0) {
        playIndex(index);
        return;
    }
    const QString title = name.isEmpty() ? QFileInfo(localPath).completeBaseName() : name;
    QueueTrack track;
    track.name = title;
    track.path = localPath;
    track.source = -1;
    m_current = track;
    m_queue.setPlayListIndex(-1);
    m_cursor.setIndex(-1);
    m_audioIndex.store(-1, std::memory_order_release);
    setMusicTitle(title);
    setMusicArtist(QString());
    setMusicHash(localPath);
    setMusicSource(-1);
    setLocalLyricsRequestPath(localPath);
    m_engine.setNoTitle(title);
    m_jsonCover.clear();
    m_next = {};
    openLocal(track, localPath);
}

void Playback::togglePlay()
{
    if (m_remote) {
        m_remote->togglePlay();
        return;
    }
    if (m_inplay) {
        setInplay(false);
        m_pauseTimer.stop();
        m_engine.clearNextSource();
        m_next = {};
        if (m_engine.source().isEmpty())
            return;
        if (m_fadeEnabled && m_fadeMs > 0) {
            m_engine.fadeOut(m_fadeMs);
            m_pauseTimer.start(m_fadeMs);
        } else {
            m_engine.pause();
        }
        return;
    }

    m_pauseTimer.stop();
    if (m_engine.source().isEmpty()) {
        if (m_queue.count() == 0)
            return;
        int index = m_queue.playListIndex();
        if (index < 0 || index >= m_queue.count())
            index = 0;
        playIndex(index);
        return;
    }

    const bool wasPlaying = m_engine.playing();
    setInplay(true);
    if (!wasPlaying)
        m_engine.play();
    if (m_fadeEnabled && m_fadeMs > 0) {
        if (wasPlaying)
            m_engine.fadeIn(m_fadeMs);
        else
            m_engine.fadeInOnNextAudio(m_fadeMs);
    }
    prepareNext();
}

void Playback::seekBy(qint64 ms)
{
    const qint64 target = qBound<qint64>(0, m_engine.position() + ms, m_engine.duration());
    m_engine.setPosition(target);
}

void Playback::seekBack()
{
    if (m_remote) {
        m_remote->seekBack();
        return;
    }
    seekBy(-qint64(qMax(1, Config::instance()->seekStep())) * 1000);
}

void Playback::seekForward()
{
    if (m_remote) {
        m_remote->seekForward();
        return;
    }
    seekBy(qint64(qMax(1, Config::instance()->seekStep())) * 1000);
}

void Playback::setAbPoint(int which)
{
    if (m_remote) {
        m_remote->setAbPoint(which);
        return;
    }
    const int position = int(m_engine.position());
    if (which == 0) {
        m_abA = position;
        if (m_abB >= 0 && m_abB <= m_abA)
            m_abB = -1;
    } else {
        m_abB = position > m_abA ? position : -1;
    }
    emit abChanged();
}

void Playback::clearAb()
{
    if (m_remote) {
        m_remote->clearAb();
        return;
    }
    if (m_abA < 0 && m_abB < 0)
        return;
    m_abA = -1;
    m_abB = -1;
    emit abChanged();
}

void Playback::armSleep(int mode, int minutes)
{
    if (m_remote) {
        m_remote->armSleep(mode, minutes);
        return;
    }
    m_sleepMode = qBound(0, mode, 2);
    m_sleepRemain = mode == 1 ? qMax(1, minutes) * 60 : 0;
    if (m_sleepMode == 1 && m_sleepRemain > 0)
        m_sleepTimer.start();
    else
        m_sleepTimer.stop();
    emit sleepChanged();
}

void Playback::stopSleep()
{
    if (m_remote) {
        m_remote->stopSleep();
        return;
    }
    m_sleepMode = 0;
    m_sleepRemain = 0;
    m_sleepTimer.stop();
    emit sleepChanged();
}

QString Playback::sleepLabel() const
{
    if (m_remote && !m_remoteSleepLabel.isEmpty())
        return m_remoteSleepLabel;
    if (m_sleepMode == 0)
        return QStringLiteral("关闭");
    if (m_sleepMode == 2)
        return QStringLiteral("本首结束");
    return fmt(qint64(m_sleepRemain) * 1000);
}

void Playback::sleepEnd()
{
    stopSleep();
    setInplay(false);
    m_engine.clearNextSource();
    m_next = {};
    if (m_fadeEnabled && m_fadeMs > 0) {
        m_engine.fadeOut(m_fadeMs);
        m_pauseTimer.start(m_fadeMs);
    } else {
        m_engine.pause();
    }
    emit warned(QStringLiteral("睡眠定时：已停止播放"), 1);
}

void Playback::onQueueChanged()
{
    if (m_appending)
        return;
    m_cursor.setTracks(m_queue.tracks());
    const int row = m_current.path.isEmpty() ? -1 : m_queue.indexOfPath(m_current.path);
    if (row >= 0) {
        m_audioIndex.store(row, std::memory_order_release);
        m_cursor.setIndex(row);
        if (m_queue.playListIndex() != row)
            m_queue.setPlayListIndex(row);
    } else {
        m_audioIndex.store(-1, std::memory_order_release);
        m_cursor.setIndex(-1);
        if (m_queue.playListIndex() != -1)
            m_queue.setPlayListIndex(-1);
    }
    prepareNext();
}

void Playback::onEngineMediaStatusChanged()
{
    switch (m_engine.mediaStatus()) {
    case AudioEngine::LoadedMedia:
        m_autoSkipCount = 0;
        return;
    case AudioEngine::EndOfMedia:
        if (!m_inplay)
            return;
        break;
    default:
        return;
    }

    if (m_sleepMode == 2) {
        sleepEnd();
        return;
    }
    if (m_cycle == 3) {
        setInplay(false);
        m_engine.stop();
        return;
    }
    const int index = m_cursor.takeAuto(false);
    if (index >= 0) {
        playIndex(index);
    } else {
        setInplay(false);
        m_engine.stop();
    }
}

void Playback::onEnginePositionChanged()
{
    if (abArmed() && m_engine.position() >= m_abB)
        m_engine.setPosition(m_abA);
}

void Playback::onEngineError(int code, const QString &message)
{
    Q_UNUSED(code);
    if (!m_inplay) {
        m_engine.stop();
        return;
    }
    if (m_queue.count() < 2) {
        setInplay(false);
        m_engine.stop();
        return;
    }
    if (m_autoSkipCount >= 2) {
        m_autoSkipCount = 0;
        emit warned(QStringLiteral("连续多首无法播放，已停止自动跳过"), 0);
        setInplay(false);
        m_engine.stop();
        return;
    }
    ++m_autoSkipCount;
    emit warned(QStringLiteral("当前歌曲无法播放，已自动跳过：") + message, 0);
    const int index = m_cursor.takeManual(m_cycle == 2);
    if (index >= 0) {
        playIndex(index);
    } else {
        setInplay(false);
        m_engine.stop();
    }
}

void Playback::onEngineMetaDataChanged()
{
    if (m_engine.source().toString().startsWith(QLatin1String("http")))
        return;
    if (!m_engine.tagTitle().isEmpty())
        setMusicTitle(m_engine.tagTitle());
    if (!m_engine.artist().isEmpty())
        setMusicArtist(m_engine.artist());
}

void Playback::onLocalMetadataReady(const QString &filePath, const QVariantMap &meta)
{
    if (!m_api || filePath != m_localLyricsRequestPath)
        return;
    const QString title = meta.value(QStringLiteral("title")).toString();
    const QString artist = meta.value(QStringLiteral("artist")).toString();
    const QString album = meta.value(QStringLiteral("album")).toString();
    const QVariantList lyrics = meta.value(QStringLiteral("lyrics")).toList();
    const QVariantList translate = meta.value(QStringLiteral("translate")).toList();
    const int duration = meta.value(QStringLiteral("duration")).toInt();

    if (!title.isEmpty())
        setMusicTitle(title);
    if (!artist.isEmpty())
        setMusicArtist(artist);
    m_engine.setAlbum(album);

    m_api->setLyricsData(lyrics);
    m_api->setLyricsTranslate(translate);
    if (lyrics.isEmpty())
        m_api->setLocalLyrics();
    m_api->readLocalLyricsAsync(filePath, title.isEmpty() ? m_engine.noTitle() : title,
                                artist, duration, lyrics.isEmpty());

    m_jsonCover = meta.value(QStringLiteral("cover")).toString();
    if (!m_jsonCover.isEmpty() && !m_jsonCover.contains(QStringLiteral("://"))) {
        // sidecar 里的封面可能是相对路径或裸路径，统一转成可加载的 file URL
        QFileInfo coverInfo(m_jsonCover);
        if (!coverInfo.isAbsolute())
            coverInfo = QFileInfo(QFileInfo(filePath).absolutePath() + QLatin1Char('/') + m_jsonCover);
        m_jsonCover = coverInfo.isFile()
                          ? QUrl::fromLocalFile(coverInfo.absoluteFilePath()).toString()
                          : QString();
    } else if (QUrl(m_jsonCover).isLocalFile()
               && !QFileInfo(QUrl(m_jsonCover).toLocalFile()).isFile()) {
        m_jsonCover.clear();
    }
    if (!m_jsonCover.isEmpty())
        m_engine.setUrlStr(m_jsonCover);
    m_cover->findEmbeddedCoverAsync(filePath);
}

void Playback::onLocalLyricsReady(const QString &filePath, const QVariantList &lyrics,
                                  const QVariantList &translate)
{
    if (!m_api || filePath != m_localLyricsRequestPath)
        return;
    m_api->setLyricsData(lyrics);
    m_api->setLyricsTranslate(translate);
}

void Playback::onLocalLyricsFailed(const QString &filePath)
{
    if (!m_api || filePath != m_localLyricsRequestPath)
        return;
    if (m_api->lyricsData().size() > 1)
        return;
    m_api->setLocalLyrics();
}

void Playback::onLocalCoverReady(const QString &filePath, const QString &coverUrl)
{
    if (filePath != m_localLyricsRequestPath)
        return;
    const QString cover = coverUrl.isEmpty() ? m_cover->findLocalCover(filePath) : coverUrl;
    if (!cover.isEmpty())
        m_engine.setUrlStr(cover);
    else if (m_jsonCover.isEmpty())
        m_engine.setUrlStr(QStringLiteral("qrc:/QueMusic/resources/app/musicpic.png"));
}

void Playback::onWebDavCached(const QString &url, const QString &localPath)
{
    if (m_engine.source().toString() != url)
        return;
    setLocalLyricsRequestPath(localPath);
    if (m_api)
        m_api->readLocalMetadataAsync(localPath);
}

void Playback::onUrlplay(const QString &playurl, const QString &title, const QString &artist,
                         const QString &cover, const QString &solve, const QString &hash, int source)
{
    Q_UNUSED(solve);
    if (playurl.isEmpty() || hash.isEmpty())
        return;
    const bool pending = m_onlinePending && hash == m_current.path;
    if (m_onlinePending && !pending)
        return;
    m_onlinePending = false;
    int index = m_queue.indexOfPath(hash);
    if (index < 0) {
        QueueTrack track;
        track.name = title;
        track.path = hash;
        track.songer = artist;
        track.source = source;
        m_current = track;
        m_appending = true;
        m_queue.appendTrack(track);
        m_appending = false;
        m_cursor.setTracks(m_queue.tracks());
        index = m_queue.count() - 1;
    }

    const QueueTrack track = m_queue.trackAt(index);
    m_current = track;
    m_queue.setPlayListIndex(index);
    m_cursor.setIndex(index);
    m_cursor.note(index);
    m_audioIndex.store(index, std::memory_order_release);
    setMusicTitle(title);
    setMusicArtist(artist);
    setMusicHash(hash);
    setMusicSource(source);
    setLocalLyricsRequestPath(QString());
    m_engine.setNoTitle(title);
    m_jsonCover.clear();
    m_engine.setUrlStr(cover.isEmpty() ? QStringLiteral("qrc:/QueMusic/resources/app/musicpic.png") : cover);
    m_engine.setSourceHeaders({});
    if (m_api) {
        m_api->setLyricsData({});
        m_api->setLyricsTranslate({});
    }
    // 起播动作（本地缓存文件或回退直连的 playurl 都走这里，保持占位暂停/起播分支与现状一致）
    const bool pausedStart = pending && !m_inplay;
    const std::function<void(const QUrl &, const QVariantMap &)> startSource =
        [this, pausedStart](const QUrl &source, const QVariantMap &headers) {
            m_engine.setSourceHeaders(headers);
            if (pausedStart) {
                m_engine.setSource(source);
                if (!m_pauseTimer.isActive())
                    m_engine.pause();
            } else {
                m_pauseTimer.stop();
                setInplay(true);
                m_engine.playSource(source, headers, m_fadeEnabled ? m_fadeMs : 0);
            }
        };
    if (m_streamCache && Config::instance()->streamCacheEnabled()) {
        // 开关开启：经流缓存三策略起播（expectedDurationMs 为 0，在线 API 时长不经此传递；
        // MP3 靠 totalBytes 缩放），失败自动回退直连
        openStreamSession(QUrl(playurl), QVariantMap(), startSource);
    } else {
        // 开关关闭：与现状完全一致的直连
        m_engine.setStreamingHints(0, 0, {});
        startSource(QUrl(playurl), QVariantMap());
    }
    m_next = {};
    recordHistory();
    prepareNext();
}

void Playback::onPlayUrlReady(const QString &hash, const QString &url, const QString &title,
                              const QString &artist, const QString &cover, int duration, int source)
{
    if (url.isEmpty() || m_next.index < 0 || m_next.track.path != hash
        || m_next.track.source != source) {
        return;
    }
    m_next.url = QUrl(url);
    m_next.title = title;
    m_next.artist = artist;
    m_next.cover = cover;
    m_next.duration = duration;
    m_engine.prepareNextSource(QUrl(url));
}

void Playback::onPlayFailed(const QString &hash, int source)
{
    if (hash != m_hash || source != m_source)
        return;
    m_onlinePending = false;
    m_engine.setSource(QUrl());
    m_next = {};
    if (!m_inplay)
        return;
    setInplay(false);
    if (m_queue.count() < 2 || m_autoSkipCount >= 5)
        return;
    ++m_autoSkipCount;
    const int index = m_cursor.takeManual(m_cycle == 2);
    if (index >= 0)
        playIndex(index);
}

int Playback::rowFor(int index, const QString &path) const
{
    if (index >= 0 && index < m_queue.count() && m_queue.trackAt(index).path == path)
        return index;
    return m_queue.indexOfPath(path);
}

void Playback::setInplay(bool inplay)
{
    if (m_inplay == inplay)
        return;
    m_inplay = inplay;
    emit inplayChanged();
}

void Playback::setMusicTitle(const QString &title)
{
    if (m_title == title)
        return;
    m_title = title;
    emit musicTitleChanged();
}

void Playback::setMusicArtist(const QString &artist)
{
    if (m_artist == artist)
        return;
    m_artist = artist;
    emit musicArtistChanged();
}

void Playback::setMusicHash(const QString &hash)
{
    if (m_hash == hash)
        return;
    m_hash = hash;
    emit musicHashChanged();
}

void Playback::setMusicSource(int source)
{
    if (m_source == source)
        return;
    m_source = source;
    emit musicSourceChanged();
}

void Playback::setLocalLyricsRequestPath(const QString &path)
{
    if (m_localLyricsRequestPath == path)
        return;
    m_localLyricsRequestPath = path;
    emit localLyricsRequestPathChanged();
}

void Playback::setCycleIndex(int index)
{
    const int clamped = qBound(0, index, 3);
    if (m_cycle == clamped)
        return;
    m_cycle = clamped;
    if (m_remote) {
        emit cycleIndexChanged();
        m_remote->setCycleIndex(clamped);
        return;
    }
    m_cursor.setCycle(clamped);
    Config::instance()->set_cycleIndex(clamped);
    emit cycleIndexChanged();
    prepareNext();
}

QString Playback::cycleIcon() const
{
    static const QString icons[] = {
        QStringLiteral("\uf118"), QStringLiteral("\uf115"),
        QStringLiteral("\uf0e2"), QStringLiteral("\uf03b")
    };
    return icons[qBound(0, m_cycle, 3)];
}

QString Playback::cycleTip() const
{
    static const QString tips[] = {
        QStringLiteral("列表循环"), QStringLiteral("单曲循环"),
        QStringLiteral("随机播放"), QStringLiteral("暂停操作")
    };
    return tips[qBound(0, m_cycle, 3)];
}

QString Playback::sourceText(int source) const
{
    return source < 0 || source == kSourceWebDav() ? QStringLiteral("本地")
                                                   : QStringLiteral("在线");
}

QString Playback::fmt(qint64 ms) const
{
    if (ms < 0)
        ms = 0;
    const qint64 seconds = ms / 1000;
    return QStringLiteral("%1:%2")
        .arg(seconds / 60, 2, 10, QLatin1Char('0'))
        .arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

void Playback::saveQueue()
{
    if (m_remote) {
        m_remote->saveQueue();
        return;
    }
    if (!m_queueLoaded)
        return;
    QJsonArray array;
    const QVector<QueueTrack> tracks = m_queue.tracks();
    for (const QueueTrack &track : tracks) {
        array.append(QJsonObject{
            {QStringLiteral("name"), track.name},
            {QStringLiteral("path"), track.path},
            {QStringLiteral("songer"), track.songer},
            {QStringLiteral("source"), track.source}
        });
    }
    Config::instance()->set_lastQueue(
        QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact)));
    Config::instance()->set_lastQueueIndex(m_queue.playListIndex());
    AppSettings::sync();
}

void Playback::loadQueue()
{
    m_queueLoaded = true;
    Config *config = Config::instance();

    if (m_queue.count() == 0 && config->autoRestoreQueue()) {
        const QJsonDocument document = QJsonDocument::fromJson(config->lastQueue().toUtf8());
        if (document.isArray()) {
            QVector<QueueTrack> tracks;
            const QJsonArray array = document.array();
            tracks.reserve(array.size());
            for (const QJsonValue &value : array) {
                const QJsonObject object = value.toObject();
                QueueTrack track;
                track.name = object.value(QStringLiteral("name")).toString();
                track.path = object.value(QStringLiteral("path")).toString();
                track.songer = object.value(QStringLiteral("songer")).toString();
                track.source = object.value(QStringLiteral("source")).toInt(-1);
                if (track.source < 0)
                    track.path = localFile(track.path);
                if (!track.path.isEmpty())
                    tracks.append(track);
            }
            if (!tracks.isEmpty()) {
                m_queue.appendTracks(tracks, false);
                const int index = config->lastQueueIndex();
                if (index >= 0 && index < m_queue.count()) {
                    m_queue.setPlayListIndex(index);
                    m_cursor.setIndex(index);
                }
            }
        }
    }

    restoreLastSong();
}

void Playback::restoreLastSong()
{
    Config *config = Config::instance();
    const QString hash = config->lastSongHash();
    if (hash.isEmpty())
        return;

    const int source = config->lastSongSource();
    const QString path = source < 0 ? localFile(hash) : hash;
    if (path.isEmpty())
        return;

    int index = m_queue.indexOfPath(path);
    if (index < 0) {
        QueueTrack track;
        track.name = config->lastSongName();
        track.path = path;
        track.songer = config->lastSongArtist();
        track.source = source;
        m_queue.appendTrack(track);
        index = m_queue.count() - 1;
    }

    const QueueTrack track = m_queue.trackAt(index);
    m_current = track;
    m_queue.setPlayListIndex(index);
    m_cursor.setIndex(index);
    setMusicTitle(track.name);
    setMusicArtist(track.songer);
    setMusicHash(track.path);
    setMusicSource(track.source);
    m_engine.setNoTitle(track.name);
    m_engine.setUrlStr(config->lastSongCover());
}

void Playback::clearHistory()
{
    if (m_remote) {
        m_history.applyRemoteClear();
        m_remote->clearHistory();
        return;
    }
    m_saveTimer.stop();
    m_history.clear();
}

void Playback::flush()
{
    if (m_remote)
        return;
    if (m_saveTimer.isActive()) {
        m_saveTimer.stop();
        m_history.save();
    }
}

QCborMap Playback::buildSnapshot() const
{
    return {
        {QStringLiteral("inplay"), m_inplay},
        {QStringLiteral("isLoaded"), isLoaded()},
        {QStringLiteral("isLoading"), isLoading()},
        {QStringLiteral("cycleIndex"), m_cycle},
        {QStringLiteral("volume"), m_volume},
        {QStringLiteral("outVolume"), outVolume()},
        {QStringLiteral("volumeStep"), volumeStep()},
        {QStringLiteral("volumeStepPercent"), m_volumeStepPercent},
        {QStringLiteral("muted"), m_muted},
        {QStringLiteral("sleepMode"), m_sleepMode},
        {QStringLiteral("sleepRemain"), m_sleepRemain},
        {QStringLiteral("sleepLabel"), sleepLabel()},
        {QStringLiteral("abA"), m_abA},
        {QStringLiteral("abB"), m_abB},
        {QStringLiteral("abArmed"), abArmed()},
        {QStringLiteral("localLyricsRequestPath"), m_localLyricsRequestPath},
        {QStringLiteral("musicTitle"), m_title},
        {QStringLiteral("musicArtist"), m_artist},
        {QStringLiteral("musicHash"), m_hash},
        {QStringLiteral("musicSource"), m_source}
    };
}

void Playback::applyRemoteState(const QCborMap &state)
{
    const bool oldLoaded = m_remoteLoaded;
    const bool oldLoading = m_remoteLoading;
    bool inplayDirty = false;

    if (state.contains(QStringLiteral("inplay"))) {
        const bool nextInplay = state.value(QStringLiteral("inplay")).toBool();
        if (m_inplay != nextInplay) {
            m_inplay = nextInplay;
            inplayDirty = true;
        }
    }

    if (state.contains(QStringLiteral("isLoaded")))
        m_remoteLoaded = state.value(QStringLiteral("isLoaded")).toBool();

    if (state.contains(QStringLiteral("isLoading"))) {
        m_remoteLoading = state.value(QStringLiteral("isLoading")).toBool();
    } else if (state.contains(QStringLiteral("inplay")) || state.contains(QStringLiteral("isLoaded"))) {
        m_remoteLoading = m_inplay && !m_remoteLoaded;
    }

    if (inplayDirty)
        emit inplayChanged();
    if (m_remoteLoaded != oldLoaded || m_remoteLoading != oldLoading)
        emit isLoadedChanged();

    if (state.contains(QStringLiteral("cycleIndex"))) {
        const int cycle = qBound(0, int(state.value(QStringLiteral("cycleIndex")).toInteger(m_cycle)), 3);
        if (m_cycle != cycle) {
            m_cycle = cycle;
            emit cycleIndexChanged();
        }
    }

    bool volumeDirty = false;
    bool mutedDirty = false;
    if (state.contains(QStringLiteral("volume"))) {
        const qreal vol = qBound(0.0, state.value(QStringLiteral("volume")).toDouble(m_volume), 1.0);
        if (!qFuzzyCompare(m_volume, vol)) {
            m_volume = vol;
            volumeDirty = true;
        }
    }
    if (state.contains(QStringLiteral("muted"))) {
        const bool muted = state.value(QStringLiteral("muted")).toBool(m_muted);
        if (m_muted != muted) {
            m_muted = muted;
            mutedDirty = true;
        }
    }
    if (mutedDirty)
        emit mutedChanged();
    if (volumeDirty || mutedDirty)
        emit volumeChanged();

    if (state.contains(QStringLiteral("volumeStepPercent"))) {
        const int step = qBound(1, int(state.value(QStringLiteral("volumeStepPercent")).toInteger(m_volumeStepPercent)), 50);
        if (m_volumeStepPercent != step) {
            m_volumeStepPercent = step;
            emit volumeStepChanged();
        }
    } else if (state.contains(QStringLiteral("volumeStep"))) {
        const qreal raw = state.value(QStringLiteral("volumeStep")).toDouble(volumeStep());
        const int step = qBound(1, qRound(raw <= 1.0 ? raw * 100.0 : raw), 50);
        if (m_volumeStepPercent != step) {
            m_volumeStepPercent = step;
            emit volumeStepChanged();
        }
    }

    const int oldSleepMode = m_sleepMode;
    const int oldSleepRemain = m_sleepRemain;
    const QString oldSleepLabel = sleepLabel();
    const bool hasSleepMode = state.contains(QStringLiteral("sleepMode"));
    const bool hasSleepRemain = state.contains(QStringLiteral("sleepRemain"));
    const bool hasSleepLabel = state.contains(QStringLiteral("sleepLabel"));
    if (hasSleepMode)
        m_sleepMode = qBound(0, int(state.value(QStringLiteral("sleepMode")).toInteger(m_sleepMode)), 2);
    if (hasSleepRemain)
        m_sleepRemain = qMax(0, int(state.value(QStringLiteral("sleepRemain")).toInteger(m_sleepRemain)));
    if (hasSleepLabel)
        m_remoteSleepLabel = state.value(QStringLiteral("sleepLabel")).toString();
    else if (hasSleepMode || hasSleepRemain)
        m_remoteSleepLabel.clear();
    if (m_sleepMode != oldSleepMode || m_sleepRemain != oldSleepRemain || sleepLabel() != oldSleepLabel)
        emit sleepChanged();

    const int oldAbA = m_abA;
    const int oldAbB = m_abB;
    if (state.contains(QStringLiteral("abA")))
        m_abA = int(state.value(QStringLiteral("abA")).toInteger(m_abA));
    if (state.contains(QStringLiteral("abB")))
        m_abB = int(state.value(QStringLiteral("abB")).toInteger(m_abB));
    if (m_abA != oldAbA || m_abB != oldAbB)
        emit abChanged();

    if (state.contains(QStringLiteral("localLyricsRequestPath")))
        setLocalLyricsRequestPath(state.value(QStringLiteral("localLyricsRequestPath")).toString());
    if (state.contains(QStringLiteral("musicTitle")))
        setMusicTitle(state.value(QStringLiteral("musicTitle")).toString());
    if (state.contains(QStringLiteral("musicArtist")))
        setMusicArtist(state.value(QStringLiteral("musicArtist")).toString());
    if (state.contains(QStringLiteral("musicHash")))
        setMusicHash(state.value(QStringLiteral("musicHash")).toString());
    if (state.contains(QStringLiteral("musicSource")))
        setMusicSource(int(state.value(QStringLiteral("musicSource")).toInteger(m_source)));
}
