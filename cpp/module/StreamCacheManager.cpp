// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "StreamCacheManager.h"

#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileInfoList>
#include <QMetaObject>
#include <QMultiMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QCryptographicHash>
#include <QtEndian>

#include <algorithm>
#include <utility>

namespace {

constexpr qint64 kProbeChunkBytes = 64 * 1024;   // 探测取文件头 64KB
constexpr qint64 kReadyGateBytes = 512 * 1024;   // Streamed 起播门控：已下载 >= 512KB
constexpr qint64 kReadyGateMinBytes = 128 * 1024; // 慢网兜底：等满 kReadyGateMaxWaitMs 后有这些就先起播
constexpr int kReadyGateMaxWaitMs = 2500;
constexpr int kFetchTimeoutMs = 15000;           // 传输超时（无数据交换才计时，长歌不受影响）
constexpr int kProbeTimeoutMs = 8000;            // 探测小请求快速失败，尽快回退乐观流式
constexpr int kProgressIntervalMs = 500;         // progressed 节流间隔
constexpr int kRetryDelaysMs[] = {1000, 2000, 4000};   // 已起播会话断线后的续传退避

// 与 MvProxy / DownloadManager 一致的浏览器 UA：不少音频 CDN 缺 UA 直接 403
const char kBrowserUa[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

// 缓存键：调用方给了歌曲身份就用身份（在线播放 URL 带签名/时间戳，每次都不同），否则用 URL
QString cacheKeyFor(const QUrl &url, const QString &identity)
{
    const QByteArray seed = identity.isEmpty()
                                ? "url:" + url.toString(QUrl::FullyEncoded).toUtf8()
                                : "id:" + identity.toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(seed, QCryptographicHash::Sha1).toHex());
}

// 扩展名取 URL 路径后缀；拿不到 / 非法 / 与 .part 命名冲突时用 "bin"
QString extensionFor(const QUrl &url)
{
    QString ext = QFileInfo(url.path()).suffix().toLower();
    if (ext.size() > 8)
        ext.truncate(8);
    for (const QChar c : ext) {
        if (c.unicode() > 127 || !c.isLetterOrNumber())
            return QStringLiteral("bin");
    }
    if (ext.isEmpty() || ext == QLatin1String("part"))
        return QStringLiteral("bin");
    return ext;
}

bool isManagedCacheName(const QString &name)
{
    if (name.size() < 43 || name.at(40) != QLatin1Char('.'))
        return false;
    for (int i = 0; i < 40; ++i) {
        const QChar c = name.at(i);
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9'))
              || (c >= QLatin1Char('a') && c <= QLatin1Char('f'))))
            return false;
    }
    const QString ext = name.mid(41);
    if (ext.isEmpty() || ext.size() > 8)
        return false;
    if (ext == QLatin1String("part"))
        return true;
    for (const QChar c : ext) {
        if (c.unicode() > 127 || !c.isLetterOrNumber())
            return false;
    }
    return true;
}

struct CachePaths {
    QString partPath;   // <cacheDir>/<key>.part（下载中）
    QString finalPath;  // <cacheDir>/<key>.<ext>（转正后）
};

CachePaths pathsFor(const QString &cacheDir, const QUrl &url, const QString &key)
{
    return { cacheDir + QLatin1Char('/') + key + QStringLiteral(".part"),
             cacheDir + QLatin1Char('/') + key + QLatin1Char('.') + extensionFor(url) };
}

// "bytes 0-65535/123456" → 123456（缺失 / "*" → -1）
qint64 totalFromContentRange(const QByteArray &value)
{
    const int slash = value.lastIndexOf('/');
    if (slash < 0)
        return -1;
    const QByteArray total = value.mid(slash + 1).trimmed();
    if (total == '*' || total.isEmpty())
        return -1;
    return total.toLongLong();
}

