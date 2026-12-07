// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// UiClient 模式下的 AudioEngine 远端代理：订阅 Daemon 广播事件、本地平滑插值播放进度、
// 并将音频输出与 DSP/EQ 参数变更经 IPC 转发至 Daemon。
#pragma once

#include <QCborMap>
#include <QCborValue>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QVariantList>

class AudioEngine;
class QTimer;

class AudioEngineRemote : public QObject
{
    Q_OBJECT
public:
    explicit AudioEngineRemote(AudioEngine *engine);
    ~AudioEngineRemote() override;

    // 播放中按 {anchorPosMs, anchorTimer, playbackRate} 本地平滑插值，并夹紧到 [0, duration]
    qint64 position() const;

    // UI 控制指令转发（乐观更新本地镜像并 notify Daemon）
    void setPosition(qint64 ms);
    void setPlaybackRate(qreal rate);
    void setPitchCompensation(bool on);
    void setPitchSemitones(qreal semitones);
    void setDeviceIndex(int index);
    void setFollowSystemDevice(bool on);
    void setOutputSampleRate(int rate);
    void setPeriodFrames(int frames);

    // DSP / EQ 控制指令转发
    void setDspEnabled(bool on);
    void setEqQ(qreal q);
    void setEqEnabled(bool on);
    void setEqGains(const QVariantList &gains);
    void setEqBand(int index, qreal gainDb);
    void applyEqPreset(const QString &name);
    void setPreampDb(qreal db);
    void setAutoHeadroom(bool on);
    void setBalance(qreal v);
    void setMono(bool on);
    void setStereoWidth(qreal v);
    void setSwapChannels(bool on);
    void setChannelGainLeft(qreal db);
    void setChannelGainRight(qreal db);
    void setReplayGainMode(int mode);
    void setReplayGainPreampDb(qreal db);
    void setReplayGainPreventClip(bool on);
    void setLimiterEnabled(bool on);
    void setLimiterThresholdDb(qreal db);

    // 事件水合入口（既由 IpcClient::eventReceived 自动触发，也可供握手快照直接调用）
    void applySnapshot(const QCborMap &payload);
    void applyState(const QCborMap &payload);
    void applyPositionTick(const QCborMap &payload);
    void applyMetadata(const QCborMap &payload);
    void applyDevices(const QCborMap &payload);
    void applyDsp(const QCborMap &payload);

private:
    // 进度是否正在推进：播放中、源已就绪、且不在加载/缓冲。这些状态下 Daemon 汇报的位置是冻结的，
    // 此时不得再按时间插值——否则进度会跑过头，再被下一次（250ms 一次的）汇报拉回来
    bool positionAdvancing() const;

    void onEventReceived(const QString &event, const QCborMap &payload);
    void onIpcDisconnected();
    void onInterpolationTick();
    void updateAnchor(qint64 posMs);
    void syncInterpTimer();
    void sendDspProp(const QString &name, const QCborValue &value);
    void refreshLocalDspComputed();

    AudioEngine *m_engine = nullptr;
    QTimer *m_interpTimer = nullptr;
    QElapsedTimer m_anchorTimer;
    qint64 m_anchorPosMs = 0;
    qint64 m_lastEmittedPosMs = -1;
    bool m_anchorValid = false;
};
