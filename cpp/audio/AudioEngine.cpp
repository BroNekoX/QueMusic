// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors

#include "AudioEngine.h"

#include "AudioSpectrumSink.h"
#include "AppSettings.h"

#include <QAudio>
#include <QAudioSink>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMediaDevices>
#include <QMetaObject>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QtCore/qspan.h>

#include <chrono>
#include <cstring>

#if defined(Q_OS_MACOS)
#  include "platform/mac/MacPlaybackActivity.h"
#endif

#ifdef Q_OS_WIN
#  include <windows.h>

namespace {
// 解码线程略高于普通优先级；音频输出回调已交给系统音频线程，无需自标
void markDecodeThread()
{
    static thread_local bool marked = false;
    if (marked)
        return;
    marked = true;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}
} // namespace
#elif defined(Q_OS_MACOS)
#  include <pthread.h>
#  include <sys/qos.h>

namespace {
// 解码线程提 QoS：最小化/切走焦点后不被 App Nap 与能效核压制，网络流不断供
void markDecodeThread()
{
    static thread_local bool marked = false;
    if (marked)
        return;
    marked = true;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}
} // namespace
#else
namespace {
void markDecodeThread() {}
} // namespace
#endif

namespace {

constexpr int kRingSeconds = 2;
constexpr int kMaxChunkFrames = 4096;
constexpr int kMaxStretchInputFrames = 24576;
constexpr int kPollIntervalMs = 50;
constexpr qint64 kSeekThrottleMs = 90;

constexpr int kClickGuardMs = 12;
constexpr int kResumeFadeMs = 180;
constexpr int kReconcileMs = 250;
constexpr int kReconcileLimitMs = 20000;

int normalizePeriodFrames(int frames)
{
    if (frames <= 0)
        return 0;
    int clamped = 256;
    while (clamped < 4096 && clamped < frames)
        clamped *= 2;
    return clamped;
}

qint64 steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

QString toSourceUrl(const QUrl &url)
{
    if (url.isEmpty())
        return QString();

    QStringList candidates;
    if (url.isLocalFile())
        candidates.append(url.toLocalFile());

    const QString raw = QUrl::fromPercentEncoding(url.toEncoded());
    candidates.append(raw);
    if (url.scheme().size() == 1)
        candidates.append(url.scheme() + QLatin1Char(':') + url.path());
    candidates.append(url.path());

    for (const QString &candidate : candidates) {
        if (!candidate.isEmpty() && QFileInfo::exists(candidate))
            return QString(candidate).replace(QLatin1Char('\\'), QLatin1Char('/'));
    }
    return raw;
}

QString deviceIdOf(const QAudioDevice &device)
{
    return QString::fromUtf8(device.id());
}

constexpr int kDeviceRefreshMs = 250;

void traceAudio(const QString &text)
{
    if (qEnvironmentVariableIsSet("QUEMUSIC_AUDIO_TRACE"))
        qInfo().noquote() << "[audio]" << text;
}

}

AudioEngine::AudioEngine(QObject *parent)
    : QObject(parent)
{
    for (auto &ring : m_rings)
        ring.configure(kRingSeconds * 48000, 2);
    m_scratch.resize(size_t(kMaxChunkFrames) * 2);
    m_stretchIn.resize(size_t(kMaxStretchInputFrames) * 2);
    m_stretch.prepare(2, 48000);
    m_dsp.prepare(48000.0);
    loadSettings();
    refreshDeviceList();
    if (!deviceExists(m_deviceId))
        m_deviceId.clear();
    markParamsPending();

    m_outputContext = new QObject;
    m_outputContext->moveToThread(&m_outputThread);
    m_outputThread.setObjectName(QStringLiteral("QueMusicAudioOutput"));
    m_outputThread.start();

    setupSink();
    startThread();

    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(400);
    connect(m_saveTimer, &QTimer::timeout, this, &AudioEngine::saveSettings);

    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(kPollIntervalMs);
    connect(m_pollTimer, &QTimer::timeout, this, &AudioEngine::pollState);
    m_pollTimer->start();

    m_deviceTimer = new QTimer(this);
    m_deviceTimer->setSingleShot(true);
    m_deviceTimer->setInterval(kDeviceRefreshMs);
    connect(m_deviceTimer, &QTimer::timeout, this, &AudioEngine::refreshDevices);
    connect(&m_devices, &QMediaDevices::audioOutputsChanged,
            this, &AudioEngine::scheduleDeviceRefresh);

    m_reconcileTimer = new QTimer(this);
    m_reconcileTimer->setSingleShot(true);
    m_reconcileTimer->setInterval(kReconcileMs);
    connect(m_reconcileTimer, &QTimer::timeout, this, &AudioEngine::reconcile);
}

AudioEngine::~AudioEngine()
{
    if (m_pollTimer)
        m_pollTimer->stop();
    if (m_saveTimer && m_saveTimer->isActive()) {
        m_saveTimer->stop();
        saveSettings();
        AppSettings::sync();
    }
    m_quit.store(true, std::memory_order_release);
    m_audioFrozen.store(false, std::memory_order_release);
    stopThread();
    teardownSinkSync();
#if defined(Q_OS_MACOS)
    MacPlaybackActivity::setActive(false);
#endif

    m_outputThread.quit();
    m_outputThread.wait();

    publishSpectrumHandle(nullptr);
    delete m_outputContext;
    m_outputContext = nullptr;
}

QAudioDevice AudioEngine::resolveDevice() const
{
    for (const QAudioDevice &device : m_outputs) {
        if (deviceIdOf(device) == m_deviceId)
            return device;
    }
    return m_devices.defaultAudioOutput();
}

bool AudioEngine::deviceExists(const QString &id) const
{
    if (id.isEmpty())
        return false;
    for (const QAudioDevice &device : m_outputs) {
        if (deviceIdOf(device) == id)
            return true;
    }
    return false;
}

QString AudioEngine::targetDeviceId() const
{
    return deviceIdOf(resolveDevice());
}

bool AudioEngine::refreshDeviceList()
{
    m_outputs = QMediaDevices::audioOutputs();
    QStringList names;
    names.reserve(m_outputs.size());
    for (const QAudioDevice &device : m_outputs)
        names.append(device.description());
    if (names == m_deviceNames)
        return false;
    m_deviceNames = names;
    return true;
}

void AudioEngine::refreshDevices()
{
    const bool listChanged = refreshDeviceList();
    if (listChanged)
        emit audioDevicesChanged();
    emit deviceIndexChanged();

    const QString target = targetDeviceId();
    if (!target.isEmpty() && target != m_activeDeviceId)
        reconfigureOutput();
}

void AudioEngine::scheduleDeviceRefresh()
{
    if (m_deviceTimer)
        m_deviceTimer->start();
}

int AudioEngine::decodeRateFor(int deviceRate) const
{

    if (m_pitchCompensation.load(std::memory_order_relaxed)
        || m_pitchMilli.load(std::memory_order_relaxed) != 1000)
        return deviceRate;
    const int rateMilli = qMax(250, m_rateMilli.load(std::memory_order_relaxed));
    return qBound(8000, int(qint64(deviceRate) * 1000 / rateMilli), 384000);
}

