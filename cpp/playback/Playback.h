// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include "module/CoverHelper.h"
#include "module/StreamCacheManager.h"
#include "PlaybackCursor.h"
#include "PlaybackHistory.h"
#include "audio/AudioEngine.h"

#include <QCborMap>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <atomic>
#include <functional>

class MusicApiService;
class PlaybackRemote;
class QQmlEngine;
class QJSEngine;

class Playback : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(AudioEngine *player READ player CONSTANT FINAL)
    Q_PROPERTY(QueueModel *queue READ queue CONSTANT FINAL)
    Q_PROPERTY(PlaybackHistory *history READ history CONSTANT FINAL)
    Q_PROPERTY(CoverHelper *coverHelper READ coverHelper CONSTANT FINAL)
    Q_PROPERTY(bool inplay READ inplay NOTIFY inplayChanged FINAL)
    Q_PROPERTY(bool isLoaded READ isLoaded NOTIFY isLoadedChanged FINAL)
    Q_PROPERTY(bool isLoading READ isLoading NOTIFY isLoadedChanged FINAL)
    Q_PROPERTY(int count READ count NOTIFY countChanged FINAL)
    Q_PROPERTY(int cycleIndex READ cycleIndex WRITE setCycleIndex NOTIFY cycleIndexChanged FINAL)
    Q_PROPERTY(QString cycleIcon READ cycleIcon NOTIFY cycleIndexChanged FINAL)
    Q_PROPERTY(QString cycleTip READ cycleTip NOTIFY cycleIndexChanged FINAL)
    Q_PROPERTY(qreal volume READ volume WRITE setVolume NOTIFY volumeChanged FINAL)
    Q_PROPERTY(qreal outVolume READ outVolume NOTIFY volumeChanged FINAL)
    Q_PROPERTY(qreal volumeStep READ volumeStep NOTIFY volumeStepChanged FINAL)
    Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY mutedChanged FINAL)
    Q_PROPERTY(int sleepMode READ sleepMode NOTIFY sleepChanged FINAL)
    Q_PROPERTY(int sleepRemain READ sleepRemain NOTIFY sleepChanged FINAL)
    Q_PROPERTY(QString sleepLabel READ sleepLabel NOTIFY sleepChanged FINAL)
    Q_PROPERTY(int abA READ abA NOTIFY abChanged FINAL)
    Q_PROPERTY(int abB READ abB NOTIFY abChanged FINAL)
    Q_PROPERTY(bool abArmed READ abArmed NOTIFY abChanged FINAL)
    Q_PROPERTY(QString localLyricsRequestPath READ localLyricsRequestPath NOTIFY localLyricsRequestPathChanged FINAL)
    Q_PROPERTY(QString musicTitle READ musicTitle NOTIFY musicTitleChanged FINAL)
    Q_PROPERTY(QString musicArtist READ musicArtist NOTIFY musicArtistChanged FINAL)
    Q_PROPERTY(QString musicHash READ musicHash NOTIFY musicHashChanged FINAL)
    Q_PROPERTY(int musicSource READ musicSource NOTIFY musicSourceChanged FINAL)
    Q_PROPERTY(int kSourceWebDav READ kSourceWebDav CONSTANT FINAL)