// "bytes 123456-999999/..." → 123456
qint64 startFromContentRange(const QByteArray &value)
{
    const int space = value.indexOf(' ');
    const int dash = value.indexOf('-', space + 1);
    if (space < 0 || dash < 0)
        return -1;
    return value.mid(space + 1, dash - space - 1).trimmed().toLongLong();
}

int httpStatusOf(const QNetworkReply *reply)
{
    return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
}

// MP4/M4A/MOV（ftyp 容器）顶层 box 顺序：moov 出现在 mdat 之前才算 faststart 可流式。
// size==1 的 64bit largesize、结构异常（size<8 / size==0）、走出 64KB 头块都按
// 「不确定」处理 → 返回 false，让调用方保守地等完整下载。
bool headHasMoovBeforeMdat(const QByteArray &head)
{
    qint64 offset = 0;
    while (offset + 8 <= head.size()) {
        const uchar *box = reinterpret_cast<const uchar *>(head.constData()) + offset;
        const quint32 boxSize = qFromBigEndian<quint32>(box);
        const QByteArray type = head.mid(offset + 4, 4);
        if (boxSize == 1)
            return false;   // largesize：不确定
        if (type == "moov")
            return true;    // moov 在 mdat 之前：faststart
        if (type == "mdat")
            return false;   // mdat 在前：moov 在文件尾
        if (boxSize < 8)
            return false;   // 结构异常：不确定
        offset += boxSize;
    }
    return false;           // 头块内没走完顶层 box：不确定
}

} // namespace

// ---------------------------------------------------------------- session

StreamCacheSession::StreamCacheSession(StreamCacheManager *manager, const QUrl &url,
                                       const QString &key, const QString &partPath,
                                       const QString &finalPath)
    : QObject(manager)
    , m_manager(manager)
    , m_url(url)
    , m_key(key)
    , m_partPath(partPath)
    , m_finalPath(finalPath)
{
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, &StreamCacheSession::onFetchRetry);
}

void StreamCacheSession::start(const QVariantMap &headers)
{
    m_headers = headers;
    startProbe();
}

void StreamCacheSession::resumeAfterRelease()
{
    if (m_complete || m_failed || !m_stopped)
        return;
    m_stopped.store(false, std::memory_order_release);
    switch (m_phase) {
    case Phase::Probe:
        startProbe();
        break;
    case Phase::Download:
        // 以磁盘上 .part 的现状为续传基线（暂停期间可能被 clearCache 删掉）
        m_resumeBase = m_rangeOk ? partSize() : 0;
        m_bytes = m_resumeBase;
        m_fetchValidated = false;
        startFetch();
        break;
    case Phase::Done:
        break;
    }
    emit progressed();   // feeding 恢复 true
}

void StreamCacheSession::handleReleased()
{
    m_retryTimer.stop();
    abortProbe();
    abortFetch();
    closePartFile();
    if (m_complete.load() && !m_finalized)
        tryFinalize();   // 边下边播期间 .part 交给了解码器，改名推迟到此刻
    if (!m_complete.load() && !m_failed.load()) {
        m_stopped.store(true, std::memory_order_release);
        emit progressed();   // feeding → false
    }
    m_manager->onSessionSettled();   // clearCache 可能欠着这个会话的文件
}

qint64 StreamCacheSession::partSize() const
{
    const QFileInfo info(m_partPath);
    return info.exists() ? qMax<qint64>(0, info.size()) : 0;
}

// ---------------------------------------------------------------- 探测

void StreamCacheSession::startProbe()
{
    m_phase = Phase::Probe;
    m_probeBuf.clear();
    m_probeHead.clear();
    m_probeStatus = 0;
    m_probeContentLength = -1;
    m_probeContentRange.clear();
    m_rangeOk = false;

    QNetworkRequest request(m_url);
    applyRequestHeaders(request);
    // 头 64KB：判 ftyp 容器与顶层 box 顺序，顺带确认 Range 支持和全量大小
    request.setRawHeader("Range", "bytes=0-" + QByteArray::number(kProbeChunkBytes - 1));
    request.setTransferTimeout(kProbeTimeoutMs);
    m_probeReply = m_manager->nam()->get(request);
    connect(m_probeReply, &QNetworkReply::readyRead, this, &StreamCacheSession::onProbeReadyRead);
    connect(m_probeReply, &QNetworkReply::finished, this, &StreamCacheSession::onProbeFinished);
}