bool AudioEngine::setupSink()
{
    m_sinkOpSeq.fetch_add(1, std::memory_order_acq_rel);
    m_sinkStarting.store(false, std::memory_order_release);
    m_sinkRunning.store(false, std::memory_order_release);
    m_activeDeviceId.clear();

    const QAudioDevice device = resolveDevice();
    if (device.isNull()) {
        m_hasSink.store(false, std::memory_order_release);
        postToOutput([this] {
            if (m_sink) {
                m_sink->stop();
                delete m_sink;
                m_sink = nullptr;
            }
        });
        return false;
    }

    QAudioFormat format = device.preferredFormat();
    format.setChannelCount(2);
    format.setSampleFormat(QAudioFormat::Float);
    if (!device.isFormatSupported(format)) {
        format.setSampleFormat(QAudioFormat::Int16);
        if (!device.isFormatSupported(format))
            format = device.preferredFormat();
    }
    if (format.sampleRate() <= 0)
        format.setSampleRate(48000);
    if (format.channelCount() <= 0)
        format.setChannelCount(2);

    if (m_requestedRate > 0) {
        QAudioFormat requested = format;
        requested.setSampleRate(m_requestedRate);
        if (device.isFormatSupported(requested))
            format = requested;
    }

    const int rate = format.sampleRate();
    const int channels = format.channelCount();
    m_outSampleRate.store(rate, std::memory_order_relaxed);
    m_outChannels.store(channels, std::memory_order_relaxed);
    m_outSampleFormat.store(int(format.sampleFormat()), std::memory_order_relaxed);
    m_hasSink.store(true, std::memory_order_release);

    // 先在 GUI 线程置冻结标志，确保随后 reconfigureOutput() 写入的 m_openRequest
    // 不会在输出线程重建环形缓冲前被解码线程抢先消费；等待停靠与重建全在输出线程异步完成。
    m_audioFrozen.store(true, std::memory_order_release);
    markParamsPending();

    const int periodFrames = m_periodFrames;
    postToOutput([this, device, format, rate, channels, periodFrames] {
        if (m_sink) {
            m_sink->stop();
            delete m_sink;
            m_sink = nullptr;
        }

        if (m_decodeThreadRunning.load(std::memory_order_acquire)) {
            for (int i = 0; i < 200
                            && !m_decodeParked.load(std::memory_order_acquire)
                            && !m_quit.load(std::memory_order_relaxed); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        m_decodeActive.store(false, std::memory_order_relaxed);

        m_format = format;
        m_dsp.prepare(double(rate));
        m_stretch.prepare(channels, rate);
        m_stretchIn.resize(size_t(kMaxStretchInputFrames) * size_t(qMax(1, channels)));
        m_scratch.resize(size_t(kMaxChunkFrames) * size_t(qMax(1, channels)));
        for (auto &ring : m_rings)
            ring.configure(kRingSeconds * rate, channels);

        m_ringGen.store(0, std::memory_order_relaxed);
        m_ringBaseMs.store(0.0, std::memory_order_relaxed);
        m_audioFrozen.store(false, std::memory_order_release);

        // 默认 0（自动）不调用 setNativePeriodFrameCount，保持系统默认（-1），避免部分蓝牙 A2DP
        // 耳机强写 kAudioDevicePropertyBufferFrameSize（如 1024）导致回调假死；仅在用户显式指定时生效。
        m_sink = new QAudioSink(device, m_format);
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
        if (periodFrames > 0)
            m_sink->setNativePeriodFrameCount(periodFrames);
#else
        Q_UNUSED(periodFrames);
#endif
        m_sink->setVolume(1.0);

        connect(m_sink, &QAudioSink::stateChanged, m_outputContext,
                [this, sink = m_sink](QAudio::State state) {
            if (sink != m_sink)
                return;
            if (state == QAudio::StoppedState && sink->error() != QAudio::NoError) {
                m_sinkRunning.store(false, std::memory_order_release);
                m_sinkErrorFlag.store(true, std::memory_order_relaxed);
            }
        });
    });

    m_activeDeviceId = deviceIdOf(device);
    emit outputFormatChanged();

    return true;
}

void AudioEngine::postToOutput(std::function<void()> fn)
{
    if (!m_outputContext || !m_outputThread.isRunning()
        || QThread::currentThread() == &m_outputThread) {
        fn();
        return;
    }
    QMetaObject::invokeMethod(m_outputContext, std::move(fn), Qt::QueuedConnection);
}

void AudioEngine::invokeOnOutputSync(std::function<void()> fn)
{
    if (!m_outputContext || !m_outputThread.isRunning()
        || QThread::currentThread() == &m_outputThread) {
        fn();
        return;
    }
    QMetaObject::invokeMethod(m_outputContext, std::move(fn), Qt::BlockingQueuedConnection);
}

void AudioEngine::teardownSinkSync()
{
    m_sinkOpSeq.fetch_add(1, std::memory_order_acq_rel);
    m_sinkStarting.store(false, std::memory_order_release);
    m_sinkRunning.store(false, std::memory_order_release);
    m_hasSink.store(false, std::memory_order_release);
    invokeOnOutputSync([this] {
        if (m_sink) {
            m_sink->stop();
            delete m_sink;
            m_sink = nullptr;
        }
    });
}

void AudioEngine::startSink(bool flush)
{
    if (!m_hasSink.load(std::memory_order_acquire))
        return;
    const int seq = m_sinkOpSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_sinkStarting.store(true, std::memory_order_release);
    postToOutput([this, flush, seq] {
        if (seq != m_sinkOpSeq.load(std::memory_order_acquire) || !m_sink) {
            if (seq == m_sinkOpSeq.load(std::memory_order_acquire))
                m_sinkStarting.store(false, std::memory_order_release);
            return;
        }
        // 实时回调模式：render() 直接跑在系统音频线程上（CoreAudio / WASAPI /
        // PipeWire），不再经过 QIODevice + 中间线程 + 应用层环形缓冲的拉取链路；
        // Qt 要求回调的 QSpan<T> 样本类型必须与 format.sampleFormat() 严格一致。
        const auto startWithCallback = [this] {
            switch (m_format.sampleFormat()) {
            case QAudioFormat::Float:
                m_sink->start([this](QSpan<float> buffer) {
                    render(reinterpret_cast<char *>(buffer.data()), qint64(buffer.size_bytes()));
                });
                break;
            case QAudioFormat::Int16:
                m_sink->start([this](QSpan<int16_t> buffer) {
                    render(reinterpret_cast<char *>(buffer.data()), qint64(buffer.size_bytes()));
                });
                break;
            case QAudioFormat::Int32:
                m_sink->start([this](QSpan<int32_t> buffer) {
                    render(reinterpret_cast<char *>(buffer.data()), qint64(buffer.size_bytes()));
                });
                break;
            case QAudioFormat::UInt8:
                m_sink->start([this](QSpan<uint8_t> buffer) {
                    render(reinterpret_cast<char *>(buffer.data()), qint64(buffer.size_bytes()));
                });
                break;
            default:
                break;
            }
        };
        const QAudio::State state = m_sink->state();
        if (state == QAudio::StoppedState) {
            startWithCallback();
        } else if (flush) {
            m_sink->stop();
            startWithCallback();
        } else if (state == QAudio::SuspendedState) {
            m_sink->resume();
        }
        const QAudio::State now = m_sink->state();
        const bool running = (now == QAudio::ActiveState || now == QAudio::IdleState);
        if (seq == m_sinkOpSeq.load(std::memory_order_acquire)) {
            m_sinkRunning.store(running, std::memory_order_release);
            m_sinkStarting.store(false, std::memory_order_release);
        }
    });
}

void AudioEngine::stopSink()
{
    const int seq = m_sinkOpSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_sinkStarting.store(false, std::memory_order_release);
    m_sinkRunning.store(false, std::memory_order_release);
    postToOutput([this, seq] {
        if (seq != m_sinkOpSeq.load(std::memory_order_acquire))
            return;
        if (m_sink && m_sink->state() != QAudio::StoppedState)
            m_sink->stop();
    });
}

QString AudioEngine::outputFormatName() const
{
    if (!m_hasSink.load(std::memory_order_acquire))
        return tr("无输出设备");
    const auto fmt = QAudioFormat::SampleFormat(m_outSampleFormat.load(std::memory_order_relaxed));
    const QString sampleFormat = (fmt == QAudioFormat::Float) ? QStringLiteral("Float32")
                              : (fmt == QAudioFormat::Int16) ? QStringLiteral("Int16")
                                                             : QStringLiteral("PCM");
    return QStringLiteral("%1 · %2 Hz · %3ch")
        .arg(sampleFormat)
        .arg(m_outSampleRate.load(std::memory_order_relaxed))
        .arg(m_outChannels.load(std::memory_order_relaxed));
}

void AudioEngine::setSource(const QUrl &url)
{
    if (m_source == url && m_mediaStatus != InvalidMedia && m_mediaStatus != NoMedia)
        return;
    clearNextSource();
    m_autoSwitchPending.store(false, std::memory_order_release);
    m_wantPlay.store(false, std::memory_order_release);
    if (m_opening.load(std::memory_order_acquire))
        m_decoder.abort();
    m_openRetries = 0;
    m_reconcileTicks = 0;
    setLoaded(false);
    const int epoch = m_sourceEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_source = url;
    emit sourceChanged();
    if (url.isEmpty()) {
        setPlaybackState(StoppedState);
        setMediaStatus(NoMedia);
        return;
    }

    m_durationMs = 0;
    m_meta = FfmpegDecoder::Meta();
    m_rgTrackDb.store(0.0, std::memory_order_relaxed);
    m_rgAlbumDb.store(0.0, std::memory_order_relaxed);
    m_rgPeak.store(0.0, std::memory_order_relaxed);
    m_positionMs.store(0, std::memory_order_relaxed);
    m_lastEmittedPosition = -1;
    m_decodeEof.store(false, std::memory_order_relaxed);
    m_drained.store(false, std::memory_order_relaxed);
    m_seekRequest.store(-1, std::memory_order_relaxed);

    m_pendingSeekMs.store(0, std::memory_order_release);

    {
        QMutexLocker lock(&m_pendingUrlMutex);
        m_pendingUrl = url;
        m_pendingHeaders = m_sourceHeaders;
        m_pendingEpoch = epoch;
    }
    setMediaStatus(LoadingMedia);
    emit durationChanged();
    emit metaDataChanged();
    m_openRequest.store(true);
}

void AudioEngine::playSource(const QUrl &url, const QVariantMap &headers, int fadeInMs)
{
    setSourceHeaders(headers);
    if (m_source == url && m_mediaStatus != InvalidMedia && m_mediaStatus != NoMedia) {
        setPosition(0);
        play();
    } else {
        setSource(url);
        play();
    }
    if (fadeInMs > 0)
        fadeInOnNextAudio(fadeInMs);
}

void AudioEngine::play()
{
    if (m_source.isEmpty())
        return;
    m_wantPlay.store(true, std::memory_order_release);
    if (loaded()) {
        startPlayback(false);
        return;
    }
    if (!m_opening.load(std::memory_order_acquire) && !m_openRequest.load(std::memory_order_relaxed))
        ensureOpen();
    armReconcile();
}

void AudioEngine::startPlayback(bool flush)
{
    if (m_source.isEmpty() || !loaded())
        return;
    if (m_mediaStatus == EndOfMedia) {
        setMediaStatus(LoadedMedia);
        requestSeek(0);
        m_decodeEof.store(false, std::memory_order_relaxed);
    }
    m_drained.store(false, std::memory_order_relaxed);
    if (m_playbackState != PlayingState
        && m_fadeTargetMilli.load(std::memory_order_relaxed) < 1000
        && m_pendingFadeInFrames.load(std::memory_order_relaxed) == 0)
        fadeInOnNextAudio(kResumeFadeMs);
    startSink(flush);
    setPlaybackState(PlayingState);
    m_openRetries = 0;
    m_reconcileTicks = 0;
    armReconcile();
}

void AudioEngine::beginLoading()
{
    m_wantPlay.store(false, std::memory_order_release);
    setLoaded(false);
    m_openRetries = 0;
    m_reconcileTicks = 0;
    setMediaStatus(LoadingMedia);
}

void AudioEngine::ensureOpen()
{
    {
        QMutexLocker lock(&m_pendingUrlMutex);
        m_pendingUrl = m_source;
        m_pendingHeaders = m_sourceHeaders;
        m_pendingEpoch = m_sourceEpoch.load(std::memory_order_acquire);
    }
    m_openRequest.store(true, std::memory_order_relaxed);
}

void AudioEngine::armReconcile()
{
    if (m_reconcileTimer && !m_reconcileTimer->isActive())
        m_reconcileTimer->start();
}

void AudioEngine::reconcile()
{
    if (!m_wantPlay.load(std::memory_order_acquire))
        return;

    if (!loaded()) {
        m_reconcileTicks += kReconcileMs;
        if (m_reconcileTicks > kReconcileLimitMs) {
            m_wantPlay.store(false, std::memory_order_release);
            if (m_opening.load(std::memory_order_acquire))
                m_decoder.abort();
            emitError(2, tr("音频加载超时"));
            return;
        }
        if (!m_opening.load(std::memory_order_acquire)
            && !m_openRequest.load(std::memory_order_relaxed) && m_openRetries++ < 3)
            ensureOpen();
    } else {
        m_reconcileTicks = 0;
        const bool stalled = m_playbackState != PlayingState
                             || (!m_sinkRunning.load(std::memory_order_acquire)
                                 && !m_sinkStarting.load(std::memory_order_acquire));
        if (stalled && m_mediaStatus != EndOfMedia && m_mediaStatus != InvalidMedia)
            startPlayback(false);
    }
    armReconcile();
}

void AudioEngine::pause()
{
    m_wantPlay.store(false, std::memory_order_release);
    if (m_playbackState != PlayingState)
        return;
    if (m_hasSink.load(std::memory_order_acquire)) {
        const int seq = m_sinkOpSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_sinkStarting.store(false, std::memory_order_release);
        m_sinkRunning.store(false, std::memory_order_release);
        postToOutput([this, seq] {
            if (seq != m_sinkOpSeq.load(std::memory_order_acquire))
                return;
            if (m_sink)
                m_sink->suspend();
            m_sinkRunning.store(false, std::memory_order_release);
        });
    }
    setPlaybackState(PausedState);
}

void AudioEngine::stop()
{
    m_wantPlay.store(false, std::memory_order_release);
    clearNextSource();
    m_autoSwitchPending.store(false, std::memory_order_release);
    stopSink();
    m_drained.store(false, std::memory_order_relaxed);
    m_positionMs.store(0, std::memory_order_relaxed);
    m_pendingSeekMs.store(0, std::memory_order_release);
    emit positionChanged();
    if (m_playbackState != StoppedState)
        setPlaybackState(StoppedState);
    if (!m_source.isEmpty() && m_mediaStatus != NoMedia)
        setMediaStatus(LoadedMedia);
    requestSeek(0);
}

void AudioEngine::prepareNextSource(const QUrl &url, const QVariantMap &headers)
{
    if (url.isEmpty())
        return;
    {
        QMutexLocker lock(&m_pendingUrlMutex);
        m_nextUrl = url;
        m_nextHeaders = headers;
    }
    m_nextReady.store(true, std::memory_order_release);
}

void AudioEngine::clearNextSource()
{
    m_nextReady.store(false, std::memory_order_relaxed);
    m_advanceToNextRequest.store(false, std::memory_order_release);
    QMutexLocker lock(&m_pendingUrlMutex);
    m_nextUrl.clear();
    m_nextHeaders.clear();
}

void AudioEngine::setTrackAdvancedCallback(std::function<void()> callback)
{
    m_advanceCallback = std::move(callback);
}

void AudioEngine::adoptSource(const QUrl &url)
{
    if (m_source == url)
        return;
    m_source = url;
    emit sourceChanged();
}

void AudioEngine::setPosition(qint64 ms)
{
    const qint64 bound = m_durationMs > 0 ? qMin(ms, m_durationMs) : ms;
    const qint64 target = qMax<qint64>(0, bound);

    const bool canSeek = m_decodeActive.load(std::memory_order_relaxed)
                         || m_openRequest.load(std::memory_order_relaxed);
    m_pendingSeekMs.store(canSeek ? target : -1, std::memory_order_release);
    m_positionMs.store(target, std::memory_order_relaxed);
    emit positionChanged();
    if (m_mediaStatus == EndOfMedia) {
        setMediaStatus(LoadedMedia);
        m_decodeEof.store(false, std::memory_order_relaxed);
        m_drained.store(false, std::memory_order_relaxed);
    }
    requestSeek(target);
}

void AudioEngine::requestSeek(qint64 ms)
{
    if (!m_decodeActive.load(std::memory_order_relaxed) && !m_openRequest.load(std::memory_order_relaxed)) {

        m_seekRequest.store(-1, std::memory_order_relaxed);
        return;
    }
    m_drained.store(false, std::memory_order_relaxed);
    m_seekRequest.store(ms, std::memory_order_relaxed);
}

void AudioEngine::setVolume(qreal v)
{
    const qreal clamped = qBound(0.0, v, 1.0);
    if (qFuzzyCompare(m_volume, clamped))
        return;
    m_volume = clamped;
    m_volumeAtomic.store(double(clamped), std::memory_order_relaxed);
    emit volumeChanged();
}

void AudioEngine::fadeTo(qreal target, int ms)
{
    m_fadeTargetMilli.store(qBound(0, int(std::lround(double(target) * 1000.0)), 1000),
                            std::memory_order_relaxed);
    m_fadeFrames.store(qBound(0, int(double(ms) * qMax(8000, m_outSampleRate.load()) / 1000.0),
                              1 << 22), std::memory_order_relaxed);
    m_fadeSeq.fetch_add(1, std::memory_order_release);
}

void AudioEngine::fadeOut(int ms) { fadeTo(0.0, ms); }

void AudioEngine::fadeIn(int ms) { fadeTo(1.0, ms); }

void AudioEngine::setPitchSemitones(qreal semitones)
{
    const qreal clamped = qBound(-12.0, semitones, 12.0);
    if (qFuzzyCompare(m_pitchSemitones, clamped))
        return;
    m_pitchSemitones = clamped;
    const double ratio = std::pow(2.0, double(clamped) / 12.0);
    m_pitchMilli.store(int(std::lround(ratio * 1000.0)), std::memory_order_relaxed);
    emit pitchChanged();
    emit outputFormatChanged();
    scheduleSave();
    requestSeek(position());
}

void AudioEngine::fadeInOnNextAudio(int ms)
{
    m_pendingFadeInFrames.store(qBound(0, int(double(ms) * qMax(8000, m_outSampleRate.load())
                                             / 1000.0), 1 << 22),
                                std::memory_order_relaxed);
    fadeIn(ms);
}

void AudioEngine::setPlaybackRate(qreal rate)
{
    const qreal clamped = qBound(0.25, rate, 4.0);
    if (qFuzzyCompare(m_playbackRate, clamped))
        return;
    m_playbackRate = clamped;
    m_rateMilli.store(int(std::lround(clamped * 1000.0)), std::memory_order_relaxed);
    m_stretchSpeedMilli.store(m_rateMilli.load(std::memory_order_relaxed), std::memory_order_relaxed);
    emit playbackRateChanged();
    emit outputFormatChanged();

    requestSeek(position());
}

void AudioEngine::setPitchCompensation(bool on)
{
    if (pitchCompensation() == on)
        return;
    m_pitchCompensation.store(on, std::memory_order_relaxed);
    emit pitchCompensationChanged();
    emit outputFormatChanged();
    requestSeek(position());
}

void AudioEngine::setOutputSampleRate(int rate)
{
    const int clamped = rate <= 0 ? 0 : qBound(8000, rate, 384000);
    if (m_requestedRate == clamped)
        return;
    m_requestedRate = clamped;
    scheduleSave();
    reconfigureOutput();
}

int AudioEngine::periodFrames() const { return m_periodFrames; }

void AudioEngine::setPeriodFrames(int frames)
{
    const int normalized = normalizePeriodFrames(frames);
    if (m_periodFrames == normalized)
        return;
    m_periodFrames = normalized;
    scheduleSave();
    reconfigureOutput();
}

void AudioEngine::setDspEnabled(bool on)
{
    if (dspEnabled() == on)
        return;
    m_eq.masterEnabled = on;
    publishParams(false, true, false, false);
    scheduleSave();
}

void AudioEngine::setEqQ(qreal q)
{
    const double value = qBound(0.2, double(q), 8.0);
    if (qFuzzyCompare(m_eq.q, value))
        return;
    m_eq.q = value;
    publishParams(true, true, false, false);
}

void AudioEngine::reconfigureOutput()
{
    const PlaybackState prev = m_playbackState;
    const qint64 pos = position();
    if (!setupSink()) {
        setPlaybackState(StoppedState);
        emit outputFormatChanged();
        return;
    }
    if (m_source.isEmpty()) {
        setPlaybackState(prev == PlayingState ? StoppedState : prev);
        emit outputFormatChanged();
        return;
    }

    {
        QMutexLocker lock(&m_pendingUrlMutex);
        m_pendingUrl = m_source;
        m_pendingHeaders = m_sourceHeaders;
        m_pendingEpoch = m_sourceEpoch.load(std::memory_order_acquire);
    }
    m_positionMs.store(pos, std::memory_order_relaxed);
    m_pendingSeekMs.store(pos, std::memory_order_release);
    m_seekRequest.store(pos, std::memory_order_relaxed);
    m_openRequest.store(true);
    if (prev == PlayingState) {
        m_wantPlay.store(true, std::memory_order_release);
        startSink();
    }
    setPlaybackState(prev == PlayingState ? PlayingState
                    : prev == PausedState ? PausedState : StoppedState);
    emit outputFormatChanged();
}

void AudioEngine::setDeviceId(const QString &id)
{
    if (m_deviceId == id)
        return;
    const bool wasFollow = m_deviceId.isEmpty();
    m_deviceId = id;
    emit deviceIdChanged();
    emit deviceIndexChanged();
    if (wasFollow != m_deviceId.isEmpty())
        emit followSystemDeviceChanged();
    scheduleSave();
    reconfigureOutput();
}

int AudioEngine::deviceIndex() const
{
    const QString target = targetDeviceId();
    for (int i = 0; i < m_outputs.size(); ++i) {
        if (deviceIdOf(m_outputs.at(i)) == target)
            return i;
    }
    return -1;
}

void AudioEngine::setDeviceIndex(int index)
{
    if (index < 0 || index >= m_outputs.size())
        return;
    setDeviceId(deviceIdOf(m_outputs.at(index)));
}

void AudioEngine::setFollowSystemDevice(bool on)
{
    if (on) {
        setDeviceId(QString());
        return;
    }
    if (!m_deviceId.isEmpty())
        return;
    const QString id = targetDeviceId();
    if (!id.isEmpty())
        setDeviceId(id);
}

void AudioEngine::setUrlStr(const QString &url)
{
    if (m_urlStr == url)
        return;
    m_urlStr = url;
    emit urlStrChanged();
}

void AudioEngine::setNoTitle(const QString &name)
{
    if (m_noTitle == name)
        return;
    m_noTitle = name;
    emit noTitleChanged();
}

void AudioEngine::setAlbum(const QString &name)
{
    if (m_album == name)
        return;
    m_album = name;
    emit albumChanged();
}

void AudioEngine::setPlaybackState(PlaybackState state)
{
    if (m_playbackState == state)
        return;
    const bool wasPlaying = (m_playbackState == PlayingState);
    m_playbackState = state;
    m_playingFlag.store(state == PlayingState, std::memory_order_relaxed);
#if defined(Q_OS_MACOS)
    // 播放期间向系统声明延迟敏感活动：窗口最小化 / 切走焦点时不被 App Nap 节流
    MacPlaybackActivity::setActive(state == PlayingState);
#endif
    traceAudio(QStringLiteral("state=%1 loaded=%2 sink=%3")
                   .arg(int(state)).arg(loaded()).arg(m_sinkRunning.load()));
    emit playbackStateChanged();
    if (wasPlaying != (state == PlayingState))
        emit playingChanged();
}

void AudioEngine::setMediaStatus(MediaStatus status)
{
    if (m_mediaStatus == status)
        return;
    m_mediaStatus = status;
    emit mediaStatusChanged();
}

void AudioEngine::setLoaded(bool on)
{
    if (m_loaded.exchange(on, std::memory_order_acq_rel) == on)
        return;
    traceAudio(QStringLiteral("loaded=%1").arg(on));
    emit loadedChanged();
}

void AudioEngine::postToSelf(std::function<void()> fn)
{
    if (QThread::currentThread() == thread())
        fn();
    else
        QMetaObject::invokeMethod(this, std::move(fn), Qt::QueuedConnection);
}

void AudioEngine::emitError(int code, const QString &message)
{
    postToSelf([this, code, message] {
        setMediaStatus(InvalidMedia);
        emit errorOccurred(code, message);
    });
}

void AudioEngine::reportSinkError()
{
    if (!m_sinkErrorFlag.exchange(false, std::memory_order_relaxed))
        return;
    if (!m_wantPlay.load(std::memory_order_acquire) && m_playbackState != PlayingState)
        return;
    const qint64 now = steadyMs();
    if (now - m_lastSinkErrorMs < 3000)
        return;
    m_lastSinkErrorMs = now;
    qWarning() << "AudioEngine: 音频输出设备异常，正在重建输出";
    reconfigureOutput();
}

void AudioEngine::applyMeta(const FfmpegDecoder::Meta &meta, int epoch)
{
    if (epoch != m_sourceEpoch.load(std::memory_order_acquire))
        return;
    m_meta = meta;
    m_durationMs = meta.durationMs;
    m_rgTrackDb.store(meta.rgTrackDb, std::memory_order_relaxed);
    m_rgAlbumDb.store(meta.rgAlbumDb, std::memory_order_relaxed);
    m_rgPeak.store(meta.rgTrackPeak, std::memory_order_relaxed);
    {
        QMutexLocker lock(&m_paramMutex);
        m_paramsPending.store(true, std::memory_order_release);
    }
    emit durationChanged();
    emit metaDataChanged();
    setMediaStatus(LoadedMedia);
    setLoaded(true);
    m_openRetries = 0;
    if (m_wantPlay.load(std::memory_order_acquire))
        startPlayback(true);
}

void AudioEngine::pollState()
{
    reportSinkError();

    if (m_advancePending.exchange(false, std::memory_order_acq_rel)) {
        if (m_advanceCallback)
            m_advanceCallback();
    }

    if (m_drained.exchange(false, std::memory_order_relaxed)) {

        setPlaybackState(StoppedState);
        if (m_durationMs > 0)
            m_positionMs.store(m_durationMs, std::memory_order_relaxed);
        emit positionChanged();
        setMediaStatus(EndOfMedia);
        return;
    }

    if (m_playbackState == StoppedState)
        return;
    const qint64 pos = position();
    if (pos != m_lastEmittedPosition) {
        m_lastEmittedPosition = pos;
        emit positionChanged();
    }
}

void AudioEngine::applyPendingParams()
{
    if (!m_paramsPending.load(std::memory_order_acquire))
        return;

    // 音频线程不阻塞：抢不到锁就沿用上一组参数
    if (!m_paramMutex.tryLock())
        return;
    m_paramsPending.store(false, std::memory_order_release);
    const EqParams p = m_eqSnapshot;
    m_paramMutex.unlock();

    const double threshold = qBound(-24.0, p.limiterThresholdDb, 0.0);
    m_dsp.setEqEnabled(p.enabled);
    m_dsp.setEqQ(p.q);
    m_dsp.setEqGains(p.gains, AudioDsp::kBandCount);
    m_dsp.setPreampDb(p.preampDb);
    m_dsp.setAutoHeadroom(p.autoHeadroom);
    m_dsp.setBalance(p.balance);
    m_dsp.setChannelGain(0, p.channelGain[0]);
    m_dsp.setChannelGain(1, p.channelGain[1]);
    m_dsp.setMono(p.mono);
    m_dsp.setStereoWidth(p.stereoWidth);
    m_dsp.setSwapChannels(p.swapChannels);
    m_dsp.setReplayGain(m_rgTrackDb.load(std::memory_order_relaxed),
                        m_rgAlbumDb.load(std::memory_order_relaxed),
                        p.rgMode, p.rgPreampDb, p.rgPreventClip,
                        m_rgPeak.load(std::memory_order_relaxed));
    m_dsp.setBypass(!p.masterEnabled);
    m_dsp.setLimiter(p.limiter, std::pow(10.0, threshold / 20.0));
}

qint64 AudioEngine::render(char *data, qint64 maxlen)
{
    const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
    const int rate = qMax(8000, m_outSampleRate.load(std::memory_order_relaxed));
    const QAudioFormat::SampleFormat sampleFormat = m_format.sampleFormat();
    const bool floatFormat = (sampleFormat == QAudioFormat::Float);

    const int bytesPerSample = int(qMax<qsizetype>(1, m_format.bytesPerSample()));
    const int frameBytes = channels * bytesPerSample;

    const int frames = int(maxlen / frameBytes);
    if (frames <= 0)
        return 0;

    if (!m_loaded.load(std::memory_order_acquire)) {
        std::memset(data, 0, size_t(frames) * size_t(frameBytes));
        return qint64(frames) * frameBytes;
    }

    const int gen = m_ringGen.load(std::memory_order_acquire);
    if (gen != m_localGen) {
        m_localGen = gen;
        m_localMs = m_ringBaseMs.load(std::memory_order_relaxed);
        m_stretch.reset();
        m_dsp.reset();

        const qint64 pending = m_pendingSeekMs.load(std::memory_order_acquire);
        if (pending >= 0 && qint64(m_localMs) == pending)
            m_pendingSeekMs.store(-1, std::memory_order_release);

        const int guard = qMax(1, kClickGuardMs * qMax(8000, rate) / 1000);
        m_genFadeInFrames = qMax(m_pendingFadeInFrames.exchange(0, std::memory_order_acq_rel), guard);
        m_genFrames = 0;
    }

    applyPendingParams();

    m_dsp.setVolume(m_volumeAtomic.load(std::memory_order_relaxed));
    const int fadeSeq = m_fadeSeq.load(std::memory_order_acquire);
    if (fadeSeq != m_fadeLocalSeq) {
        m_fadeLocalSeq = fadeSeq;
        m_dsp.rampFade(m_fadeTargetMilli.load(std::memory_order_relaxed) / 1000.0,
                       m_fadeFrames.load(std::memory_order_relaxed));
    }

    const int speedMilli = m_stretchSpeedMilli.load(std::memory_order_relaxed);
    const int pitchMilli = m_pitchMilli.load(std::memory_order_relaxed);
    const bool speedChanged = speedMilli != 1000;
    const bool pitchChanged = pitchMilli != 1000;

    const bool stretching = pitchChanged
                            || (m_pitchCompensation.load(std::memory_order_relaxed) && speedChanged);
    if (stretching) {
        const double speed = speedChanged ? speedMilli / 1000.0 : 1.0;
        const double pitch = pitchMilli / 1000.0;
        if (!qFuzzyCompare(m_stretch.speed(), speed) || !qFuzzyCompare(m_stretch.pitch(), pitch))
            m_stretch.setRatios(speed, pitch);
    }

    AudioRing &ring = m_rings[gen & 1];

    const bool direct = floatFormat && !stretching;
    int produced = 0;

    while (produced < frames) {
        const int want = qMin(frames - produced, kMaxChunkFrames);
        char *dst = data + size_t(produced) * frameBytes;
        float *buf = direct ? reinterpret_cast<float *>(dst) : m_scratch.data();
        int got = 0;

        if (stretching) {
            const int available = ring.available() / channels;
            const int needIn = int(want * m_stretch.speed()) + 1;
            const int give = qMin(available, qMin(kMaxStretchInputFrames, needIn + kMaxChunkFrames));
            if (give > 0) {
                const int read = ring.read(m_stretchIn.data(), give * channels) / channels;
                if (read > 0)
                    m_stretch.push(m_stretchIn.data(), read);
            }
            got = m_stretch.pull(buf, want);
        } else {
            got = ring.read(buf, want * channels) / channels;
        }

        if (got <= 0)
            break;

        if (m_genFrames == 0 && m_genFadeInFrames > 0) {
            m_dsp.jumpFade(0.0);
            m_dsp.rampFade(1.0, m_genFadeInFrames);
            m_genFadeInFrames = 0;
        }
        m_genFrames += got;

        m_dsp.process(buf, got, channels);

        if (auto handle = acquireSpectrumHandle())
            handle->push(buf, got, channels, rate);

        if (!direct) {
            const int samples = got * channels;
            if (floatFormat) {
                std::memcpy(dst, buf, size_t(samples) * sizeof(float));
            } else if (sampleFormat == QAudioFormat::Int32) {
                auto *out = reinterpret_cast<qint32 *>(dst);
                for (int i = 0; i < samples; ++i) {
                    out[i] = qint32(qBound(-2147483648.0,
                                           double(buf[i]) * 2147483647.0,
                                           2147483647.0));
                }
            } else if (sampleFormat == QAudioFormat::UInt8) {
                auto *out = reinterpret_cast<quint8 *>(dst);
                for (int i = 0; i < samples; ++i) {
                    const double v = qBound(-1.0, double(buf[i]), 1.0);
                    out[i] = quint8(qBound(0.0, (v * 127.5) + 127.5, 255.0));
                }
            } else {
                auto *out = reinterpret_cast<qint16 *>(dst);
                for (int i = 0; i < samples; ++i) {
                    const float v = buf[i];
                    out[i] = qint16(qBound(-32768.0f, v * 32767.0f, 32767.0f));
                }
            }
        }
        produced += got;
    }

    if (produced < frames) {
        std::memset(data + size_t(produced) * frameBytes, 0,
                    size_t(frames - produced) * frameBytes);
        if (produced == 0 && ring.available() == 0
            && m_decodeEof.load(std::memory_order_relaxed)
            && m_playingFlag.load(std::memory_order_relaxed)
            && !m_autoSwitchPending.load(std::memory_order_acquire)) {
            // 实时音频回调内零锁、零内存分配：只置原子标志，由解码线程取下一首 URL 并打开
            if (m_nextReady.exchange(false, std::memory_order_acq_rel)) {
                m_pendingSeekMs.store(0, std::memory_order_release);
                m_autoSwitchPending.store(true, std::memory_order_release);
                m_drained.store(false, std::memory_order_relaxed);
                m_advanceToNextRequest.store(true, std::memory_order_release);
            } else {
                m_drained.store(true, std::memory_order_relaxed);
            }
        }
    }

    if (produced > 0) {

        const double posHz = stretching ? double(rate) / m_stretch.speed()
                                        : double(m_decodeRate.load(std::memory_order_relaxed));
        if (posHz > 1.0)
            m_localMs += double(produced) * 1000.0 / posHz;
    }
    if (m_pendingSeekMs.load(std::memory_order_relaxed) < 0)
        m_positionMs.store(qint64(m_localMs), std::memory_order_relaxed);
    return qint64(frames) * frameBytes;
}

void AudioEngine::beginGeneration(qint64 baseMs)
{
    const int next = m_ringGen.load(std::memory_order_relaxed) + 1;

    m_rings[next & 1].clear();
    m_ringBaseMs.store(double(baseMs), std::memory_order_relaxed);
    m_ringGen.store(next, std::memory_order_release);

    const qint64 pending = m_pendingSeekMs.load(std::memory_order_acquire);
    if (pending < 0 || pending == baseMs)
        m_positionMs.store(baseMs, std::memory_order_relaxed);
}

void AudioEngine::startThread()
{
    m_quit.store(false);
    m_thread = std::thread([this] { decodeLoop(); });
}

void AudioEngine::stopThread()
{
    if (!m_thread.joinable())
        return;
    m_quit.store(true);
    m_decoder.abort();
    m_thread.join();
}

void AudioEngine::decodeLoop()
{
    m_decodeThreadRunning.store(true, std::memory_order_release);
    markDecodeThread();
    std::vector<float> buffer(size_t(kMaxChunkFrames) * 2);

    while (!m_quit.load(std::memory_order_relaxed)) {

        if (m_audioFrozen.load(std::memory_order_acquire)) {
            m_decodeParked.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        m_decodeParked.store(false, std::memory_order_release);

        const bool openManual = m_openRequest.exchange(false, std::memory_order_relaxed);
        const bool openNext = m_advanceToNextRequest.exchange(false, std::memory_order_acq_rel);
        if (openManual || openNext) {
            QUrl url;
            QVariantMap headers;
            int epoch = 0;
            if (openManual) {
                QMutexLocker lock(&m_pendingUrlMutex);
                url = m_pendingUrl;
                headers = m_pendingHeaders;
                epoch = m_pendingEpoch;
            } else {
                {
                    QMutexLocker lock(&m_pendingUrlMutex);
                    url = std::move(m_nextUrl);
                    headers = std::move(m_nextHeaders);
                    m_nextUrl.clear();
                    m_nextHeaders.clear();
                    m_pendingUrl = url;
                    m_pendingHeaders = headers;
                    epoch = m_sourceEpoch.load(std::memory_order_acquire);
                    m_pendingEpoch = epoch;
                }
                if (url.isEmpty()) {
                    m_autoSwitchPending.store(false, std::memory_order_release);
                    m_drained.store(true, std::memory_order_relaxed);
                    continue;
                }
                m_advancePending.store(true, std::memory_order_release);
            }
            QMetaObject::invokeMethod(this, [this] { setLoaded(false); }, Qt::QueuedConnection);
            const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
            const int rate = qMax(8000, m_outSampleRate.load(std::memory_order_relaxed));
            const int targetRate = decodeRateFor(rate);
            m_decoder.setTargetFormat(targetRate, channels);
            m_decodeRate.store(targetRate, std::memory_order_relaxed);

            QString error;
            QByteArray headerText;
            for (auto it = headers.cbegin(); it != headers.cend(); ++it)
                headerText += it.key().toUtf8() + ": " + it.value().toString().toUtf8() + "\r\n";
            m_opening.store(true, std::memory_order_release);
            m_decoder.clearAbort();
            const bool ok = !url.isEmpty()
                            && m_decoder.open(toSourceUrl(url), &error, headerText);
            m_opening.store(false, std::memory_order_release);
            const bool autoSwitch = m_autoSwitchPending.exchange(false, std::memory_order_acq_rel);
            if (!ok) {
                m_decodeActive.store(false, std::memory_order_relaxed);
                if (autoSwitch)
                    m_drained.store(true, std::memory_order_relaxed);
                const QString message = error.isEmpty() ? tr("无法打开音频源") : error;
                QMetaObject::invokeMethod(this, [this, message, epoch] {
                    if (epoch == m_sourceEpoch.load(std::memory_order_acquire))
                        emitError(1, message);
                }, Qt::QueuedConnection);
                continue;
            }

            const FfmpegDecoder::Meta meta = m_decoder.meta();
            const int producerChannels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
            if (int(buffer.size()) < kMaxChunkFrames * producerChannels)
                buffer.resize(size_t(kMaxChunkFrames) * size_t(producerChannels));
            beginGeneration(0);
            m_decodeEof.store(false, std::memory_order_relaxed);
            m_drained.store(false, std::memory_order_relaxed);
            m_decodeActive.store(true, std::memory_order_relaxed);
            QMetaObject::invokeMethod(this, [this, meta, epoch] { applyMeta(meta, epoch); },
                                      Qt::QueuedConnection);
            continue;
        }

        const qint64 seek = m_seekRequest.exchange(-1, std::memory_order_relaxed);
        if (seek >= 0 && m_decodeActive.load(std::memory_order_relaxed)) {

            const qint64 since = steadyMs() - m_lastSeekDoneMs.load(std::memory_order_relaxed);
            if (since < kSeekThrottleMs && since >= 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(kSeekThrottleMs - since));

            const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
            const int rate = qMax(8000, m_outSampleRate.load(std::memory_order_relaxed));
            const int targetRate = decodeRateFor(rate);
            if (m_decoder.targetSampleRate() != targetRate)
                m_decoder.setTargetFormat(targetRate, channels);
            m_decodeRate.store(targetRate, std::memory_order_relaxed);
            if (!m_decoder.seekTo(seek)) {

                qWarning() << "[audio] seek 失败，保持当前播放位置:" << seek;
                m_pendingSeekMs.store(-1, std::memory_order_release);
                continue;
            }
            beginGeneration(seek);
            m_lastSeekDoneMs.store(steadyMs(), std::memory_order_relaxed);
            m_decodeEof.store(false, std::memory_order_relaxed);
            continue;
        }

        if (!m_decodeActive.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
        AudioRing &ring = m_rings[m_ringGen.load(std::memory_order_relaxed) & 1];
        if (ring.space() < kMaxChunkFrames * channels) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        const int read = m_decoder.readFrames(buffer.data(), kMaxChunkFrames);
        if (read > 0) {
            if (ring.write(buffer.data(), read * channels) > 0) {
                m_decodeEof.store(false, std::memory_order_relaxed);
                m_drained.store(false, std::memory_order_relaxed);
            }
        } else if (m_decoder.isOpen()) {
            m_decodeEof.store(true, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    m_decodeParked.store(false, std::memory_order_release);
    m_decodeThreadRunning.store(false, std::memory_order_release);
}

void AudioEngine::setEqEnabled(bool on)
{
    if (m_eq.enabled == on)
        return;
    m_eq.enabled = on;
    publishParams(true, true, false, false);
}

QVariantList AudioEngine::eqGains() const
{
    QVariantList list;
    list.reserve(AudioDsp::kBandCount);
    for (int i = 0; i < AudioDsp::kBandCount; ++i)
        list.append(m_eq.gains[i]);
    return list;
}

void AudioEngine::setEqGains(const QVariantList &gains)
{
    const int n = qMin(gains.size(), AudioDsp::kBandCount);
    bool changed = false;
    for (int i = 0; i < n; ++i) {
        const double value = qBound(-24.0, gains.at(i).toDouble(), 24.0);
        if (m_eq.gains[i] == value)
            continue;
        m_eq.gains[i] = value;
        changed = true;
    }
    if (changed)
        publishParams(true, true, false, false);
}

void AudioEngine::setEqBand(int index, qreal gainDb)
{
    if (index < 0 || index >= AudioDsp::kBandCount)
        return;
    const double value = qBound(-24.0, double(gainDb), 24.0);
    if (m_eq.gains[index] == value)
        return;
    m_eq.gains[index] = value;
    publishParams(true, true, false, false);
}

void AudioEngine::applyEqPreset(const QString &name)
{
    const QList<qreal> gains = AudioDsp::presetGains(name);
    for (int i = 0; i < AudioDsp::kBandCount && i < gains.size(); ++i)
        m_eq.gains[i] = gains.at(i);
    m_eq.enabled = true;
    publishParams(true, true, false, false);
}

QStringList AudioEngine::eqPresetNames() const { return AudioDsp::presetNames(); }
QStringList AudioEngine::eqBandLabels() const { return AudioDsp::bandLabels(); }

void AudioEngine::setPreampDb(qreal db)
{
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.preampDb == value)
        return;
    m_eq.preampDb = value;
    publishParams(true, true, false, false);
}

void AudioEngine::setAutoHeadroom(bool on)
{
    if (m_eq.autoHeadroom == on)
        return;
    m_eq.autoHeadroom = on;
    publishParams(true, true, false, false);
}

void AudioEngine::setBalance(qreal v)
{
    const double value = qBound(-1.0, double(v), 1.0);
    if (m_eq.balance == value)
        return;
    m_eq.balance = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setMono(bool on)
{
    if (m_eq.mono == on)
        return;
    m_eq.mono = on;
    publishParams(false, true, false, false);
}

void AudioEngine::setStereoWidth(qreal v)
{
    const double value = qBound(0.0, double(v), 2.0);
    if (m_eq.stereoWidth == value)
        return;
    m_eq.stereoWidth = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setSwapChannels(bool on)
{
    if (m_eq.swapChannels == on)
        return;
    m_eq.swapChannels = on;
    publishParams(false, true, false, false);
}

void AudioEngine::setChannelGainLeft(qreal db)
{
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.channelGain[0] == value)
        return;
    m_eq.channelGain[0] = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setChannelGainRight(qreal db)
{
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.channelGain[1] == value)
        return;
    m_eq.channelGain[1] = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setReplayGainMode(int mode)
{
    const int value = qBound(0, mode, 2);
    if (m_eq.rgMode == value)
        return;
    m_eq.rgMode = value;
    publishParams(false, false, true, false);
}

void AudioEngine::setReplayGainPreampDb(qreal db)
{
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.rgPreampDb == value)
        return;
    m_eq.rgPreampDb = value;
    publishParams(false, false, true, false);
}

void AudioEngine::setReplayGainPreventClip(bool on)
{
    if (m_eq.rgPreventClip == on)
        return;
    m_eq.rgPreventClip = on;
    publishParams(false, false, true, false);
}

void AudioEngine::setLimiterEnabled(bool on)
{
    if (m_eq.limiter == on)
        return;
    m_eq.limiter = on;
    publishParams(false, true, false, true);
}

void AudioEngine::setLimiterThresholdDb(qreal db)
{
    const double value = qBound(-24.0, double(db), 0.0);
    if (m_eq.limiterThresholdDb == value)
        return;
    m_eq.limiterThresholdDb = value;
    publishParams(false, true, false, true);
}

bool AudioEngine::dspActive() const
{
    if (!dspEnabled())
        return false;
    if (m_eq.enabled) {
        for (int i = 0; i < AudioDsp::kBandCount; ++i)
            if (m_eq.gains[i] != 0.0)
                return true;
    }
    return !qFuzzyIsNull(m_eq.preampDb) || m_eq.rgMode > 0 || m_eq.limiter
           || !qFuzzyIsNull(m_eq.balance) || m_eq.mono
           || !qFuzzyCompare(m_eq.stereoWidth, 1.0) || m_eq.swapChannels
           || !qFuzzyIsNull(m_eq.channelGain[0]) || !qFuzzyIsNull(m_eq.channelGain[1]);
}

qreal AudioEngine::effectiveGainDb() const
{
    double headroom = 0.0;
    if (m_eq.autoHeadroom && m_eq.enabled) {
        double maxGain = 0.0;
        for (int i = 0; i < AudioDsp::kBandCount; ++i)
            maxGain = qMax(maxGain, m_eq.gains[i]);
        headroom = qMax(0.0, maxGain);
    }
    double rg = 0.0;
    if (m_eq.rgMode > 0) {
        rg = (m_eq.rgMode == 2 ? m_rgAlbumDb.load(std::memory_order_relaxed)
                               : m_rgTrackDb.load(std::memory_order_relaxed)) + m_eq.rgPreampDb;
        const double peak = m_rgPeak.load(std::memory_order_relaxed);
        if (m_eq.rgPreventClip && peak > 0.0)
            rg = qMin(rg, -20.0 * std::log10(peak));
    }
    return m_eq.preampDb + rg - headroom;
}

void AudioEngine::markParamsPending()
{
    QMutexLocker lock(&m_paramMutex);
    m_eqSnapshot = m_eq;
    m_paramsPending.store(true, std::memory_order_release);
}

void AudioEngine::publishParams(bool eqChangedFlag, bool dspChangedFlag, bool rgChangedFlag,
                                bool limiterChangedFlag)
{
    markParamsPending();
    if (eqChangedFlag)
        emit eqChanged();
    if (dspChangedFlag)
        emit dspChanged();
    if (rgChangedFlag)
        emit replayGainChanged();
    if (limiterChangedFlag)
        emit limiterChanged();
    scheduleSave();
}

void AudioEngine::setSpectrumSink(QObject *sink)
{

    std::shared_ptr<AudioSpectrumSinkHandle> handle;
    if (auto *source = dynamic_cast<AudioSpectrumSource *>(sink))
        handle = source->spectrumSinkHandle();
    else if (sink)
        qWarning() << "[audio] 频谱订阅者未实现 AudioSpectrumSource，已忽略:" << sink;
    publishSpectrumHandle(std::move(handle));
}

void AudioEngine::publishSpectrumHandle(std::shared_ptr<AudioSpectrumSinkHandle> handle)
{
    QMutexLocker lock(&m_spectrumMutex);
    m_spectrumHandle = std::move(handle);
}

std::shared_ptr<AudioSpectrumSinkHandle> AudioEngine::acquireSpectrumHandle()
{

    std::unique_lock<QMutex> lock(m_spectrumMutex, std::try_to_lock);
    if (!lock.owns_lock())
        return {};
    return m_spectrumHandle;
}

void AudioEngine::loadSettings()
{
    m_eq.enabled = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("eqEnabled"), false).toBool();
    const QJsonArray gains = QJsonDocument::fromJson(
                                 AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("eqGains")).toByteArray())
                                 .array();
    for (int i = 0; i < AudioDsp::kBandCount && i < gains.size(); ++i)
        m_eq.gains[i] = qBound(-24.0, gains.at(i).toDouble(), 24.0);
    m_eq.q = qBound(0.2, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("eqQ"), 1.41).toDouble(), 8.0);
    m_eq.preampDb = qBound(-24.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("preampDb"), 0.0).toDouble(), 24.0);
    m_eq.autoHeadroom = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("autoHeadroom"), true).toBool();
    m_eq.balance = qBound(-1.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("balance"), 0.0).toDouble(), 1.0);
    m_eq.stereoWidth = qBound(0.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("stereoWidth"), 1.0).toDouble(), 2.0);
    m_eq.mono = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("mono"), false).toBool();
    m_eq.swapChannels = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("swapChannels"), false).toBool();
    m_eq.channelGain[0] = qBound(-24.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("gainLeft"), 0.0).toDouble(), 24.0);
    m_eq.channelGain[1] = qBound(-24.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("gainRight"), 0.0).toDouble(), 24.0);
    m_eq.rgMode = qBound(0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("rgMode"), 0).toInt(), 2);
    m_eq.rgPreampDb = qBound(-24.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("rgPreamp"), 0.0).toDouble(), 24.0);
    m_eq.rgPreventClip = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("rgPreventClip"), true).toBool();
    m_eq.limiter = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("limiter"), false).toBool();
    m_eq.limiterThresholdDb = qBound(-24.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("limiterDb"), -0.5).toDouble(), 0.0);
    m_pitchSemitones = qBound(-12.0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("pitchSemitones"), 0.0).toDouble(), 12.0);
    m_pitchMilli.store(int(std::lround(std::pow(2.0, double(m_pitchSemitones) / 12.0) * 1000.0)),
                       std::memory_order_relaxed);
    m_eq.masterEnabled = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("dspEnabled"), true).toBool();
    m_requestedRate = qBound(0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("outputSampleRate"), 0).toInt(), 384000);
    m_periodFrames = normalizePeriodFrames(
        AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("nativePeriodFrames"), 0).toInt());

    m_deviceId = AppSettings::value(QStringLiteral("AudioOutput"), QStringLiteral("deviceId")).toString();
}

