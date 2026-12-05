// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "AudioEngineRemote.h"

#include "audio/AudioDsp.h"
#include "audio/AudioEngine.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"

#include <QCborArray>
#include <QTimer>
#include <QUrl>
#include <cmath>

namespace {

constexpr int kInterpIntervalMs = 60;

bool doubleEqual(double a, double b)
{
    return std::abs(a - b) <= 1e-6;
}

int normalizePeriodFramesRemote(int frames)
{
    if (frames <= 0)
        return 0;
    int clamped = 256;
    while (clamped < 4096 && clamped < frames)
        clamped *= 2;
    return clamped;
}

} // namespace

AudioEngineRemote::AudioEngineRemote(AudioEngine *engine)
    : QObject(nullptr)
    , m_engine(engine)
    , m_interpTimer(new QTimer(this))
{
    m_interpTimer->setInterval(kInterpIntervalMs);
    connect(m_interpTimer, &QTimer::timeout, this, &AudioEngineRemote::onInterpolationTick);

    IpcClient *client = IpcClient::instance();
    connect(client, &IpcClient::eventReceived, this, &AudioEngineRemote::onEventReceived);
    connect(client, &IpcClient::disconnected, this, &AudioEngineRemote::onIpcDisconnected);
}

AudioEngineRemote::~AudioEngineRemote()
{
    if (m_interpTimer)
        m_interpTimer->stop();
}

bool AudioEngineRemote::positionAdvancing() const
{
    if (!m_engine || m_engine->m_playbackState != AudioEngine::PlayingState)
        return false;
    if (!m_engine->m_loaded.load(std::memory_order_acquire))
        return false;
    switch (m_engine->m_mediaStatus) {
    case AudioEngine::LoadingMedia:
    case AudioEngine::StalledMedia:
    case AudioEngine::BufferingMedia:
        return false;
    default:
        return true;
    }
}

qint64 AudioEngineRemote::position() const
{
    if (!m_engine)
        return 0;
    if (!m_anchorValid)
        return m_engine->m_positionMs.load(std::memory_order_relaxed);

    qint64 pos = m_anchorPosMs;
    if (positionAdvancing() && m_anchorTimer.isValid()) {
        const double elapsedMs = double(m_anchorTimer.elapsed());
        const double rate = qBound(0.25, double(m_engine->m_playbackRate), 4.0);
        pos += qint64(elapsedMs * rate);
    }

    const qint64 dur = m_engine->m_durationMs;
    if (dur > 0)
        pos = qMin(pos, dur);
    return qMax<qint64>(0, pos);
}

void AudioEngineRemote::updateAnchor(qint64 posMs)
{
    qint64 clamped = qMax<qint64>(0, posMs);
    if (m_engine && m_engine->m_durationMs > 0)
        clamped = qMin(clamped, m_engine->m_durationMs);

    m_anchorPosMs = clamped;
    m_anchorTimer.restart();
    m_anchorValid = true;
    if (m_engine)
        m_engine->m_positionMs.store(clamped, std::memory_order_relaxed);
}

void AudioEngineRemote::syncInterpTimer()
{
    if (!m_interpTimer || !m_engine)
        return;

    if (m_engine->m_playbackState == AudioEngine::PlayingState) {
        if (!m_interpTimer->isActive())
            m_interpTimer->start();
    } else {
        if (m_interpTimer->isActive())
            m_interpTimer->stop();
    }
}

void AudioEngineRemote::onIpcDisconnected()
{
    if (m_anchorValid && m_engine && m_engine->m_playbackState == AudioEngine::PlayingState)
        updateAnchor(position());
    if (m_interpTimer && m_interpTimer->isActive())
        m_interpTimer->stop();
}

void AudioEngineRemote::onInterpolationTick()
{
    if (!m_engine || m_engine->m_playbackState != AudioEngine::PlayingState) {
        if (m_interpTimer)
            m_interpTimer->stop();
        return;
    }

    const qint64 pos = position();
    m_engine->m_positionMs.store(pos, std::memory_order_relaxed);
    if (pos != m_lastEmittedPosMs) {
        m_lastEmittedPosMs = pos;
        emit m_engine->positionChanged();
    }
}

void AudioEngineRemote::onEventReceived(const QString &event, const QCborMap &payload)
{
    if (!m_engine)
        return;

    if (event == IpcEvent::AudioPositionTick) {
        applyPositionTick(payload);
    } else if (event == IpcEvent::AudioStateChanged) {
        applyState(payload);
    } else if (event == IpcEvent::AudioMetadataChanged) {
        applyMetadata(payload);
    } else if (event == IpcEvent::AudioDevicesChanged) {
        applyDevices(payload);
    } else if (event == IpcEvent::AudioDspChanged) {
        applyDsp(payload);
    } else if (event == IpcEvent::AudioSnapshot) {
        applySnapshot(payload);
    }
}