public:
    explicit Playback(QObject *parent);
    ~Playback() override;

    static Playback *create(QQmlEngine *qmlEngine, QJSEngine *jsEngine);
    static Playback *instance() { return s_instance; }
    static void notifyApiReady(MusicApiService *api);

    AudioEngine *player() { return &m_engine; }
    QueueModel *queue() { return &m_queue; }
    PlaybackHistory *history() { return &m_history; }
    CoverHelper *coverHelper() { return m_cover; }
    // 在线流缓存管理器（仅 daemon/单进程创建；UiClient 为空），供 RPC 查占用/清缓存用
    StreamCacheManager *streamCacheManager() const { return m_streamCache; }

    int count() const { return m_queue.count(); }
    bool inplay() const { return m_inplay; }
    bool isLoaded() const { return m_remote ? m_remoteLoaded : m_engine.loaded(); }
    bool isLoading() const { return m_remote ? m_remoteLoading : (m_inplay && !m_engine.loaded()); }
    int cycleIndex() const { return m_cycle; }
    void setCycleIndex(int index);
    QString cycleIcon() const;
    QString cycleTip() const;

    qreal volume() const { return m_volume; }
    Q_INVOKABLE void setVolume(qreal value);
    qreal outVolume() const { return m_muted ? 0.0 : m_volume; }
    qreal volumeStep() const { return m_volumeStepPercent / 100.0; }
    bool muted() const { return m_muted; }
    void setMuted(bool muted);

    int sleepMode() const { return m_sleepMode; }
    int sleepRemain() const { return m_sleepRemain; }
    QString sleepLabel() const;
    int abA() const { return m_abA; }
    int abB() const { return m_abB; }
    bool abArmed() const { return m_abA >= 0 && m_abB > m_abA; }

    QString localLyricsRequestPath() const { return m_localLyricsRequestPath; }
    QString musicTitle() const { return m_title; }
    QString musicArtist() const { return m_artist; }
    QString musicHash() const { return m_hash; }
    int musicSource() const { return m_source; }
    // WebDAV 不是在线音源，编号必须避开 ApiSource 的 0-5（3 是 QQ 音乐）
    int kSourceWebDav() const { return 90; }

    Q_INVOKABLE void playIndex(int index);
    Q_INVOKABLE void next(bool random = false);
    Q_INVOKABLE void previous();
    Q_INVOKABLE bool enqueue(const QString &name, const QString &path,
                             const QString &songer, int source);
    Q_INVOKABLE void playNext(const QString &name, const QString &path,
                              const QString &songer, int source);
    Q_INVOKABLE void playItem(const QString &name, const QString &path,
                              const QString &songer, int source);
    Q_INVOKABLE void playLocalSong(const QString &path, const QString &name);
    Q_INVOKABLE void togglePlay();
    Q_INVOKABLE void stepVolume(qreal delta);
    Q_INVOKABLE void toggleMute();
    Q_INVOKABLE void seekBy(qint64 ms);
    Q_INVOKABLE void seekBack();
    Q_INVOKABLE void seekForward();
    Q_INVOKABLE void setAbPoint(int which);
    Q_INVOKABLE void clearAb();
    Q_INVOKABLE void armSleep(int mode, int minutes);
    Q_INVOKABLE void stopSleep();
    Q_INVOKABLE void saveQueue();
    Q_INVOKABLE void clearHistory();
    Q_INVOKABLE void flush();
    Q_INVOKABLE QString sourceText(int source) const;
    Q_INVOKABLE QString fmt(qint64 ms) const;

    // 序列化与远程状态同步接口（供 Daemon RPC 与 UiClient Proxy 使用）
    QCborMap buildSnapshot() const;
    void applyRemoteState(const QCborMap &state);

signals:
    void countChanged();
    void inplayChanged();
    void isLoadedChanged();
    void cycleIndexChanged();
    void volumeChanged();
    void volumeStepChanged();
    void mutedChanged();
    void sleepChanged();
    void abChanged();
    void localLyricsRequestPathChanged();
    void musicTitleChanged();
    void musicArtistChanged();
    void musicHashChanged();
    void musicSourceChanged();
    void warned(const QString &text, int type);

