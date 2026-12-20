// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors

#include "AudioEngine.h"

#include "AudioSpectrumSink.h"
#include "AppSettings.h"
#include "daemon/ProcessMode.h"
#include "proxy/AudioEngineRemote.h"

#include <QAudio>
#include <QAudioSink>
#include <QCborArray>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMediaDevices>
#include <QMetaObject>
#include <QIODevice>
#include <QStringList>
#include <QThread>
#include <QTimer>

#include <chrono>
#include <cstring>

#if defined(Q_OS_MACOS)
#  include "platform/mac/MacPlaybackActivity.h"
#endif

#ifdef Q_OS_WIN
#  include <windows.h>
#  include <avrt.h>

namespace {
// 解码线程略高于普通优先级
void markDecodeThread()
{
    static thread_local bool marked = false;
    if (marked)
        return;
    marked = true;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}

// 拉模式渲染线程走 MMCSS Audio 调度，系统忙时优先保证不断音
void markAudioThread()
{
    static thread_local bool marked = false;
    if (marked)
        return;
    marked = true;
    DWORD taskIndex = 0;
    if (HANDLE handle = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex)) {
        AvSetMmThreadPriority(handle, AVRT_PRIORITY_CRITICAL);
        return;
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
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
void markAudioThread() {}
} // namespace
#else
namespace {
void markDecodeThread() {}
void markAudioThread() {}
} // namespace
#endif

namespace {

constexpr int kRingSeconds = 2;
constexpr int kMaxChunkFrames = 4096;
constexpr int kMaxStretchInputFrames = 24576;
constexpr int kPollIntervalMs = 50;
constexpr qint64 kSeekThrottleMs = 90;

constexpr int kBufferMsMin = 10;
constexpr int kBufferMsMax = 100;
constexpr int kBufferMsDefault = 50;
constexpr int kMinBufferFrames = 1024;

constexpr int kClickGuardMs = 12;
constexpr int kResumeFadeMs = 180;
constexpr int kReconcileMs = 250;
constexpr int kReconcileLimitMs = 20000;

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

} // namespace

// 仅在 SingleProcess / Daemon 模式下堆分配：UiClient 进程零线程、零音频设备、零解码/DSP 开销
struct AudioEngine::LocalCore
{
    QVariantMap pendingHeaders;
    QUrl nextUrl;
    QVariantMap nextHeaders;
    std::atomic<bool> nextReady{false};
    std::atomic<bool> advanceToNextRequest{false};
    std::atomic<bool> autoSwitchPending{false};
    std::function<void()> advanceCallback;
    std::atomic<bool> advancePending{false};
    std::atomic<bool> wantPlay{false};
    // 切歌占位（beginLoading）：m_source 还是上一首的，play()/reconcile() 不得把它重开，
    // 直到下一次 setSource 解除
    std::atomic<bool> placeholder{false};
    bool ioStalled = false;            // 解码线程在读数据上等待（仅主线程读写）
    std::atomic<bool> sinkRunning{false};
    std::atomic<bool> sinkStarting{false};
    std::atomic<bool> hasSink{false};
    std::atomic<int> sinkOpSeq{0};
    std::atomic<int> setupSeq{0};
    std::atomic<int> sourceEpoch{0};

    QString activeDeviceId;
    QList<QAudioDevice> outputs;
    QMediaDevices devices;
    std::atomic<int> rateMilli{1000};
    std::atomic<int> pitchMilli{1000};
    qint64 lastEmittedPosition = -1;

    QThread outputThread;
    QObject *outputContext = nullptr;
    QAudioSink *sink = nullptr;
    EngineIoDevice *io = nullptr;
    QAudioFormat format;

    AudioRing rings[2];
    std::atomic<int> ringGen{0};
    std::atomic<double> ringBaseMs{0.0};
    int localGen = -1;
    double localMs = 0.0;

    std::vector<float> scratch;
    std::vector<float> stretchIn;
    PitchShifter stretch;

    AudioDsp dsp;
    AudioEngine::EqParams eqSnapshot;
    QMutex paramMutex;
    std::atomic<bool> paramsPending{false};
    std::atomic<bool> playingFlag{false};
    std::atomic<bool> sinkErrorFlag{false};
    std::atomic<double> volumeAtomic{1.0};
    std::atomic<int> fadeTargetMilli{1000};
    std::atomic<int> fadeFrames{0};
    std::atomic<int> fadeSeq{0};
    std::atomic<int> pendingFadeInFrames{0};
    int fadeLocalSeq = -1;
    int genFadeInFrames = 0;
    int genFrames = 0;

    FfmpegDecoder decoder;
    std::thread thread;
    std::atomic<bool> quit{false};
    std::atomic<bool> openRequest{false};
    std::atomic<unsigned> decodeWakeRevision{0};
    void wakeDecoder()
    {
        decodeWakeRevision.fetch_add(1, std::memory_order_release);
        decodeWakeRevision.notify_one();
    }

    void requestOpen()
    {
        openRequest.store(true, std::memory_order_release);
        wakeDecoder();
    }

    std::atomic<bool> opening{false};
    QUrl pendingUrl;
    int pendingEpoch = 0;
    QMutex pendingUrlMutex;
    // 渐进式下载提示：setStreamingHints 存入，setSource 在同锁段消费一次并清零
    qint64 pendingHintDurationMs = 0;
    qint64 pendingHintTotalBytes = 0;
    std::function<bool()> pendingHintProbe;
    std::function<bool()> pendingHintComplete;
    // setSource 消费出的、随 open 请求携带给解码线程的数据；open 失败重试复用，下次 setSource 覆盖
    qint64 openHintDurationMs = 0;
    qint64 openHintTotalBytes = 0;
    std::function<bool()> openHintProbe;
    std::function<bool()> openHintComplete;
    std::atomic<bool> decodeEof{false};
    std::atomic<bool> drained{false};
    std::atomic<qint64> seekRequest{-1};

    int openRetries = 0;
    int reconcileTicks = 0;
    std::atomic<qint64> pendingSeekMs{-1};
    std::atomic<qint64> lastSeekDoneMs{0};
    std::atomic<bool> decodeActive{false};

    std::atomic<bool> audioFrozen{false};
    std::atomic<bool> decodeParked{false};
    std::atomic<bool> decodeThreadRunning{false};

    QTimer *pollTimer = nullptr;
    QTimer *saveTimer = nullptr;
    QTimer *deviceTimer = nullptr;
    QTimer *reconcileTimer = nullptr;

    QMutex spectrumMutex;
    std::shared_ptr<AudioSpectrumSinkHandle> spectrumHandle;
    qint64 lastSinkErrorMs = 0;
};

class EngineIoDevice final : public QIODevice
{
public:
    explicit EngineIoDevice(AudioEngine *engine) : m_engine(engine) {}

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override { return 1 << 20; }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        return m_engine ? m_engine->render(data, maxlen) : 0;
    }
    qint64 writeData(const char *, qint64) override { return 0; }

private:
    AudioEngine *m_engine;
};

AudioEngine::AudioEngine(QObject *parent)
    : QObject(parent)
{
    if (isUiClient()) {
        m_remoteOutputFormatName = tr("无输出设备");
        m_remote = std::make_unique<AudioEngineRemote>(this);
        return;
    }

    m_local = std::make_unique<LocalCore>();
    // 渐进式下载追平前沿、等数据超过阈值时由解码线程通知：置缓冲中，数据恢复后清除。
    // 带 epoch：切歌后旧源迟到的"缓冲中"不得污染新源的状态
    m_local->decoder.setStallCallback([this](bool stalled) {
        postToSelf([this, stalled, epoch = m_local->sourceEpoch.load(std::memory_order_acquire)] {
            if (m_local && epoch == m_local->sourceEpoch.load(std::memory_order_acquire)) {
                m_local->ioStalled = stalled;
                updateBuffering();
            }
        });
    });
    for (auto &ring : m_local->rings)
        ring.configure(kRingSeconds * 48000, 2);
    m_local->scratch.resize(size_t(kMaxChunkFrames) * 2);
    m_local->stretchIn.resize(size_t(kMaxStretchInputFrames) * 2);
    m_local->stretch.prepare(2, 48000);
    m_local->dsp.prepare(48000.0);
    loadSettings();
    refreshDeviceList();
    if (!deviceExists(m_deviceId))
        m_deviceId.clear();
    markParamsPending();

    m_local->outputContext = new QObject;
    m_local->outputContext->moveToThread(&m_local->outputThread);
    m_local->outputThread.setObjectName(QStringLiteral("QueMusicAudioOutput"));
    m_local->outputThread.start();

    setupSink();
    startThread();

    m_local->saveTimer = new QTimer(this);
    m_local->saveTimer->setSingleShot(true);
    m_local->saveTimer->setInterval(400);
    connect(m_local->saveTimer, &QTimer::timeout, this, &AudioEngine::saveSettings);

    m_local->pollTimer = new QTimer(this);
    m_local->pollTimer->setInterval(kPollIntervalMs);
    connect(m_local->pollTimer, &QTimer::timeout, this, &AudioEngine::pollState);

    m_local->deviceTimer = new QTimer(this);
    m_local->deviceTimer->setSingleShot(true);
    m_local->deviceTimer->setInterval(kDeviceRefreshMs);
    connect(m_local->deviceTimer, &QTimer::timeout, this, &AudioEngine::refreshDevices);
    connect(&m_local->devices, &QMediaDevices::audioOutputsChanged,
            this, &AudioEngine::scheduleDeviceRefresh);

    m_local->reconcileTimer = new QTimer(this);
    m_local->reconcileTimer->setSingleShot(true);
    m_local->reconcileTimer->setInterval(kReconcileMs);
    connect(m_local->reconcileTimer, &QTimer::timeout, this, &AudioEngine::reconcile);
}