void AudioEngineRemote::applySnapshot(const QCborMap &payload)
{
    if (!m_engine)
        return;
    // 先灌入元数据、设备、DSP，最后灌入播放状态，避免业务槽在 loaded/playing 回调中读到旧元数据
    applyMetadata(payload);
    applyDevices(payload);
    applyDsp(payload);
    applyState(payload);
}

void AudioEngineRemote::applyState(const QCborMap &payload)
{
    if (!m_engine)
        return;

    bool sourceDirty = false;
    bool durationDirty = false;
    bool volumeDirty = false;
    bool rateDirty = false;
    bool pitchCompDirty = false;
    bool pitchDirty = false;
    bool formatDirty = false;
    bool stateDirty = false;
    bool playingDirty = false;
    bool statusDirty = false;
    bool loadedDirty = false;
    bool posDirty = false;

    // 推进/冻结状态可能在本事件里翻转：记下翻转前的插值结果，事件不带位置时用它重定锚点
    const bool wasAdvancing = positionAdvancing();
    const qint64 posBefore = wasAdvancing ? position() : 0;

    if (payload.contains(QStringLiteral("source"))) {
        const QUrl newSource(payload.value(QStringLiteral("source")).toString());
        if (m_engine->m_source != newSource) {
            m_engine->m_source = newSource;
            sourceDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("duration"))) {
        const qint64 newDur = qMax<qint64>(0, payload.value(QStringLiteral("duration")).toInteger(0));
        if (m_engine->m_durationMs != newDur) {
            m_engine->m_durationMs = newDur;
            durationDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("volume"))) {
        const qreal newVol = qBound(0.0, payload.value(QStringLiteral("volume")).toDouble(1.0), 1.0);
        if (!doubleEqual(m_engine->m_volume, newVol)) {
            m_engine->m_volume = newVol;
            volumeDirty = true;
        }
    }

    const bool hasPosition = payload.contains(QStringLiteral("position"));

    if (payload.contains(QStringLiteral("playbackRate"))) {
        const qreal newRate = qBound(0.25, payload.value(QStringLiteral("playbackRate")).toDouble(1.0), 4.0);
        if (!doubleEqual(m_engine->m_playbackRate, newRate)) {
            if (!hasPosition && m_anchorValid && m_engine->m_playbackState == AudioEngine::PlayingState)
                updateAnchor(position());
            m_engine->m_playbackRate = newRate;
            rateDirty = true;
            formatDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("pitchCompensation"))) {
        const bool on = payload.value(QStringLiteral("pitchCompensation")).toBool(false);
        if (m_engine->m_pitchCompensation.exchange(on, std::memory_order_relaxed) != on) {
            pitchCompDirty = true;
            formatDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("pitchSemitones"))) {
        const qreal semi = qBound(-12.0, payload.value(QStringLiteral("pitchSemitones")).toDouble(0.0), 12.0);
        if (!doubleEqual(m_engine->m_pitchSemitones, semi)) {
            m_engine->m_pitchSemitones = semi;
            pitchDirty = true;
            formatDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("decodeSampleRate"))) {
        const int rate = int(payload.value(QStringLiteral("decodeSampleRate")).toInteger(48000));
        if (m_engine->m_decodeRate.exchange(rate, std::memory_order_relaxed) != rate)
            formatDirty = true;
    }

    if (payload.contains(QStringLiteral("outputFormatName"))) {
        const QString fmt = payload.value(QStringLiteral("outputFormatName")).toString();
        if (m_engine->m_remoteOutputFormatName != fmt) {
            m_engine->m_remoteOutputFormatName = fmt;
            formatDirty = true;
        }
    }

    const AudioEngine::PlaybackState oldState = m_engine->m_playbackState;
    AudioEngine::PlaybackState newState = oldState;
    if (payload.contains(QStringLiteral("playbackState"))) {
        const int raw = int(payload.value(QStringLiteral("playbackState")).toInteger(int(AudioEngine::StoppedState)));
        if (raw == int(AudioEngine::PlayingState))
            newState = AudioEngine::PlayingState;
        else if (raw == int(AudioEngine::PausedState))
            newState = AudioEngine::PausedState;
        else
            newState = AudioEngine::StoppedState;
    } else if (payload.contains(QStringLiteral("playing"))) {
        const bool isPlaying = payload.value(QStringLiteral("playing")).toBool(false);
        if (isPlaying)
            newState = AudioEngine::PlayingState;
        else if (oldState == AudioEngine::PlayingState)
            newState = AudioEngine::PausedState;
    }

    if (newState != oldState) {
        // 从播放态切出且事件未附带 position 时，先把当前插值结果冻结成新锚点
        if (!hasPosition && m_anchorValid && oldState == AudioEngine::PlayingState)
            updateAnchor(position());
        m_engine->m_playbackState = newState;
        stateDirty = true;
        playingDirty = ((oldState == AudioEngine::PlayingState) != (newState == AudioEngine::PlayingState));
    }

    if (payload.contains(QStringLiteral("mediaStatus"))) {
        const int raw = int(payload.value(QStringLiteral("mediaStatus")).toInteger(int(AudioEngine::NoMedia)));
        const auto newStatus = static_cast<AudioEngine::MediaStatus>(
            qBound(int(AudioEngine::NoMedia), raw, int(AudioEngine::InvalidMedia)));
        if (m_engine->m_mediaStatus != newStatus) {
            m_engine->m_mediaStatus = newStatus;
            statusDirty = true;
        }
    } else if (payload.contains(QStringLiteral("onMedia"))) {
        const bool onMedia = payload.value(QStringLiteral("onMedia")).toBool(false);
        if (!onMedia && m_engine->m_mediaStatus != AudioEngine::NoMedia) {
            m_engine->m_mediaStatus = AudioEngine::NoMedia;
            statusDirty = true;
        } else if (onMedia && m_engine->m_mediaStatus == AudioEngine::NoMedia) {
            m_engine->m_mediaStatus = AudioEngine::LoadedMedia;
            statusDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("loaded"))) {
        const bool on = payload.value(QStringLiteral("loaded")).toBool(false);
        if (m_engine->m_loaded.exchange(on, std::memory_order_acq_rel) != on)
            loadedDirty = true;
    }

    if (hasPosition) {
        const qint64 rawPos = payload.value(QStringLiteral("position")).toInteger(0);
        updateAnchor(rawPos);
        if (m_anchorPosMs != m_lastEmittedPosMs) {
            m_lastEmittedPosMs = m_anchorPosMs;
            posDirty = true;
        }
    } else if (m_anchorValid && wasAdvancing != positionAdvancing()) {
        // 转入冻结：停在当前位置；转回推进：从冻结的锚点重新计时，不补算冻结期间的时间
        if (wasAdvancing)
            updateAnchor(posBefore);
        else
            m_anchorTimer.restart();
    }

    syncInterpTimer();

    if (sourceDirty)
        emit m_engine->sourceChanged();
    if (durationDirty)
        emit m_engine->durationChanged();
    if (volumeDirty)
        emit m_engine->volumeChanged();
    if (rateDirty)
        emit m_engine->playbackRateChanged();
    if (pitchCompDirty)
        emit m_engine->pitchCompensationChanged();
    if (pitchDirty)
        emit m_engine->pitchChanged();
    if (formatDirty)
        emit m_engine->outputFormatChanged();
    if (stateDirty)
        emit m_engine->playbackStateChanged();
    if (playingDirty)
        emit m_engine->playingChanged();
    if (statusDirty)
        emit m_engine->mediaStatusChanged();
    if (loadedDirty)
        emit m_engine->loadedChanged();
    if (posDirty)
        emit m_engine->positionChanged();

    if (payload.contains(QStringLiteral("errorCode"))) {
        const int code = int(payload.value(QStringLiteral("errorCode")).toInteger(0));
        if (code != 0)
            emit m_engine->errorOccurred(code, payload.value(QStringLiteral("errorMessage")).toString());
    }
}