private:
    friend class PlaybackRemote;

    struct Ready {
        int index = -1;
        QueueTrack track;
        QUrl url;
        QString title;
        QString artist;
        QString cover;
        int duration = 0;
    };

    void bindApi();
    void bindWebDav();
    void openLocal(const QueueTrack &track, const QString &localPath);
    void openOnline(const QueueTrack &track);
    void openWebDav(const QueueTrack &track);
    using StartSourceFn = std::function<void(const QUrl &source, const QVariantMap &headers)>;
    // 在线音乐缓存是否参与起播（daemon/单进程侧且有 manager 且开关已开）
    bool streamCacheActive() const;
    // 归还当前曲目的流缓存会话并清引擎提示（每次切歌的统一清理点）
    void releaseStreamSession();
    // 经流缓存起播一个在线地址：会话就绪后 start(本地缓存文件, {})；失败或迟迟不就绪则
    // start(原地址, 原 headers) 回退直连。start 是真正起播的动作，由调用方按现场状态定义
    void openStreamSession(const QUrl &remoteUrl, const QVariantMap &headers, const QString &cacheKey,
                           const StartSourceFn &start);
    // WebDAV 音频落地到 WebDavCache：audioPath 非空 = 流缓存已下完，直接收编；为空 = 直连播放，后台下载
    void adoptWebDavAudio(const QString &url, const QString &audioPath, const QString &auth,
                          const QString &lyricsUrl, const QString &coverUrl);
    // 回调仍属于当前曲目的会话？（切歌后会话对象可能被复用，靠代数 + 当前指针 + 曲目 hash 三重甄别）
    bool isCurrentStreamSession(int gen, const QString &hash,
                                const QPointer<StreamCacheSession> &guard) const;
    // 放弃当前会话改走直连：未起播从头播，已起播则从当前位置续播
    void fallbackFromStreamSession(bool discardCache = false);
    // 提前把下一首下进缓存（不注册无缝切换）；keepKey 是仍需保留的预热键
    void warmStreamSession(const QString &url, const QString &hash, int source);
    void releaseWarmStreamSession(const QString &keepKey = QString());
    static QString streamCacheKeyFor(const QString &hash, int source);
    void prepareNext();
    void onTrackAdvanced();
    void adoptAuto(int index, const TrackKey &key);
    void recordHistory();
    void loadQueue();
    void restoreLastSong();
    void sleepEnd();
    int rowFor(int index, const TrackKey &key) const;
    void setMusicHash(const QString &hash);
    void setMusicSource(int source);
    void setLocalLyricsRequestPath(const QString &path);
    void setMusicTitle(const QString &title);
    void setMusicArtist(const QString &artist);
    void setInplay(bool inplay);
    void updateVolume();
    void onQueueChanged();
    void onEngineMediaStatusChanged();
    void onEnginePositionChanged();
    void onEngineError(int code, const QString &message);
    void onEngineMetaDataChanged();
    void onLocalMetadataReady(const QString &filePath, const QVariantMap &meta);
    void onLocalLyricsReady(const QString &filePath, const QVariantList &lyrics,
                            const QVariantList &translate);
    void onLocalLyricsFailed(const QString &filePath);
    void onLocalCoverReady(const QString &filePath, const QString &coverUrl);
    void onWebDavCached(const QString &url, const QString &localPath);
    void onUrlplay(const QString &playurl, const QString &title, const QString &artist,
                   const QString &cover, const QString &solve, const QString &hash, int source);
    void onPlayUrlReady(const QString &hash, const QString &url, const QString &title,
                        const QString &artist, const QString &cover, int duration, int source);
    void onPlayFailed(const QString &hash, int source);

    AudioEngine m_engine;
    QueueModel m_queue;
    PlaybackHistory m_history;
    PlaybackCursor m_cursor;
    CoverHelper *m_cover = nullptr;
    QPointer<MusicApiService> m_api;
    // 在线流缓存（daemon/单进程侧）
    StreamCacheManager *m_streamCache = nullptr;
    struct StreamStart {
        QUrl remoteUrl;
        QVariantMap headers;
        StartSourceFn start;
        QString trackPath;
    };
    // 当前曲目的会话：QPointer 防悬挂；代数每次新会话递增，供回调丢弃切歌竞态下的过期事件
    QPointer<StreamCacheSession> m_streamSession;
    QString m_streamSessionKey;
    int m_streamSessionGen = 0;
    bool m_streamSessionStarted = false;   // 新歌已经通过本地缓存文件起播
    StreamStart m_streamStart;             // 回退直连所需的原始地址 / 头 / 起播动作
    QTimer m_streamStartTimer;             // 起播看门狗：迟迟不就绪就回退直连
    // 下一首的预热会话：提前下进缓存，播完切过去时直接命中
    QPointer<StreamCacheSession> m_warmSession;
    QString m_warmKey;
    inline static Playback *s_instance = nullptr;

    QTimer m_sleepTimer;
    QTimer m_pauseTimer;
    QTimer m_saveTimer;

    QueueTrack m_current;
    Ready m_next;
    std::atomic<int> m_audioIndex{-1};
    bool m_appending = false;
    bool m_onlinePending = false;
    bool m_webDavBound = false;
    bool m_queueLoaded = false;

    QString m_title = QStringLiteral("QueMusic");
    QString m_artist;
    QString m_hash;
    int m_source = -1;
    QString m_localLyricsRequestPath;
    QString m_jsonCover;
    int m_autoSkipCount = 0;

    int m_cycle = 0;
    bool m_inplay = false;
    bool m_muted = false;
    qreal m_volume = 0.6;
    int m_volumeStepPercent = 5;
    bool m_fadeEnabled = true;
    int m_fadeMs = 200;
    int m_shuffleAvoid = 2;
    int m_historyLimit = 200;

    int m_sleepMode = 0;
    int m_sleepRemain = 0;
    int m_abA = -1;
    int m_abB = -1;

    PlaybackRemote *m_remote = nullptr;
    bool m_remoteLoaded = false;
    bool m_remoteLoading = false;
    QString m_remoteSleepLabel;
};
