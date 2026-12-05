// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 在线音乐磁盘缓存管理器（渐进式下载，边下边播）
#ifndef STREAMCACHEMANAGER_H
#define STREAMCACHEMANAGER_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QUrl>
#include <QVariantMap>

#include <atomic>

class QFile;
class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;

// 会话：一次 URL 的在线缓存获取过程。对象由 StreamCacheManager 持有，
// Playback 通过 obtain() 拿到、release() 归还。生命周期约定：
//   - 不要 delete 会话（父对象是 manager），release() 之后也不要再使用它；
//     失败的会话会从复用表移除（下次 obtain 重新探测），但对象仍存活，照常 release() 即可
//   - 同一 URL 的活跃会话会被复用（引用计数）；历史已发过的 ready()/completed()
//     会对新接入方按 queued 补发，不会错过
//   - failed() 只报告一次，不做网络层重试；Playback 侧收到后应回退直连 http
class StreamCacheManager;

class StreamCacheSession : public QObject
{
    Q_OBJECT
public:
    enum class Strategy {
        Direct,           // 完整缓存命中：localPath 即完整文件，可离线播
        Streamed,         // 边下边播：localPath 指向 .part，达到起播门控后 ready()
        WaitForComplete   // 尾-moov 的 MP4/M4A/MOV：下载并转正完成后才有 localPath / ready()
    };
    Q_ENUM(Strategy)

    // 探测完成前是乐观缺省（Streamed），以 strategyChanged / ready() 之后的取值为准
    Q_PROPERTY(Strategy strategy READ strategy NOTIFY strategyChanged FINAL)
    // Streamed 为 .part 路径（Windows 上转正被占用时完成后仍停留在此）；探测完成前与
    // WaitForComplete 转正前为空串
    Q_PROPERTY(QString localPath READ localPath NOTIFY localPathChanged FINAL)
    Q_PROPERTY(bool complete READ complete NOTIFY completeChanged FINAL)
    // .part 当前大小（Direct 为文件大小）
    Q_PROPERTY(qint64 downloadedBytes READ downloadedBytes NOTIFY progressed FINAL)
    // 探测解出的全量大小（Content-Range / Content-Length）；拿不到为 -1
    Q_PROPERTY(qint64 totalBytes READ totalBytes NOTIFY totalBytesChanged FINAL)
    // 下载未完成 = true（解码器供数探针用）；release 引用归零或失败后为 false
    Q_PROPERTY(bool feeding READ isFeeding NOTIFY progressed FINAL)

    Strategy strategy() const;
    QString localPath() const;
    bool complete() const;
    qint64 downloadedBytes() const;
    qint64 totalBytes() const;
    bool isFeeding() const;

signals:
    void ready();      // Streamed：已下载 ≥ 起播门控（512KB）或下载完成；Direct/WaitForComplete：文件就绪
    void progressed(); // downloadedBytes / feeding 变化（≥500ms 节流；状态切换时立即发）
    void completed();  // 下载完成（Direct 命中也会补发一次，保持「complete() ⇒ completed() 已发」）
    void failed(const QString &reason);

    // 属性通知
    void strategyChanged();
    void localPathChanged();
    void completeChanged();
    void totalBytesChanged();

private:
    friend class StreamCacheManager;
    enum class Phase { ProbeHead, ProbeTail, Fetch, Done };

    explicit StreamCacheSession(StreamCacheManager *manager, const QUrl &url,
                                const QString &key, const QString &partPath,
                                const QString &finalPath);

    // —— 仅 StreamCacheManager 调用 ——
    void start(const QVariantMap &headers);   // 缓存未命中：进入头块探测
    void resumeAfterPause();                  // release 归零后再 obtain：从当前阶段继续
    void handleReleased();                    // 引用归零：停网络（不删文件）、补转正

    void startProbeHead();
    void startProbeTail();
    void captureProbeMeta(QNetworkReply *reply);
    void completeProbeStage(bool hadError);
    void decideStrategyAndStartFetch();
    void startFetch();
    bool restartFetchFromScratch();
    bool validateFetchResponse(int status, const QByteArray &contentRange);
    void onProbeReadyRead();
    void onProbeFinished();
    void onFetchReadyRead();
    void onFetchFinished();
    void finishDownload();
    void failSession(const QString &reason);
    bool tryFinalize();
    void initDirect(qint64 fileSize);
    void closePartFile();
    void abortProbeQuietly();
    void abortFetchQuietly();
    void applyRequestHeaders(QNetworkRequest &request) const;
    void emitProgressedThrottled();

