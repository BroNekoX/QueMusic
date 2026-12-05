// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
//
// FFmpeg 解码器：解封装 + 解码 + 重采样，统一输出 float32 交错 PCM
#pragma once

#include <QByteArray>
#include <QString>

#include <atomic>
#include <functional>
#include <vector>

struct AVCodecContext;
struct AVFormatContext;
struct AVFrame;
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

    // 渐进式下载（.part 文件）支持：以下三者由调用方在每次 open() 之前设置，跨 open 保留（close 不清理）
    // 数据供数探针：返回 true 表示文件仍会增长（下载未完成），EOF 应等待而非终止；未设置时行为与现状完全一致
    void setFeedingProbe(std::function<bool()> probe);
    // 外部已知时长（在线 API 提供，毫秒）；>0 时 open() 后用其覆盖 meta.durationMs
    void setExpectedDurationMs(qint64 ms);
    // 外部已知文件总字节数；>0 且 open 时实际文件更小、且编解码器为 mp3 时，
    // 按 (expectedTotalBytes / 实际文件大小) 比例放大 meta.durationMs（部分文件的 MP3 是按
    // 文件大小估时长的；flac 的时长在 STREAMINFO 头里本就准确，wav 头里也有真实大小，均不缩放）
    void setExpectedTotalBytes(qint64 bytes);

    // 仅供解码线程调用
    void setTargetFormat(int sampleRate, int channels);
    int targetSampleRate() const { return m_outRate; }

    // 返回写入的帧数；0 = EOF；-1 = 出错
    int readFrames(float *out, int frames);
    bool seekTo(qint64 ms);

    void abort();
    void clearAbort();

private:
    static int interruptCallback(void *opaque);
    bool buildResampler();
    int convertFrame(const AVFrame *frame);
    int decodeNextFrame();

    AVFormatContext *m_fmt = nullptr;
    AVCodecContext *m_codecCtx = nullptr;
    SwrContext *m_swr = nullptr;
    AVPacket *m_pkt = nullptr;
    AVFrame *m_frame = nullptr;

    int m_streamIndex = -1;
    int m_outRate = 48000;
    int m_outChannels = 2;

    std::vector<float> m_stage;
    int m_stageFrames = 0;
    int m_stageOffset = 0;

    double m_lastPtsMs = 0.0;
    double m_skipUntilMs = 0.0;
    bool m_eof = false;
    int m_error = 0;   // 最近一次解码/读流错误码；readFrames() 用它区分自然 EOF 与中断
    std::atomic<bool> m_abort{false};
    Meta m_meta;

    std::function<bool()> m_feedingProbe;  // 供数探针：空 = 未启用增长等待（行为与旧版一致）
    qint64 m_expectedDurationMs = 0;       // 外部已知时长（毫秒），>0 时 open() 覆盖 meta
    qint64 m_expectedTotalBytes = 0;       // 外部已知总字节数，mp3 部分文件据此缩放时长
};
