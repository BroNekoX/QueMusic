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

signals:
    void optionChanged(const QString &key, const QVariant &value);
#define QUE_MUSIC_SIGNAL(TYPE, NAME, DEFAULT) void NAME##Changed();
    QUE_MUSIC_OPTIONS(QUE_MUSIC_SIGNAL)
#undef QUE_MUSIC_SIGNAL

private:
    explicit Config(QObject *parent = nullptr);
    void persistOrForwardOption(const char *key, const QVariant &value);
    void onIpcEvent(const QString &event, const QCborMap &payload);

    bool m_applyingRemote = false;
};
