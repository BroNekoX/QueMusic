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

constexpr int kStreamStartTimeoutMs = 15000;   // 在线缓存起播看门狗：这么久还没进展就回退直连
const auto kQueueStateFile = QStringLiteral("playback-queue.json");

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
    m_streamCache->setCacheDir(config->streamCacheStorageDir());
    m_streamCache->setLimitBytes(qint64(config->streamCacheLimitMb()) * 1024 * 1024);
    connect(config, &Config::streamCacheDirChanged, this, [this, config] {
        m_streamCache->setCacheDir(config->streamCacheStorageDir());
    });
    connect(config, &Config::streamCacheLimitMbChanged, this, [this, config] {
        m_streamCache->setLimitBytes(qint64(config->streamCacheLimitMb()) * 1024 * 1024);
    });

    // 起播看门狗：缓存会话迟迟不就绪（网络卡死、探测失败后没有进展）就回退直连，
    // 不能让界面停在加载态。每次有下载进展就续期，下载完整文件较慢时不会误触发
    m_streamStartTimer.setSingleShot(true);
    m_streamStartTimer.setInterval(kStreamStartTimeoutMs);
    connect(&m_streamStartTimer, &QTimer::timeout, this, [this] {
        if (!m_streamSession || m_streamSessionStarted)
            return;
        qWarning() << "[playback] 在线缓存起播超时，回退直连";
        fallbackFromStreamSession();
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
    releaseWarmStreamSession();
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
    setMusicArtist(track.artist);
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
                           ? QStringLiteral("qrc:/QueMusic/resources/app/rainbowMusicIcon.jpg")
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
        m_engine.setUrlStr(QStringLiteral("qrc:/QueMusic/resources/app/rainbowMusicIcon.jpg"));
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

    setLocalLyricsRequestPath(QString());
    m_engine.setUrlStr(coverUrl.isEmpty()
                           ? QStringLiteral("qrc:/QueMusic/resources/app/rainbowMusicIcon.jpg")
                           : coverUrl);
    const QVariantMap headers = auth.isEmpty()
        ? QVariantMap()
        : QVariantMap{{QStringLiteral("Authorization"), auth}};
    // 开着在线缓存：经流缓存起播，失败自动回退等价的直连 http 播放（WebDAV 地址稳定，
    // 直接以 URL 做缓存键）。缓存就绪是异步的，旧歌必须立刻进加载态，否则等待期间它会一直放下去
    if (streamCacheActive()) {
        const QString url = track.path;
        m_engine.beginLoading();
        openStreamSession(QUrl(track.path), headers, QString(),
                          [this, url, auth, lyricsUrl, coverUrl](const QUrl &source, const QVariantMap &h) {
                              m_engine.setSourceHeaders(h);
                              if (!source.isLocalFile()) {
                                  // 回退了直连：音频照旧交给 WebDAV 自己的后台缓存落地
                                  adoptWebDavAudio(url, QString(), auth, lyricsUrl, coverUrl);
                              }
                              // 等缓存就绪期间按了暂停：只加载不起播
                              if (!m_inplay) {
                                  m_engine.setSource(source);
                                  if (!m_pauseTimer.isActive())
                                      m_engine.pause();
                                  return;
                              }
                              m_pauseTimer.stop();
                              setInplay(true);
                              m_engine.playSource(source, h, m_fadeEnabled ? m_fadeMs : 0);
                          });
        // 流缓存把音频下完后收编进 WebDAV 自己的缓存：同一首歌不再下载第二遍，
        // 歌词/封面仍由它取，之后这首歌与"后台下载落地"完全一致
        if (m_streamSession) {
            const int gen = m_streamSessionGen;
            const QPointer<StreamCacheSession> guard = m_streamSession;
            connect(guard.data(), &StreamCacheSession::completed, this, [this, gen, url, guard, auth,
                                                                        lyricsUrl, coverUrl] {
                if (!isCurrentStreamSession(gen, url, guard))
                    return;
                adoptWebDavAudio(url, guard->localPath(), auth, lyricsUrl, coverUrl);
            });
        }
        recordHistory();
        prepareNext();
        return;
    }
    if (cache)
        cache->cache(track.path, auth, lyricsUrl, coverUrl);
    m_engine.playSource(QUrl(track.path), headers, m_fadeEnabled ? m_fadeMs : 0);
    recordHistory();
    prepareNext();
}

// WebDAV 音频落地：audioPath 非空 = 在线音乐缓存已经下完，直接收编（不联网）；
// 为空 = 走的是直连播放，交给后台缓存去下
void Playback::adoptWebDavAudio(const QString &url, const QString &audioPath, const QString &auth,
                                const QString &lyricsUrl, const QString &coverUrl)
{
    auto *cache = WebDavCache::instance();
    if (!cache)
        return;
    if (!audioPath.isEmpty())
        cache->adoptAudio(url, audioPath, auth, lyricsUrl, coverUrl);
    else
        cache->cache(url, auth, lyricsUrl, coverUrl);
}

// 归还当前曲目的流缓存会话并清引擎提示。引用归零后 manager 停网络、保 .part 供下次续传。
void Playback::releaseStreamSession()
{
    m_streamStartTimer.stop();
    m_streamSessionKey.clear();
    m_streamStart = {};
    m_streamSessionStarted = false;
    m_engine.setStreamingHints(0, 0, {});
    if (m_streamSession) {
        // 先断开本对象在该会话上的全部回调，再归还引用：同键的会话对象会被 manager 复用，
        // 残留连接可能在 A→B→A 后收到补发的 ready 而过期起播
        disconnect(m_streamSession.data(), nullptr, this, nullptr);
        if (m_streamCache)
            m_streamCache->release(m_streamSession.data());
        m_streamSession = nullptr;
    }
}

bool Playback::streamCacheActive() const
{
    return m_streamCache && Config::instance()->streamCacheEnabled();
}

QString Playback::streamCacheKeyFor(const QString &hash, int source)
{
    // 同一首歌换了音质就是另一个文件，音质要进键
    return QStringLiteral("online:%1:%2:%3")
        .arg(source)
        .arg(hash)
        .arg(Config::instance()->soundQuality());
}

bool Playback::isCurrentStreamSession(int gen, const QString &hash,
                                      const QPointer<StreamCacheSession> &guard) const
{
    return !guard.isNull() && gen == m_streamSessionGen && guard == m_streamSession
           && hash == m_current.path;
}

// 经流缓存起播在线地址。manager 按 Direct / Streamed / WaitForComplete 给出 ready：
//   Direct / WaitForComplete → ready 时 localPath 是完整文件
//   Streamed                → ready 时 localPath 是 .part，带供数探针与总字节数边下边播
// 三条出口必达其一：起播、failed 回退直连、看门狗超时回退直连。不存在静默卡死的路径。
void Playback::openStreamSession(const QUrl &remoteUrl, const QVariantMap &headers,
                                 const QString &cacheKey, const StartSourceFn &start)
{
    m_streamStartTimer.stop();
    m_streamSessionStarted = false;
    m_streamSessionKey = cacheKey;
    m_streamStart = StreamStart{remoteUrl, headers, start, m_current.path};

    StreamCacheSession *session = m_streamCache ? m_streamCache->obtain(remoteUrl, headers, cacheKey)
                                                : nullptr;
    if (!session) {
        // 空 / 非 http(s) 地址拿不到会话：与开关关闭等价，直接直连
        m_engine.setStreamingHints(0, 0, {});
        start(remoteUrl, headers);
        prepareNext();
        return;
    }

    m_streamSession = session;
    const int gen = ++m_streamSessionGen;
    const QPointer<StreamCacheSession> guard(session);
    const QString hash = m_current.path;

    connect(session, &StreamCacheSession::ready, this, [this, gen, hash, guard, start] {
        if (!isCurrentStreamSession(gen, hash, guard))
            return;   // 已切歌 / 已回退：过期回调丢弃
        m_streamStartTimer.stop();
        const QString path = guard->localPath();
        if (path.isEmpty()) {
            // ready 却没有可播路径：不该发生，按失败处理回退直连
            qWarning() << "[playback] 在线缓存会话就绪但无可播路径，回退直连";
            fallbackFromStreamSession();
            return;
        }
        if (guard->strategy() == StreamCacheSession::Strategy::Streamed) {
            // 边下边播：解码器读 .part，读到前沿等数据；总字节数用于按文件大小估时长的格式
            m_engine.setStreamingHints(0, guard->totalBytes(), guard->feedingProbe(),
                                       guard->completeProbe());
        } else {
            m_engine.setStreamingHints(0, 0, {});
        }
        m_streamSessionStarted = true;
        start(QUrl::fromLocalFile(path), QVariantMap());
        // 起播此刻 engine.source() 才就位：补一次预取（与直连路径在 playSource 后预取对齐）
        prepareNext();
    });
    connect(session, &StreamCacheSession::failed, this, [this, gen, hash, guard](const QString &reason) {
        if (!isCurrentStreamSession(gen, hash, guard))
            return;   // 已切歌：过期失败事件丢弃（会话引用已由切歌路径归还）
        qWarning() << "[playback] 在线缓存不可用，回退直连:" << reason;
        fallbackFromStreamSession();
    });
    connect(session, &StreamCacheSession::progressed, this, [this, gen, hash, guard] {
        // 起播前每次有下载进展就给看门狗续期；起播后由会话自己的续传重试兜底
        if (m_streamSessionStarted || !isCurrentStreamSession(gen, hash, guard))
            return;
        m_streamStartTimer.start();
    });
    m_streamStartTimer.start();
}

void Playback::fallbackFromStreamSession(bool discardCache)
{
    if (!m_streamSession || m_streamStart.trackPath != m_current.path) {
        releaseStreamSession();
        return;
    }
    // 由 failed 回调 / 起播看门狗 / 缓存文件播放失败调用，且会话仍是当前曲目的。
    // 未起播：直连从头播；已起播后缓存断了：直连从当前位置续播，不从头来。
    const StreamStart info = m_streamStart;
    const qint64 resumePos = m_streamSessionStarted ? m_engine.position() : 0;
    const QPointer<StreamCacheSession> guard = m_streamSession;

    m_streamStartTimer.stop();
    m_streamSessionKey.clear();
    m_streamStart = {};
    m_streamSession = nullptr;
    m_streamSessionStarted = false;
    m_engine.setStreamingHints(0, 0, {});
    if (guard) {
        disconnect(guard.data(), nullptr, this, nullptr);
        if (m_streamCache) {
            if (discardCache)
                m_streamCache->discard(guard.data());
            else
                m_streamCache->release(guard.data());
        }
    }
    if (!info.start)
        return;
    info.start(info.remoteUrl, info.headers);
    if (resumePos > 1000)
        m_engine.setPosition(resumePos);
    prepareNext();
}

void Playback::warmStreamSession(const QString &url, const QString &hash, int source)
{
    if (!m_streamCache)
        return;
    const QString key = streamCacheKeyFor(hash, source);
    // 正在播的就是它（再次 obtain 会给当前会话补发 ready，把在播的歌重新起播）/ 已经在预热
    if (key == m_streamSessionKey || (m_warmSession && key == m_warmKey))
        return;
    releaseWarmStreamSession(key);
    // 只取引用、不接信号：目的只是提前把文件下进缓存
    if (StreamCacheSession *session = m_streamCache->obtain(QUrl(url), {}, key)) {
        m_warmSession = session;
        m_warmKey = key;
    }
}

void Playback::releaseWarmStreamSession(const QString &keepKey)
{
    if (!m_warmSession)
        return;
    if (!keepKey.isEmpty() && keepKey == m_warmKey)
        return;
    if (m_streamCache)
        m_streamCache->release(m_warmSession.data());
    m_warmSession = nullptr;
    m_warmKey.clear();
}

void Playback::prepareNext()
{
    m_next = {};
    // 下一首换了 / 没有下一首时，不再属于新目标的预热会话要归还，别为不播的歌继续下载
    auto noNext = [this] {
        m_engine.clearNextSource();
        releaseWarmStreamSession();
    };
    if (!m_inplay || m_sleepMode == 2) {
        noNext();
        return;
    }
    if (m_engine.source().isEmpty()) {
        noNext();
        return;
    }
    const int index = m_cursor.peekAuto();
    if (index < 0) {
        noNext();
        return;
    }
    const QueueTrack track = m_cursor.track(index);
    if (track.path.isEmpty()) {
        noNext();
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
        releaseWarmStreamSession();
        return;
    }

    m_engine.clearNextSource();
    const bool online = track.source > 0 && track.source != kSourceWebDav();
    releaseWarmStreamSession(online && streamCacheActive()
                                 ? streamCacheKeyFor(track.path, track.source)
                                 : QString());
    if (online) {
        m_next.index = index;
        m_next.track = track;
        bindApi();
        if (m_api)
            m_api->prefetchMusicInfo(track.path, track.source);
    }
}

void Playback::onTrackAdvanced()
{
    if (m_sleepMode == 2) {
        sleepEnd();
        return;
    }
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

    QMetaObject::invokeMethod(this, [this, index, key = track.key()] {
        adoptAuto(index, key);
    }, Qt::QueuedConnection);
}

void Playback::adoptAuto(int index, const TrackKey &key)
{
    if (m_audioIndex.load(std::memory_order_acquire) != index)
        return;
    if (m_sleepMode == 2) {
        sleepEnd();
        return;
    }
    const int row = rowFor(index, key);
    if (row < 0)
        return;
    // 自动切歌：归还上一在线源的缓存会话并清引擎提示（新源已由解码线程直开，无流提示）
    releaseStreamSession();
    const QueueTrack track = m_queue.trackAt(row);
    const bool ready = m_next.index == index && m_next.track.key() == track.key();
    const QString title = ready && !m_next.title.isEmpty() ? m_next.title : track.name;
    const QString artist = ready && !m_next.artist.isEmpty() ? m_next.artist : track.artist;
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
                           ? QStringLiteral("qrc:/QueMusic/resources/app/rainbowMusicIcon.jpg")
                           : autoCover);
    m_engine.setSourceHeaders({});

    if (ready && !m_next.url.isEmpty()) {
        m_engine.adoptSource(m_next.url);
    } else if (track.source < 0) {
        m_engine.adoptSource(QUrl::fromLocalFile(localFile(track.path)));
    }

    if (m_api) {
        m_api->invalidatePlayRequest();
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
    // 手动切歌跟随循环模式（random 参数仅兼容旧调用点，不再作为唯一依据）。
    Q_UNUSED(random)
    const bool shuffle = m_cycle == PlaybackCursor::Shuffle;
    if (m_remote) {
        m_remote->next(shuffle);
        return;
    }
    const int index = m_cursor.takeManual(shuffle);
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
    if (itemPath.isEmpty() || m_queue.indexOfTrack(itemPath, source) >= 0)
        return false;
    QueueTrack track;
    track.name = name;
    track.path = itemPath;
    track.artist = songer;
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
    const int existing = m_queue.indexOfTrack(itemPath, source);
    if (existing >= 0) {
        m_queue.moveTo(existing, m_queue.playListIndex() + 1);
        return;
    }
    QueueTrack track;
    track.name = name;
    track.path = itemPath;
    track.artist = songer;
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
    int index = m_queue.indexOfTrack(itemPath, source);
    if (index < 0) {
        QueueTrack track;
        track.name = name;
        track.path = itemPath;
        track.artist = songer;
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
    const int index = m_queue.indexOfTrack(localPath, -1);
    if (index >= 0) {
        playIndex(index);
        return;
    }
    // 队列外的本地文件不经过 playIndex，也要取消旧歌的起播计时器。
    releaseStreamSession();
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
    const bool wasAtEnd = m_sleepMode == 2;
    m_sleepMode = qBound(0, mode, 2);
    m_sleepRemain = mode == 1 ? qMax(1, minutes) * 60 : 0;
    if (wasAtEnd || m_sleepMode == 2)
        prepareNext();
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
    const bool wasAtEnd = m_sleepMode == 2;
    m_sleepMode = 0;
    m_sleepRemain = 0;
    m_sleepTimer.stop();
    if (wasAtEnd)
        prepareNext();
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
    setInplay(false);
    stopSleep();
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
    const int row = m_current.path.isEmpty() ? -1 : rowFor(m_queue.playListIndex(), m_current.key());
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
    // 经本地缓存文件起播后引擎才报错（文件损坏 / 容器不识别 / 等数据超时）：丢弃这份缓存，
    // 从当前位置回退直连重试一次；直连再报错才走下面的自动跳过
    if (m_streamSessionStarted && m_streamSession) {
        qWarning() << "[playback] 缓存文件播放失败，丢弃并回退直连:" << message;
        fallbackFromStreamSession(true);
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
        m_engine.setUrlStr(QStringLiteral("qrc:/QueMusic/resources/app/rainbowMusicIcon.jpg"));
}

void Playback::onWebDavCached(const QString &url, const QString &localPath)
{
    // 直连播放时引擎的源就是这个地址；经在线缓存起播时引擎读的是缓存文件，只要当前曲目
    // 就是它并且确实走的流缓存，落地后的标签/歌词/封面同样走本地那套
    const bool viaStreamCache = m_streamSession && m_streamSessionStarted && m_current.path == url;
    if (m_engine.source().toString() != url && !viaStreamCache)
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
    const TrackKey key{hash, source};
    const bool pending = m_onlinePending && m_current.key() == key;
    if (m_onlinePending && !pending)
        return;
    m_onlinePending = false;
    // 搜索结果直接点播不经过 playIndex。接受新请求后才归还旧会话；
    // 此刻确定起播意图，后续异步回调须尊重用户在加载期间的暂停操作。
    if (!pending) {
        releaseStreamSession();
        m_pauseTimer.stop();
        setInplay(true);
        if (streamCacheActive()) {
            m_engine.clearNextSource();
            m_engine.beginLoading();
        }
    }
    int index = rowFor(m_queue.playListIndex(), key);
    if (index < 0) {
        QueueTrack track;
        track.name = title;
        track.path = hash;
        track.artist = artist;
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
    m_engine.setUrlStr(cover.isEmpty() ? QStringLiteral("qrc:/QueMusic/resources/app/rainbowMusicIcon.jpg") : cover);
    m_engine.setSourceHeaders({});
    if (m_api) {
        m_api->setLyricsData({});
        m_api->setLyricsTranslate({});
    }
    // 起播动作（本地缓存文件或回退直连的 playurl 都走这里，保持占位暂停/起播分支与现状一致）。
    // 暂停与否在调用时判断：开着在线缓存时它可能要等缓存就绪才被调用，期间用户可能按了暂停
    const auto startSource = [this](const QUrl &source, const QVariantMap &headers) {
        m_engine.setSourceHeaders(headers);
        if (!m_inplay) {
            m_engine.setSource(source);
            if (!m_pauseTimer.isActive())
                m_engine.pause();
            return;
        }
        m_pauseTimer.stop();
        setInplay(true);
        m_engine.playSource(source, headers, m_fadeEnabled ? m_fadeMs : 0);
    };
    if (streamCacheActive()) {
        // 开关开启：经流缓存起播，失败自动回退直连。在线播放地址带签名/时间戳、每次都不同，
        // 缓存键用歌曲身份（音源 + hash + 音质），否则同一首歌第二次永远命不中
        openStreamSession(QUrl(playurl), QVariantMap(), streamCacheKeyFor(hash, source), startSource);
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
    if (streamCacheActive()) {
        // 开着在线缓存：不把直连地址交给引擎做无缝切换（那条路会绕过缓存直接走 http）。
        // 改为提前把下一首下进缓存，播完走正常的 playIndex → 缓存起播
        warmStreamSession(url, hash, source);
        return;
    }
    m_engine.prepareNextSource(QUrl(url));
}

void Playback::onPlayFailed(const QString &hash, int source)
{
    if (hash != m_hash || source != m_source)
        return;
    m_onlinePending = false;
    releaseStreamSession();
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

int Playback::rowFor(int index, const TrackKey &key) const
{
    if (index >= 0 && index < m_queue.count() && m_queue.trackAt(index).key() == key)
        return index;
    return m_queue.indexOfTrack(key.first, key.second);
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
            {QStringLiteral("songer"), track.artist},
            {QStringLiteral("source"), track.source}
        });
    }
    const QJsonDocument state(QJsonObject{
        {QStringLiteral("tracks"), array},
        {QStringLiteral("index"), m_queue.playListIndex()}
    });
    if (!AppSettings::savePlaybackState(kQueueStateFile, state)) {
        qWarning() << "[playback] 无法保存播放队列";
        return;
    }

    // 新文件提交后才移除旧数据，写入失败时仍可从旧版配置恢复。
    const auto options = QStringLiteral("Options");
    const auto legacyQueue = QStringLiteral("lastQueue");
    const auto legacyIndex = QStringLiteral("lastQueueIndex");
    if (AppSettings::value(options, legacyQueue).isValid()
        || AppSettings::value(options, legacyIndex).isValid()) {
        AppSettings::remove(options, legacyQueue);
        AppSettings::remove(options, legacyIndex);
        AppSettings::sync();
    }
}

void Playback::loadQueue()
{
    m_queueLoaded = true;
    Config *config = Config::instance();

    if (m_queue.count() == 0 && config->autoRestoreQueue()) {
        const QJsonObject state = AppSettings::loadPlaybackState(kQueueStateFile).object();
        QJsonValue savedTracks = state.value(QStringLiteral("tracks"));
        int index = state.value(QStringLiteral("index")).toInt(-1);
        if (!savedTracks.isArray()) {
            const auto options = QStringLiteral("Options");
            const auto legacy = AppSettings::value(options, QStringLiteral("lastQueue")).toString();
            savedTracks = QJsonDocument::fromJson(legacy.toUtf8()).array();
            index = AppSettings::get<int>(options, "lastQueueIndex", -1);
        }
        const QJsonArray array = savedTracks.toArray();
        if (!array.isEmpty()) {
            QVector<QueueTrack> tracks;
            tracks.reserve(array.size());
            for (const QJsonValue &value : array) {
                const QJsonObject object = value.toObject();
                QueueTrack track;
                track.name = object.value(QStringLiteral("name")).toString();
                track.path = object.value(QStringLiteral("path")).toString();
                track.artist = object.value(QStringLiteral("songer")).toString();
                track.source = object.value(QStringLiteral("source")).toInt(-1);
                if (track.source < 0)
                    track.path = localFile(track.path);
                if (!track.path.isEmpty())
                    tracks.append(track);
            }
            if (!tracks.isEmpty()) {
                m_queue.appendTracks(tracks, false);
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

    int index = m_queue.indexOfTrack(path, source);
    if (index < 0) {
        QueueTrack track;
        track.name = config->lastSongName();
        track.path = path;
        track.artist = config->lastSongArtist();
        track.source = source;
        m_queue.appendTrack(track);
        index = m_queue.count() - 1;
    }

    const QueueTrack track = m_queue.trackAt(index);
    m_current = track;
    m_queue.setPlayListIndex(index);
    m_cursor.setIndex(index);
    setMusicTitle(track.name);
    setMusicArtist(track.artist);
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
