// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 在线音乐磁盘缓存管理器（渐进式下载，边下边播）
#ifndef STREAMCACHEMANAGER_H
#define STREAMCACHEMANAGER_H

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>

class QFile;
class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;

class StreamCacheManager;

// 会话：一个缓存键对应的一次获取过程。对象归 StreamCacheManager 所有（不要 delete），
// 调用方通过 obtain() 取得引用、release() 归还，严格配对。
//
//   ready()      恰好发一次，表示"现在可以起播"；对之后接入的引用方按 queued 补发，不会错过。
//                Streamed：已下载到起播门控；Direct / WaitForComplete：完整文件已就绪。
//   failed()     最多发一次。未起播的会话一失败即报；已起播的会话先做有限次断线续传，
//                重试耗尽才报。调用方收到后应 release() 并回退直连。
//   会话引用归零（release）时立即停止网络，.part 保留供下次续传；再次 obtain 同一键会接着下。
class StreamCacheSession : public QObject
{
    Q_OBJECT
public:
    enum class Strategy {
        Direct,           // 完整缓存命中：localPath 即完整文件，可离线播
        Streamed,         // 边下边播：localPath 指向 .part，下载期间可能追平前沿等数据
        WaitForComplete   // 尾 moov 的 MP4/M4A/MOV：下载并转正完成后才 ready
    };
    Q_ENUM(Strategy)

    Strategy strategy() const { return m_strategy; }
    // 可直接交给解码器的本地路径；未就绪（探测中 / WaitForComplete 未转正）为空串。
    // Streamed 下载完成、会话被归还后，会从 .part 切换为正式文件。
    QString localPath() const { return m_localPath; }
    bool complete() const { return m_state->load(std::memory_order_acquire) == State::Complete; }
    qint64 downloadedBytes() const { return m_bytes; }
    qint64 totalBytes() const { return m_totalBytes; }   // -1 = 未知
    // 解码线程经供数探针调用：true = 文件还会继续增长（下载中，含断线重试的间隔），
    // 读到文件尾应等待；false 后读到文件尾才是真 EOF。
    // 解码线程只持有独立的标记，不跨线程解引用已经归还的 QObject。
    bool isFeeding() const { return m_state->load(std::memory_order_acquire) == State::Feeding; }
    std::function<bool()> feedingProbe() const
    {
        return [state = m_state] { return state->load(std::memory_order_acquire) == State::Feeding; };
    }
    std::function<bool()> completeProbe() const
    {
        return [state = m_state] { return state->load(std::memory_order_acquire) == State::Complete; };
    }

signals:
    void ready();
    void progressed();   // downloadedBytes 变化（节流）或供数状态变化
    void completed();
    void failed(const QString &reason);

private:
    friend class StreamCacheManager;

    explicit StreamCacheSession(StreamCacheManager *manager, const QUrl &url, const QString &key,
                                const QString &partPath, const QString &finalPath);

    // —— 仅 StreamCacheManager 调用 ——
    void start(const QVariantMap &headers);   // 缓存未命中：开始探测
    void handleReleased();                    // 引用归零：停网络、补转正

    void startProbe();
    void onProbeReadyRead();
    void onProbeFinished();
    void finishProbe(bool networkError);
    void decideStrategyAndFetch();
    void startFetch();
    void onFetchRetry();
    bool validateFetchResponse(int status, const QByteArray &contentRange);
    void onFetchReadyRead();
    void onFetchFinished();
    void handleFetchFailure(int networkError, int httpStatus, const QString &reason);
    void finishDownload();
    void failSession(const QString &reason);
    bool tryFinalize();
    void initDirect(qint64 fileSize);
    void emitReady();
    void closePartFile();
    void abortProbe();
    void abortFetch();
    void applyRequestHeaders(QNetworkRequest &request) const;
    void emitProgressedThrottled();
    qint64 partSize() const;
    bool networkActive() const { return m_probeReply != nullptr || m_fetchReply != nullptr; }

    StreamCacheManager *m_manager = nullptr;  // 持有者：生命周期严格长于会话
    QUrl m_url;
    QVariantMap m_headers;                    // WebDAV Authorization 等透传头
    QString m_key;                            // 缓存键（歌曲身份或 URL 的 sha1）
    QString m_partPath;                       // <cacheDir>/<key>.part
    QString m_finalPath;                      // <cacheDir>/<key>.<ext>
    QString m_localPath;