void StreamCacheSession::onProbeReadyRead()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_probeReply)
        return;
    m_probeBuf += reply->readAll();
    // 服务器无视 Range 回 200 全量时及时掐断，别把整首歌灌进内存
    if (m_probeBuf.size() > kProbeChunkBytes) {
        m_probeStatus = httpStatusOf(reply);
        m_probeContentLength = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
        m_probeContentRange = reply->rawHeader(QByteArrayLiteral("Content-Range"));
        finishProbe(false);
    }
}

void StreamCacheSession::onProbeFinished()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_probeReply)
        return;
    m_probeStatus = httpStatusOf(reply);
    m_probeContentLength = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    m_probeContentRange = reply->rawHeader(QByteArrayLiteral("Content-Range"));
    finishProbe(reply->error() != QNetworkReply::NoError && m_probeStatus != 200);
}

void StreamCacheSession::finishProbe(bool networkError)
{
    const QByteArray data = m_probeBuf.left(kProbeChunkBytes);
    if (QNetworkReply *reply = std::exchange(m_probeReply, nullptr)) {
        reply->disconnect(this);   // 先断回调再 abort，避免残余 finished 串进来
        if (reply->isRunning())
            reply->abort();
        reply->deleteLater();
    }
    m_probeBuf.clear();
    if (m_stopped || m_failed)
        return;   // 归还 / 失败期间掐断后的残余回调

    m_rangeOk = !networkError && m_probeStatus == 206;
    m_probeHead = (m_probeStatus == 206 || m_probeStatus == 200) ? data : QByteArray();
    if (m_probeStatus == 404 || m_probeStatus == 403 || m_probeStatus == 401) {
        // 地址已过期 / 无权限：重下也没用，直接失败让调用方回退直连
        failSession(QStringLiteral("HTTP %1").arg(m_probeStatus));
        return;
    }
    // 206 时 Content-Length 是段长，全量大小从 Content-Range 解出
    m_totalBytes = m_rangeOk ? totalFromContentRange(m_probeContentRange)
                             : (m_probeStatus == 200 ? m_probeContentLength : -1);
    decideStrategyAndFetch();
}

void StreamCacheSession::decideStrategyAndFetch()
{
    // 探测失败（网络错 / 无 Range 支持）按非 ftyp 处理 → 乐观 Streamed
    if (m_rangeOk && m_probeHead.size() >= 8 && m_probeHead.mid(4, 4) == QByteArrayLiteral("ftyp"))
        m_strategy = headHasMoovBeforeMdat(m_probeHead) ? Strategy::Streamed : Strategy::WaitForComplete;
    else
        m_strategy = Strategy::Streamed;

    // .part 续传基线：只有探测确认 Range 支持（206）后才可信，否则重下
    qint64 size = partSize();
    if (m_totalBytes > 0 && size > m_totalBytes) {
        QFile::remove(m_partPath);   // 远端文件变了：残段作废
        size = 0;
    } else if (m_totalBytes > 0 && size == m_totalBytes && tryFinalize()) {
        // 上次已下载完整、只差转正（进程退出残留）：当完整命中处理
        initDirect(m_totalBytes);
        QMetaObject::invokeMethod(this, [this] { emitReady(); emit completed(); },
                                  Qt::QueuedConnection);
        return;
    }
    if (!m_rangeOk)
        size = 0;

    m_resumeBase = size;
    m_bytes = size;
    m_phase = Phase::Download;
    if (m_strategy == Strategy::Streamed && !m_finalized)
        m_localPath = m_partPath;   // 边下边播：解码器从头到尾读的就是这个 .part
    m_fetchClock.start();
    startFetch();
    emit progressed();
}

