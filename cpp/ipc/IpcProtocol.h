// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 进程间通信协议定义：命名规则、长度前缀 CBOR 分帧、信封构造与方法/事件契约常量。
#pragma once

#include <QByteArray>
#include <QCborMap>
#include <QCborValue>
#include <QLatin1StringView>
#include <QString>
#include <QtGlobal>

inline constexpr int kProtocolVersion = 1;
inline constexpr quint32 kMaxFrameBytes = 32u * 1024u * 1024u;

namespace IpcField {
inline constexpr QLatin1StringView Type("t");
inline constexpr QLatin1StringView Id("id");
inline constexpr QLatin1StringView Method("m");
inline constexpr QLatin1StringView Payload("p");
inline constexpr QLatin1StringView Ok("ok");
inline constexpr QLatin1StringView Error("err");
} // namespace IpcField

namespace IpcType {
inline constexpr QLatin1StringView Request("req");
inline constexpr QLatin1StringView Response("res");
inline constexpr QLatin1StringView Event("evt");
} // namespace IpcType

namespace IpcMethod {
// App / Session
inline constexpr QLatin1StringView AppHello("app.hello");
inline constexpr QLatin1StringView AppPing("app.ping");
inline constexpr QLatin1StringView AppShowMainWindow("app.showMainWindow");
inline constexpr QLatin1StringView AppUiClosing("app.uiClosing");
inline constexpr QLatin1StringView AppQuitAll("app.quitAll");
inline constexpr QLatin1StringView AppSetMediaControlsEnabled("app.setMediaControlsEnabled");

// AudioEngine
inline constexpr QLatin1StringView AudioSetPosition("audio.setPosition");
inline constexpr QLatin1StringView AudioSetPlaybackRate("audio.setPlaybackRate");
inline constexpr QLatin1StringView AudioSetPitchCompensation("audio.setPitchCompensation");
inline constexpr QLatin1StringView AudioSetPitchSemitones("audio.setPitchSemitones");
inline constexpr QLatin1StringView AudioSetDeviceIndex("audio.setDeviceIndex");
inline constexpr QLatin1StringView AudioSetFollowSystemDevice("audio.setFollowSystemDevice");
inline constexpr QLatin1StringView AudioSetOutputSampleRate("audio.setOutputSampleRate");
inline constexpr QLatin1StringView AudioSetPeriodFrames("audio.setPeriodFrames");
inline constexpr QLatin1StringView AudioSetDspProp("audio.setDspProp");
inline constexpr QLatin1StringView AudioSetEqBand("audio.setEqBand");
inline constexpr QLatin1StringView AudioApplyEqPreset("audio.applyEqPreset");

// Playback
inline constexpr QLatin1StringView PlaybackPlayIndex("playback.playIndex");
inline constexpr QLatin1StringView PlaybackNext("playback.next");
inline constexpr QLatin1StringView PlaybackPrevious("playback.previous");
inline constexpr QLatin1StringView PlaybackEnqueue("playback.enqueue");
inline constexpr QLatin1StringView PlaybackPlayNext("playback.playNext");
inline constexpr QLatin1StringView PlaybackPlayItem("playback.playItem");
inline constexpr QLatin1StringView PlaybackPlayLocalSong("playback.playLocalSong");
inline constexpr QLatin1StringView PlaybackTogglePlay("playback.togglePlay");
inline constexpr QLatin1StringView PlaybackSetVolume("playback.setVolume");
inline constexpr QLatin1StringView PlaybackStepVolume("playback.stepVolume");
inline constexpr QLatin1StringView PlaybackToggleMute("playback.toggleMute");
inline constexpr QLatin1StringView PlaybackSetCycleIndex("playback.setCycleIndex");
inline constexpr QLatin1StringView PlaybackSeekBack("playback.seekBack");
inline constexpr QLatin1StringView PlaybackSeekForward("playback.seekForward");
inline constexpr QLatin1StringView PlaybackSetAbPoint("playback.setAbPoint");
inline constexpr QLatin1StringView PlaybackClearAb("playback.clearAb");
inline constexpr QLatin1StringView PlaybackArmSleep("playback.armSleep");
inline constexpr QLatin1StringView PlaybackStopSleep("playback.stopSleep");
inline constexpr QLatin1StringView PlaybackSaveQueue("playback.saveQueue");
inline constexpr QLatin1StringView PlaybackClearHistory("playback.clearHistory");
inline constexpr QLatin1StringView PlaybackCoverCacheOp("playback.coverCacheOp");
// 在线流缓存管理：payload {action:"usage"} → {usageBytes:qint64}；{action:"clear"} → {ok:true}
inline constexpr QLatin1StringView StreamCacheManage("playback.streamCacheManage");

// Queue & History
inline constexpr QLatin1StringView QueueAppend("queue.append");
inline constexpr QLatin1StringView QueueAppendBatch("queue.appendBatch");
inline constexpr QLatin1StringView QueueMoveTo("queue.moveTo");
inline constexpr QLatin1StringView QueueRemove("queue.remove");
inline constexpr QLatin1StringView QueueClear("queue.clear");
inline constexpr QLatin1StringView QueueSetPlayListIndex("queue.setPlayListIndex");
inline constexpr QLatin1StringView QueueSavePlaylist("queue.savePlaylist");
inline constexpr QLatin1StringView QueueLoadPlaylist("queue.loadPlaylist");
inline constexpr QLatin1StringView QueueRenamePlaylist("queue.renamePlaylist");
inline constexpr QLatin1StringView QueueDeletePlaylist("queue.deletePlaylist");
inline constexpr QLatin1StringView QueuePreviewPlaylist("queue.previewPlaylist");
inline constexpr QLatin1StringView HistoryRemove("history.remove");
inline constexpr QLatin1StringView HistoryClear("history.clear");

// Spectrum
inline constexpr QLatin1StringView SpectrumSubscribe("spectrum.subscribe");

// MusicApi & Download
inline constexpr QLatin1StringView ApiPlayOnline("api.playOnline");
inline constexpr QLatin1StringView ApiDownloadOnline("api.downloadOnline");
inline constexpr QLatin1StringView ApiFindLocalLyrics("api.findLocalLyrics");
inline constexpr QLatin1StringView ApiReloadSources("api.reloadSources");
inline constexpr QLatin1StringView ApiSetSourcePluginEnabled("api.setSourcePluginEnabled");
inline constexpr QLatin1StringView ApiImportSourcePlugin("api.importSourcePlugin");
inline constexpr QLatin1StringView ApiRemoveSourcePlugin("api.removeSourcePlugin");
inline constexpr QLatin1StringView DownloadRetryTask("download.retryTask");
inline constexpr QLatin1StringView DownloadRemoveTask("download.removeTask");
inline constexpr QLatin1StringView DownloadSetDownloadPath("download.setDownloadPath");

// Account / WebDav / Config
inline constexpr QLatin1StringView AccountReload("account.reload");
inline constexpr QLatin1StringView WebDavSync("webdav.sync");
inline constexpr QLatin1StringView ConfigSet("config.set");
inline constexpr QLatin1StringView ConfigBatchSet("config.batchSet");
} // namespace IpcMethod

