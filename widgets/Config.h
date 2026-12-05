#pragma once

#include "AppSettings.h"

#include <QCborMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QtQmlIntegration/qqmlintegration.h>

class QQmlEngine;
class QJSEngine;

class Config final : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    static Config *instance();
    static Config *create(QQmlEngine *, QJSEngine *);

    struct RenderOptions
    {
        int gpuRenderMode = 0;
        bool timerAnimator = false;
        bool qmlAnimator = false;
    };
    static RenderOptions readRenderOptions(const QString &configDir);

    QCborMap buildSnapshot() const;
    bool applyRemoteValue(const QString &key, const QVariant &value);
    void applySnapshot(const QCborMap &snapshot);

// 预处理设置项，让他编译生成设置项内容
#define QUE_MUSIC_OPTIONS(set) \
    set(bool, closeToManage, false) \
    set(int, trayLeftClickAction, 1) \
    set(bool, rememberWindow, false) \
    set(int, winX, 0) \
    set(int, winY, 0) \
    set(int, winW, 0) \
    set(int, winH, 0) \
    set(bool, autoUpdate, false) \
    set(QStringList, searchList, QStringList()) \
    set(bool, openShortCut, true) \
    set(bool, picCache, false) \
    set(int, soundQuality, 1) \
    set(bool, autoPlay, true) \
    set(int, playerRateIndex, 2) \
    set(int, volumeStep, 5) \
    set(bool, recursive, true) \
    set(int, seekStep, 5) \
    set(bool, fadeEnabled, true) \
    set(int, fadeMs, 200) \
    set(int, sleepMinutes, 30) \
    set(int, historyLimit, 200) \
    set(int, shuffleAvoid, 2) \
    set(bool, mediaControls, true) \
    set(bool, autoRestoreQueue, true) \
    set(QString, playHistory, QStringLiteral("[]")) \
    set(QString, lastQueue, QStringLiteral("[]")) \
    set(int, lastQueueIndex, -1) \
    set(QString, lastSongName, QString()) \
    set(QString, lastSongArtist, QString()) \
    set(QString, lastSongCover, QString()) \
    set(QString, lastSongHash, QString()) \
    set(int, lastSongSource, -1) \
    set(QString, downloadFolder, QString()) \
    set(int, scanTime, 15) \
    set(QString, cacheUrl, QString()) \
    set(QString, dataUrl, QString()) \
    set(int, metaDataSource, 0) \
    set(int, mainMusicSource, 0) \
    set(int, serverAgency, 0) \
    set(int, cacheSize, 500) \
    set(QString, editSource, QString()) \
    set(bool, noWindowKit, false) \
    set(bool, softwareRender, false) \
    set(int, gpuRenderMode, 0) \
    set(bool, displayFps, false) \
    set(bool, debug, false) \
    set(bool, timerAnimator, false) \
    set(bool, qmlAnimator, false) \
    set(bool, displayDebugControl, false) \
    set(qreal, musicVolume, 0.6) \
    set(bool, muted, false) \
    set(int, cycleIndex, 0) \
    set(bool, logEnabled, true) \
    set(int, logLevel, 1) \
    set(bool, isFirst, true) \
    set(QString, pluginServer, QStringLiteral("http://8.133.18.144/")) \
    set(bool, autoPluginUpdate, false) \
    set(bool, desktopLyricsOn, false) \
    set(bool, desktopMiniPlayerOn, false)

// 在线音乐缓存（渐进式下载）：与上面通用项同走 optionChanged/IPC 同步，但持久化在独立 StreamCache 分组；
// 因 setter 需要上限收敛与默认目录回退逻辑，Q_PROPERTY 由下方手写而非 QUE_MUSIC_OPTION 宏生成
#define QUE_MUSIC_STREAM_CACHE_OPTIONS(set) \
    set(bool, streamCacheEnabled, false) \
    set(int, streamCacheLimitMb, 512) \
    set(QString, streamCacheDir, QString())

#define QUE_MUSIC_OPTION(TYPE, NAME, DEFAULT) \
    Q_PROPERTY(TYPE NAME READ NAME WRITE set_##NAME NOTIFY NAME##Changed FINAL) \
public: \
    TYPE NAME() const { return m_##NAME; } \
    void set_##NAME(const TYPE &value) \
    { \
        if (m_##NAME == value) \
            return; \
        m_##NAME = value; \
        const QVariant boxed = QVariant::fromValue(value); \
        persistOrForwardOption(#NAME, boxed); \
        emit NAME##Changed(); \
        emit optionChanged(QStringLiteral(#NAME), boxed); \
    } \
private: \
    TYPE m_##NAME = DEFAULT;

    QUE_MUSIC_OPTIONS(QUE_MUSIC_OPTION)
#undef QUE_MUSIC_OPTION

// 在线音乐缓存三项：setter 实现见 Config.cpp，持久化分组路由见 persistOrForwardOption
public:
    Q_PROPERTY(bool streamCacheEnabled READ streamCacheEnabled WRITE set_streamCacheEnabled NOTIFY streamCacheEnabledChanged FINAL)
    Q_PROPERTY(int streamCacheLimitMb READ streamCacheLimitMb WRITE set_streamCacheLimitMb NOTIFY streamCacheLimitMbChanged FINAL)
    Q_PROPERTY(QString streamCacheDir READ streamCacheDir WRITE set_streamCacheDir NOTIFY streamCacheDirChanged FINAL)
    bool streamCacheEnabled() const { return m_streamCacheEnabled; }
    int streamCacheLimitMb() const { return m_streamCacheLimitMb; }
    // 未自定义时回退 <configDir>/stream_cache（与 cacheUrl 的“系统默认”回退风格一致）
    QString streamCacheDir() const;
    void set_streamCacheEnabled(bool enabled);
    void set_streamCacheLimitMb(int limitMb);
    void set_streamCacheDir(const QString &dir);

    // 「在线音乐缓存」设置页的占用查询/清除：仅 UI 进程有效，daemon 进程内为 no-op；
    // 走阻塞式 IpcClient::call（用法同 main.cpp AppHello），默认 -1 表示未知/查询失败（UI 显示 --）
    Q_PROPERTY(qint64 streamCacheUsageBytes READ streamCacheUsageBytes NOTIFY streamCacheUsageChanged FINAL)
    qint64 streamCacheUsageBytes() const { return m_streamCacheUsageBytes; }
    Q_INVOKABLE void refreshStreamCacheUsage();
    Q_INVOKABLE void clearStreamCache();

signals:
    void optionChanged(const QString &key, const QVariant &value);
#define QUE_MUSIC_SIGNAL(TYPE, NAME, DEFAULT) void NAME##Changed();
    QUE_MUSIC_OPTIONS(QUE_MUSIC_SIGNAL)
    QUE_MUSIC_STREAM_CACHE_OPTIONS(QUE_MUSIC_SIGNAL)
#undef QUE_MUSIC_SIGNAL
    void streamCacheUsageChanged();

private:
    explicit Config(QObject *parent = nullptr);
    void persistOrForwardOption(const char *key, const QVariant &value);
    void onIpcEvent(const QString &event, const QCborMap &payload);

    bool m_applyingRemote = false;

    // 在线音乐缓存三项（QUE_MUSIC_STREAM_CACHE_OPTIONS，持久化在 StreamCache 分组）
    bool m_streamCacheEnabled = false;
    int m_streamCacheLimitMb = 512;
    QString m_streamCacheDir;

    // 在线音乐缓存占用字节数（UI 进程专用，不持久化；-1 = 未知/查询失败）
    qint64 m_streamCacheUsageBytes = -1;
};