// ---------------------------------------------------------------- 下载

void StreamCacheSession::startFetch()
{
    if (m_fetchReply || m_failed || m_stopped)
        return;
    const bool resume = m_resumeBase > 0;
    closePartFile();
    m_partFile = new QFile(m_partPath, this);
    if (!m_partFile->open(resume ? QIODevice::WriteOnly | QIODevice::Append
                                 : QIODevice::WriteOnly | QIODevice::Truncate)) {
        failSession(QStringLiteral("无法写入缓存文件：%1").arg(m_partFile->errorString()));
        return;
    }

    QNetworkRequest request(m_url);
    applyRequestHeaders(request);
    if (resume)
        request.setRawHeader("Range",
                             "bytes=" + QByteArray::number(m_resumeBase) + QByteArrayLiteral("-"));
    request.setTransferTimeout(kFetchTimeoutMs);   // 无数据交换超时，卡死的 CDN 不至于挂死会话
    m_fetchValidated = false;
    m_fetchReply = m_manager->nam()->get(request);
    connect(m_fetchReply, &QNetworkReply::readyRead, this, &StreamCacheSession::onFetchReadyRead);
    connect(m_fetchReply, &QNetworkReply::finished, this, &StreamCacheSession::onFetchFinished);
}

// 断线重试：从 .part 现状续传
void StreamCacheSession::onFetchRetry()
{
    if (m_stopped || m_failed || m_complete || m_fetchReply)
        return;
    m_resumeBase = m_rangeOk ? partSize() : 0;
    m_bytes = m_resumeBase;
    startFetch();
}

// 首包校验：全新下载直接放行；续传时 200 = 服务器无视 Range（响应体是全量内容，
// 就地截断从 0 写）；206 = 校验 Content-Range 起点；其余（416 等）从头重下，只补试一次。
// 返回 false 表示调用方应立即返回，不再写当前响应。
bool StreamCacheSession::validateFetchResponse(int status, const QByteArray &contentRange)
{
    if (status == 404 || status == 403 || status == 401) {
        failSession(QStringLiteral("HTTP %1").arg(status));
        return false;
    }
    if (m_resumeBase <= 0)
        return true;
    if (status == 200) {
        m_partFile->resize(0);
        m_resumeBase = 0;
        m_bytes = 0;
        return true;
    }
    if (status == 206) {
        const qint64 start = startFromContentRange(contentRange);
        if (start < 0 || start == m_resumeBase)
            return true;   // 起点吻合（或服务器没回 Content-Range，信 206）
    }
    // 起点对不上 / 416：掐断后从头重下
    abortFetch();
    if (m_fetchRestarted) {
        failSession(QStringLiteral("服务器未按请求范围返回数据"));
        return false;
    }
    m_fetchRestarted = true;
    m_resumeBase = 0;
    m_bytes = 0;
    closePartFile();
    startFetch();
    return false;
}

void StreamCacheSession::onFetchReadyRead()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_fetchReply || !m_partFile)
        return;

    if (!m_fetchValidated) {
        m_fetchValidated = true;
        m_fetchStatus = httpStatusOf(reply);
        if (!validateFetchResponse(m_fetchStatus, reply->rawHeader(QByteArrayLiteral("Content-Range"))))
            return;
    }

    const QByteArray chunk = reply->readAll();
    if (chunk.isEmpty())
        return;
    // 短写（磁盘满 / 权限）必须让会话失败，否则留下截断的 .part 还标记完成
    const qint64 written = m_partFile->write(chunk);
    if (written != chunk.size()) {
        failSession(QStringLiteral("写入缓存失败：%1").arg(m_partFile->errorString()));
        return;
    }
    m_bytes += written;
    m_partFile->flush();   // 解码器从文件系统读 .part，数据必须尽快可见

    // 起播门控（仅 Streamed；WaitForComplete 等转正）
    if (!m_readyEmitted && m_strategy == Strategy::Streamed) {
        const bool whole = m_totalBytes > 0 && m_bytes >= m_totalBytes;
        if (whole || m_bytes >= kReadyGateBytes
            || (m_bytes >= kReadyGateMinBytes && m_fetchClock.elapsed() >= kReadyGateMaxWaitMs)) {
            emitReady();
        }
    }
    emitProgressedThrottled();
}