void AudioEngine::scheduleSave()
{
    if (m_saveTimer)
        m_saveTimer->start();
}

void AudioEngine::saveSettings()
{
    QJsonArray gains;
    for (int i = 0; i < AudioDsp::kBandCount; ++i)
        gains.append(m_eq.gains[i]);

    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("eqEnabled"), m_eq.enabled);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("eqGains"),
                          QJsonDocument(gains).toJson(QJsonDocument::Compact));
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("eqQ"), m_eq.q);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("preampDb"), m_eq.preampDb);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("autoHeadroom"), m_eq.autoHeadroom);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("balance"), m_eq.balance);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("stereoWidth"), m_eq.stereoWidth);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("mono"), m_eq.mono);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("swapChannels"), m_eq.swapChannels);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("gainLeft"), m_eq.channelGain[0]);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("gainRight"), m_eq.channelGain[1]);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("rgMode"), m_eq.rgMode);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("rgPreamp"), m_eq.rgPreampDb);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("rgPreventClip"), m_eq.rgPreventClip);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("limiter"), m_eq.limiter);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("limiterDb"), m_eq.limiterThresholdDb);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("dspEnabled"), dspEnabled());
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("outputSampleRate"), m_requestedRate);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("nativePeriodFrames"), m_periodFrames);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("pitchSemitones"), m_pitchSemitones);
    AppSettings::setValue(QStringLiteral("AudioOutput"), QStringLiteral("deviceId"), m_deviceId);

    AppSettings::sync();
}