void AudioEngineRemote::applyPositionTick(const QCborMap &payload)
{
    if (!m_engine)
        return;

    bool durationDirty = false;
    bool rateDirty = false;
    bool stateDirty = false;
    bool playingDirty = false;

    if (payload.contains(QStringLiteral("duration"))) {
        const qint64 newDur = qMax<qint64>(0, payload.value(QStringLiteral("duration")).toInteger(0));
        if (m_engine->m_durationMs != newDur) {
            m_engine->m_durationMs = newDur;
            durationDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("playbackRate"))) {
        const qreal newRate = qBound(0.25, payload.value(QStringLiteral("playbackRate")).toDouble(1.0), 4.0);
        if (!doubleEqual(m_engine->m_playbackRate, newRate)) {
            m_engine->m_playbackRate = newRate;
            rateDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("playing"))) {
        const bool isPlaying = payload.value(QStringLiteral("playing")).toBool(false);
        const AudioEngine::PlaybackState oldState = m_engine->m_playbackState;
        AudioEngine::PlaybackState newState = oldState;
        if (isPlaying)
            newState = AudioEngine::PlayingState;
        else if (oldState == AudioEngine::PlayingState)
            newState = AudioEngine::PausedState;

        if (newState != oldState) {
            m_engine->m_playbackState = newState;
            stateDirty = true;
            playingDirty = ((oldState == AudioEngine::PlayingState) != (newState == AudioEngine::PlayingState));
        }
    }

    const qint64 newPos = payload.value(QStringLiteral("position")).toInteger(m_anchorPosMs);
    updateAnchor(newPos);
    m_lastEmittedPosMs = m_anchorPosMs;

    syncInterpTimer();

    if (durationDirty)
        emit m_engine->durationChanged();
    if (rateDirty)
        emit m_engine->playbackRateChanged();
    if (stateDirty)
        emit m_engine->playbackStateChanged();
    if (playingDirty)
        emit m_engine->playingChanged();
    emit m_engine->positionChanged();
}

