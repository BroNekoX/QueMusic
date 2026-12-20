// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#ifndef MUSICAPISERVICE_H
#define MUSICAPISERVICE_H

#include <QCborMap>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QUrl>
#include "SearchRequests.h"
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <memory>

#include "MusicSource.h"
#include "OnlineListModel.h"
#include "../cpp/DownloadManager.h"

class AccountManager;
class ApiResultRouter;
class BilibiliApi;
class KugouApi;
class LocalMedia;
class MvProxy;
class NeteaseCloudApi;
class AppleMusicApi;
class PlaybackCoordinator;
class QQMusicApi;
class SpotifyApi;
class QualityHashCache;
class QQmlEngine;
class QJSEngine;
class ScriptSourceHost;

class MusicApiService : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(MusicApi)
    QML_SINGLETON

    Q_PROPERTY(int songSource READ songSource WRITE setSongSource NOTIFY songSourceChanged FINAL)
    Q_PROPERTY(QVariantList sources READ sources NOTIFY sourcesChanged FINAL)
    Q_PROPERTY(QStringList sourceNames READ sourceNames NOTIFY sourcesChanged FINAL)
    Q_PROPERTY(QVariantList sourceIds READ sourceIds NOTIFY sourcesChanged FINAL)
    Q_PROPERTY(int soundQuality READ soundQuality WRITE setSoundQuality NOTIFY soundQualityChanged FINAL)
    Q_PROPERTY(QVariantList sourcePlugins READ sourcePlugins NOTIFY sourcePluginsChanged FINAL)

    Q_PROPERTY(OnlineListModel *searchSongsResults READ searchSongsResults CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *newSongs READ newSongs CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *recommendSongs READ recommendSongs CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *musicPlaylists READ musicPlaylists CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *allPlaylistMenu READ allPlaylistMenu CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *playlistSong READ playlistSong CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *hotPlayLists READ hotPlayLists CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *recommendPlaylists READ recommendPlaylists CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *getHotlistMenu READ getHotlistMenu CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *musicToplist READ musicToplist CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *toplistList READ toplistList CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *singerList READ singerList CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *personalFm READ personalFm CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *personalRadar READ personalRadar CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *comments READ comments CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *userPlaylists READ userPlaylists CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *userFavoriteSongs READ userFavoriteSongs CONSTANT FINAL)
    Q_PROPERTY(OnlineListModel *followedArtists READ followedArtists CONSTANT FINAL)
    Q_PROPERTY(bool commentsHasMore READ commentsHasMore NOTIFY commentsHasMoreChanged FINAL)

    Q_PROPERTY(QString mvTitle READ mvTitle NOTIFY mvMetaChanged FINAL)
    Q_PROPERTY(QString mvArtist READ mvArtist NOTIFY mvMetaChanged FINAL)
    Q_PROPERTY(QString mvCover READ mvCover NOTIFY mvMetaChanged FINAL)
    Q_PROPERTY(QString mvSourceName READ mvSourceName NOTIFY mvMetaChanged FINAL)
    Q_PROPERTY(int mvSourceId READ mvSourceId NOTIFY mvMetaChanged FINAL)
    Q_PROPERTY(QString mvUrl READ mvUrl NOTIFY mvUrlChanged FINAL)
    Q_PROPERTY(bool mvLoading READ mvLoading NOTIFY mvLoadingChanged FINAL)
    Q_PROPERTY(QString mvError READ mvError NOTIFY mvErrorChanged FINAL)

    Q_PROPERTY(QVariantList lyricsData READ lyricsData WRITE setLyricsData NOTIFY lyricsDataChanged FINAL)
    Q_PROPERTY(QVariantList lyricsTranslate READ lyricsTranslate WRITE setLyricsTranslate NOTIFY lyricsTranslateChanged FINAL)

    Q_PROPERTY(bool lyricFollowActive READ lyricFollowActive WRITE setLyricFollowActive NOTIFY lyricFollowActiveChanged FINAL)
    Q_PROPERTY(qlonglong lyricPositionMs READ lyricPositionMs WRITE setLyricPositionMs NOTIFY lyricPositionMsChanged FINAL)
    Q_PROPERTY(int lyricOffsetMs READ lyricOffsetMs WRITE setLyricOffsetMs NOTIFY lyricOffsetMsChanged FINAL)
    Q_PROPERTY(int lyricIndex READ lyricIndex NOTIFY lyricIndexChanged FINAL)

    Q_PROPERTY(bool loadState READ loadState WRITE setLoadState NOTIFY loadStateChanged FINAL)
    Q_PROPERTY(QVariant globalid READ globalid WRITE setGlobalid NOTIFY globalidChanged FINAL)
    Q_PROPERTY(QVariant globaltagid READ globaltagid WRITE setGlobaltagid NOTIFY globaltagidChanged FINAL)
    Q_PROPERTY(QVariant globalinfo READ globalinfo WRITE setGlobalinfo NOTIFY globalinfoChanged FINAL)
    Q_PROPERTY(int nowIndex READ nowIndex WRITE setNowIndex NOTIFY nowIndexChanged FINAL)
    Q_PROPERTY(int songFilter MEMBER m_songFilter NOTIFY songFilterChanged FINAL)
    Q_PROPERTY(DownloadManager *downloader READ downloader CONSTANT FINAL)
    Q_PROPERTY(QString downloadPath READ downloadPath WRITE setDownloadPath NOTIFY downloadPathChanged FINAL)

