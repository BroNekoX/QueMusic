// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
#include "FfmpegDecoder.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QtGlobal>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libswresample/swresample.h>
}

namespace {

std::once_flag g_networkInit;
std::atomic<int> g_abortingDecoders{0};

void ffmpegLogCallback(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_ERROR)
        return;

    char line[512];
    int printPrefix = 1;
    av_log_format_line(avcl, level, fmt, vl, line, sizeof(line), &printPrefix);

    // 主动中断/停播/退出时，HTTP/M4A 读流被 interruptCallback 掐断后 FFmpeg mov 解封装器
    // 会打印 "stream 0, offset ...: partial file" 等伴随错误，属于预期行为，直接静音。
    if (g_abortingDecoders.load(std::memory_order_relaxed) > 0)
        return;

    const QString text = QString::fromUtf8(line).trimmed();
    if (!text.isEmpty())
        qWarning().noquote() << "[ffmpeg]" << text;
}

QString avErrorText(int err)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof(buf));
    return QString::fromLocal8Bit(buf);
}

QString dictValue(AVDictionary *dict, const char *key)
{
    const AVDictionaryEntry *e = av_dict_get(dict, key, nullptr, AV_DICT_IGNORE_SUFFIX);
    return e ? QString::fromUtf8(e->value).trimmed() : QString();
}

double dictNumber(AVDictionary *dict, const char *key)
{
    const QString text = dictValue(dict, key);
    if (text.isEmpty())
        return 0.0;
    bool ok = false;
    const double v = text.split(QLatin1Char(' ')).first().toDouble(&ok);
    return ok ? v : 0.0;
}

int layoutChannels(const AVChannelLayout &layout)
{
    return layout.nb_channels > 0 ? layout.nb_channels : 2;
}

} // namespace

// ---------------------------------------------------------------- 渐进式下载的自定义 IO
//
// .part 文件还在被下载线程追加时，FFmpeg 自带的 file 协议会把"当前文件尾"当成 EOF。
// 这里把文件包成自定义 AVIOContext：读到前沿就在回调里等数据，供数探针说"下完了"之后
// 读到文件尾才是真 EOF。上下文只被解码线程使用。

struct GrowingFile
{
    QFile file;
    std::function<bool()> feeding;        // true = 文件还会增长
    std::function<bool()> complete;       // feeding=false 时：true=下载完成，false=断供/失败
    std::function<void(bool)> onStall;    // 等数据状态翻转通知
    const std::atomic<bool> *abort = nullptr;
    bool stalled = false;
    // 非 0 时 AVSEEK_SIZE 答远端全量大小。只对 ftyp 容器（mov/mp4/m4a/分片 m4s）启用：
    // FFmpeg 拿这个值做 mov 头解析预算和 sidx 完备性判定，答前沿会把分片索引建一半，
    // 播到索引尽头就误报文件结束。其余格式必须保持前沿语义——mp3 打开时要读文件尾找
    // ID3v1，wav/无 Xing mp3 的时长缩放也依赖"FFmpeg 只见到前沿"的前提
    qint64 totalBytes = 0;
};