void AudioEngineRemote::applyMetadata(const QCborMap &payload)
{
    if (!m_engine)
        return;

    bool urlStrDirty = false;
    bool noTitleDirty = false;
    bool albumDirty = false;
    bool metaDirty = false;

    if (payload.contains(QStringLiteral("urlStr"))) {
        const QString v = payload.value(QStringLiteral("urlStr")).toString();
        if (m_engine->m_urlStr != v) {
            m_engine->m_urlStr = v;
            urlStrDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("noTitle"))) {
        const QString v = payload.value(QStringLiteral("noTitle")).toString();
        if (m_engine->m_noTitle != v) {
            m_engine->m_noTitle = v;
            noTitleDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("album"))) {
        const QString v = payload.value(QStringLiteral("album")).toString();
        if (m_engine->m_album != v) {
            m_engine->m_album = v;
            albumDirty = true;
        }
    }

    auto setMetaString = [&](const QString &key, QString &dst) {
        if (!payload.contains(key))
            return;
        const QString v = payload.value(key).toString();
        if (dst != v) {
            dst = v;
            metaDirty = true;
        }
    };

    setMetaString(QStringLiteral("title"), m_engine->m_meta.title);
    setMetaString(QStringLiteral("tagTitle"), m_engine->m_meta.tagTitle);
    setMetaString(QStringLiteral("artist"), m_engine->m_meta.artist);
    setMetaString(QStringLiteral("albumTitle"), m_engine->m_meta.album);
    setMetaString(QStringLiteral("mediaDate"), m_engine->m_meta.date);

    if (payload.contains(QStringLiteral("codecName"))) {
        setMetaString(QStringLiteral("codecName"), m_engine->m_meta.codec);
    } else if (payload.contains(QStringLiteral("mediaType"))) {
        setMetaString(QStringLiteral("mediaType"), m_engine->m_meta.codec);
    }

    if (payload.contains(QStringLiteral("bitRate"))) {
        const int v = int(payload.value(QStringLiteral("bitRate")).toInteger(0));
        if (m_engine->m_meta.bitRate != v) {
            m_engine->m_meta.bitRate = v;
            metaDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("sourceSampleRate"))) {
        const int v = int(payload.value(QStringLiteral("sourceSampleRate")).toInteger(0));
        if (m_engine->m_meta.sampleRate != v) {
            m_engine->m_meta.sampleRate = v;
            metaDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("sourceChannels"))) {
        const int v = int(payload.value(QStringLiteral("sourceChannels")).toInteger(0));
        if (m_engine->m_meta.channels != v) {
            m_engine->m_meta.channels = v;
            metaDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("rgTrackDb")))
        m_engine->m_rgTrackDb.store(payload.value(QStringLiteral("rgTrackDb")).toDouble(0.0), std::memory_order_relaxed);
    if (payload.contains(QStringLiteral("rgAlbumDb")))
        m_engine->m_rgAlbumDb.store(payload.value(QStringLiteral("rgAlbumDb")).toDouble(0.0), std::memory_order_relaxed);
    if (payload.contains(QStringLiteral("rgPeak")))
        m_engine->m_rgPeak.store(payload.value(QStringLiteral("rgPeak")).toDouble(0.0), std::memory_order_relaxed);

    if (urlStrDirty)
        emit m_engine->urlStrChanged();
    if (noTitleDirty)
        emit m_engine->noTitleChanged();
    if (albumDirty)
        emit m_engine->albumChanged();
    if (metaDirty)
        emit m_engine->metaDataChanged();
}