    bool networkActive() const { return m_probeReply != nullptr || m_fetchReply != nullptr; }

    StreamCacheManager *m_manager = nullptr;  // 持有者：生命周期严格长于会话
    QUrl m_url;
    QVariantMap m_headers;                    // WebDAV Authorization 等透传头
    QString m_key;                            // URL 的 sha1（复用表键）
    QString m_partPath;                       // <cacheDir>/<sha1>.part
    QString m_finalPath;                      // <cacheDir>/<sha1>.<ext>
    QString m_localPath;

    Strategy m_strategy = Strategy::Streamed; // 探测前的乐观缺省
    Phase m_phase = Phase::ProbeHead;
    qint64 m_totalBytes = -1;
    qint64 m_bytes = 0;
    qint64 m_resumeBase = 0;                  // 续传基线：本次请求 Range 的起点
    // complete/failed/stopped 会被解码线程经供数探针（isFeeding）跨线程读取，必须是原子量
    std::atomic<bool> m_complete{false};
    std::atomic<bool> m_failed{false};
    std::atomic<bool> m_stopped{false};       // 引用归零网络被掐：不再供数，obtain 复用时恢复
    bool m_readyEmitted = false;
    bool m_rangeOk = false;                   // 探测确认服务器支持 Range（206）
    bool m_finalized = false;                 // .part 已转正
    bool m_fetchValidated = false;            // 本次响应已校验（续传起点 / 200 全量）
    bool m_fetchRestarted = false;            // 续传响应异常时从头重下，只补试一次

    QNetworkReply *m_probeReply = nullptr;
    QNetworkReply *m_fetchReply = nullptr;
    QFile *m_partFile = nullptr;
    QByteArray m_probeBuf;                    // 探测响应体累积（超过 64KB 即掐断）
    QByteArray m_probeHead;                   // 头 64KB：ftyp / 顶层 box 顺序判定
    int m_probeStatus = 0;
    qint64 m_probeContentLength = -1;
    QByteArray m_probeContentRange;

    QElapsedTimer m_progressClock;            // progressed 节流（500ms）
    int m_refCount = 0;
};

// 在线音乐磁盘缓存管理器：完整命中播本地文件，未命中先做头/尾 64KB 探测选策略
// （非 ftyp 流式 / faststart MP4 流式 / 尾-moov 等完整），再由独立 fetcher 静默
// 后台下载。manager 与 session 均在调用方线程（daemon 主线程）使用，网络回调内
// 已做 sender()/成员比对防护（参考 DownloadManager 的做法）。
class StreamCacheManager : public QObject
{
    Q_OBJECT
public:
    explicit StreamCacheManager(QObject *parent = nullptr);

    // 变更缓存目录并重建；不做迁移（在途会话仍写各自创建时的目录）
    void setCacheDir(const QString &dir);
    // 缓存占用上限；obtain() 时超限触发 LRU（默认 1GB，≤0 视为不限制）
    void setLimitBytes(qint64 bytes);
    // 取（或复用）一个 URL 的缓存会话，引用计数 +1；url 为空 / 非 http(s) / 目录未设置时返回 nullptr。
    // 同 URL 活跃会话复用；失败会话不复用（再次 obtain 会重新探测）。
    StreamCacheSession *obtain(const QUrl &url, const QVariantMap &headers);
    // 归还引用；计数归零后停止网络（保留 .part 供续传），已完成的 .part 尝试转正。
    // 与 obtain() 严格配对，每个会话的引用只归零一次。
    void release(StreamCacheSession *s);
    // 缓存目录占用（目录扫描，不维护索引；脏读无妨）
    qint64 totalBytes() const;
    // 删除全部缓存文件；活跃会话涉及的文件跳过，延迟到其引用归零后删
    void clearCache();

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
    qint64 m_limitBytes = 1024LL * 1024 * 1024;      // 默认 1GB，与 WebDavCache 对齐
    QHash<QString, StreamCacheSession *> m_sessions; // key = URL 的 sha1
    QSet<QString> m_deferredDeletes;                 // clearCache 时被活跃会话占住、待其结束后删的路径
};

#endif // STREAMCACHEMANAGER_H