AudioEngine::~AudioEngine()
{
    if (!m_local) {
        m_remote.reset();
        return;
    }

    if (m_local->pollTimer)
        m_local->pollTimer->stop();
    if (m_local->deviceTimer)
        m_local->deviceTimer->stop();
    if (m_local->reconcileTimer)
        m_local->reconcileTimer->stop();
    if (m_local->saveTimer && m_local->saveTimer->isActive()) {
        m_local->saveTimer->stop();
        saveSettings();
        AppSettings::sync();
    }
    m_local->quit.store(true, std::memory_order_release);
    m_local->audioFrozen.store(false, std::memory_order_release);
    stopThread();
    teardownSinkSync();
    invokeOnOutputSync([this] {
        if (m_local->io) {
            m_local->io->close();
            delete m_local->io;
            m_local->io = nullptr;
        }
    });
#if defined(Q_OS_MACOS)
    MacPlaybackActivity::setActive(false);
#endif

    m_local->outputThread.quit();
    m_local->outputThread.wait();

    publishSpectrumHandle(nullptr);
    delete m_local->outputContext;
    m_local->outputContext = nullptr;
}

qint64 AudioEngine::position() const
{
    if (m_remote)
        return m_remote->position();
    return m_positionMs.load(std::memory_order_relaxed);
}

bool AudioEngine::seekPending() const
{
    if (m_remote)
        return false;
    return m_local && m_local->pendingSeekMs.load(std::memory_order_acquire) >= 0;
}

QAudioDevice AudioEngine::resolveDevice() const
{
    if (!m_local)
        return {};
    for (const QAudioDevice &device : m_local->outputs) {
        if (deviceIdOf(device) == m_deviceId)
            return device;
    }
    return m_local->devices.defaultAudioOutput();
}

bool AudioEngine::deviceExists(const QString &id) const
{
    if (!m_local || id.isEmpty())
        return false;
    for (const QAudioDevice &device : m_local->outputs) {
        if (deviceIdOf(device) == id)
            return true;
    }
    return false;
}

QString AudioEngine::targetDeviceId() const
{
    if (!m_local)
        return {};
    return deviceIdOf(resolveDevice());
}

bool AudioEngine::refreshDeviceList()
{
    if (!m_local)
        return false;
    m_local->outputs = QMediaDevices::audioOutputs();
    QStringList names;
    names.reserve(m_local->outputs.size());
    for (const QAudioDevice &device : m_local->outputs)
        names.append(device.description());
    if (names == m_deviceNames)
        return false;
    m_deviceNames = names;
    return true;
}

void AudioEngine::refreshDevices()
{
    if (!m_local)
        return;
    const bool listChanged = refreshDeviceList();
    if (listChanged)
        emit audioDevicesChanged();
    emit deviceIndexChanged();

    const QString target = targetDeviceId();
    if (!target.isEmpty() && target != m_local->activeDeviceId)
        reconfigureOutput();
}

void AudioEngine::scheduleDeviceRefresh()
{
    if (m_local && m_local->deviceTimer)
        m_local->deviceTimer->start();
}

int AudioEngine::decodeRateFor(int deviceRate) const
{
    if (!m_local)
        return deviceRate;
    if (m_pitchCompensation.load(std::memory_order_relaxed)
        || m_local->pitchMilli.load(std::memory_order_relaxed) != 1000)
        return deviceRate;
    const int rateMilli = qMax(250, m_local->rateMilli.load(std::memory_order_relaxed));
    return qBound(8000, int(qint64(deviceRate) * 1000 / rateMilli), 384000);
}