    Strategy m_strategy = Strategy::Streamed; // 探测前的乐观缺省
    qint64 m_totalBytes = -1;
    qint64 m_bytes = 0;
    qint64 m_resumeBase = 0;                  // 续传基线：本次请求 Range 的起点
    int m_retryLeft = 3;

    // 归还后新会话从磁盘恢复，旧解码器的标记不再变回 true。
    enum class State { Feeding, Complete, Stopped };
    std::shared_ptr<std::atomic<State>> m_state = std::make_shared<std::atomic<State>>(State::Feeding);

    bool m_readyEmitted = false;
    bool m_partHandedOut = false;             // ready 时交出的是 .part 路径：改名须推迟到归还后
    bool m_rangeOk = false;                   // 探测确认服务器支持 Range（206）
    bool m_finalized = false;                 // .part 已转正
    bool m_fetchValidated = false;            // 本次响应已校验（续传起点 / 200 全量）
    bool m_fetchRestarted = false;            // 续传响应异常时从头重下，只补试一次
    int m_fetchStatus = 0;

    QNetworkReply *m_probeReply = nullptr;
    QNetworkReply *m_fetchReply = nullptr;
    QFile *m_partFile = nullptr;
    QByteArray m_probeBuf;                    // 探测响应体累积（超过 64KB 即掐断）
    QByteArray m_probeHead;                   // 头 64KB：ftyp / 顶层 box 顺序判定
    int m_probeStatus = 0;
    qint64 m_probeContentLength = -1;
    QByteArray m_probeContentRange;

    QElapsedTimer m_fetchClock;               // 起播门控的慢网兜底计时
    QElapsedTimer m_progressClock;            // progressed 节流
    QTimer m_retryTimer;
    int m_refCount = 0;
};

// 在线音乐磁盘缓存管理器。完整命中直接给本地文件；未命中先取文件头 64KB 探测
// （非 ftyp 容器 / faststart MP4 边下边播，尾 moov 的等下载完整），再由独立 fetcher 静默
// 后台下载。manager 与 session 都只在调用方线程（daemon 主线程）使用。
class StreamCacheManager : public QObject
{
    Q_OBJECT
public:
    explicit StreamCacheManager(QObject *parent = nullptr);

    // 变更缓存目录并重建；不做迁移（在途会话仍写各自创建时的目录）
    void setCacheDir(const QString &dir);
    // 缓存占用上限；obtain() 时超限触发 LRU。<= 0 表示不限制
    void setLimitBytes(qint64 bytes);

    // 取（或复用）一个缓存键的会话，引用计数 +1。
    //   cacheKey 非空时以它做键（歌曲身份，如 "online:<音源>:<hash>:<音质"）——在线音源的播放 URL
    //   带签名/时间戳，每次都不同，按 URL 做键永远命不中；为空时按 URL 本身做键（WebDAV 等稳定地址）。
    // url 为空 / 非 http(s) / 目录未设置时返回 nullptr。
    StreamCacheSession *obtain(const QUrl &url, const QVariantMap &headers = {},
                               const QString &cacheKey = QString());
    // 归还引用；计数归零后停止网络（保留 .part 供续传）。与 obtain() 严格配对。
    void release(StreamCacheSession *s);
    // 放弃一个会话的全部缓存：归还其全部引用、停止网络、删除 .part / 正式文件、移出复用表。
    // 用于缓存文件被证明不可用（损坏 / 解码失败）的场合
    void discard(StreamCacheSession *s);

    qint64 cacheUsageBytes() const;   // 缓存目录占用（目录扫描）
    bool clearCache();                // 活跃文件延迟删除，其余文件删除失败时返回 false

private:
    friend class StreamCacheSession;

    QNetworkAccessManager *nam() const { return m_nam; }
    void forgetSession(const StreamCacheSession *session);
    QSet<QString> protectedSessionPaths() const;
    void pruneLru(const QSet<QString> &extraProtected);
    void onSessionSettled();
    void ensureDir();

    QNetworkAccessManager *m_nam = nullptr;
    QString m_cacheDir;
    qint64 m_limitBytes = 1024LL * 1024 * 1024;
    QHash<QString, StreamCacheSession *> m_sessions; // 按 .part 绝对路径复用活跃会话
    QSet<QString> m_deferredDeletes;                 // clearCache 时被活跃会话占住、待其归还后删的路径
};

#endif // STREAMCACHEMANAGER_H
