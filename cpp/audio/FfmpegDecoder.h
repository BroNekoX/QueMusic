// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// FFmpeg 解码器：解封装 + 解码 + 重采样，统一输出 float32 交错 PCM
#pragma once

#include <QByteArray>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

struct AVCodecContext;
struct AVFormatContext;
struct AVIOContext;
struct AVFrame;
struct GrowingFile;
struct AVPacket;
struct SwrContext;

class FfmpegDecoder
{
public:
    struct Meta
    {
        qint64 durationMs = 0;
        int sampleRate = 0;
        int channels = 0;
        int bitRate = 0;
        QString codec;
        QString title;      // 无标签时回退为文件名
        QString tagTitle;   // 仅标签值，可能为空
        QString artist;
        QString album;
        QString date;
        double rgTrackDb = 0.0;
        double rgAlbumDb = 0.0;
        double rgTrackPeak = 0.0;
    };

    FfmpegDecoder();
    ~FfmpegDecoder();

    FfmpegDecoder(const FfmpegDecoder &) = delete;
    FfmpegDecoder &operator=(const FfmpegDecoder &) = delete;

    // httpHeaders：额外请求头（每行 "Key: Value\r\n"，如远端鉴权用的 Authorization）
    bool open(const QString &pathOrUrl, QString *error, const QByteArray &httpHeaders = {});
    void close();
    bool isOpen() const { return m_fmt != nullptr; }

    const Meta &meta() const { return m_meta; }

    // 渐进式下载（仍在增长的 .part 文件）支持：以下由调用方在每次 open() 之前按需设置，close() 不清理。
    //
    // 供数探针：返回 true 表示文件还会继续增长。设置后 open() 走自定义 AVIO：读到当前文件尾时
    // 在 IO 回调里阻塞等数据，而不是把 EOF 报给 FFmpeg（解封装器一旦看到 EOF 会 flush 解析器、
    // 产出截断帧，上层还会把它误判成"播完"）。探针返回 false 后读到文件尾才是真 EOF。
    // 未设置时走 FFmpeg 自带的协议栈，行为与普通文件/网络源完全一致。
    void setFeedingProbe(std::function<bool()> probe);
    bool hasFeedingProbe() const { return static_cast<bool>(m_feedingProbe); }
    // 等数据超过阈值（约 300ms）时回调 true，数据恢复后回调 false（解码线程调用，仅在状态翻转时触发）
    void setStallCallback(std::function<void(bool)> onStall);
    // 供数结束后才可能自然 EOF：探针变 false 但 complete 探针也为 false 时按读流错误处理
    void setFeedCompleteProbe(std::function<bool()> probe);
    // 外部已知时长（毫秒）；>0 时 open() 后用其覆盖 meta.durationMs
    void setExpectedDurationMs(qint64 ms);
    // 外部已知文件总字节数。仅在"时长本来就是按文件大小估出来"的情况下按比例放大
    // meta.durationMs（无 Xing/VBRI 头的 mp3、wav）；时长写在文件头里的格式（带 Xing 的 mp3、
    // flac、mp4/m4a）本就准确，缩放反而会出错。
    void setExpectedTotalBytes(qint64 bytes);

    // 仅供解码线程调用
    void setTargetFormat(int sampleRate, int channels);
    int targetSampleRate() const { return m_outRate; }

    // 返回写入的帧数；0 = 需看 atEnd() 是否真播完；-1 = 出错
    int readFrames(float *out, int frames);
    bool seekTo(qint64 ms);
    bool atEnd() const
    {
        return m_eof && m_naturalEnd && m_error == 0
               && !m_abort.load(std::memory_order_relaxed);
    }

    void abort();
    void clearAbort();

private:
    static int interruptCallback(void *opaque);
    bool buildResampler();
    int convertFrame(const AVFrame *frame);
    int decodeNextFrame();
    bool openGrowingFile(const QString &path, QString *error);
    void closeGrowingFile();
    void calibrateDuration();

    AVFormatContext *m_fmt = nullptr;
    AVCodecContext *m_codecCtx = nullptr;
    SwrContext *m_swr = nullptr;
    AVPacket *m_pkt = nullptr;
    AVFrame *m_frame = nullptr;
    AVIOContext *m_avio = nullptr;                      // 自定义 IO（仅增长文件）；FFmpeg 不负责释放
    std::unique_ptr<GrowingFile> m_grow;                // 自定义 IO 的回调上下文

    int m_streamIndex = -1;
    int m_outRate = 48000;
    int m_outChannels = 2;

    std::vector<float> m_stage;
    int m_stageFrames = 0;
    int m_stageOffset = 0;

    double m_lastPtsMs = 0.0;
    double m_skipUntilMs = 0.0;
    bool m_eof = false;
    bool m_naturalEnd = false;   // 仅 av_read_frame 明确 AVERROR_EOF 时置真（abort 不算）
    int m_error = 0;   // 最近一次解码/读流错误码；readFrames() 用它区分自然 EOF 与中断
    std::atomic<bool> m_abort{false};
    Meta m_meta;

    std::function<bool()> m_feedingProbe;            // 供数探针：空 = 普通源
    std::function<bool()> m_feedCompleteProbe;       // 供数已完成（isFeeding 为 false 时判 EOF / 错误）
    std::function<void(bool)> m_stallCallback;      // 等数据状态翻转通知
    qint64 m_expectedDurationMs = 0;                // 外部已知时长（毫秒），>0 时 open() 覆盖 meta
    qint64 m_expectedTotalBytes = 0;                // 外部已知总字节数，按文件大小估时长的格式据此缩放
};