bool AudioEngine::setupSink()
{
    if (!m_local)
        return false;
    m_local->sinkOpSeq.fetch_add(1, std::memory_order_acq_rel);
    m_local->sinkStarting.store(false, std::memory_order_release);
    m_local->sinkRunning.store(false, std::memory_order_release);
    m_local->activeDeviceId.clear();
    const int setupSeq = m_local->setupSeq.fetch_add(1, std::memory_order_acq_rel) + 1;

    const QAudioDevice device = resolveDevice();
    if (device.isNull()) {
        m_local->hasSink.store(false, std::memory_order_release);
        postToOutput([this] {
            if (m_local->sink) {
                m_local->sink->stop();
                delete m_local->sink;
                m_local->sink = nullptr;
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
    m_local->hasSink.store(true, std::memory_order_release);

    // 先在 GUI 线程置冻结标志，确保随后 reconfigureOutput() 写入的 openRequest
    // 不会在输出线程重建环形缓冲前被解码线程抢先消费；等待停靠与重建全在输出线程异步完成。
    m_local->audioFrozen.store(true, std::memory_order_release);
    m_local->wakeDecoder();
    markParamsPending();

    const int bufferMs = qBound(kBufferMsMin, m_bufferMs, kBufferMsMax);
    postToOutput([this, device, format, rate, channels, bufferMs, setupSeq] {
        if (setupSeq != m_local->setupSeq.load(std::memory_order_acquire))
            return;
        if (m_local->sink) {
            m_local->sink->stop();
            delete m_local->sink;
            m_local->sink = nullptr;
        }

        bool parked = true;
        if (m_local->decodeThreadRunning.load(std::memory_order_acquire)) {
            for (int i = 0; i < 200
                            && !m_local->decodeParked.load(std::memory_order_acquire)
                            && !m_local->quit.load(std::memory_order_relaxed); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            parked = m_local->decodeParked.load(std::memory_order_acquire);
            if (!parked && !m_local->quit.load(std::memory_order_relaxed)) {
                // 常规等待取不到才打断：解码线程可能阻塞在 readFrames()/open() 里
                m_local->decoder.abort();
                for (int i = 0; i < 500
                                && !m_local->decodeParked.load(std::memory_order_acquire)
                                && !m_local->quit.load(std::memory_order_relaxed); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                parked = m_local->decodeParked.load(std::memory_order_acquire);
            }
        }
        if (!parked && !m_local->quit.load(std::memory_order_relaxed)) {
            // 解码线程未停下就不碰环形缓冲；保持冻结，交给 GUI 线程稍后重试。
            qWarning() << "[audio] 解码线程未停下，保持冻结并稍后重试";
            QMetaObject::invokeMethod(this, [this] {
                if (!m_local || m_local->quit.load(std::memory_order_relaxed)
                    || !m_local->audioFrozen.load(std::memory_order_acquire))
                    return;
                QTimer::singleShot(100, this, [this] {
                    if (m_local && m_local->audioFrozen.load(std::memory_order_acquire)
                        && !m_local->quit.load(std::memory_order_relaxed))
                        reconfigureOutput();
                });
            }, Qt::QueuedConnection);
            return;
        }
        m_local->decoder.clearAbort();
        m_local->decodeActive.store(false, std::memory_order_relaxed);

        m_local->format = format;
        m_local->dsp.prepare(double(rate));
        m_local->stretch.prepare(channels, rate);
        m_local->stretchIn.resize(size_t(kMaxStretchInputFrames) * size_t(qMax(1, channels)));
        m_local->scratch.resize(size_t(kMaxChunkFrames) * size_t(qMax(1, channels)));
        if (parked) {
            for (auto &ring : m_local->rings)
                ring.configure(kRingSeconds * rate, channels);
        } else {
            // 解码线程未确认停下：宁可不重建环形缓冲，也不能让写者读到正在换的缓冲
            qWarning() << "[audio] 解码线程未停下，跳过环形缓冲重建";
        }

        m_local->ringGen.store(0, std::memory_order_relaxed);
        m_local->ringBaseMs.store(0.0, std::memory_order_relaxed);
        m_local->decodeParked.store(false, std::memory_order_release);
        m_local->audioFrozen.store(false, std::memory_order_release);
        m_local->wakeDecoder();

        m_local->sink = new QAudioSink(device, m_local->format);
        // 应用侧输出缓冲（10~100ms）；过大会让位置/尾部提前，与真正出声错位。
        m_local->sink->setBufferSize(qMax<qsizetype>(
            m_local->format.bytesForDuration(bufferMs * 1000),
            m_local->format.bytesForFrames(kMinBufferFrames)));
        m_local->sink->setVolume(1.0);
        if (!m_local->io) {
            m_local->io = new EngineIoDevice(this);
            m_local->io->open(QIODevice::ReadOnly);
        }

        connect(m_local->sink, &QAudioSink::stateChanged, m_local->outputContext,
                [this, sink = m_local->sink](QAudio::State state) {
            if (sink != m_local->sink)
                return;
            if (state == QAudio::StoppedState && sink->error() != QAudio::NoError) {
                m_local->sinkRunning.store(false, std::memory_order_release);
                m_local->sinkErrorFlag.store(true, std::memory_order_relaxed);
            }
        });
    });

    m_local->activeDeviceId = deviceIdOf(device);
    emit outputFormatChanged();

    return true;
}

void AudioEngine::postToOutput(std::function<void()> fn)
{
    if (!m_local)
        return;
    if (!m_local->outputContext || !m_local->outputThread.isRunning()
        || QThread::currentThread() == &m_local->outputThread) {
        fn();
        return;
    }
    QMetaObject::invokeMethod(m_local->outputContext, std::move(fn), Qt::QueuedConnection);
}

void AudioEngine::invokeOnOutputSync(std::function<void()> fn)
{
    if (!m_local)
        return;
    if (!m_local->outputContext || !m_local->outputThread.isRunning()
        || QThread::currentThread() == &m_local->outputThread) {
        fn();
        return;
    }
    QMetaObject::invokeMethod(m_local->outputContext, std::move(fn), Qt::BlockingQueuedConnection);
}

void AudioEngine::teardownSinkSync()
{
    if (!m_local)
        return;
    m_local->sinkOpSeq.fetch_add(1, std::memory_order_acq_rel);
    m_local->sinkStarting.store(false, std::memory_order_release);
    m_local->sinkRunning.store(false, std::memory_order_release);
    m_local->hasSink.store(false, std::memory_order_release);
    invokeOnOutputSync([this] {
        if (m_local->sink) {
            m_local->sink->stop();
            delete m_local->sink;
            m_local->sink = nullptr;
        }
    });
}

void AudioEngine::startSink(bool flush)
{
    if (!m_local || !m_local->hasSink.load(std::memory_order_acquire))
        return;
    const int seq = m_local->sinkOpSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_local->sinkStarting.store(true, std::memory_order_release);
    postToOutput([this, flush, seq] {
        if (seq != m_local->sinkOpSeq.load(std::memory_order_acquire) || !m_local->sink) {
            if (seq == m_local->sinkOpSeq.load(std::memory_order_acquire))
                m_local->sinkStarting.store(false, std::memory_order_release);
            return;
        }
        if (!m_local->io) {
            m_local->sinkStarting.store(false, std::memory_order_release);
            return;
        }
        const QAudio::State state = m_local->sink->state();
        if (state == QAudio::StoppedState) {
            m_local->sink->start(m_local->io);
        } else if (flush) {
            m_local->sink->stop();
            m_local->sink->start(m_local->io);
        } else if (state == QAudio::SuspendedState) {
            m_local->sink->resume();
        }
        const QAudio::State now = m_local->sink->state();
        const bool running = (now == QAudio::ActiveState || now == QAudio::IdleState);
        if (seq == m_local->sinkOpSeq.load(std::memory_order_acquire)) {
            m_local->sinkRunning.store(running, std::memory_order_release);
            m_local->sinkStarting.store(false, std::memory_order_release);
        }
    });
}

void AudioEngine::stopSink()
{
    if (!m_local)
        return;
    const int seq = m_local->sinkOpSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_local->sinkStarting.store(false, std::memory_order_release);
    m_local->sinkRunning.store(false, std::memory_order_release);
    postToOutput([this, seq] {
        if (seq != m_local->sinkOpSeq.load(std::memory_order_acquire))
            return;
        if (m_local->sink && m_local->sink->state() != QAudio::StoppedState)
            m_local->sink->stop();
    });
}

QString AudioEngine::outputFormatName() const
{
    if (m_remote)
        return m_remoteOutputFormatName;
    if (!m_local || !m_local->hasSink.load(std::memory_order_acquire))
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
    if (!m_local)
        return;
    // 切歌占位中即使源没变也要重新走一遍：占位只能在这里解除，时长 / 元数据也要重新打开才回得来
    // （单曲循环重播已缓存的歌就是这种情况：路径相同，但上一轮占位已把加载态清空）
    if (m_source == url && m_mediaStatus != InvalidMedia && m_mediaStatus != NoMedia
        && !m_local->placeholder.load(std::memory_order_acquire)) {
        return;
    }
    clearNextSource();
    m_local->advanceToNextRequest.store(false, std::memory_order_release);
    m_local->autoSwitchPending.store(false, std::memory_order_release);
    m_local->wantPlay.store(false, std::memory_order_release);
    // 打断上一源的阻塞读：除了打开中的源，边下边播的源还可能卡在前沿等数据（供数探针为 true
    // 时最坏要等到 60s 兜底超时），不打断的话新源要等它退出等待才能开始打开
    if (m_local->opening.load(std::memory_order_acquire) || m_local->decoder.hasFeedingProbe())
        m_local->decoder.abort();
    m_local->openRetries = 0;
    m_local->reconcileTicks = 0;
    setLoaded(false);
    // 新源从干净的播放状态起步：占位解除，上一源残留的等数据状态不得带到新源上
    m_local->placeholder.store(false, std::memory_order_release);
    m_local->ioStalled = false;
    const int epoch = m_local->sourceEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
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
    m_local->lastEmittedPosition = -1;
    m_local->decodeEof.store(false, std::memory_order_relaxed);
    m_local->drained.store(false, std::memory_order_relaxed);
    m_local->seekRequest.store(-1, std::memory_order_relaxed);

    m_local->pendingSeekMs.store(0, std::memory_order_release);

    {
        QMutexLocker lock(&m_local->pendingUrlMutex);
        m_local->pendingUrl = url;
        m_local->pendingHeaders = m_sourceHeaders;
        m_local->pendingEpoch = epoch;
        // 消费一次性渐进下载提示，塞进随本次 open 请求携带的数据；
        // 未显式设置的下一源天然回到 0/0/空探针，行为与现状一致
        m_local->openHintDurationMs = m_local->pendingHintDurationMs;
        m_local->openHintTotalBytes = m_local->pendingHintTotalBytes;
        m_local->openHintProbe = std::move(m_local->pendingHintProbe);
        m_local->openHintComplete = std::move(m_local->pendingHintComplete);
        m_local->pendingHintDurationMs = 0;
        m_local->pendingHintTotalBytes = 0;
        m_local->pendingHintProbe = nullptr;
        m_local->pendingHintComplete = nullptr;
    }
    setMediaStatus(LoadingMedia);
    emit durationChanged();
    emit metaDataChanged();
    if (!m_local->pollTimer->isActive())
        m_local->pollTimer->start();
    m_local->requestOpen();
}

// 渐进式下载提示：存入 pendingHint*（pendingUrlMutex 保护），由下次 setSource 消费。
// UiClient 无本地解码管线，直接忽略。
void AudioEngine::setStreamingHints(qint64 expectedDurationMs, qint64 expectedTotalBytes,
                                    std::function<bool()> feedingProbe,
                                    std::function<bool()> completeProbe)
{
    if (!m_local)
        return;
    QMutexLocker lock(&m_local->pendingUrlMutex);
    m_local->pendingHintDurationMs = expectedDurationMs;
    m_local->pendingHintTotalBytes = expectedTotalBytes;
    m_local->pendingHintProbe = std::move(feedingProbe);
    m_local->pendingHintComplete = std::move(completeProbe);
}

void AudioEngine::playSource(const QUrl &url, const QVariantMap &headers, int fadeInMs)
{
    if (!m_local)
        return;
    setSourceHeaders(headers);
    // 占位中不走"同源只需从头播"的捷径：那条路不经过 setSource，占位解不开
    if (m_source == url && m_mediaStatus != InvalidMedia && m_mediaStatus != NoMedia
        && !m_local->placeholder.load(std::memory_order_acquire)) {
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
    if (!m_local || m_source.isEmpty())
        return;
    m_local->wantPlay.store(true, std::memory_order_release);
    if (m_local->placeholder.load(std::memory_order_acquire))
        return;   // 切歌占位中：源还是上一首的，不能把它重开；新源就绪后由 playSource 起播
    if (loaded()) {
        startPlayback(false);
        return;
    }
    if (!m_local->opening.load(std::memory_order_acquire)
        && !m_local->openRequest.load(std::memory_order_relaxed))
        ensureOpen();
    armReconcile();
}

void AudioEngine::startPlayback(bool flush)
{
    if (!m_local || m_source.isEmpty() || !loaded())
        return;
    if (m_mediaStatus == EndOfMedia) {
        setMediaStatus(LoadedMedia);
        requestSeek(0);
        m_local->decodeEof.store(false, std::memory_order_relaxed);
    }
    m_local->drained.store(false, std::memory_order_relaxed);
    if (m_playbackState != PlayingState
        && m_local->fadeTargetMilli.load(std::memory_order_relaxed) < 1000
        && m_local->pendingFadeInFrames.load(std::memory_order_relaxed) == 0)
        fadeInOnNextAudio(kResumeFadeMs);
    startSink(flush);
    setPlaybackState(PlayingState);
    m_local->openRetries = 0;
    m_local->reconcileTicks = 0;
    armReconcile();
}

void AudioEngine::beginLoading()
{
    if (!m_local)
        return;
    m_local->sourceEpoch.fetch_add(1, std::memory_order_acq_rel);
    if (m_local->opening.load(std::memory_order_acquire) || m_local->decoder.hasFeedingProbe())
        m_local->decoder.abort();
    m_local->decodeActive.store(false, std::memory_order_relaxed);
    m_local->seekRequest.store(-1, std::memory_order_relaxed);
    m_local->wantPlay.store(false, std::memory_order_release);
    m_local->placeholder.store(true, std::memory_order_release);
    setLoaded(false);
    m_local->openRetries = 0;
    m_local->reconcileTicks = 0;
    // 加载态的观感与直连路径（setSource）对齐：进度归零、时长未知。此时新歌的标题/封面已经
    // 切过去，进度条若还停在上一首的位置，看起来就像"切了歌但没反应"
    m_durationMs = 0;
    m_positionMs.store(0, std::memory_order_relaxed);
    m_local->lastEmittedPosition = -1;
    m_local->pendingSeekMs.store(0, std::memory_order_release);
    setMediaStatus(LoadingMedia);
    emit durationChanged();
    emit positionChanged();
}

void AudioEngine::ensureOpen()
{
    if (!m_local)
        return;
    {
        QMutexLocker lock(&m_local->pendingUrlMutex);
        m_local->pendingUrl = m_source;
        m_local->pendingHeaders = m_sourceHeaders;
        m_local->pendingEpoch = m_local->sourceEpoch.load(std::memory_order_acquire);
    }
    m_local->requestOpen();
}

void AudioEngine::armReconcile()
{
    if (m_local && m_local->reconcileTimer && !m_local->reconcileTimer->isActive())
        m_local->reconcileTimer->start();
}

void AudioEngine::reconcile()
{
    // 占位中没有可恢复的源：wantPlay 可能是用户在等待期间按下的，此时也不能去重开上一首
    if (!m_local || !m_local->wantPlay.load(std::memory_order_acquire)
        || m_local->placeholder.load(std::memory_order_acquire)) {
        return;
    }

    if (!loaded()) {
        m_local->reconcileTicks += kReconcileMs;
        if (m_local->reconcileTicks > kReconcileLimitMs) {
            m_local->wantPlay.store(false, std::memory_order_release);
            if (m_local->opening.load(std::memory_order_acquire))
                m_local->decoder.abort();
            emitError(2, tr("音频加载超时"));
            return;
        }
        if (!m_local->opening.load(std::memory_order_acquire)
            && !m_local->openRequest.load(std::memory_order_relaxed)
            && m_local->openRetries++ < 3)
            ensureOpen();
    } else {
        if (m_mediaStatus == EndOfMedia || m_mediaStatus == InvalidMedia)
            return;
        m_local->reconcileTicks = 0;
        const bool stalled = m_playbackState != PlayingState
                             || (!m_local->sinkRunning.load(std::memory_order_acquire)
                                 && !m_local->sinkStarting.load(std::memory_order_acquire));
        if (stalled && m_mediaStatus != EndOfMedia && m_mediaStatus != InvalidMedia)
            startPlayback(false);
    }
    armReconcile();
}

void AudioEngine::pause()
{
    if (!m_local)
        return;
    m_local->wantPlay.store(false, std::memory_order_release);
    if (m_playbackState != PlayingState)
        return;
    if (m_local->hasSink.load(std::memory_order_acquire)) {
        const int seq = m_local->sinkOpSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_local->sinkStarting.store(false, std::memory_order_release);
        m_local->sinkRunning.store(false, std::memory_order_release);
        postToOutput([this, seq] {
            if (seq != m_local->sinkOpSeq.load(std::memory_order_acquire))
                return;
            if (m_local->sink)
                m_local->sink->suspend();
            m_local->sinkRunning.store(false, std::memory_order_release);
        });
    }
    setPlaybackState(PausedState);
}

void AudioEngine::stop()
{
    if (!m_local)
        return;
    m_local->wantPlay.store(false, std::memory_order_release);
    clearNextSource();
    m_local->advanceToNextRequest.store(false, std::memory_order_release);
    m_local->autoSwitchPending.store(false, std::memory_order_release);
    stopSink();
    m_local->drained.store(false, std::memory_order_relaxed);
    m_positionMs.store(0, std::memory_order_relaxed);
    m_local->pendingSeekMs.store(0, std::memory_order_release);
    emit positionChanged();
    if (m_playbackState != StoppedState)
        setPlaybackState(StoppedState);
    if (!m_source.isEmpty() && m_mediaStatus != NoMedia)
        setMediaStatus(LoadedMedia);
    requestSeek(0);
}

void AudioEngine::prepareNextSource(const QUrl &url, const QVariantMap &headers)
{
    if (!m_local || url.isEmpty())
        return;
    {
        QMutexLocker lock(&m_local->pendingUrlMutex);
        m_local->nextUrl = url;
        m_local->nextHeaders = headers;
    }
    m_local->nextReady.store(true, std::memory_order_release);
}

void AudioEngine::clearNextSource()
{
    if (!m_local)
        return;
    // 已到 EOF 时让解码线程消费切歌请求。空的下一源会让它发出 EndOfMedia。
    QMutexLocker lock(&m_local->pendingUrlMutex);
    m_local->nextReady.store(false, std::memory_order_release);
    m_local->nextUrl.clear();
    m_local->nextHeaders.clear();
}

void AudioEngine::setTrackAdvancedCallback(std::function<void()> callback)
{
    if (!m_local)
        return;
    m_local->advanceCallback = std::move(callback);
}

void AudioEngine::adoptSource(const QUrl &url)
{
    if (!m_local)
        return;
    if (m_source == url)
        return;
    m_source = url;
    emit sourceChanged();
}

void AudioEngine::setPosition(qint64 ms)
{
    if (m_remote) {
        m_remote->setPosition(ms);
        return;
    }
    if (!m_local)
        return;
    if (m_local->placeholder.load(std::memory_order_acquire))
        return;   // 占位中源还是上一首的，seek 没有意义（新源总是从头播）

    const qint64 bound = m_durationMs > 0 ? qMin(ms, m_durationMs) : ms;
    const qint64 target = qMax<qint64>(0, bound);

    const bool canSeek = m_local->decodeActive.load(std::memory_order_relaxed)
                         || m_local->opening.load(std::memory_order_acquire)
                         || m_local->openRequest.load(std::memory_order_relaxed);
    m_local->pendingSeekMs.store(canSeek ? target : -1, std::memory_order_release);
    m_positionMs.store(target, std::memory_order_relaxed);
    emit positionChanged();
    if (m_mediaStatus == EndOfMedia)
        setMediaStatus(LoadedMedia);
    m_local->decodeEof.store(false, std::memory_order_relaxed);
    m_local->drained.store(false, std::memory_order_relaxed);
    requestSeek(target);
}

void AudioEngine::requestSeek(qint64 ms)
{
    if (!m_local)
        return;
    if (!m_local->decodeActive.load(std::memory_order_relaxed)
        && !m_local->opening.load(std::memory_order_acquire)
        && !m_local->openRequest.load(std::memory_order_relaxed)) {
        m_local->seekRequest.store(-1, std::memory_order_relaxed);
        return;
    }
    m_local->drained.store(false, std::memory_order_relaxed);
    m_local->seekRequest.store(ms, std::memory_order_relaxed);
}

void AudioEngine::setVolume(qreal v)
{
    const qreal clamped = qBound(0.0, v, 1.0);
    if (qFuzzyCompare(m_volume, clamped))
        return;
    m_volume = clamped;
    if (m_local)
        m_local->volumeAtomic.store(double(clamped), std::memory_order_relaxed);
    emit volumeChanged();
}

void AudioEngine::fadeTo(qreal target, int ms)
{
    if (!m_local)
        return;
    m_local->fadeTargetMilli.store(qBound(0, int(std::lround(double(target) * 1000.0)), 1000),
                                   std::memory_order_relaxed);
    m_local->fadeFrames.store(qBound(0, int(double(ms) * qMax(8000, m_outSampleRate.load()) / 1000.0),
                                     1 << 22), std::memory_order_relaxed);
    m_local->fadeSeq.fetch_add(1, std::memory_order_release);
}

void AudioEngine::fadeOut(int ms) { fadeTo(0.0, ms); }

void AudioEngine::fadeIn(int ms) { fadeTo(1.0, ms); }

void AudioEngine::setPitchSemitones(qreal semitones)
{
    if (m_remote) {
        m_remote->setPitchSemitones(semitones);
        return;
    }
    if (!m_local)
        return;
    const qreal clamped = qBound(-12.0, semitones, 12.0);
    if (qFuzzyCompare(m_pitchSemitones, clamped))
        return;
    m_pitchSemitones = clamped;
    const double ratio = std::pow(2.0, double(clamped) / 12.0);
    m_local->pitchMilli.store(int(std::lround(ratio * 1000.0)), std::memory_order_relaxed);
    emit pitchChanged();
    emit outputFormatChanged();
    scheduleSave();
    requestSeek(position());
}

void AudioEngine::fadeInOnNextAudio(int ms)
{
    if (!m_local)
        return;
    m_local->pendingFadeInFrames.store(qBound(0, int(double(ms) * qMax(8000, m_outSampleRate.load())
                                                     / 1000.0), 1 << 22),
                                       std::memory_order_relaxed);
    fadeIn(ms);
}

void AudioEngine::setPlaybackRate(qreal rate)
{
    if (m_remote) {
        m_remote->setPlaybackRate(rate);
        return;
    }
    if (!m_local)
        return;
    const qreal clamped = qBound(0.25, rate, 4.0);
    if (qFuzzyCompare(m_playbackRate, clamped))
        return;
    m_playbackRate = clamped;
    m_local->rateMilli.store(int(std::lround(clamped * 1000.0)), std::memory_order_relaxed);
    emit playbackRateChanged();
    emit outputFormatChanged();

    requestSeek(position());
}

void AudioEngine::setPitchCompensation(bool on)
{
    if (m_remote) {
        m_remote->setPitchCompensation(on);
        return;
    }
    if (!m_local)
        return;
    if (pitchCompensation() == on)
        return;
    m_pitchCompensation.store(on, std::memory_order_relaxed);
    emit pitchCompensationChanged();
    emit outputFormatChanged();
    requestSeek(position());
}

void AudioEngine::setOutputSampleRate(int rate)
{
    if (m_remote) {
        m_remote->setOutputSampleRate(rate);
        return;
    }
    if (!m_local)
        return;
    const int clamped = rate <= 0 ? 0 : qBound(8000, rate, 384000);
    if (m_requestedRate == clamped)
        return;
    m_requestedRate = clamped;
    scheduleSave();
    reconfigureOutput();
}

int AudioEngine::bufferMs() const { return m_bufferMs; }

void AudioEngine::setBufferMs(int ms)
{
    if (m_remote) {
        m_remote->setBufferMs(ms);
        return;
    }
    if (!m_local)
        return;
    const int clamped = ms <= 0 ? kBufferMsDefault : qBound(kBufferMsMin, ms, kBufferMsMax);
    if (m_bufferMs == clamped)
        return;
    m_bufferMs = clamped;
    scheduleSave();
    reconfigureOutput();
}

void AudioEngine::setDspEnabled(bool on)
{
    if (m_remote) {
        m_remote->setDspEnabled(on);
        return;
    }
    if (dspEnabled() == on)
        return;
    m_eq.masterEnabled = on;
    publishParams(false, true, false, false);
    scheduleSave();
}

void AudioEngine::setEqQ(qreal q)
{
    if (m_remote) {
        m_remote->setEqQ(q);
        return;
    }
    const double value = qBound(0.2, double(q), 8.0);
    if (qFuzzyCompare(m_eq.q, value))
        return;
    m_eq.q = value;
    publishParams(true, true, false, false);
}

void AudioEngine::reconfigureOutput()
{
    if (!m_local)
        return;
    const PlaybackState prev = m_playbackState;
    const qint64 pos = position();
    if (!setupSink()) {
        setPlaybackState(StoppedState);
        emit outputFormatChanged();
        return;
    }
    // 切歌占位中：m_source 还是上一首的，重开它会让加载态翻回"已加载"、旧歌的标签闪回界面。
    // 什么都不做，新源 setSource 时自然按重建后的输出格式打开
    if (m_source.isEmpty() || m_local->placeholder.load(std::memory_order_acquire)) {
        setPlaybackState(m_source.isEmpty() && prev == PlayingState ? StoppedState : prev);
        emit outputFormatChanged();
        return;
    }

    {
        QMutexLocker lock(&m_local->pendingUrlMutex);
        m_local->pendingUrl = m_source;
        m_local->pendingHeaders = m_sourceHeaders;
        m_local->pendingEpoch = m_local->sourceEpoch.load(std::memory_order_acquire);
    }
    m_positionMs.store(pos, std::memory_order_relaxed);
    m_local->pendingSeekMs.store(pos, std::memory_order_release);
    m_local->seekRequest.store(pos, std::memory_order_relaxed);
    m_local->decodeEof.store(false, std::memory_order_relaxed);
    m_local->drained.store(false, std::memory_order_relaxed);
    setLoaded(false);
    m_local->requestOpen();
    // 是否恢复播放以 wantPlay 为准，而不是播放态标志：切歌占位（beginLoading）期间状态标志仍是
    // 播放态，但此时重开的是"上一首"，按标志恢复会把已经切走的旧歌重新放出来
    const bool resume = prev == PlayingState && m_local->wantPlay.load(std::memory_order_acquire);
    if (resume)
        startSink();
    setPlaybackState(prev == PlayingState ? PlayingState
                    : prev == PausedState ? PausedState : StoppedState);
    emit outputFormatChanged();
}

void AudioEngine::setDeviceId(const QString &id)
{
    if (m_remote) {
        if (id.isEmpty())
            m_remote->setFollowSystemDevice(true);
        return;
    }
    if (!m_local)
        return;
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
    if (m_remote)
        return m_remoteDeviceIndex;
    if (!m_local)
        return -1;
    const QString target = targetDeviceId();
    for (int i = 0; i < m_local->outputs.size(); ++i) {
        if (deviceIdOf(m_local->outputs.at(i)) == target)
            return i;
    }
    return -1;
}

void AudioEngine::setDeviceIndex(int index)
{
    if (m_remote) {
        m_remote->setDeviceIndex(index);
        return;
    }
    if (!m_local)
        return;
    if (index < 0 || index >= m_local->outputs.size())
        return;
    setDeviceId(deviceIdOf(m_local->outputs.at(index)));
}

void AudioEngine::setFollowSystemDevice(bool on)
{
    if (m_remote) {
        m_remote->setFollowSystemDevice(on);
        return;
    }
    if (!m_local)
        return;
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
    if (!m_local)
        return;
    if (m_playbackState == state)
        return;
    const bool wasPlaying = (m_playbackState == PlayingState);
    m_playbackState = state;
    m_local->playingFlag.store(state == PlayingState, std::memory_order_relaxed);
#if defined(Q_OS_MACOS)
    // 播放期间向系统声明延迟敏感活动：窗口最小化 / 切走焦点时不被 App Nap 节流
    MacPlaybackActivity::setActive(state == PlayingState);
#endif
    traceAudio(QStringLiteral("state=%1 loaded=%2 sink=%3")
                   .arg(int(state)).arg(loaded()).arg(m_local->sinkRunning.load()));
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

// 缓冲中 = 解码线程在读数据上等待，或环被读空、正在重新蓄水。两者都意味着位置不再推进：
// 置 BufferingMedia，UI 据此停掉进度插值（否则进度会跑过头，再被下一次汇报拉回来）
void AudioEngine::updateBuffering()
{
    if (!m_local)
        return;
    const bool buffering = m_local->ioStalled;
    if (buffering) {
        if (m_mediaStatus == LoadedMedia)
            setMediaStatus(BufferingMedia);
    } else if (m_mediaStatus == BufferingMedia) {
        setMediaStatus(LoadedMedia);
    }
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
    if (!m_local)
        return;
    if (!m_local->sinkErrorFlag.exchange(false, std::memory_order_relaxed))
        return;
    if (!m_local->wantPlay.load(std::memory_order_acquire) && m_playbackState != PlayingState)
        return;
    const qint64 now = steadyMs();
    if (now - m_local->lastSinkErrorMs < 3000)
        return;
    m_local->lastSinkErrorMs = now;
    qWarning() << "AudioEngine: 音频输出设备异常，正在重建输出";
    reconfigureOutput();
}

void AudioEngine::applyMeta(const FfmpegDecoder::Meta &meta, int epoch)
{
    if (!m_local)
        return;
    if (epoch != m_local->sourceEpoch.load(std::memory_order_acquire))
        return;
    m_meta = meta;
    m_durationMs = meta.durationMs;
    m_rgTrackDb.store(meta.rgTrackDb, std::memory_order_relaxed);
    m_rgAlbumDb.store(meta.rgAlbumDb, std::memory_order_relaxed);
    m_rgPeak.store(meta.rgTrackPeak, std::memory_order_relaxed);
    {
        QMutexLocker lock(&m_local->paramMutex);
        m_local->paramsPending.store(true, std::memory_order_release);
    }
    emit durationChanged();
    emit metaDataChanged();
    // 打开期间等过数据的话，解码线程可能留下一个迟到的"缓冲中"；此刻读等待已经结束
    m_local->ioStalled = false;
    setMediaStatus(LoadedMedia);
    setLoaded(true);
    m_local->openRetries = 0;
    if (m_local->wantPlay.load(std::memory_order_acquire))
        startPlayback(true);
}

void AudioEngine::pollState()
{
    if (!m_local)
        return;
    reportSinkError();

    if (m_local->advancePending.exchange(false, std::memory_order_acq_rel)) {
        if (m_local->advanceCallback)
            m_local->advanceCallback();
    }

    if (m_local->drained.exchange(false, std::memory_order_relaxed)) {
        m_local->wantPlay.store(false, std::memory_order_release);
        setPlaybackState(StoppedState);
        if (m_durationMs > 0)
            m_positionMs.store(m_durationMs, std::memory_order_relaxed);
        emit positionChanged();
        setMediaStatus(EndOfMedia);
        return;
    }

    if (m_playbackState == StoppedState)
        return;
    // 解码线程的等数据标志转成 mediaStatus（跨线程不能直接发信号）
    updateBuffering();
    const qint64 pos = position();
    if (pos != m_local->lastEmittedPosition) {
        m_local->lastEmittedPosition = pos;
        emit positionChanged();
    }
}

void AudioEngine::applyPendingParams()
{
    if (!m_local || !m_local->paramsPending.load(std::memory_order_acquire))
        return;

    // 音频线程不阻塞：抢不到锁就沿用上一组参数
    if (!m_local->paramMutex.tryLock())
        return;
    m_local->paramsPending.store(false, std::memory_order_release);
    const EqParams p = m_local->eqSnapshot;
    m_local->paramMutex.unlock();

    const double threshold = qBound(-24.0, p.limiterThresholdDb, 0.0);
    m_local->dsp.setEqEnabled(p.enabled);
    m_local->dsp.setEqQ(p.q);
    m_local->dsp.setEqGains(p.gains, AudioDsp::kBandCount);
    m_local->dsp.setPreampDb(p.preampDb);
    m_local->dsp.setAutoHeadroom(p.autoHeadroom);
    m_local->dsp.setBalance(p.balance);
    m_local->dsp.setChannelGain(0, p.channelGain[0]);
    m_local->dsp.setChannelGain(1, p.channelGain[1]);
    m_local->dsp.setMono(p.mono);
    m_local->dsp.setStereoWidth(p.stereoWidth);
    m_local->dsp.setSwapChannels(p.swapChannels);
    m_local->dsp.setReplayGain(m_rgTrackDb.load(std::memory_order_relaxed),
                               m_rgAlbumDb.load(std::memory_order_relaxed),
                               p.rgMode, p.rgPreampDb, p.rgPreventClip,
                               m_rgPeak.load(std::memory_order_relaxed));
    m_local->dsp.setBypass(!p.masterEnabled);
    m_local->dsp.setLimiter(p.limiter, threshold);
}

qint64 AudioEngine::render(char *data, qint64 maxlen)
{
    if (!m_local)
        return 0;
    markAudioThread();
    const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
    const int rate = qMax(8000, m_outSampleRate.load(std::memory_order_relaxed));
    const QAudioFormat::SampleFormat sampleFormat = m_local->format.sampleFormat();
    const bool floatFormat = (sampleFormat == QAudioFormat::Float);

    const int bytesPerSample = int(qMax<qsizetype>(1, m_local->format.bytesPerSample()));
    const int frameBytes = channels * bytesPerSample;

    int frames = int(maxlen / frameBytes);
    if (frames <= 0)
        return 0;
    if (frames > kMaxChunkFrames)
        frames = kMaxChunkFrames;

    if (!m_loaded.load(std::memory_order_acquire)) {
        std::memset(data, 0, size_t(frames) * size_t(frameBytes));
        return qint64(frames) * frameBytes;
    }

    const int gen = m_local->ringGen.load(std::memory_order_acquire);
    const int guard = qMax(1, kClickGuardMs * qMax(8000, rate) / 1000);
    if (gen != m_local->localGen) {
        m_local->localGen = gen;
        m_local->localMs = m_local->ringBaseMs.load(std::memory_order_relaxed);
        m_local->stretch.reset();
        m_local->dsp.reset();
        const qint64 pending = m_local->pendingSeekMs.load(std::memory_order_acquire);
        if (pending >= 0 && qint64(m_local->localMs) == pending)
            m_local->pendingSeekMs.store(-1, std::memory_order_release);

        m_local->genFadeInFrames = qMax(m_local->pendingFadeInFrames.exchange(0, std::memory_order_acq_rel), guard);
        m_local->genFrames = 0;
    }

    applyPendingParams();

    m_local->dsp.setVolume(m_local->volumeAtomic.load(std::memory_order_relaxed));
    const int fadeSeq = m_local->fadeSeq.load(std::memory_order_acquire);
    if (fadeSeq != m_local->fadeLocalSeq) {
        m_local->fadeLocalSeq = fadeSeq;
        m_local->dsp.rampFade(m_local->fadeTargetMilli.load(std::memory_order_relaxed) / 1000.0,
                              m_local->fadeFrames.load(std::memory_order_relaxed));
    }

    const int speedMilli = m_local->rateMilli.load(std::memory_order_relaxed);
    const int pitchMilli = m_local->pitchMilli.load(std::memory_order_relaxed);
    const bool speedChanged = speedMilli != 1000;
    const bool pitchChanged = pitchMilli != 1000;

    const bool stretching = pitchChanged
                            || (m_pitchCompensation.load(std::memory_order_relaxed) && speedChanged);
    if (stretching) {
        const double speed = speedChanged ? speedMilli / 1000.0 : 1.0;
        const double pitch = pitchMilli / 1000.0;
        if (!qFuzzyCompare(m_local->stretch.speed(), speed) || !qFuzzyCompare(m_local->stretch.pitch(), pitch))
            m_local->stretch.setRatios(speed, pitch);
    }

    AudioRing &ring = m_local->rings[gen & 1];

    const bool direct = floatFormat && !stretching;
    int produced = 0;

    while (produced < frames) {
        const int want = qMin(frames - produced, kMaxChunkFrames);
        char *dst = data + size_t(produced) * frameBytes;
        float *buf = direct ? reinterpret_cast<float *>(dst) : m_local->scratch.data();
        int got = 0;

        if (stretching) {
            const int available = ring.available() / channels;
            const int needIn = int(want * m_local->stretch.speed()) + 1;
            const int give = qMin(available, qMin(kMaxStretchInputFrames, needIn + kMaxChunkFrames));
            if (give > 0) {
                const int read = ring.read(m_local->stretchIn.data(), give * channels) / channels;
                if (read > 0)
                    m_local->stretch.push(m_local->stretchIn.data(), read);
            }
            got = m_local->stretch.pull(buf, want);
        } else {
            got = ring.read(buf, want * channels) / channels;
        }

        if (got <= 0)
            break;

        if (m_local->genFrames == 0 && m_local->genFadeInFrames > 0) {
            m_local->dsp.jumpFade(0.0);
            m_local->dsp.rampFade(1.0, m_local->genFadeInFrames);
            m_local->genFadeInFrames = 0;
        }
        m_local->genFrames += got;

        m_local->dsp.process(buf, got, channels);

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
                    size_t(frames - produced) * size_t(frameBytes));
        if (produced == 0 && ring.available() == 0
            && m_local->decodeEof.load(std::memory_order_relaxed)
            && m_local->playingFlag.load(std::memory_order_relaxed)
            && !m_local->autoSwitchPending.load(std::memory_order_acquire)) {
            // 音频线程内只置原子标志，由解码线程取下一首 URL 并打开
            if (m_local->nextReady.load(std::memory_order_acquire)) {
                m_local->pendingSeekMs.store(0, std::memory_order_release);
                m_local->autoSwitchPending.store(true, std::memory_order_release);
                m_local->drained.store(false, std::memory_order_relaxed);
                m_local->decodeEof.store(false, std::memory_order_relaxed);
                m_local->advanceToNextRequest.store(true, std::memory_order_release);
            } else {
                m_local->drained.store(true, std::memory_order_relaxed);
            }
        }
    }

    if (produced > 0) {
        const double posHz = stretching ? double(rate) / m_local->stretch.speed()
                                        : double(m_decodeRate.load(std::memory_order_relaxed));
        if (posHz > 1.0)
            m_local->localMs += double(produced) * 1000.0 / posHz;
    }
    if (m_local->pendingSeekMs.load(std::memory_order_relaxed) < 0)
        m_positionMs.store(qint64(m_local->localMs), std::memory_order_relaxed);
    return qint64(frames) * frameBytes;
}

void AudioEngine::beginGeneration(qint64 baseMs)
{
    if (!m_local)
        return;
    const int next = m_local->ringGen.load(std::memory_order_relaxed) + 1;

    m_local->rings[next & 1].clear();
    m_local->ringBaseMs.store(double(baseMs), std::memory_order_relaxed);
    m_local->ringGen.store(next, std::memory_order_release);

    const qint64 pending = m_local->pendingSeekMs.load(std::memory_order_acquire);
    if (pending < 0 || pending == baseMs)
        m_positionMs.store(baseMs, std::memory_order_relaxed);
}

void AudioEngine::startThread()
{
    if (!m_local)
        return;
    m_local->quit.store(false);
    m_local->thread = std::thread([this] { decodeLoop(); });
}

void AudioEngine::stopThread()
{
    if (!m_local || !m_local->thread.joinable())
        return;
    m_local->quit.store(true);
    m_local->decoder.abort();
    m_local->wakeDecoder();
    m_local->thread.join();
}

void AudioEngine::decodeLoop()
{
    m_local->decodeThreadRunning.store(true, std::memory_order_release);
    markDecodeThread();
    std::vector<float> buffer(size_t(kMaxChunkFrames) * 2);
    bool hasHandledSource = false;

    for (;;) {
        // 先读版本，再检查状态，避免收到请求后仍睡在旧状态上。
        const unsigned wakeRevision = m_local->decodeWakeRevision.load(std::memory_order_acquire);
        if (m_local->quit.load(std::memory_order_acquire))
            break;

        if (m_local->audioFrozen.load(std::memory_order_acquire)) {
            m_local->decodeParked.store(true, std::memory_order_release);
            m_local->decodeWakeRevision.wait(wakeRevision, std::memory_order_acquire);
            continue;
        }
        m_local->decodeParked.store(false, std::memory_order_release);

        const bool openManual = m_local->openRequest.exchange(false, std::memory_order_acquire);
        const bool openNext = m_local->advanceToNextRequest.exchange(false, std::memory_order_acq_rel);
        if (openManual || openNext) {
            hasHandledSource = true;
            m_local->opening.store(true, std::memory_order_release);
            QUrl url;
            QVariantMap headers;
            int epoch = 0;
            if (openManual) {
                QMutexLocker lock(&m_local->pendingUrlMutex);
                url = m_local->pendingUrl;
                headers = m_local->pendingHeaders;
                epoch = m_local->pendingEpoch;
            } else {
                {
                    QMutexLocker lock(&m_local->pendingUrlMutex);
                    url = std::move(m_local->nextUrl);
                    headers = std::move(m_local->nextHeaders);
                    m_local->nextUrl.clear();
                    m_local->nextHeaders.clear();
                    m_local->pendingUrl = url;
                    m_local->pendingHeaders = headers;
                    // 自动切到预取的下一源（本期预取不含流缓存提示）：显式清零随路提示，
                    // 避免上一源的探针/时长提示泄漏到下一源
                    m_local->openHintDurationMs = 0;
                    m_local->openHintTotalBytes = 0;
                    m_local->openHintProbe = nullptr;
                    m_local->openHintComplete = nullptr;
                    m_local->nextReady.store(false, std::memory_order_release);
                    epoch = m_local->sourceEpoch.load(std::memory_order_acquire);
                    m_local->pendingEpoch = epoch;
                }
                if (url.isEmpty()) {
                    m_local->autoSwitchPending.store(false, std::memory_order_release);
                    m_local->drained.store(true, std::memory_order_relaxed);
                    m_local->opening.store(false, std::memory_order_release);
                    continue;
                }
                m_local->advancePending.store(true, std::memory_order_release);
            }
            QMetaObject::invokeMethod(this, [this] { setLoaded(false); }, Qt::QueuedConnection);
            const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
            const int rate = qMax(8000, m_outSampleRate.load(std::memory_order_relaxed));
            const int targetRate = decodeRateFor(rate);
            m_local->decoder.setTargetFormat(targetRate, channels);
            m_decodeRate.store(targetRate, std::memory_order_relaxed);

            QString error;
            QByteArray headerText;
            for (auto it = headers.cbegin(); it != headers.cend(); ++it)
                headerText += it.key().toUtf8() + ": " + it.value().toString().toUtf8() + "\r\n";
            m_local->decoder.clearAbort();
            // 渐进式下载提示随 open 请求携带：每次 open 前都显式应用（未设提示的源为 0/0/空探针，
            // 与现状一致）；open 被输出重建打断而重试时提示仍在（下次 setSource 才覆盖）
            {
                QMutexLocker lock(&m_local->pendingUrlMutex);
                m_local->decoder.setExpectedDurationMs(m_local->openHintDurationMs);
                m_local->decoder.setExpectedTotalBytes(m_local->openHintTotalBytes);
                m_local->decoder.setFeedingProbe(m_local->openHintProbe);
                m_local->decoder.setFeedCompleteProbe(m_local->openHintComplete);
            }
            const bool ok = !url.isEmpty()
                            && m_local->decoder.open(toSourceUrl(url), &error, headerText);
            const bool autoSwitch = m_local->autoSwitchPending.exchange(false, std::memory_order_acq_rel);
            if (!ok) {
                m_local->opening.store(false, std::memory_order_release);
                if (m_local->audioFrozen.load(std::memory_order_acquire)) {
                    // 这次失败是冻结/重建输出期间的打断造成的：解冻后用同一请求重试，
                    // 不要当成播放错误
                    m_local->openRequest.store(true, std::memory_order_relaxed);
                    continue;
                }
                m_local->decodeActive.store(false, std::memory_order_relaxed);
                if (autoSwitch)
                    m_local->drained.store(true, std::memory_order_relaxed);
                const QString message = error.isEmpty() ? tr("无法打开音频源") : error;
                QMetaObject::invokeMethod(this, [this, message, epoch] {
                    if (m_local && epoch == m_local->sourceEpoch.load(std::memory_order_acquire))
                        emitError(1, message);
                }, Qt::QueuedConnection);
                continue;
            }
            if (epoch != m_local->sourceEpoch.load(std::memory_order_acquire)) {
                m_local->opening.store(false, std::memory_order_release);
                m_local->decodeActive.store(false, std::memory_order_relaxed);
                continue;
            }

            const FfmpegDecoder::Meta meta = m_local->decoder.meta();
            const int producerChannels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
            if (int(buffer.size()) < kMaxChunkFrames * producerChannels)
                buffer.resize(size_t(kMaxChunkFrames) * size_t(producerChannels));
            beginGeneration(0);
            m_local->decodeEof.store(false, std::memory_order_relaxed);
            m_local->drained.store(false, std::memory_order_relaxed);
            m_local->decodeActive.store(true, std::memory_order_relaxed);
            m_local->opening.store(false, std::memory_order_release);
            QMetaObject::invokeMethod(this, [this, meta, epoch] { applyMeta(meta, epoch); },
                                      Qt::QueuedConnection);
            continue;
        }

        const qint64 seek = m_local->seekRequest.exchange(-1, std::memory_order_relaxed);
        if (seek >= 0 && m_local->decodeActive.load(std::memory_order_relaxed)) {

            const qint64 since = steadyMs() - m_local->lastSeekDoneMs.load(std::memory_order_relaxed);
            if (since < kSeekThrottleMs && since >= 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(kSeekThrottleMs - since));

            const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
            const int rate = qMax(8000, m_outSampleRate.load(std::memory_order_relaxed));
            const int targetRate = decodeRateFor(rate);
            if (m_local->decoder.targetSampleRate() != targetRate)
                m_local->decoder.setTargetFormat(targetRate, channels);
            m_decodeRate.store(targetRate, std::memory_order_relaxed);
            if (!m_local->decoder.seekTo(seek)) {
                qWarning() << "[audio] seek 失败，保持当前播放位置:" << seek;
                m_local->pendingSeekMs.store(-1, std::memory_order_release);
                continue;
            }
            beginGeneration(seek);
            m_local->lastSeekDoneMs.store(steadyMs(), std::memory_order_relaxed);
            m_local->decodeEof.store(false, std::memory_order_relaxed);
            continue;
        }

        if (!m_local->decodeActive.load(std::memory_order_relaxed)) {
            if (!hasHandledSource) {
                m_local->decodeWakeRevision.wait(wakeRevision, std::memory_order_acquire);
            } else {
                // 已经打开过媒体时，音频回调可以只置原子切歌标志，无需参与唤醒。
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            continue;
        }

        const int channels = qMax(1, m_outChannels.load(std::memory_order_relaxed));
        AudioRing &ring = m_local->rings[m_local->ringGen.load(std::memory_order_relaxed) & 1];
        if (ring.space() < kMaxChunkFrames * channels) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        const int read = m_local->decoder.readFrames(buffer.data(), kMaxChunkFrames);
        if (read > 0) {
            if (ring.write(buffer.data(), read * channels) > 0) {
                m_local->decodeEof.store(false, std::memory_order_relaxed);
                m_local->drained.store(false, std::memory_order_relaxed);
            }
        } else if (read < 0) {
            // 解码/读流错误（自然 EOF 不会返回负值）：停住本源解码，
            // epoch 校验防止切歌后的过期报错，交给 UI 决定自动跳过
            m_local->decodeActive.store(false, std::memory_order_relaxed);
            const int epoch = m_local->sourceEpoch.load(std::memory_order_acquire);
            postToSelf([this, epoch] {
                if (m_local && epoch == m_local->sourceEpoch.load(std::memory_order_acquire))
                    emitError(3, tr("音频解码中断"));
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } else if (m_local->decoder.atEnd()) {
            m_local->decodeEof.store(true, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } else if (m_local->decoder.isOpen()) {
            // 被 abort 的 read 不是 EOF：等 open/seek 分支接手，不能进入播完路径
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    m_local->decodeParked.store(false, std::memory_order_release);
    m_local->decodeThreadRunning.store(false, std::memory_order_release);
}

void AudioEngine::setEqEnabled(bool on)
{
    if (m_remote) {
        m_remote->setEqEnabled(on);
        return;
    }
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
    if (m_remote) {
        m_remote->setEqGains(gains);
        return;
    }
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
    if (m_remote) {
        m_remote->setEqBand(index, gainDb);
        return;
    }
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
    if (m_remote) {
        m_remote->applyEqPreset(name);
        return;
    }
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
    if (m_remote) {
        m_remote->setPreampDb(db);
        return;
    }
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.preampDb == value)
        return;
    m_eq.preampDb = value;
    publishParams(true, true, false, false);
}

void AudioEngine::setAutoHeadroom(bool on)
{
    if (m_remote) {
        m_remote->setAutoHeadroom(on);
        return;
    }
    if (m_eq.autoHeadroom == on)
        return;
    m_eq.autoHeadroom = on;
    publishParams(true, true, false, false);
}

void AudioEngine::setBalance(qreal v)
{
    if (m_remote) {
        m_remote->setBalance(v);
        return;
    }
    const double value = qBound(-1.0, double(v), 1.0);
    if (m_eq.balance == value)
        return;
    m_eq.balance = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setMono(bool on)
{
    if (m_remote) {
        m_remote->setMono(on);
        return;
    }
    if (m_eq.mono == on)
        return;
    m_eq.mono = on;
    publishParams(false, true, false, false);
}

void AudioEngine::setStereoWidth(qreal v)
{
    if (m_remote) {
        m_remote->setStereoWidth(v);
        return;
    }
    const double value = qBound(0.0, double(v), 2.0);
    if (m_eq.stereoWidth == value)
        return;
    m_eq.stereoWidth = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setSwapChannels(bool on)
{
    if (m_remote) {
        m_remote->setSwapChannels(on);
        return;
    }
    if (m_eq.swapChannels == on)
        return;
    m_eq.swapChannels = on;
    publishParams(false, true, false, false);
}

void AudioEngine::setChannelGainLeft(qreal db)
{
    if (m_remote) {
        m_remote->setChannelGainLeft(db);
        return;
    }
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.channelGain[0] == value)
        return;
    m_eq.channelGain[0] = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setChannelGainRight(qreal db)
{
    if (m_remote) {
        m_remote->setChannelGainRight(db);
        return;
    }
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.channelGain[1] == value)
        return;
    m_eq.channelGain[1] = value;
    publishParams(false, true, false, false);
}

void AudioEngine::setReplayGainMode(int mode)
{
    if (m_remote) {
        m_remote->setReplayGainMode(mode);
        return;
    }
    const int value = qBound(0, mode, 2);
    if (m_eq.rgMode == value)
        return;
    m_eq.rgMode = value;
    publishParams(false, false, true, false);
}

void AudioEngine::setReplayGainPreampDb(qreal db)
{
    if (m_remote) {
        m_remote->setReplayGainPreampDb(db);
        return;
    }
    const double value = qBound(-24.0, double(db), 24.0);
    if (m_eq.rgPreampDb == value)
        return;
    m_eq.rgPreampDb = value;
    publishParams(false, false, true, false);
}

void AudioEngine::setReplayGainPreventClip(bool on)
{
    if (m_remote) {
        m_remote->setReplayGainPreventClip(on);
        return;
    }
    if (m_eq.rgPreventClip == on)
        return;
    m_eq.rgPreventClip = on;
    publishParams(false, false, true, false);
}

void AudioEngine::setLimiterEnabled(bool on)
{
    if (m_remote) {
        m_remote->setLimiterEnabled(on);
        return;
    }
    if (m_eq.limiter == on)
        return;
    m_eq.limiter = on;
    publishParams(false, true, false, true);
}

void AudioEngine::setLimiterThresholdDb(qreal db)
{
    if (m_remote) {
        m_remote->setLimiterThresholdDb(db);
        return;
    }
    const double value = qBound(-24.0, double(db), 0.0);
    if (m_eq.limiterThresholdDb == value)
        return;
    m_eq.limiterThresholdDb = value;
    publishParams(false, true, false, true);
}

bool AudioEngine::computeDspActive() const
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

bool AudioEngine::dspActive() const
{
    if (m_remote)
        return m_remoteDspActive;
    return computeDspActive();
}

qreal AudioEngine::computeEffectiveGainDb() const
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

qreal AudioEngine::effectiveGainDb() const
{
    if (m_remote)
        return m_remoteEffectiveGainDb;
    return computeEffectiveGainDb();
}

QCborMap AudioEngine::buildStatePayload() const
{
    QCborMap m;
    m.insert(QStringLiteral("source"), m_source.toString());
    m.insert(QStringLiteral("playing"), playing());
    m.insert(QStringLiteral("playbackState"), int(m_playbackState));
    m.insert(QStringLiteral("mediaStatus"), int(m_mediaStatus));
    m.insert(QStringLiteral("onMedia"), onMedia());
    m.insert(QStringLiteral("loaded"), loaded());
    m.insert(QStringLiteral("duration"), m_durationMs);
    m.insert(QStringLiteral("position"), position());
    m.insert(QStringLiteral("volume"), double(m_volume));
    m.insert(QStringLiteral("playbackRate"), double(m_playbackRate));
    m.insert(QStringLiteral("pitchCompensation"), pitchCompensation());
    m.insert(QStringLiteral("pitchSemitones"), double(m_pitchSemitones));
    m.insert(QStringLiteral("decodeSampleRate"), decodeSampleRate());
    m.insert(QStringLiteral("outputFormatName"), outputFormatName());
    return m;
}

QCborMap AudioEngine::buildPositionTickPayload() const
{
    QCborMap m;
    m.insert(QStringLiteral("position"), position());
    return m;
}

QCborMap AudioEngine::buildMetadataPayload() const
{
    QCborMap m;
    m.insert(QStringLiteral("urlStr"), m_urlStr);
    m.insert(QStringLiteral("noTitle"), m_noTitle);
    m.insert(QStringLiteral("album"), m_album);
    m.insert(QStringLiteral("title"), m_meta.title);
    m.insert(QStringLiteral("tagTitle"), m_meta.tagTitle);
    m.insert(QStringLiteral("artist"), m_meta.artist);
    m.insert(QStringLiteral("albumTitle"), m_meta.album);
    m.insert(QStringLiteral("mediaType"), m_meta.codec);
    m.insert(QStringLiteral("mediaDate"), m_meta.date);
    m.insert(QStringLiteral("bitRate"), m_meta.bitRate);
    m.insert(QStringLiteral("sourceSampleRate"), m_meta.sampleRate);
    m.insert(QStringLiteral("sourceChannels"), m_meta.channels);
    m.insert(QStringLiteral("codecName"), m_meta.codec);
    m.insert(QStringLiteral("rgTrackDb"), m_rgTrackDb.load(std::memory_order_relaxed));
    m.insert(QStringLiteral("rgAlbumDb"), m_rgAlbumDb.load(std::memory_order_relaxed));
    m.insert(QStringLiteral("rgPeak"), m_rgPeak.load(std::memory_order_relaxed));
    return m;
}

QCborMap AudioEngine::buildDevicesPayload() const
{
    QCborMap m;
    m.insert(QStringLiteral("deviceId"), m_deviceId);
    QCborArray devs;
    for (const QString &name : m_deviceNames)
        devs.append(name);
    m.insert(QStringLiteral("audioDevices"), devs);
    m.insert(QStringLiteral("deviceIndex"), deviceIndex());
    m.insert(QStringLiteral("followSystemDevice"), followSystemDevice());
    m.insert(QStringLiteral("outputSampleRate"), outputSampleRate());
    m.insert(QStringLiteral("bufferMs"), bufferMs());
    m.insert(QStringLiteral("outputFormatName"), outputFormatName());
    return m;
}

QCborMap AudioEngine::buildDspPayload() const
{
    QCborMap m;
    m.insert(QStringLiteral("dspEnabled"), dspEnabled());
    m.insert(QStringLiteral("dspActive"), dspActive());
    m.insert(QStringLiteral("effectiveGainDb"), double(effectiveGainDb()));
    m.insert(QStringLiteral("eqQ"), double(eqQ()));
    m.insert(QStringLiteral("eqEnabled"), eqEnabled());
    QCborArray gains;
    for (int i = 0; i < AudioDsp::kBandCount; ++i)
        gains.append(m_eq.gains[i]);
    m.insert(QStringLiteral("eqGains"), gains);
    m.insert(QStringLiteral("preampDb"), double(preampDb()));
    m.insert(QStringLiteral("autoHeadroom"), autoHeadroom());
    m.insert(QStringLiteral("balance"), double(balance()));
    m.insert(QStringLiteral("mono"), mono());
    m.insert(QStringLiteral("stereoWidth"), double(stereoWidth()));
    m.insert(QStringLiteral("swapChannels"), swapChannels());
    m.insert(QStringLiteral("channelGainLeft"), double(channelGainLeft()));
    m.insert(QStringLiteral("channelGainRight"), double(channelGainRight()));
    m.insert(QStringLiteral("replayGainMode"), replayGainMode());
    m.insert(QStringLiteral("replayGainPreampDb"), double(replayGainPreampDb()));
    m.insert(QStringLiteral("replayGainPreventClip"), replayGainPreventClip());
    m.insert(QStringLiteral("limiterEnabled"), limiterEnabled());
    m.insert(QStringLiteral("limiterThresholdDb"), double(limiterThresholdDb()));
    return m;
}

QCborMap AudioEngine::buildSnapshot() const
{
    QCborMap snap = buildStatePayload();
    auto merge = [&snap](const QCborMap &part) {
        for (auto it = part.constBegin(); it != part.constEnd(); ++it)
            snap.insert(it.key(), it.value());
    };
    merge(buildMetadataPayload());
    merge(buildDevicesPayload());
    merge(buildDspPayload());
    return snap;
}

void AudioEngine::applyRemoteDspProperty(const QString &name, const QVariant &value)
{
    if (name == QLatin1StringView("dspEnabled"))
        setDspEnabled(value.toBool());
    else if (name == QLatin1StringView("eqQ"))
        setEqQ(value.toDouble());
    else if (name == QLatin1StringView("eqEnabled"))
        setEqEnabled(value.toBool());
    else if (name == QLatin1StringView("eqGains"))
        setEqGains(value.toList());
    else if (name == QLatin1StringView("preampDb"))
        setPreampDb(value.toDouble());
    else if (name == QLatin1StringView("autoHeadroom"))
        setAutoHeadroom(value.toBool());
    else if (name == QLatin1StringView("balance"))
        setBalance(value.toDouble());
    else if (name == QLatin1StringView("mono"))
        setMono(value.toBool());
    else if (name == QLatin1StringView("stereoWidth"))
        setStereoWidth(value.toDouble());
    else if (name == QLatin1StringView("swapChannels"))
        setSwapChannels(value.toBool());
    else if (name == QLatin1StringView("channelGainLeft"))
        setChannelGainLeft(value.toDouble());
    else if (name == QLatin1StringView("channelGainRight"))
        setChannelGainRight(value.toDouble());
    else if (name == QLatin1StringView("replayGainMode"))
        setReplayGainMode(value.toInt());
    else if (name == QLatin1StringView("replayGainPreampDb"))
        setReplayGainPreampDb(value.toDouble());
    else if (name == QLatin1StringView("replayGainPreventClip"))
        setReplayGainPreventClip(value.toBool());
    else if (name == QLatin1StringView("limiterEnabled"))
        setLimiterEnabled(value.toBool());
    else if (name == QLatin1StringView("limiterThresholdDb"))
        setLimiterThresholdDb(value.toDouble());
    else
        qWarning() << "[audio] Unknown remote DSP property:" << name;
}

void AudioEngine::markParamsPending()
{
    if (!m_local)
        return;
    QMutexLocker lock(&m_local->paramMutex);
    m_local->eqSnapshot = m_eq;
    m_local->paramsPending.store(true, std::memory_order_release);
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
    if (!m_local)
        return;
    std::shared_ptr<AudioSpectrumSinkHandle> handle;
    if (auto *source = dynamic_cast<AudioSpectrumSource *>(sink))
        handle = source->spectrumSinkHandle();
    else if (sink)
        qWarning() << "[audio] 频谱订阅者未实现 AudioSpectrumSource，已忽略:" << sink;
    publishSpectrumHandle(std::move(handle));
}

void AudioEngine::publishSpectrumHandle(std::shared_ptr<AudioSpectrumSinkHandle> handle)
{
    if (!m_local)
        return;
    QMutexLocker lock(&m_local->spectrumMutex);
    m_local->spectrumHandle = std::move(handle);
}

std::shared_ptr<AudioSpectrumSinkHandle> AudioEngine::acquireSpectrumHandle()
{
    if (!m_local)
        return {};
    std::unique_lock<QMutex> lock(m_local->spectrumMutex, std::try_to_lock);
    if (!lock.owns_lock())
        return {};
    return m_local->spectrumHandle;
}

void AudioEngine::loadSettings()
{
    if (!m_local)
        return;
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
    m_local->pitchMilli.store(int(std::lround(std::pow(2.0, double(m_pitchSemitones) / 12.0) * 1000.0)),
                              std::memory_order_relaxed);
    m_eq.masterEnabled = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("dspEnabled"), true).toBool();
    m_requestedRate = qBound(0, AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("outputSampleRate"), 0).toInt(), 384000);
    {
        const int saved = AppSettings::value(QStringLiteral("AudioDsp"), QStringLiteral("outputBufferMs"), 0).toInt();
        m_bufferMs = saved <= 0 ? kBufferMsDefault : qBound(kBufferMsMin, saved, kBufferMsMax);
    }

    m_deviceId = AppSettings::value(QStringLiteral("AudioOutput"), QStringLiteral("deviceId")).toString();
}

void AudioEngine::scheduleSave()
{
    if (m_local && m_local->saveTimer)
        m_local->saveTimer->start();
}

void AudioEngine::saveSettings()
{
    if (!m_local)
        return;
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
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("outputBufferMs"), m_bufferMs);
    AppSettings::setValue(QStringLiteral("AudioDsp"), QStringLiteral("pitchSemitones"), m_pitchSemitones);
    AppSettings::setValue(QStringLiteral("AudioOutput"), QStringLiteral("deviceId"), m_deviceId);

    AppSettings::sync();
}