void StreamCacheSession::onFetchFinished()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_fetchReply)
        return;
    const int error = int(reply->error());
    const int status = httpStatusOf(reply);
    const QString reason = reply->errorString();
    reply->disconnect(this);
    reply->deleteLater();
    m_fetchReply = nullptr;
    closePartFile();

    if (m_stopped || m_failed)
        return;   // 归还 / 失败时掐断的残余回调
    if (error != QNetworkReply::NoError) {
        handleFetchFailure(status, reason);
        return;
    }
    if (m_totalBytes > 0 && m_bytes != m_totalBytes) {
        handleFetchFailure(status,
                           QStringLiteral("下载不完整（%1/%2）").arg(m_bytes).arg(m_totalBytes));
        return;
    }
    finishDownload();
}

void StreamCacheSession::handleFetchFailure(int httpStatus, const QString &reason)
{
    // 已起播的会话遇到临时性故障（断连 / 超时 / 5xx / 不完整）：从 .part 现状续传，有限次退避重试；
    // 重试间隔里 isFeeding() 保持 true，解码器在前沿等数据而不是报错。
    // 4xx（地址过期 / 无权限）与尚未起播的会话不重试：直接 failed，调用方回退直连。
    const bool permanent = httpStatus >= 400 && httpStatus < 500;
    if (m_readyEmitted && !permanent && m_retryLeft > 0) {
        const int delay = kRetryDelaysMs[std::size(kRetryDelaysMs) - m_retryLeft];   // 1s → 2s → 4s
        qWarning() << "[stream-cache] 下载中断，" << delay << "ms 后续传:" << reason;
        --m_retryLeft;
        emit progressed();
        m_retryTimer.start(delay);
        return;
    }
    failSession(reason);
}

void StreamCacheSession::finishDownload()
{
    m_complete.store(true, std::memory_order_release);
    m_phase = Phase::Done;

    // .part 已经交给解码器（Streamed 起播后）：此刻改名会让还没来得及 open 的解码线程找不到
    // 文件，转正推迟到引用归还后（Windows 上文件被占用本来也改不了名）。
    // 尚未交出路径的（WaitForComplete，或小文件没经过门控就下完）现在转正，ready 给出正式路径。
    if (!m_partHandedOut && !tryFinalize()) {
        if (m_strategy == Strategy::WaitForComplete) {
            // 等完整播的会话没有可播文件：按失败上报，调用方回退直连
            m_complete.store(false, std::memory_order_release);
            failSession(QStringLiteral("缓存文件转正失败"));
            return;
        }
    }
    emit progressed();   // feeding → false
    emitReady();
    emit completed();
}

void StreamCacheSession::failSession(const QString &reason)
{
    if (m_failed.load())
        return;
    m_failed.store(true, std::memory_order_release);
    m_phase = Phase::Done;
    m_retryTimer.stop();
    abortProbe();
    abortFetch();
    closePartFile();
    m_manager->forgetSession(this);   // 失败会话不再复用；下次 obtain 重新探测
    qWarning() << "[stream-cache] 下载失败:" << reason << m_url.toString(QUrl::FullyEncoded);
    emit progressed();   // feeding → false
    emit failed(reason);
    if (m_refCount == 0)
        deleteLater();
}