void AudioEngineRemote::applyDevices(const QCborMap &payload)
{
    if (!m_engine)
        return;

    bool deviceIdDirty = false;
    bool devicesDirty = false;
    bool indexDirty = false;
    bool followDirty = false;
    bool formatDirty = false;

    if (payload.contains(QStringLiteral("deviceId"))) {
        const QString id = payload.value(QStringLiteral("deviceId")).toString();
        if (m_engine->m_deviceId != id) {
            m_engine->m_deviceId = id;
            deviceIdDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("audioDevices"))) {
        const QCborArray arr = payload.value(QStringLiteral("audioDevices")).toArray();
        QStringList names;
        names.reserve(int(arr.size()));
        for (const QCborValue &v : arr)
            names.append(v.toString());
        if (m_engine->m_deviceNames != names) {
            m_engine->m_deviceNames = names;
            devicesDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("deviceIndex"))) {
        const int idx = int(payload.value(QStringLiteral("deviceIndex")).toInteger(-1));
        if (m_engine->m_remoteDeviceIndex != idx) {
            m_engine->m_remoteDeviceIndex = idx;
            indexDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("followSystemDevice"))) {
        const bool follow = payload.value(QStringLiteral("followSystemDevice")).toBool(true);
        if (m_engine->m_remoteFollowSystemDevice != follow) {
            m_engine->m_remoteFollowSystemDevice = follow;
            followDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("outputSampleRate"))) {
        const int rate = int(payload.value(QStringLiteral("outputSampleRate")).toInteger(48000));
        if (m_engine->m_outSampleRate.exchange(rate, std::memory_order_relaxed) != rate)
            formatDirty = true;
    }

    if (payload.contains(QStringLiteral("periodFrames"))) {
        const int frames = normalizePeriodFramesRemote(
            int(payload.value(QStringLiteral("periodFrames")).toInteger(0)));
        if (m_engine->m_periodFrames != frames) {
            m_engine->m_periodFrames = frames;
            formatDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("outputFormatName"))) {
        const QString fmt = payload.value(QStringLiteral("outputFormatName")).toString();
        if (m_engine->m_remoteOutputFormatName != fmt) {
            m_engine->m_remoteOutputFormatName = fmt;
            formatDirty = true;
        }
    }

    if (deviceIdDirty)
        emit m_engine->deviceIdChanged();
    if (devicesDirty)
        emit m_engine->audioDevicesChanged();
    if (indexDirty)
        emit m_engine->deviceIndexChanged();
    if (followDirty)
        emit m_engine->followSystemDeviceChanged();
    if (formatDirty)
        emit m_engine->outputFormatChanged();
}

void AudioEngineRemote::applyDsp(const QCborMap &payload)
{
    if (!m_engine)
        return;

    bool eqDirty = false;
    bool dspDirty = false;
    bool rgDirty = false;
    bool limiterDirty = false;

    auto &eq = m_engine->m_eq;

    if (payload.contains(QStringLiteral("dspEnabled"))) {
        const bool on = payload.value(QStringLiteral("dspEnabled")).toBool(true);
        if (eq.masterEnabled != on) {
            eq.masterEnabled = on;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("eqQ"))) {
        const double q = qBound(0.2, payload.value(QStringLiteral("eqQ")).toDouble(1.41), 8.0);
        if (!doubleEqual(eq.q, q)) {
            eq.q = q;
            eqDirty = true;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("eqEnabled"))) {
        const bool on = payload.value(QStringLiteral("eqEnabled")).toBool(false);
        if (eq.enabled != on) {
            eq.enabled = on;
            eqDirty = true;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("eqGains"))) {
        const QCborArray arr = payload.value(QStringLiteral("eqGains")).toArray();
        const int n = qMin(int(arr.size()), AudioDsp::kBandCount);
        for (int i = 0; i < n; ++i) {
            const double val = qBound(-24.0, arr.at(i).toDouble(0.0), 24.0);
            if (!doubleEqual(eq.gains[i], val)) {
                eq.gains[i] = val;
                eqDirty = true;
                dspDirty = true;
            }
        }
    }

    if (payload.contains(QStringLiteral("preampDb"))) {
        const double db = qBound(-24.0, payload.value(QStringLiteral("preampDb")).toDouble(0.0), 24.0);
        if (!doubleEqual(eq.preampDb, db)) {
            eq.preampDb = db;
            eqDirty = true;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("autoHeadroom"))) {
        const bool on = payload.value(QStringLiteral("autoHeadroom")).toBool(true);
        if (eq.autoHeadroom != on) {
            eq.autoHeadroom = on;
            eqDirty = true;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("balance"))) {
        const double v = qBound(-1.0, payload.value(QStringLiteral("balance")).toDouble(0.0), 1.0);
        if (!doubleEqual(eq.balance, v)) {
            eq.balance = v;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("mono"))) {
        const bool on = payload.value(QStringLiteral("mono")).toBool(false);
        if (eq.mono != on) {
            eq.mono = on;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("stereoWidth"))) {
        const double v = qBound(0.0, payload.value(QStringLiteral("stereoWidth")).toDouble(1.0), 2.0);
        if (!doubleEqual(eq.stereoWidth, v)) {
            eq.stereoWidth = v;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("swapChannels"))) {
        const bool on = payload.value(QStringLiteral("swapChannels")).toBool(false);
        if (eq.swapChannels != on) {
            eq.swapChannels = on;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("channelGainLeft"))) {
        const double db = qBound(-24.0, payload.value(QStringLiteral("channelGainLeft")).toDouble(0.0), 24.0);
        if (!doubleEqual(eq.channelGain[0], db)) {
            eq.channelGain[0] = db;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("channelGainRight"))) {
        const double db = qBound(-24.0, payload.value(QStringLiteral("channelGainRight")).toDouble(0.0), 24.0);
        if (!doubleEqual(eq.channelGain[1], db)) {
            eq.channelGain[1] = db;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("replayGainMode"))) {
        const int mode = qBound(0, int(payload.value(QStringLiteral("replayGainMode")).toInteger(0)), 2);
        if (eq.rgMode != mode) {
            eq.rgMode = mode;
            rgDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("replayGainPreampDb"))) {
        const double db = qBound(-24.0, payload.value(QStringLiteral("replayGainPreampDb")).toDouble(0.0), 24.0);
        if (!doubleEqual(eq.rgPreampDb, db)) {
            eq.rgPreampDb = db;
            rgDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("replayGainPreventClip"))) {
        const bool on = payload.value(QStringLiteral("replayGainPreventClip")).toBool(true);
        if (eq.rgPreventClip != on) {
            eq.rgPreventClip = on;
            rgDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("limiterEnabled"))) {
        const bool on = payload.value(QStringLiteral("limiterEnabled")).toBool(false);
        if (eq.limiter != on) {
            eq.limiter = on;
            limiterDirty = true;
            dspDirty = true;
        }
    }

    if (payload.contains(QStringLiteral("limiterThresholdDb"))) {
        const double db = qBound(-24.0, payload.value(QStringLiteral("limiterThresholdDb")).toDouble(-0.5), 0.0);
        if (!doubleEqual(eq.limiterThresholdDb, db)) {
            eq.limiterThresholdDb = db;
            limiterDirty = true;
            dspDirty = true;
        }
    }

    const bool active = payload.contains(QStringLiteral("dspActive"))
                            ? payload.value(QStringLiteral("dspActive")).toBool(false)
                            : m_engine->computeDspActive();
    if (m_engine->m_remoteDspActive != active) {
        m_engine->m_remoteDspActive = active;
        dspDirty = true;
    }

    const qreal gain = payload.contains(QStringLiteral("effectiveGainDb"))
                           ? payload.value(QStringLiteral("effectiveGainDb")).toDouble(0.0)
                           : m_engine->computeEffectiveGainDb();
    if (!doubleEqual(m_engine->m_remoteEffectiveGainDb, gain)) {
        m_engine->m_remoteEffectiveGainDb = gain;
        dspDirty = true;
    }

    if (eqDirty)
        emit m_engine->eqChanged();
    if (dspDirty)
        emit m_engine->dspChanged();
    if (rgDirty)
        emit m_engine->replayGainChanged();
    if (limiterDirty)
        emit m_engine->limiterChanged();
}