public:
    explicit MusicApiService(QObject *parent);
    ~MusicApiService() override;

    static MusicApiService *create(QQmlEngine *qmlEngine, QJSEngine *jsEngine);
    static MusicApiService *instance();
    static void setSharedAccountManager(AccountManager *am);

    void setAccountManager(AccountManager *am);

    int songSource() const { return m_source; }
    void setSongSource(int source);

    int soundQuality() const { return m_soundQuality; }
    void setSoundQuality(int quality);

    QVariantList sources() const { return m_sourceList; }
    QStringList sourceNames() const { return m_sourceNames; }
    QVariantList sourceIds() const { return m_sourceIds; }
    Q_INVOKABLE int sourceIdAt(int index) const;
    Q_INVOKABLE QString sourceNameOf(int source) const;
    Q_INVOKABLE QVariantMap selfCheck() const;
    Q_INVOKABLE void reloadSources();

    OnlineListModel *searchSongsResults() { return &m_searchSongsResults; }

    QString mvTitle() const { return m_mvTitle; }
    QString mvArtist() const { return m_mvArtist; }
    QString mvCover() const { return m_mvCover; }
    QString mvSourceName() const { return sourceNameOf(m_mvSource); }
    int mvSourceId() const { return m_mvSource; }
    QString mvUrl() const { return m_mvUrl; }
    bool mvLoading() const { return m_mvLoading; }
    QString mvError() const { return m_mvError; }
    OnlineListModel *newSongs() { return &m_newSongs; }
    OnlineListModel *recommendSongs() { return &m_recommendSongs; }
    OnlineListModel *musicPlaylists() { return &m_musicPlaylists; }
    OnlineListModel *playlistSong() { return &m_playlistSong; }
    OnlineListModel *hotPlayLists() { return &m_hotPlayLists; }
    OnlineListModel *recommendPlaylists() { return &m_recommendPlaylists; }
    OnlineListModel *getHotlistMenu() { return &m_getHotlistMenu; }
    OnlineListModel *musicToplist() { return &m_musicToplist; }
    OnlineListModel *toplistList() { return &m_toplistList; }
    OnlineListModel *singerList() { return &m_singerList; }
    OnlineListModel *personalFm() { return &m_personalFm; }
    OnlineListModel *personalRadar() { return &m_personalRadar; }
    OnlineListModel *comments() { return &m_comments; }
    OnlineListModel *userPlaylists() { return &m_userPlaylists; }
    OnlineListModel *userFavoriteSongs() { return &m_userFavoriteSongs; }
    OnlineListModel *followedArtists() { return &m_followedArtists; }
    bool commentsHasMore() const { return m_commentsHasMore; }
    void setCommentsHasMore(bool hasMore);

    OnlineListModel *allPlaylistMenu() { return &m_allPlaylistMenu; }
    QVariantList lyricsData() const { return m_lyricsData; }
    void setLyricsData(const QVariantList &data);
    QVariantList lyricsTranslate() const { return m_lyricsTranslate; }
    void setLyricsTranslate(const QVariantList &translate);

    bool lyricFollowActive() const { return m_lyricFollowActive; }
    void setLyricFollowActive(bool active);
    qlonglong lyricPositionMs() const { return m_lyricPositionMs; }
    void setLyricPositionMs(qlonglong ms);
    int lyricOffsetMs() const { return m_lyricOffsetMs; }
    void setLyricOffsetMs(int ms);
    int lyricIndex() const { return m_lyricIndex; }

    bool loadState() const { return m_loadState; }
    void setLoadState(bool state);
    QVariant globalid() const { return m_globalid; }
    void setGlobalid(const QVariant &value);
    QVariant globaltagid() const { return m_globaltagid; }
    void setGlobaltagid(const QVariant &value);
    QVariant globalinfo() const { return m_globalinfo; }
    void setGlobalinfo(const QVariant &value);
    int nowIndex() const { return m_nowIndex; }
    void setNowIndex(int index);

    DownloadManager *downloader() { return &m_downloader; }
    QString downloadPath() const { return m_downloader.downloadPath(); }
    void setDownloadPath(const QString &path);

    Q_INVOKABLE void searchSongs(const QString &keyword, int type, int page, int pageSize,
                                 int source = -1);
    Q_INVOKABLE void searchMvs(const QString &keyword, int page = 1, int pageSize = 20,
                               int source = -1);
    Q_INVOKABLE bool playMv(const QVariantMap &mv, int source = -1);
    Q_INVOKABLE void switchMvSource(int source);
    Q_INVOKABLE void retryMv();
    Q_INVOKABLE void getPlaylistMenu(int type, int source = -1);
    Q_INVOKABLE void getMusicPlaylists(const QString &tagid, int page = 1, int pageSize = 20,
                                       int source = -1);
    Q_INVOKABLE void getCategoryPlaylists(const QString &id, int page = 1, int pageSize = 20,
                                          int source = -1);
    Q_INVOKABLE void getPlaylistSongs(const QString &listid, int page = 1, int pageSize = 20,
                                      int source = -1);
    Q_INVOKABLE void getRecommendSongs(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getHotPlaylistMenu(int type, int source = -1);
    Q_INVOKABLE void getHotPlaylists(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getRecommendPlaylists(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getNewSongs(int type, int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getAllToplist(int source = -1);
    Q_INVOKABLE void getMusicToplist(int page, int pageSize, int rankid, int source = -1);
    Q_INVOKABLE void getHotSingers(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getSingerCategory(int area, int page = 1, int pageSize = 30,
                                       int source = -1);
    Q_INVOKABLE void getSingerSongs(const QString &singerid, int page = 1, int pageSize = 20,
                                    int source = -1);
    Q_INVOKABLE void getMusicInfo(const QString &hash, int type = 0, int source = -1);
    QVariantList sourcePlugins() const;
    Q_INVOKABLE void setSourcePluginEnabled(int id, bool on);
    Q_INVOKABLE QString importSourcePlugin(const QUrl &path);
    Q_INVOKABLE QString removeSourcePlugin(int id);
    Q_INVOKABLE void revealSourcePlugins();
    // 在系统文件管理器中打开本地目录；文件则打开其所在目录。接受绝对路径或 file:/// URL
    Q_INVOKABLE void revealInFileManager(const QString &path);
    Q_INVOKABLE QString localFilePath(const QUrl &url) const { return url.toLocalFile(); }
    Q_INVOKABLE QUrl localFileUrl(const QString &path) const { return QUrl::fromLocalFile(path); }
    Q_INVOKABLE void getMusicInfoAtQuality(const QString &hash, int type, int source,
                                           int quality);
    Q_INVOKABLE void prefetchMusicInfo(const QString &hash, int source = -1);
    void invalidatePlayRequest();
    Q_INVOKABLE void getLyricInfo(const QString &hash, int duration, int source = -1);
    Q_INVOKABLE void getPersonalFm(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getPersonalRadar(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getComments(const QString &hash, int page = 1, int pageSize = 30,
                                 int source = -1);
    Q_INVOKABLE void getUserPlaylists(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getUserFavoriteSongs(int page = 1, int pageSize = 20, int source = -1);
    Q_INVOKABLE void getFollowedArtists(int page = 1, int pageSize = 20, int source = -1);

    // 该音源一次请求最多能取多少首歌单曲目（界面用它决定「播放整个歌单」的分页粒度）。
    Q_INVOKABLE int playlistBulkLimit(int source = -1) const;

    Q_INVOKABLE bool playSong(const QVariantMap &song, int source = -1);
    Q_INVOKABLE bool downloadSong(const QVariantMap &song, int source = -1);

    // Daemon RPC 辅助：接收 UI 转发的在线播放/下载请求与构建快照载荷
    void playOnlineFromRemote(const QString &baseHash, const QString &playHash, int source,
                              const QVariantMap &song);
    void downloadOnlineFromRemote(const QString &baseHash, const QString &playHash, int source,
                                  const QVariantMap &song);
    QCborMap buildLyricsPayload() const;
    QCborMap buildSourcePluginsPayload() const;

    Q_INVOKABLE void setLocalLyrics();
    Q_INVOKABLE void readLocalMetadataAsync(const QString &filePath);
    Q_INVOKABLE QString readLocalCoverHint(const QString &filePath);
    Q_INVOKABLE QVariantMap readLocalAudioInfo(const QString &filePath);
    Q_INVOKABLE QString readLocalLyricsText(const QString &filePath);
    Q_INVOKABLE void writeLocalMetadata(const QString &filePath, const QVariantMap &meta);
    Q_INVOKABLE void readLocalLyricsAsync(const QString &filePath, const QString &title,
                                          const QString &artist, int duration = 0,
                                          bool allowOnlineSearch = true);
    Q_INVOKABLE void findLocalLyrics(const QString &filePath, const QString &title,
                                     const QString &artist, int duration = 0,
                                     int source = -1);

signals:
    void loaded();
    void finished();
    void urlplay(const QString &playurl, const QString &title, const QString &artist,
                 const QString &cover, const QString &solve, const QString &hash, int source);
    void warned(const QString &text, int type);
    void playUrlReady(const QString &hash, const QString &url, const QString &title,
                      const QString &artist, const QString &cover, int duration, int source);
    void playFailed(const QString &hash, int source);
    void songSourceChanged();
    void mvMetaChanged();
    void mvUrlChanged();
    void mvLoadingChanged();
    void mvErrorChanged();
    void mvReady();
    void soundQualityChanged();
    void sourcePluginsChanged();
    void sourcesChanged();
    void lyricsDataChanged();
    void lyricsTranslateChanged();
    void lyricFollowActiveChanged();
    void lyricPositionMsChanged();
    void lyricOffsetMsChanged();
    void lyricIndexChanged();
    void loadStateChanged();
    void globalidChanged();
    void globaltagidChanged();
    void globalinfoChanged();
    void nowIndexChanged();
    void songFilterChanged();
    void commentsHasMoreChanged();
    void downloadPathChanged();
    void localLyricsReady(const QString &filePath, const QVariantList &lyrics,
                          const QVariantList &translate);
    void localLyricsFailed(const QString &filePath);
    void localMetadataReady(const QString &filePath, const QVariantMap &meta);
    void localMetadataSaved(const QString &filePath, bool ok);
    void lyricFuncted();

private slots:
    void handleResult(const QString &action, const QVariant &data, int source);

private:
    int resolveSource(int source) const;
    void search(const QString &action, const QVariantMap &args, int source);
    void dispatchSearch(const SearchRequests::Request &request);
    SearchRequests m_searchRequests;
    void send(const QString &action, const QVariantMap &args, int source, bool tracked = true);
    void requestMusicInfoAtQuality(const QString &hash, int type, int source, int quality,
                                   bool retry);
    void sendResolved(const QString &action, const QVariantMap &args, int resolvedSource,
                      bool tracked);
    void refreshCredentials();
    QString qualityHashFor(const QVariantMap &song) const;

    void rebuildSources();
    void rebuildPluginMappings();
    void refreshSourcePlugins();
    void refreshAccountState();
    void onIpcEvent(const QString &event, const QCborMap &payload);
    void seedQualityCacheFromRemote(const QString &baseHash, const QString &playHash,
                                    const QVariantMap &song);

    void beginRequest(const QString &action);
    void endRequest(const QString &action);

    void setLyricIndex(int index);
    void rebuildLyricTimes(const QVariantList &list);
    void advanceLyricIndex();

    void setMv(const QVariantMap &mv, int source);
    void resolveMv();
    void failMv(const QString &message);
    void handleMvInfo(const QVariantMap &message, int source);
    void handleMvCandidates(const QVariantList &items, int source);
    static QVariantMap pickBestMv(const QVariantList &items, const QString &title,
                                  const QString &artist);

    static AccountManager *s_accountManager;
    static MusicApiService *s_instance;

    int m_source = 0;
    int m_soundQuality = 1;
    int m_songFilter = 0;

    std::unique_ptr<KugouApi> m_kugou;
    std::unique_ptr<NeteaseCloudApi> m_netease;
    std::unique_ptr<BilibiliApi> m_bilibili;
    std::unique_ptr<QQMusicApi> m_qq;
    std::unique_ptr<SpotifyApi> m_spotify;
    std::unique_ptr<AppleMusicApi> m_apple;
    std::unique_ptr<ScriptSourceHost> m_scripts;
    std::unique_ptr<QualityHashCache> m_qualityCache;
    std::unique_ptr<LocalMedia> m_localMedia;
    std::unique_ptr<ApiResultRouter> m_router;
    std::unique_ptr<PlaybackCoordinator> m_playback;
    MusicSourceRegistry m_registry;

    AccountManager *m_account = nullptr;
    QHash<int, SourceCredentials> m_credentials;
    QList<int> m_pluginSourceIds;
    QString m_sourcesDir;
    QVariantList m_sourcePluginList;
    QVariantList m_remoteSourcePlugins;

    QVariantList m_sourceList;
    QStringList m_sourceNames;
    QVariantList m_sourceIds;
    OnlineListModel m_allPlaylistMenu;
    QVariantList m_lyricsData;
    QVariantList m_lyricsTranslate;

    OnlineListModel m_searchSongsResults;

    std::unique_ptr<MvProxy> m_mvProxy;

    QVariantMap m_mvCurrent;
    QString m_mvTitle;
    QString m_mvArtist;
    QString m_mvCover;
    QString m_mvUrl;
    QString m_mvError;
    QString m_mvSearchTitle;
    QString m_mvSearchArtist;
    int m_mvSource = -1;
    bool m_mvLoading = false;
    bool m_mvSwitching = false;
    OnlineListModel m_newSongs;
    OnlineListModel m_recommendSongs;
    OnlineListModel m_musicPlaylists;
    OnlineListModel m_playlistSong;
    OnlineListModel m_hotPlayLists;
    OnlineListModel m_recommendPlaylists;
    OnlineListModel m_getHotlistMenu;
    OnlineListModel m_musicToplist;
    OnlineListModel m_toplistList;
    OnlineListModel m_singerList;
    OnlineListModel m_personalFm;
    OnlineListModel m_personalRadar;
    OnlineListModel m_comments;
    OnlineListModel m_userPlaylists;
    OnlineListModel m_userFavoriteSongs;
    OnlineListModel m_followedArtists;
    bool m_commentsHasMore = false;

    bool m_loadState = false;
    QHash<QString, int> m_pendingByAction;
    int m_pendingRequests = 0;
    QHash<QString, qint64> m_inflight;
    QTimer m_requestWatchdog;

    QTimer m_lyricTimer;
    QList<qlonglong> m_lyricTimes;
    qlonglong m_lyricPositionMs = 0;
    int m_lyricOffsetMs = 0;
    int m_lyricIndex = 0;
    bool m_lyricFollowActive = false;

    QVariant m_globalid;
    QVariant m_globaltagid;
    QVariant m_globalinfo;
    int m_nowIndex = 0;

    DownloadManager m_downloader;
};

#endif // MUSICAPISERVICE_H
