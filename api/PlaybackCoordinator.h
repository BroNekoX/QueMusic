// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
// 播放地址 / 歌词 / 下载元数据链路；通过信号向宿主发请求。

#ifndef PLAYBACKCOORDINATOR_H
#define PLAYBACKCOORDINATOR_H

#include <QDebug>
#include <QHash>
#include <QList>
#include <QSet>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

class QualityHashCache;
class QTimer;

class PlaybackCoordinator : public QObject
{
    Q_OBJECT

public:
    explicit PlaybackCoordinator(QualityHashCache *qualityCache, QObject *parent = nullptr);
    ~PlaybackCoordinator() override = default;

    void setDefaultSource(int source) { m_defaultSource = source; }
    void setKugouLoggedIn(bool loggedIn) { m_kugouLoggedIn = loggedIn; }
    void setSoundQuality(int quality) { m_soundQuality = quality; }
    void setSourcePlugins(const QList<int> &ids) { m_sourcePlugins = ids; }

    int beginPlay(const QString &hash, int source);
    void expectPlayHash(const QString &hash) { m_playHash = hash; }
    void expectPlaybackLyrics(const QString &hash, int source);
    void invalidate();

    void handleMusicInfo(const QVariantMap &data, int source);
    void handleLyricInfo(const QVariantMap &data, int source);
    void handleLyricSearchResult(const QVariant &info, int source, bool failed);

    void findLocalLyrics(const QString &filePath, const QString &title, const QString &artist,
                         int duration, int source = -1);
    void readLocalLyricsAsync(const QString &filePath, const QString &title,
                              const QString &artist, int duration, bool allowOnlineSearch);

signals:
    void urlplay(const QString &playurl, const QString &title, const QString &artist,
                 const QString &cover, const QString &solve, const QString &hash, int source);
    void playUrlReady(const QString &hash, const QString &url, const QString &title,
                      const QString &artist, const QString &cover, int duration, int source);
    void playFailed(const QString &hash, int source);
    void lowQualityRequested(const QString &hash, int source);
    void warned(const QString &text, int type);

    void lyricsReady(const QVariantList &lyrics, const QVariantList &translate);
    void localLyricsReady(const QString &filePath, const QVariantList &lyrics,
                          const QVariantList &translate);
    void localLyricsFailed(const QString &filePath);

    // 请求宿主代为发送（宿主统一计加载态 / 走音源注册表）。
    void lyricRequested(const QString &hash, int duration, int source);
    void searchRequested(const QString &action, const QVariantMap &args, int source);
    void downloadRequested(const QString &url, const QString &fileName, const QVariantMap &meta);

private:
    struct LyricSearch
    {
        QString filePath; // 为空 = 纯在线回退（B 站无字幕时用）
        QString title;
        QString artist;
        int duration = 0;
        int playGeneration = 0;
    };

    struct BiliTrack
    {
        QString hash;
        QString title;
        QString artist;
        int duration = 0;
    };

    using MediaKey = QPair<int, QString>;
    struct DownloadLyrics
    {
        quint64 request = 0;
        QList<QVariantMap> downloads;
    };

    int resolveSource(int source) const { return source < 0 ? m_defaultSource : source; }
    void finishDownloads(const MediaKey &key, const QVariantList &lyrics,
                         const QVariantList &translate);
    void findOnlineLyrics(const QString &title, const QString &artist, int duration);
    void startChain(const QVariantMap &data, const QString &hash, int source);
    void finishChain();
    void stopChain();
    void playResolved(const QVariantMap &payload, int source, const QString &hash, int type);
    void failPlay(const QVariantMap &data, const QString &hash, int source);
    static QString keywordOf(const QString &title, const QString &artist);

    QualityHashCache *m_qualityCache = nullptr;
    int m_defaultSource = 0;
    bool m_kugouLoggedIn = false;

    int m_playGeneration = 0;
    QString m_playHash;
    int m_playSource = -1;
    bool m_playPending = false;
    MediaKey m_playLyrics;

    int m_soundQuality = 2;
    QList<int> m_sourcePlugins;
    bool m_chainActive = false;
    bool m_chainLow = false;
    QSet<int> m_chainPending;
    QTimer *m_chainTimer = nullptr;
    QString m_chainHash;
    QString m_chainTrialUrl;
    QVariantMap m_chainData;
    int m_chainSource = -1;

    int m_localLyricsGeneration = 0;
    QHash<int, LyricSearch> m_localLyricSearches;   // 本地文件搜词（结果回填文件）
    QHash<int, LyricSearch> m_onlineLyricSearches;  // B 站无字幕时的在线回退
    QHash<MediaKey, LyricSearch> m_pendingLocalLyrics;
    QHash<MediaKey, DownloadLyrics> m_pendingDownloads;
    quint64 m_downloadRequest = 0;
    BiliTrack m_biliTrack;
};

#endif // PLAYBACKCOORDINATOR_H