// .part → <key>.<ext>；目标已存在（陈旧缓存）先删。失败不删数据。
bool StreamCacheSession::tryFinalize()
{
    if (m_finalized)
        return true;
    closePartFile();
    QFile::remove(m_finalPath);
    if (!QFile::rename(m_partPath, m_finalPath)) {
        qWarning() << "[stream-cache] .part 转正失败:" << m_partPath;
        return false;
    }
    m_finalized = true;
    m_partHandedOut = false;
    m_localPath = m_finalPath;
    return true;
}

void StreamCacheSession::initDirect(qint64 fileSize)
{
    m_strategy = Strategy::Direct;
    m_complete.store(true, std::memory_order_release);
    m_finalized = true;
    m_partHandedOut = false;
    m_phase = Phase::Done;
    m_localPath = m_finalPath;
    m_totalBytes = fileSize;
    m_bytes = fileSize;
}

void StreamCacheSession::emitReady()
{
    if (m_localPath == m_partPath)
        m_partHandedOut = true;
    if (m_readyEmitted)
        return;
    m_readyEmitted = true;
    emit ready();
}

void StreamCacheSession::closePartFile()
{
    if (QFile *file = std::exchange(m_partFile, nullptr)) {
        file->close();   // close 含 flush；完整性由 onFetchFinished 的长度校验兜底
        file->deleteLater();
    }
}

void StreamCacheSession::abortProbe()
{
    if (QNetworkReply *reply = std::exchange(m_probeReply, nullptr)) {
        reply->disconnect(this);   // 与 DownloadManager::abortCurrentDownload 同款：先断回调再 abort
        reply->abort();
        reply->deleteLater();
    }
}