void AudioEngineRemote::refreshLocalDspComputed()
{
    if (!m_engine)
        return;
    m_engine->m_remoteDspActive = m_engine->computeDspActive();
    m_engine->m_remoteEffectiveGainDb = m_engine->computeEffectiveGainDb();
}

void AudioEngineRemote::sendDspProp(const QString &name, const QCborValue &value)
{
    IpcClient::instance()->notify(
        IpcMethod::AudioSetDspProp,
        {{QStringLiteral("name"), name}, {QStringLiteral("value"), value}});
}

void AudioEngineRemote::setPosition(qint64 ms)
{
    if (!m_engine)
        return;
    const qint64 bound = m_engine->m_durationMs > 0 ? qMin(ms, m_engine->m_durationMs) : ms;
    const qint64 target = qMax<qint64>(0, bound);

    // 乐观更新本地锚点，拖拽进度条松手后不回弹
    updateAnchor(target);
    m_lastEmittedPosMs = target;
    emit m_engine->positionChanged();

    IpcClient::instance()->notify(IpcMethod::AudioSetPosition, {{QStringLiteral("position"), target}});
}

void AudioEngineRemote::setPlaybackRate(qreal rate)
{
    if (!m_engine)
        return;
    const qreal clamped = qBound(0.25, rate, 4.0);
    if (doubleEqual(m_engine->m_playbackRate, clamped))
        return;

    if (m_anchorValid && m_engine->m_playbackState == AudioEngine::PlayingState)
        updateAnchor(position());

    m_engine->m_playbackRate = clamped;
    emit m_engine->playbackRateChanged();
    emit m_engine->outputFormatChanged();

    IpcClient::instance()->notify(IpcMethod::AudioSetPlaybackRate, {{QStringLiteral("rate"), double(clamped)}});
}

void AudioEngineRemote::setPitchCompensation(bool on)
{
    if (!m_engine)
        return;
    if (m_engine->m_pitchCompensation.load(std::memory_order_relaxed) == on)
        return;
    m_engine->m_pitchCompensation.store(on, std::memory_order_relaxed);
    emit m_engine->pitchCompensationChanged();
    emit m_engine->outputFormatChanged();

    IpcClient::instance()->notify(IpcMethod::AudioSetPitchCompensation, {{QStringLiteral("enabled"), on}});
}

void AudioEngineRemote::setPitchSemitones(qreal semitones)
{
    if (!m_engine)
        return;
    const qreal clamped = qBound(-12.0, semitones, 12.0);
    if (doubleEqual(m_engine->m_pitchSemitones, clamped))
        return;
    m_engine->m_pitchSemitones = clamped;
    emit m_engine->pitchChanged();
    emit m_engine->outputFormatChanged();

    IpcClient::instance()->notify(IpcMethod::AudioSetPitchSemitones, {{QStringLiteral("semitones"), double(clamped)}});
}