namespace {

constexpr int kAvioBufferSize = 64 * 1024;
constexpr int kStallSignalMs = 300;            // 等数据超过这个时长才上报"缓冲中"，抹掉正常的前沿抖动
constexpr int kStallHardTimeoutMs = 60000;     // 探针一直说"还在下载"却始终没有数据的兜底

void setStalled(GrowingFile *g, bool on)
{
    if (g->stalled == on)
        return;
    g->stalled = on;
    if (g->onStall)
        g->onStall(on);
}

int growingRead(void *opaque, uint8_t *buf, int size)
{
    auto *g = static_cast<GrowingFile *>(opaque);
    if (size <= 0)
        return 0;

    QElapsedTimer wait;
    for (;;) {
        const qint64 n = g->file.read(reinterpret_cast<char *>(buf), size);
        if (n > 0) {
            setStalled(g, false);
            return int(n);
        }
        if (n < 0)
            return AVERROR(EIO);

        // n == 0：到了当前文件尾
        if (!g->feeding || !g->feeding()) {
            // 只有下载完成才是真 EOF；失败 / 暂停 / 取消都必须报错，不能伪装成播完触发切歌
            if (g->complete && !g->complete()) {
                setStalled(g, false);
                return AVERROR(EIO);
            }
            // 供数刚结束的竞态保险：磁盘上还有没读完的数据就不是真 EOF，继续读
            if (g->file.size() > g->file.pos())
                continue;
            setStalled(g, false);
            return AVERROR_EOF;    // 下载已结束：真 EOF
        }
        if (g->abort && g->abort->load(std::memory_order_relaxed)) {
            setStalled(g, false);
            return AVERROR_EXIT;   // 切歌/设备重建：立即退出等待
        }
        if (!wait.isValid()) {
            wait.start();
        } else if (wait.elapsed() > kStallHardTimeoutMs) {
            setStalled(g, false);
            return AVERROR(ETIMEDOUT);
        }
        if (wait.elapsed() >= kStallSignalMs)
            setStalled(g, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

int64_t growingSeek(void *opaque, int64_t offset, int whence)
{
    auto *g = static_cast<GrowingFile *>(opaque);
    if (whence == AVSEEK_SIZE) {
        // 实证依据（FFmpeg mov.c）：头解析预算（mov_read_header 的 atom.size）与 sidx 的
        // 完备性判定（is_complete = sidx 覆盖长度 == avio_size）都拿这个值；答前沿会把分片索引
        // 冻结在起播时已下载的部分（B 站 .m4s 实测 20~28s 处 AVERROR_EOF 假播完）。只在 ftyp
        // 容器且总大小已知时启用；其余格式退回前沿，保持旧行为
        return g->totalBytes > 0 ? g->totalBytes : g->file.size();
    }

    qint64 target = 0;
    switch (whence & ~AVSEEK_FORCE) {
    case SEEK_SET:
        target = offset;
        break;
    case SEEK_CUR:
        target = g->file.pos() + offset;
        break;
    case SEEK_END:
        target = g->file.size() + offset;
        break;
    default:
        return AVERROR(EINVAL);
    }
    if (target < 0)
        return AVERROR(EINVAL);
    // 允许 seek 到尚未下载的位置：后续 read 会在前沿等数据
    return g->file.seek(target) ? target : AVERROR(EIO);
}

// ID3v2 标签占用的字节数（10 字节标签头 + 标签体 + 可选的 10 字节 footer）；
// 开头不是 ID3v2 返回 0
qint64 id3v2TagBytes(const uchar *head, int size)
{
    if (size < 10 || memcmp(head, "ID3", 3) != 0)
        return 0;
    // 长度是 syncsafe：每字节 7 位
    const int tagSize = ((head[6] & 0x7f) << 21) | ((head[7] & 0x7f) << 14) | ((head[8] & 0x7f) << 7)
                        | (head[9] & 0x7f);
    return 10 + tagSize + ((head[5] & 0x10) ? 10 : 0);
}

qint64 id3v2TagBytes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return 0;
    const QByteArray head = file.read(10);
    return id3v2TagBytes(reinterpret_cast<const uchar *>(head.constData()), int(head.size()));
}

// mp3 是否带帧计数头（Xing / Info / VBRI）。带的话时长写在头里、与文件大小无关；
// 不带的话 FFmpeg 只能按"已下载字节数 / 码率"估，截断文件的时长会偏小。
bool mp3HasFrameCountHeader(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return true;   // 读不了就当准确：宁可不缩放，也不能把对的时长放大

    // ID3v2 标签可能内嵌封面、远大于一个探测块：先按标签头里的长度跳到标签末尾，
    // 再读帧头区域（只读开头 64KB 的话，大标签会被误判成"读不到帧头"）
    const QByteArray tagHead = file.read(10);
    if (!file.seek(id3v2TagBytes(reinterpret_cast<const uchar *>(tagHead.constData()),
                                 int(tagHead.size())))) {
        return true;
    }
    const QByteArray head = file.read(64 * 1024);
    const auto *b = reinterpret_cast<const uchar *>(head.constData());
    int offset = 0;
    while (offset < head.size() && b[offset] == 0)
        ++offset;      // 跳过补零的填充
    if (offset + 40 > head.size())
        return true;
    const uchar h1 = b[offset + 1], h3 = b[offset + 3];
    const bool mpeg1 = ((h1 >> 3) & 3) == 3;
    const bool mono = ((h3 >> 6) & 3) == 3;
    const int sideInfo = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);
    return memcmp(b + offset + 4 + sideInfo, "Xing", 4) == 0
           || memcmp(b + offset + 4 + sideInfo, "Info", 4) == 0
           || memcmp(b + offset + 4 + 32, "VBRI", 4) == 0;
}

} // namespace

FfmpegDecoder::FfmpegDecoder() = default;

FfmpegDecoder::~FfmpegDecoder()
{
    close();
    clearAbort();
}

void FfmpegDecoder::abort()
{
    if (!m_abort.exchange(true, std::memory_order_relaxed))
        g_abortingDecoders.fetch_add(1, std::memory_order_relaxed);
}

void FfmpegDecoder::clearAbort()
{
    if (m_abort.exchange(false, std::memory_order_relaxed))
        g_abortingDecoders.fetch_sub(1, std::memory_order_relaxed);
}

int FfmpegDecoder::interruptCallback(void *opaque)
{
    auto *self = static_cast<FfmpegDecoder *>(opaque);
    return self->m_abort.load(std::memory_order_relaxed) ? 1 : 0;
}

bool FfmpegDecoder::open(const QString &pathOrUrl, QString *error, const QByteArray &httpHeaders)
{
    close();
    std::call_once(g_networkInit, [] {
        av_log_set_callback(&ffmpegLogCallback);
        avformat_network_init();
    });

    m_fmt = avformat_alloc_context();
    if (!m_fmt) {
        if (error) *error = QStringLiteral("无法分配格式上下文");
        return false;
    }
    m_fmt->interrupt_callback.callback = &FfmpegDecoder::interruptCallback;
    m_fmt->interrupt_callback.opaque = this;

    // 仍在增长的文件走自定义 IO（见 GrowingFile）；open 失败时 close() 会连带释放
    if (m_feedingProbe && !openGrowingFile(pathOrUrl, error)) {
        close();
        return false;
    }

    AVDictionary *opts = nullptr;
    // B 站 CDN 校验 Referer/UA，非浏览器 UA 会被拒
    const bool bili = pathOrUrl.contains(QLatin1String("bilivideo"), Qt::CaseInsensitive)
                      || pathOrUrl.contains(QLatin1String("bilibili"), Qt::CaseInsensitive);
    const bool qqMusic = pathOrUrl.contains(QLatin1String("qqmusic"), Qt::CaseInsensitive)
                         || pathOrUrl.contains(QLatin1String("tc.qq.com"), Qt::CaseInsensitive);
    if (bili) {
        av_dict_set(&opts, "user_agent",
                    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36",
                    0);
        av_dict_set(&opts, "referer", "https://www.bilibili.com", 0);
    } else if (qqMusic) {
        av_dict_set(&opts, "user_agent",
                    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36",
                    0);
        av_dict_set(&opts, "referer", "https://y.qq.com/", 0);
    } else {
        av_dict_set(&opts, "user_agent", "QueMusic", 0);
    }
    av_dict_set(&opts, "rw_timeout", "15000000", 0);
    av_dict_set(&opts, "timeout", "15000000", 0);
    av_dict_set(&opts, "reconnect", "1", 0);
    av_dict_set(&opts, "reconnect_streamed", "1", 0);
    av_dict_set(&opts, "reconnect_delay_max", "5", 0);
    // 远端鉴权等自定义头（WebDAV 用）
    if (!httpHeaders.isEmpty())
        av_dict_set(&opts, "headers", httpHeaders.constData(), 0);

    const QByteArray target = pathOrUrl.toUtf8();
    int ret = avformat_open_input(&m_fmt, target.constData(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        if (error) *error = avErrorText(ret);
        close();
        return false;
    }

    ret = avformat_find_stream_info(m_fmt, nullptr);
    if (ret < 0) {
        if (error) *error = avErrorText(ret);
        close();
        return false;
    }

    const AVCodec *decoder = nullptr;
    m_streamIndex = av_find_best_stream(m_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (m_streamIndex < 0 || !decoder) {
        if (error) *error = QStringLiteral("没有可解码的音频流");
        close();
        return false;
    }

    AVStream *stream = m_fmt->streams[m_streamIndex];
    m_codecCtx = avcodec_alloc_context3(decoder);
    if (!m_codecCtx) {
        if (error) *error = QStringLiteral("无法分配解码上下文");
        close();
        return false;
    }
    avcodec_parameters_to_context(m_codecCtx, stream->codecpar);
    m_codecCtx->pkt_timebase = stream->time_base;
    // 音频解码用不上帧级多线程：thread_count=0 会让 FFmpeg 按 CPU 核数创建线程上下文
    // 及其私有缓冲（本机 16 核即 16 份）。固定 1：48 kHz 立体声的解码开销远小于
    // 一个线程上下文的代价，而线程数与常驻缓冲会一直挂着。
    m_codecCtx->thread_count = 1;

    ret = avcodec_open2(m_codecCtx, decoder, nullptr);
    if (ret < 0) {
        if (error) *error = avErrorText(ret);
        close();
        return false;
    }

    m_pkt = av_packet_alloc();
    m_frame = av_frame_alloc();
    if (!m_pkt || !m_frame) {
        if (error) *error = QStringLiteral("无法分配解码帧");
        close();
        return false;
    }

    m_meta.sampleRate = m_codecCtx->sample_rate;
    m_meta.channels = layoutChannels(m_codecCtx->ch_layout);
    m_meta.codec = QString::fromLatin1(avcodec_get_name(m_codecCtx->codec_id));
    m_meta.bitRate = m_codecCtx->bit_rate > 0 ? int(m_codecCtx->bit_rate / 1000)
                                              : int(m_fmt->bit_rate / 1000);

    if (m_fmt->duration > 0)
        m_meta.durationMs = m_fmt->duration / (AV_TIME_BASE / 1000);
    else if (stream->duration > 0)
        m_meta.durationMs = qint64(stream->duration * av_q2d(stream->time_base) * 1000.0);

    calibrateDuration();

    AVDictionary *meta = stream->metadata;
    m_meta.tagTitle = dictValue(meta, "title");
    m_meta.artist = dictValue(meta, "artist");
    if (m_meta.artist.isEmpty())
        m_meta.artist = dictValue(meta, "album_artist");
    m_meta.album = dictValue(meta, "album");
    m_meta.date = dictValue(meta, "date");
    if (m_meta.tagTitle.isEmpty())
        m_meta.tagTitle = dictValue(m_fmt->metadata, "title");
    if (m_meta.album.isEmpty())
        m_meta.album = dictValue(m_fmt->metadata, "album");
    if (m_meta.date.isEmpty())
        m_meta.date = dictValue(m_fmt->metadata, "date");
    m_meta.title = m_meta.tagTitle.isEmpty() ? QFileInfo(pathOrUrl).completeBaseName()
                                             : m_meta.tagTitle;

    m_meta.rgTrackDb = dictNumber(meta, "REPLAYGAIN_TRACK_GAIN");
    m_meta.rgAlbumDb = dictNumber(meta, "REPLAYGAIN_ALBUM_GAIN");
    m_meta.rgTrackPeak = dictNumber(meta, "REPLAYGAIN_TRACK_PEAK");

    m_eof = false;
    m_naturalEnd = false;
    m_skipUntilMs = 0.0;
    m_stageFrames = m_stageOffset = 0;
    clearAbort();

    if (!buildResampler()) {
        if (error) *error = QStringLiteral("无法初始化重采样器");
        close();
        return false;
    }
    return true;
}

bool FfmpegDecoder::buildResampler()
{
    swr_free(&m_swr);

    AVChannelLayout inLayout;
    if (m_codecCtx->ch_layout.nb_channels > 0)
        av_channel_layout_copy(&inLayout, &m_codecCtx->ch_layout);
    else
        av_channel_layout_default(&inLayout, 2);

    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, m_outChannels);

    const int ret = swr_alloc_set_opts2(&m_swr, &outLayout, AV_SAMPLE_FMT_FLT, m_outRate,
                                        &inLayout, m_codecCtx->sample_fmt,
                                        m_codecCtx->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&inLayout);
    av_channel_layout_uninit(&outLayout);
    if (ret < 0 || !m_swr)
        return false;
    if (swr_init(m_swr) < 0) {
        swr_free(&m_swr);
        return false;
    }
    return true;
}

void FfmpegDecoder::setTargetFormat(int sampleRate, int channels)
{
    const int rate = qBound(8000, sampleRate, 384000);
    const int ch = qBound(1, channels, 2);
    if (rate == m_outRate && ch == m_outChannels)
        return;
    m_outRate = rate;
    m_outChannels = ch;
    if (m_codecCtx)
        buildResampler();
}

void FfmpegDecoder::setFeedingProbe(std::function<bool()> probe)
{
    m_feedingProbe = std::move(probe);
}

void FfmpegDecoder::setStallCallback(std::function<void(bool)> onStall)
{
    m_stallCallback = std::move(onStall);
}

void FfmpegDecoder::setFeedCompleteProbe(std::function<bool()> probe)
{
    m_feedCompleteProbe = std::move(probe);
}

bool FfmpegDecoder::openGrowingFile(const QString &path, QString *error)
{
    m_grow = std::make_unique<GrowingFile>();
    m_grow->file.setFileName(path);
    if (!m_grow->file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("无法打开缓存文件：%1").arg(m_grow->file.errorString());
        m_grow.reset();
        return false;
    }
    m_grow->feeding = m_feedingProbe;
    m_grow->complete = m_feedCompleteProbe;
    m_grow->onStall = m_stallCallback;
    m_grow->abort = &m_abort;
    // 只认 ftyp 容器（见 GrowingFile::totalBytes 注释）；开头不是 ftyp 一律保持前沿语义
    const QByteArray head = m_grow->file.read(12);
    const bool ftypContainer = head.size() >= 8 && head.mid(4, 4) == QByteArrayLiteral("ftyp");
    m_grow->totalBytes = ftypContainer ? m_expectedTotalBytes : 0;
    m_grow->file.seek(0);

    auto *buffer = static_cast<unsigned char *>(av_malloc(kAvioBufferSize));
    m_avio = avio_alloc_context(buffer, kAvioBufferSize, 0, m_grow.get(), &growingRead, nullptr,
                                &growingSeek);
    if (!m_avio) {
        av_free(buffer);
        m_grow.reset();
        if (error)
            *error = QStringLiteral("无法分配音频 IO 上下文");
        return false;
    }
    m_fmt->pb = m_avio;
    return true;
}

void FfmpegDecoder::closeGrowingFile()
{
    if (m_avio) {
        av_freep(&m_avio->buffer);   // avio_context_free 不负责调用方提供的缓冲区
        avio_context_free(&m_avio);
    }
    m_grow.reset();
}

// 仍在下载的文件只有一部分落盘，按文件大小估出来的时长会偏小。只有"时长本来就靠文件大小
// 估"的格式才按比例放大；时长写在文件头里的格式本就准确，放大反而出错。
void FfmpegDecoder::calibrateDuration()
{
    if (m_expectedDurationMs > 0) {
        m_meta.durationMs = m_expectedDurationMs;
        return;
    }
    if (!m_grow || m_expectedTotalBytes <= 0 || m_meta.durationMs <= 0)
        return;

    const bool wav = m_fmt->iformat && qstrncmp(m_fmt->iformat->name, "wav", 3) == 0;
    const bool rawMp3 = m_codecCtx->codec_id == AV_CODEC_ID_MP3
                        && !mp3HasFrameCountHeader(m_grow->file.fileName());
    if (!wav && !rawMp3)
        return;

    // "已下载字节数"必须取前沿（文件当前大小），不能问 avio_size：AVSEEK_SIZE 现在返回的是
    // 远端全量（见 growingSeek），拿它当已下字节会让时长缩放永远不触发
    const qint64 actualBytes = m_grow->file.size();
    // ID3 标签（常内嵌封面）不是音频：FFmpeg 的估时只按标签之后的字节算，折算比例也得把它排除，
    // 否则大标签会让时长被严重低估
    const qint64 tagBytes = rawMp3 ? id3v2TagBytes(m_grow->file.fileName()) : 0;
    if (actualBytes > tagBytes && m_expectedTotalBytes > actualBytes) {
        m_meta.durationMs = qRound(double(m_meta.durationMs)
                                   * double(m_expectedTotalBytes - tagBytes)
                                   / double(actualBytes - tagBytes));
    }
}

void FfmpegDecoder::setExpectedDurationMs(qint64 ms)
{
    m_expectedDurationMs = ms;
}

void FfmpegDecoder::setExpectedTotalBytes(qint64 bytes)
{
    m_expectedTotalBytes = bytes;
}

void FfmpegDecoder::close()
{
    if (m_swr)
        swr_free(&m_swr);
    if (m_frame)
        av_frame_free(&m_frame);
    if (m_pkt)
        av_packet_free(&m_pkt);
    if (m_codecCtx)
        avcodec_free_context(&m_codecCtx);
    if (m_fmt)
        avformat_close_input(&m_fmt);
    closeGrowingFile();   // 必须在 avformat_close_input 之后：它不负责释放自定义 IO
    m_streamIndex = -1;
    m_stage.clear();
    m_stageFrames = m_stageOffset = 0;
    m_meta = Meta();
    m_eof = false;
    m_naturalEnd = false;
    m_error = 0;
}

int FfmpegDecoder::convertFrame(const AVFrame *frame)
{
    if (!m_swr)
        return 0;

    const int capacity = swr_get_out_samples(m_swr, frame->nb_samples);
    if (capacity <= 0)
        return 0;

    const size_t need = size_t(capacity) * size_t(m_outChannels);
    if (m_stage.capacity() < need)
        m_stage.reserve(need);
    m_stage.resize(need);

    uint8_t *out = reinterpret_cast<uint8_t *>(m_stage.data());
    const int got = swr_convert(m_swr, &out, capacity,
                                const_cast<const uint8_t **>(frame->extended_data),
                                frame->nb_samples);
    if (got <= 0)
        return 0;

    m_stageFrames = got;
    m_stageOffset = 0;

    if (m_skipUntilMs > 0.0) {
        const double startMs = m_lastPtsMs;
        const double durMs = double(frame->nb_samples) * 1000.0 / qMax(1, m_codecCtx->sample_rate);
        if (startMs + durMs <= m_skipUntilMs) {
            m_stageFrames = m_stageOffset = 0;
            return 0;
        }
        if (startMs < m_skipUntilMs) {
            const double dropMs = m_skipUntilMs - startMs;
            m_stageOffset = qBound(0, int(dropMs * m_outRate / 1000.0), m_stageFrames);
        }
        m_skipUntilMs = 0.0;
    }

    return m_stageFrames - m_stageOffset;
}

int FfmpegDecoder::decodeNextFrame()
{
    for (;;) {
        const int ret = avcodec_receive_frame(m_codecCtx, m_frame);
        if (ret == 0) {
            const AVStream *stream = m_fmt->streams[m_streamIndex];
            const qint64 ts = (m_frame->best_effort_timestamp != AV_NOPTS_VALUE)
                                  ? m_frame->best_effort_timestamp
                                  : m_frame->pts;
            if (ts != AV_NOPTS_VALUE)
                m_lastPtsMs = double(ts) * av_q2d(stream->time_base) * 1000.0;
            const double durMs = double(m_frame->nb_samples) * 1000.0
                                 / qMax(1, m_codecCtx->sample_rate);
            const int produced = convertFrame(m_frame);
            m_lastPtsMs += durMs;
            av_frame_unref(m_frame);
            if (produced > 0)
                return produced;
            if (m_abort.load(std::memory_order_relaxed))
                return 0;
            continue;
        }
        if (ret == AVERROR(EAGAIN)) {
            if (m_eof)
                return 0;
            const int read = av_read_frame(m_fmt, m_pkt);
            if (read >= 0) {
                if (m_pkt->stream_index == m_streamIndex)
                    avcodec_send_packet(m_codecCtx, m_pkt);
                av_packet_unref(m_pkt);
                continue;
            }
            if (read == AVERROR_EOF)
                m_naturalEnd = true;
            else if (!m_abort.load(std::memory_order_relaxed))
                m_error = read;
            m_eof = true;
            avcodec_send_packet(m_codecCtx, nullptr);
            continue;
        }
        // 排空结束的 AVERROR_EOF 是自然播完信号，不算解码错误
        if (ret != AVERROR_EOF && !m_abort.load(std::memory_order_relaxed))
            m_error = ret;
        return 0;
    }
}

int FfmpegDecoder::readFrames(float *out, int frames)
{
    if (!m_codecCtx || !m_swr || frames <= 0)
        return 0;

    int produced = 0;
    while (produced < frames) {
        if (m_stageOffset >= m_stageFrames) {
            m_stageFrames = m_stageOffset = 0;
            if (m_abort.load(std::memory_order_relaxed))
                break;
            if (decodeNextFrame() == 0) {
                if (m_error != 0 && !m_abort.load(std::memory_order_relaxed))
                    return produced > 0 ? produced : -1;
                break;
            }
        }
        const int take = qMin(frames - produced, m_stageFrames - m_stageOffset);
        std::memcpy(out + size_t(produced) * m_outChannels,
                    m_stage.data() + size_t(m_stageOffset) * m_outChannels,
                    size_t(take) * m_outChannels * sizeof(float));
        m_stageOffset += take;
        produced += take;
    }
    return produced;
}

bool FfmpegDecoder::seekTo(qint64 ms)
{
    if (!m_fmt || !m_codecCtx || m_streamIndex < 0)
        return false;

    const qint64 target = qMax<qint64>(0, ms);
    if (avformat_seek_file(m_fmt, -1, INT64_MIN, target * 1000, INT64_MAX,
                           AVSEEK_FLAG_BACKWARD) < 0)
        return false;

    avcodec_flush_buffers(m_codecCtx);
    if (m_swr)
        swr_init(m_swr);
    if (m_pkt)
        av_packet_unref(m_pkt);
    m_stageFrames = m_stageOffset = 0;
    m_eof = false;
    m_naturalEnd = false;
    m_error = 0;
    m_skipUntilMs = double(target);
    m_lastPtsMs = double(target);
    return true;
}