void StreamCacheSession::abortFetch()
{
    if (QNetworkReply *reply = std::exchange(m_fetchReply, nullptr)) {
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
}

void StreamCacheSession::applyRequestHeaders(QNetworkRequest &request) const
{
    // 静默后台 fetcher：默认浏览器 UA，B 站 CDN 校验 Referer（与 DownloadManager 同款兜底）；
    // 调用方显式传入的头（WebDAV Authorization 等）后设置、可覆盖默认值
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setRawHeader("User-Agent", kBrowserUa);
    const QString encoded = m_url.toString(QUrl::FullyEncoded);
    if (encoded.contains(QLatin1String("bilibili"), Qt::CaseInsensitive)
        || encoded.contains(QLatin1String("bilivideo"), Qt::CaseInsensitive))
        request.setRawHeader("Referer", "https://www.bilibili.com");
    for (auto it = m_headers.cbegin(); it != m_headers.cend(); ++it) {
        if (!it.key().isEmpty())
            request.setRawHeader(it.key().toUtf8(), it.value().toString().toUtf8());
    }
}

void StreamCacheSession::emitProgressedThrottled()
{
    if (m_progressClock.isValid() && m_progressClock.elapsed() < kProgressIntervalMs)
        return;
    m_progressClock.restart();
    emit progressed();
}

// ---------------------------------------------------------------- manager

StreamCacheManager::StreamCacheManager(QObject *parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

void StreamCacheManager::setCacheDir(const QString &dir)
{
    if (dir.isEmpty())
        return;
    const QString normalized = QDir(dir).absolutePath();
    if (normalized == m_cacheDir)
        return;
    m_cacheDir = normalized;
    ensureDir();
}

void StreamCacheManager::setLimitBytes(qint64 bytes)
{
    m_limitBytes = bytes;
}

StreamCacheSession *StreamCacheManager::obtain(const QUrl &url, const QVariantMap &headers,
                                               const QString &cacheKey)
{
    if (url.isEmpty()
        || (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https"))) {
        qWarning() << "[stream-cache] 不支持的 URL:" << url.toString(QUrl::FullyEncoded);
        return nullptr;
    }
    if (m_cacheDir.isEmpty()) {
        qWarning() << "[stream-cache] 未设置缓存目录（先调 setCacheDir）";
        return nullptr;
    }

    const QString key = cacheKeyFor(url, cacheKey);
    if (auto it = m_sessions.find(key); it != m_sessions.end()) {
        StreamCacheSession *session = it.value();
        if (session->m_complete.load() && !session->m_finalized)
            session->tryFinalize();   // 归还时被解码器占着没改成名的，趁这次补上
        if (session->m_refCount == 0 && session->m_complete.load()
            && !QFileInfo::exists(session->m_localPath)) {
            m_sessions.erase(it);
            session->deleteLater();   // clearCache / LRU 已删掉缓存文件，丢弃过期会话
        } else {
            ++session->m_refCount;
            // 新接入方可能错过历史信号：按 queued 补发，等调用方 connect 完再送达
            if (session->m_readyEmitted)
                QMetaObject::invokeMethod(session, [session] { emit session->ready(); },
                                          Qt::QueuedConnection);
            if (session->m_complete.load())
                QMetaObject::invokeMethod(session, [session] { emit session->completed(); },
                                          Qt::QueuedConnection);
            if (session->m_stopped.load())
                session->resumeAfterRelease();   // 归还时被暂停的会话：从当前阶段继续
            return session;
        }
    }

    const CachePaths paths = pathsFor(m_cacheDir, url, key);
    // LRU 在建会话前做：本次要用的文件必须先进保护名单
    pruneLru(QSet<QString>{ paths.partPath, paths.finalPath });

    auto *session = new StreamCacheSession(this, url, key, paths.partPath, paths.finalPath);
    m_sessions.insert(key, session);
    session->m_refCount = 1;
    const QFileInfo hitInfo(paths.finalPath);
    if (hitInfo.isFile() && hitInfo.size() > 0) {
        // 完整命中：直接播本地文件（可离线）。信号按 queued 补发（调用方还没 connect）
        session->initDirect(hitInfo.size());
        // LRU 按 mtime 淘汰：命中即视为最近使用。setFileTime 需要文件处于打开状态（Qt 文档），
        // 只读文件改不了 mtime 就放弃——LRU 是启发式，脏一次排序无碍正确性
        QFile touched(paths.finalPath);
        if (touched.open(QIODevice::ReadWrite)) {
            touched.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
            touched.close();
        }
        QMetaObject::invokeMethod(session, [session] { session->emitReady(); emit session->completed(); },
                                  Qt::QueuedConnection);
    } else {
        session->start(headers);
    }
    return session;
}

void StreamCacheManager::release(StreamCacheSession *s)
{
    if (!s)
        return;
    if (s->m_refCount <= 0) {
        qWarning() << "[stream-cache] release 引用计数异常（重复 release?）:" << s->m_key;
        return;
    }
    if (--s->m_refCount > 0)
        return;
    s->handleReleased();
    onSessionSettled();
    if (m_sessions.value(s->m_key) != s)
        s->deleteLater();
}

void StreamCacheManager::discard(StreamCacheSession *s)
{
    if (!s)
        return;
    s->m_retryTimer.stop();
    s->abortProbe();
    s->abortFetch();
    s->closePartFile();
    forgetSession(s);
    // 标记失败：解码线程的供数探针立即变 false，不再为这份文件等数据
    s->m_failed.store(true, std::memory_order_release);
    s->m_refCount = 0;
    // 解码器可能还开着这个文件：类 Unix 上删除后已打开的句柄仍可读，Windows 上删不掉就留着
    QFile::remove(s->m_partPath);
    QFile::remove(s->m_finalPath);
    onSessionSettled();
    s->deleteLater();
}

qint64 StreamCacheManager::cacheUsageBytes() const
{
    const QDir dir(m_cacheDir);
    qint64 total = 0;
    const QFileInfoList files = dir.entryInfoList(QDir::Files);
    for (const QFileInfo &fi : files) {
        if (!isManagedCacheName(fi.fileName()))
            continue;
        total += fi.size();
    }
    return total;
}

void StreamCacheManager::clearCache()
{
    const QDir dir(m_cacheDir);
    if (!dir.exists())
        return;
    const QSet<QString> protect = protectedSessionPaths();
    const QFileInfoList files = dir.entryInfoList(QDir::Files);
    for (const QFileInfo &fi : files) {
        const QString path = fi.absoluteFilePath();
        if (!isManagedCacheName(fi.fileName()))
            continue;
        if (protect.contains(path)) {
            // 活跃会话还占着：登记延迟删除，等引用归零 / 网络停止后补删
            m_deferredDeletes.insert(path);
            continue;
        }
        QFile::remove(path);
    }
}

void StreamCacheManager::forgetSession(const StreamCacheSession *session)
{
    const auto it = m_sessions.constFind(session->m_key);
    if (it != m_sessions.cend() && it.value() == session)
        m_sessions.erase(it);
}

// 活跃会话（引用 > 0 或网络在途）涉及的文件：LRU 与 clearCache 都不得删除
QSet<QString> StreamCacheManager::protectedSessionPaths() const
{
    QSet<QString> paths;
    paths.reserve(m_sessions.size() * 2);
    for (const StreamCacheSession *s : std::as_const(m_sessions)) {
        if (s->m_refCount <= 0 && !s->networkActive())
            continue;   // 空闲会话不占保护名额
        paths.insert(s->m_partPath);
        paths.insert(s->m_finalPath);
    }
    return paths;
}

// LRU：目录占用超 limit 时，按 mtime 从老到新删完整文件。
// .part（可能是唯一数据）与活跃会话文件绝不删；<=0 视为不限制。
void StreamCacheManager::pruneLru(const QSet<QString> &extraProtected)
{
    if (m_limitBytes <= 0)
        return;
    const QDir dir(m_cacheDir);
    if (!dir.exists())
        return;
    QSet<QString> protect = protectedSessionPaths();
    protect.unite(extraProtected);

    const QFileInfoList files = dir.entryInfoList(QDir::Files);
    qint64 total = 0;
    for (const QFileInfo &fi : files) {
        if (isManagedCacheName(fi.fileName()))
            total += fi.size();
    }
    if (total <= m_limitBytes)
        return;

    QMultiMap<qint64, QFileInfo> byMtime;   // key = mtime，老在前
    for (const QFileInfo &fi : files) {
        if (!isManagedCacheName(fi.fileName()))
            continue;
        const QString path = fi.absoluteFilePath();
        if (!path.endsWith(QLatin1String(".part")) && !protect.contains(path))
            byMtime.insert(fi.lastModified().toMSecsSinceEpoch(), fi);
    }
    while (total > m_limitBytes && !byMtime.isEmpty()) {
        auto it = byMtime.constBegin();
        const QFileInfo fi = it.value();
        byMtime.erase(it);
        if (protect.contains(fi.absoluteFilePath()))
            continue;   // 双保险：会话可能在扫描过程中变为活跃
        const qint64 size = fi.size();
        if (QFile::remove(fi.absoluteFilePath()))
            total -= size;
        else
            break;   // 删不掉（被占用）：避免死循环
    }
}

// clearCache 欠下的延迟删除：保护名单里没有的现在补删
void StreamCacheManager::onSessionSettled()
{
    if (m_deferredDeletes.isEmpty())
        return;
    const QSet<QString> protect = protectedSessionPaths();
    for (auto it = m_deferredDeletes.begin(); it != m_deferredDeletes.end();) {
        if (protect.contains(*it)) {
            ++it;
            continue;
        }
        QFile::remove(*it);
        it = m_deferredDeletes.erase(it);
    }
}

void StreamCacheManager::ensureDir()
{
    if (!m_cacheDir.isEmpty() && !QDir().mkpath(m_cacheDir))
        qWarning() << "[stream-cache] 无法创建缓存目录:" << m_cacheDir;
}