void AudioEngineRemote::setDeviceIndex(int index)
{
    if (!m_engine)
        return;
    if (index < 0 || index >= m_engine->m_deviceNames.size())
        return;

    if (m_engine->m_remoteDeviceIndex != index) {
        m_engine->m_remoteDeviceIndex = index;
        emit m_engine->deviceIndexChanged();
    }
    if (m_engine->m_remoteFollowSystemDevice) {
        m_engine->m_remoteFollowSystemDevice = false;
        emit m_engine->followSystemDeviceChanged();
    }

    IpcClient::instance()->notify(IpcMethod::AudioSetDeviceIndex, {{QStringLiteral("index"), index}});
}

void AudioEngineRemote::setFollowSystemDevice(bool on)
{
    if (!m_engine)
        return;
    if (m_engine->m_remoteFollowSystemDevice == on)
        return;
    m_engine->m_remoteFollowSystemDevice = on;
    emit m_engine->followSystemDeviceChanged();

    IpcClient::instance()->notify(IpcMethod::AudioSetFollowSystemDevice, {{QStringLiteral("enabled"), on}});
}

void AudioEngineRemote::setOutputSampleRate(int rate)
{
    if (!m_engine)
        return;
    const int clamped = rate <= 0 ? 0 : qBound(8000, rate, 384000);
    // 0 表示“设备默认”，不能与当前协商输出采样率（如 48000）做等值短路，始终交由 Daemon 判定
    IpcClient::instance()->notify(IpcMethod::AudioSetOutputSampleRate, {{QStringLiteral("rate"), clamped}});
}

void AudioEngineRemote::setPeriodFrames(int frames)
{
    if (!m_engine)
        return;
    const int normalized = normalizePeriodFramesRemote(frames);
    if (m_engine->m_periodFrames == normalized)
        return;
    m_engine->m_periodFrames = normalized;
    emit m_engine->outputFormatChanged();

    IpcClient::instance()->notify(IpcMethod::AudioSetPeriodFrames, {{QStringLiteral("frames"), normalized}});
}

void AudioEngineRemote::setDspEnabled(bool on)
{
    if (!m_engine || m_engine->m_eq.masterEnabled == on)
        return;
    m_engine->m_eq.masterEnabled = on;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("dspEnabled"), on);
}

void AudioEngineRemote::setEqQ(qreal q)
{
    if (!m_engine)
        return;
    const double value = qBound(0.2, double(q), 8.0);
    if (doubleEqual(m_engine->m_eq.q, value))
        return;
    m_engine->m_eq.q = value;
    refreshLocalDspComputed();
    emit m_engine->eqChanged();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("eqQ"), value);
}

void AudioEngineRemote::setEqEnabled(bool on)
{
    if (!m_engine || m_engine->m_eq.enabled == on)
        return;
    m_engine->m_eq.enabled = on;
    refreshLocalDspComputed();
    emit m_engine->eqChanged();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("eqEnabled"), on);
}

void AudioEngineRemote::setEqGains(const QVariantList &gains)
{
    if (!m_engine)
        return;
    const int n = qMin(int(gains.size()), AudioDsp::kBandCount);
    bool changed = false;
    for (int i = 0; i < n; ++i) {
        const double value = qBound(-24.0, gains.at(i).toDouble(), 24.0);
        if (doubleEqual(m_engine->m_eq.gains[i], value))
            continue;
        m_engine->m_eq.gains[i] = value;
        changed = true;
    }
    if (!changed)
        return;
    refreshLocalDspComputed();
    emit m_engine->eqChanged();
    emit m_engine->dspChanged();

    QCborArray arr;
    for (int i = 0; i < AudioDsp::kBandCount; ++i)
        arr.append(m_engine->m_eq.gains[i]);
    sendDspProp(QStringLiteral("eqGains"), arr);
}

void AudioEngineRemote::setEqBand(int index, qreal gainDb)
{
    if (!m_engine || index < 0 || index >= AudioDsp::kBandCount)
        return;
    const double value = qBound(-24.0, double(gainDb), 24.0);
    if (doubleEqual(m_engine->m_eq.gains[index], value))
        return;
    m_engine->m_eq.gains[index] = value;
    refreshLocalDspComputed();
    emit m_engine->eqChanged();
    emit m_engine->dspChanged();

    IpcClient::instance()->notify(
        IpcMethod::AudioSetEqBand,
        {{QStringLiteral("index"), index}, {QStringLiteral("gainDb"), value}});
}