namespace IpcEvent {
// App / Session
inline constexpr QLatin1StringView AppRaise("app.raise");
inline constexpr QLatin1StringView AppQuit("app.quit");
inline constexpr QLatin1StringView AppToggleMainWindow("app.toggleMainWindow");
inline constexpr QLatin1StringView AppMediaControlsChanged("app.mediaControlsChanged");

// AudioEngine
inline constexpr QLatin1StringView AudioSnapshot("audio.snapshot");
inline constexpr QLatin1StringView AudioStateChanged("audio.stateChanged");
inline constexpr QLatin1StringView AudioPositionTick("audio.positionTick");
inline constexpr QLatin1StringView AudioMetadataChanged("audio.metadataChanged");
inline constexpr QLatin1StringView AudioDevicesChanged("audio.devicesChanged");
inline constexpr QLatin1StringView AudioDspChanged("audio.dspChanged");

// Playback
inline constexpr QLatin1StringView PlaybackSnapshot("playback.snapshot");
inline constexpr QLatin1StringView PlaybackStateChanged("playback.stateChanged");
inline constexpr QLatin1StringView PlaybackWarned("playback.warned");

// Queue & History
inline constexpr QLatin1StringView QueueSnapshot("queue.snapshot");
inline constexpr QLatin1StringView QueueChanged("queue.changed");
inline constexpr QLatin1StringView QueuePlaylistResult("queue.playlistResult");
inline constexpr QLatin1StringView HistorySnapshot("history.snapshot");
inline constexpr QLatin1StringView HistoryChanged("history.changed");

// Favorites：宿主侧改动（全局快捷键收藏等）后提示 UI 客户端的收藏模型 reload
inline constexpr QLatin1StringView FavoritesChanged("favorites.changed");

// MusicApi & Download
inline constexpr QLatin1StringView ApiLyricsChanged("api.lyricsChanged");
inline constexpr QLatin1StringView ApiSourcePluginsChanged("api.sourcePluginsChanged");
inline constexpr QLatin1StringView DownloadSnapshot("download.snapshot");
inline constexpr QLatin1StringView DownloadChanged("download.changed");

// Account / WebDav / Config
inline constexpr QLatin1StringView AccountReload("account.reload");
inline constexpr QLatin1StringView WebDavSync("webdav.sync");
inline constexpr QLatin1StringView ConfigSnapshot("config.snapshot");
inline constexpr QLatin1StringView ConfigChanged("config.changed");
} // namespace IpcEvent

// 跨平台本地服务名（尊重 QUEMUSIC_IPC_NAME 环境变量，便于 --ipc-selftest 隔离）
QString ipcServerName();

// 跨平台频谱共享内存键（按用户隔离，尊重 QUEMUSIC_IPC_NAME 后缀）
QString spectrumShmKey();

// 长度前缀 CBOR 分帧：4 字节大端 quint32 长度 + CBOR 字节流
QByteArray encodeFrame(const QCborMap &msg);

// 增量解码：支持半包、多帧粘包；超限或非法 CBOR 时置 protocolError = true 并返回 false
bool tryDecodeFrame(QByteArray &buffer, QCborMap &out, bool *protocolError = nullptr);

// 消息信封构造辅助函数
QCborMap makeRequest(qint64 id, const QString &method, const QCborMap &params = {});
QCborMap makeNotify(const QString &method, const QCborMap &params = {});
QCborMap makeResponse(qint64 id, bool ok, const QCborMap &payload = {}, const QString &err = {});
QCborMap makeEvent(const QString &event, const QCborMap &payload = {});

inline QCborMap makeRequest(qint64 id, QLatin1StringView method, const QCborMap &params = {})
{
    return makeRequest(id, QString(method), params);
}

inline QCborMap makeNotify(QLatin1StringView method, const QCborMap &params = {})
{
    return makeNotify(QString(method), params);
}

inline QCborMap makeEvent(QLatin1StringView event, const QCborMap &payload = {})
{
    return makeEvent(QString(event), payload);
}

// IPC 端到端自检：隔离测试分帧、服务端/客户端通信与共享内存频谱环
bool runIpcSelfTest();