void AudioEngineRemote::applyEqPreset(const QString &name)
{
    if (!m_engine)
        return;
    const QList<qreal> gains = AudioDsp::presetGains(name);
    for (int i = 0; i < AudioDsp::kBandCount && i < gains.size(); ++i)
        m_engine->m_eq.gains[i] = gains.at(i);
    m_engine->m_eq.enabled = true;
    refreshLocalDspComputed();
    emit m_engine->eqChanged();
    emit m_engine->dspChanged();

    IpcClient::instance()->notify(IpcMethod::AudioApplyEqPreset, {{QStringLiteral("name"), name}});
}

void AudioEngineRemote::setPreampDb(qreal db)
{
    if (!m_engine)
        return;
    const double value = qBound(-24.0, double(db), 24.0);
    if (doubleEqual(m_engine->m_eq.preampDb, value))
        return;
    m_engine->m_eq.preampDb = value;
    refreshLocalDspComputed();
    emit m_engine->eqChanged();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("preampDb"), value);
}

void AudioEngineRemote::setAutoHeadroom(bool on)
{
    if (!m_engine || m_engine->m_eq.autoHeadroom == on)
        return;
    m_engine->m_eq.autoHeadroom = on;
    refreshLocalDspComputed();
    emit m_engine->eqChanged();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("autoHeadroom"), on);
}

void AudioEngineRemote::setBalance(qreal v)
{
    if (!m_engine)
        return;
    const double value = qBound(-1.0, double(v), 1.0);
    if (doubleEqual(m_engine->m_eq.balance, value))
        return;
    m_engine->m_eq.balance = value;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("balance"), value);
}

void AudioEngineRemote::setMono(bool on)
{
    if (!m_engine || m_engine->m_eq.mono == on)
        return;
    m_engine->m_eq.mono = on;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("mono"), on);
}

void AudioEngineRemote::setStereoWidth(qreal v)
{
    if (!m_engine)
        return;
    const double value = qBound(0.0, double(v), 2.0);
    if (doubleEqual(m_engine->m_eq.stereoWidth, value))
        return;
    m_engine->m_eq.stereoWidth = value;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("stereoWidth"), value);
}

void AudioEngineRemote::setSwapChannels(bool on)
{
    if (!m_engine || m_engine->m_eq.swapChannels == on)
        return;
    m_engine->m_eq.swapChannels = on;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("swapChannels"), on);
}

void AudioEngineRemote::setChannelGainLeft(qreal db)
{
    if (!m_engine)
        return;
    const double value = qBound(-24.0, double(db), 24.0);
    if (doubleEqual(m_engine->m_eq.channelGain[0], value))
        return;
    m_engine->m_eq.channelGain[0] = value;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("channelGainLeft"), value);
}

void AudioEngineRemote::setChannelGainRight(qreal db)
{
    if (!m_engine)
        return;
    const double value = qBound(-24.0, double(db), 24.0);
    if (doubleEqual(m_engine->m_eq.channelGain[1], value))
        return;
    m_engine->m_eq.channelGain[1] = value;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("channelGainRight"), value);
}

void AudioEngineRemote::setReplayGainMode(int mode)
{
    if (!m_engine)
        return;
    const int value = qBound(0, mode, 2);
    if (m_engine->m_eq.rgMode == value)
        return;
    m_engine->m_eq.rgMode = value;
    refreshLocalDspComputed();
    emit m_engine->replayGainChanged();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("replayGainMode"), value);
}

void AudioEngineRemote::setReplayGainPreampDb(qreal db)
{
    if (!m_engine)
        return;
    const double value = qBound(-24.0, double(db), 24.0);
    if (doubleEqual(m_engine->m_eq.rgPreampDb, value))
        return;
    m_engine->m_eq.rgPreampDb = value;
    refreshLocalDspComputed();
    emit m_engine->replayGainChanged();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("replayGainPreampDb"), value);
}

void AudioEngineRemote::setReplayGainPreventClip(bool on)
{
    if (!m_engine || m_engine->m_eq.rgPreventClip == on)
        return;
    m_engine->m_eq.rgPreventClip = on;
    refreshLocalDspComputed();
    emit m_engine->replayGainChanged();
    emit m_engine->dspChanged();
    sendDspProp(QStringLiteral("replayGainPreventClip"), on);
}

void AudioEngineRemote::setLimiterEnabled(bool on)
{
    if (!m_engine || m_engine->m_eq.limiter == on)
        return;
    m_engine->m_eq.limiter = on;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    emit m_engine->limiterChanged();
    sendDspProp(QStringLiteral("limiterEnabled"), on);
}

void AudioEngineRemote::setLimiterThresholdDb(qreal db)
{
    if (!m_engine)
        return;
    const double value = qBound(-24.0, double(db), 0.0);
    if (doubleEqual(m_engine->m_eq.limiterThresholdDb, value))
        return;
    m_engine->m_eq.limiterThresholdDb = value;
    refreshLocalDspComputed();
    emit m_engine->dspChanged();
    emit m_engine->limiterChanged();
    sendDspProp(QStringLiteral("limiterThresholdDb"), value);
}
