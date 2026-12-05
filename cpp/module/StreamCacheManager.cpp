// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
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

#include <utility>

namespace {

constexpr qint64 kProbeChunkBytes = 64 * 1024;   // 探测头/尾各取 64KB
constexpr qint64 kReadyGateBytes = 512 * 1024;   // Streamed 起播门控：已下载 ≥ 512KB
constexpr int kFetchTimeoutMs = 15000;           // 传输超时（无数据交换才计时，长歌不受影响）
constexpr int kProbeTimeoutMs = 8000;            // 探测小请求快速失败，尽快回退乐观流式
constexpr int kProgressIntervalMs = 500;         // progressed 节流间隔

// 与 MvProxy / DownloadManager 一致的浏览器 UA：不少音频 CDN 缺 UA 直接 403
const char kBrowserUa[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

// URL → 稳定缓存键：FullyEncoded 字符串的 sha1（与项目其它缓存命名同风格）
QString cacheKeyFor(const QUrl &url)
{
    const QByteArray seed = url.toString(QUrl::FullyEncoded).toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(seed, QCryptographicHash::Sha1).toHex());
}

// 扩展名取 URL 路径后缀；拿不到 / 非法 / 与 .part 命名冲突时用 "bin"
QString extensionFor(const QUrl &url)
{
    QString ext = QFileInfo(QUrl(url).path()).suffix().toLower();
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

struct CachePaths {
    QString partPath;   // <cacheDir>/<sha1>.part（下载中）
    QString finalPath;  // <cacheDir>/<sha1>.<ext>（转正后）
};

CachePaths pathsFor(const QString &cacheDir, const QUrl &url)
{
    const QString key = cacheKeyFor(url);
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
    if (total == '*')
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
        if (boxSize < 8 || boxSize == 0)
            return false;   // 结构异常 / 延伸到文件尾：不确定
        offset += boxSize;
    }
    return false;           // 头块内没走完顶层 box：不确定
}

} // namespace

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
}

StreamCacheSession::Strategy StreamCacheSession::strategy() const
{
    return m_strategy;
}

QString StreamCacheSession::localPath() const
{
    return m_localPath;
}

bool StreamCacheSession::complete() const
{
    return m_complete;
}

qint64 StreamCacheSession::downloadedBytes() const
{
    return m_bytes;
}

qint64 StreamCacheSession::totalBytes() const
{
    return m_totalBytes;
}

bool StreamCacheSession::isFeeding() const
{
    return !m_complete && !m_failed && !m_stopped;
}

void StreamCacheSession::start(const QVariantMap &headers)
{
    m_headers = headers;
    startProbeHead();
}

void StreamCacheSession::resumeAfterPause()
{
    if (m_complete || m_failed || !m_stopped || networkActive())
        return;
    m_stopped = false;
    emit progressed();   // feeding 恢复 true
    switch (m_phase) {
    case Phase::ProbeHead:
        startProbeHead();
        break;
    case Phase::ProbeTail:
        startProbeTail();
        break;
    case Phase::Fetch:
        // 以磁盘上 .part 的现状为续传基线（暂停期间可能被 clearCache 删掉）
        m_resumeBase = m_rangeOk && QFileInfo::exists(m_partPath)
                           ? qMax<qint64>(0, QFileInfo(m_partPath).size())
                           : 0;
        m_bytes = m_resumeBase;
        m_fetchValidated = false;
        startFetch();
        break;
    case Phase::Done:
        break;
    }
}

void StreamCacheSession::handleReleased()
{
    // 引用归零：停网络保数据（.part 留着下次续传），已完成的补转正
    abortProbeQuietly();
    abortFetchQuietly();
    closePartFile();
    if (m_complete && !m_finalized)
        tryFinalize();   // Streamed 完成但转正被解码器占用（Windows）时，此刻通常已放手
    if (!m_complete && !m_failed) {
        m_stopped = true;
        emit progressed();   // feeding → false 的属性通知
    }
    m_manager->onSessionSettled();   // clearCache 可能欠着这个会话的文件
}

void StreamCacheSession::startProbeHead()
{
    m_phase = Phase::ProbeHead;
    m_probeBuf.clear();
    m_probeHead.clear();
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

void StreamCacheSession::startProbeTail()
{
    m_phase = Phase::ProbeTail;
    m_probeBuf.clear();

    QNetworkRequest request(m_url);
    applyRequestHeaders(request);
    request.setRawHeader("Range", "bytes=" + QByteArray::number(m_totalBytes - kProbeChunkBytes)
                                      + '-' + QByteArray::number(m_totalBytes - 1));
    request.setTransferTimeout(kProbeTimeoutMs);
    m_probeReply = m_manager->nam()->get(request);
    connect(m_probeReply, &QNetworkReply::readyRead, this, &StreamCacheSession::onProbeReadyRead);
    connect(m_probeReply, &QNetworkReply::finished, this, &StreamCacheSession::onProbeFinished);
}

void StreamCacheSession::captureProbeMeta(QNetworkReply *reply)
{
    m_probeStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    m_probeContentLength = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    m_probeContentRange = reply->rawHeader(QByteArrayLiteral("Content-Range"));
}

void StreamCacheSession::onProbeReadyRead()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_probeReply)
        return;
    m_probeBuf += reply->readAll();
    // 服务器无视 Range 回 200 全量时及时掐断，别把整首歌灌进内存
    if (m_probeBuf.size() > kProbeChunkBytes) {
        captureProbeMeta(reply);
        completeProbeStage(/*hadError=*/false);
    }
}

void StreamCacheSession::onProbeFinished()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_probeReply)
        return;
    captureProbeMeta(reply);
    completeProbeStage(reply->error() != QNetworkReply::NoError);
}

void StreamCacheSession::completeProbeStage(bool hadError)
{
    const QByteArray data = m_probeBuf.left(kProbeChunkBytes);
    const int status = m_probeStatus;
    const bool rangeOk = !hadError && status == 206;
    if (QNetworkReply *reply = std::exchange(m_probeReply, nullptr)) {
        reply->disconnect(this);   // 先断回调再 abort，避免残余 finished 串进来
        if (reply->isRunning())
            reply->abort();
        reply->deleteLater();
    }
    m_probeBuf.clear();

    if (m_phase == Phase::ProbeHead) {
        m_phase = Phase::ProbeTail;
        if (hadError || status == 0) {
            // 探测失败（网络错 / 无 Range 支持）：按规格走乐观 Streamed，不带探测结论
            m_rangeOk = false;
            m_totalBytes = -1;
            m_probeHead.clear();
        } else {
            m_rangeOk = rangeOk;
            // 206 时 Content-Length 是段长，全量大小从 Content-Range 解出
            m_totalBytes = rangeOk ? totalFromContentRange(m_probeContentRange)
                                   : (status == 200 ? m_probeContentLength : -1);
            m_probeHead = data;
        }
        if (m_rangeOk && m_totalBytes > kProbeChunkBytes) {
            startProbeTail();
            return;
        }
    } else if (m_phase == Phase::ProbeTail) {
        m_phase = Phase::Fetch;
        if (!hadError && rangeOk) {
            // 判定只依赖头块（尾块见 moov 或不确定都归 WaitForComplete），
            // 尾块按规格取回，这里只留一条日志供排查
            qDebug() << "[stream-cache] 尾块含 moov:" << data.contains("moov")
                     << m_url.toString(QUrl::FullyEncoded);
        }
    } else {
        return;   // 已被 release / failSession 掐断的残余回调
    }
    decideStrategyAndStartFetch();
}

void StreamCacheSession::decideStrategyAndStartFetch()
{
    // 策略判定：探测失败（m_rangeOk=false）按非 ftyp 处理 → 乐观 Streamed
    if (m_rangeOk && m_probeHead.size() >= 8
        && m_probeHead.mid(4, 4) == QByteArrayLiteral("ftyp")) {
        m_strategy = headHasMoovBeforeMdat(m_probeHead) ? Strategy::Streamed
                                                        : Strategy::WaitForComplete;
    } else {
        m_strategy = Strategy::Streamed;
    }
    emit strategyChanged();

    // .part 续传基线：只有探测确认 Range 支持（206）后才可信，否则重下
    qint64 partSize = QFileInfo::exists(m_partPath)
                          ? qMax<qint64>(0, QFileInfo(m_partPath).size())
                          : 0;
    if (m_totalBytes > 0 && partSize > m_totalBytes) {
        QFile::remove(m_partPath);   // 远端文件变了：残段作废
        partSize = 0;
    } else if (m_totalBytes > 0 && partSize == m_totalBytes) {
        // 上次其实已下载完整（进程退出残留）：直接转正当完整命中
        if (tryFinalize()) {
            initDirect(m_totalBytes);
            emit ready();
            emit completed();
            return;
        }
        QFile::remove(m_partPath);   // 转正失败就重下
        partSize = 0;
    }
    if (!m_rangeOk)
        partSize = 0;   // 无法续传：重下（打开时 truncate）

    m_resumeBase = partSize;
    m_bytes = partSize;
    m_phase = Phase::Fetch;
    emit totalBytesChanged();
    emit progressed();   // fetch 已启动：消费方此时可重新检查 localPath / feeding
    startFetch();
}

void StreamCacheSession::startFetch()
{
    if (m_fetchReply || m_failed)
        return;
    const bool resume = m_resumeBase > 0;
    m_partFile = new QFile(m_partPath, this);
    if (!m_partFile->open(resume ? QIODevice::WriteOnly | QIODevice::Append
                                 : QIODevice::WriteOnly | QIODevice::Truncate)) {
        failSession(QStringLiteral("无法打开缓存文件：%1").arg(m_partFile->errorString()));
        return;
    }

    QNetworkRequest request(m_url);
    applyRequestHeaders(request);
    if (resume)
        request.setRawHeader("Range",
                             "bytes=" + QByteArray::number(m_resumeBase) + QByteArrayLiteral("-"));
    request.setTransferTimeout(kFetchTimeoutMs);   // 无数据交换超时，卡死的 CDN 不至于挂死会话
    m_fetchReply = m_manager->nam()->get(request);
    connect(m_fetchReply, &QNetworkReply::readyRead, this, &StreamCacheSession::onFetchReadyRead);
    connect(m_fetchReply, &QNetworkReply::finished, this, &StreamCacheSession::onFetchFinished);
}

// 续传响应异常（起点对不上 / 416 被拒）时掐断后从头重下；只补试一次。
// 返回 false 表示调用方应立即返回，不再写当前响应。
bool StreamCacheSession::restartFetchFromScratch()
{
    abortFetchQuietly();
    if (m_fetchRestarted) {
        failSession(QStringLiteral("服务器未按请求范围返回数据"));
        return false;
    }
    m_fetchRestarted = true;
    m_resumeBase = 0;
    m_bytes = 0;
    m_fetchValidated = false;
    closePartFile();
    startFetch();
    return false;
}

// 首包校验：全新下载直接放行；续传时 200 = 服务器无视 Range（响应体是全量内容，
// 就地截断从 0 写）；206 = 校验 Content-Range 起点；其余（416 等）从头重下。
bool StreamCacheSession::validateFetchResponse(int status, const QByteArray &contentRange)
{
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
    return restartFetchFromScratch();
}

void StreamCacheSession::onFetchReadyRead()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_fetchReply || !m_partFile)
        return;

    if (!m_fetchValidated) {
        m_fetchValidated = true;
        if (!validateFetchResponse(
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
                reply->rawHeader(QByteArrayLiteral("Content-Range"))))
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

    // 起播门控：已下载 ≥ 512KB 或已下载完成（仅 Streamed；WaitForComplete 等转正）
    if (!m_readyEmitted && m_strategy == Strategy::Streamed
        && (m_bytes >= kReadyGateBytes || (m_totalBytes > 0 && m_bytes >= m_totalBytes))) {
        m_readyEmitted = true;
        emit ready();
    }
    emitProgressedThrottled();
}

void StreamCacheSession::onFetchFinished()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_fetchReply)
        return;
    const auto error = reply->error();
    const QString errorString = reply->errorString();
    reply->disconnect(this);
    reply->deleteLater();
    m_fetchReply = nullptr;
    closePartFile();

    if (m_stopped || m_failed)   // release 掐断 / failSession 已处理：不再报告
        return;
    if (error != QNetworkReply::NoError) {
        // 一次失败即 failed（Playback 侧会回退直连 http）；.part 保留供下次续传
        failSession(errorString);
        return;
    }
    if (m_totalBytes > 0 && m_bytes != m_totalBytes) {
        failSession(QStringLiteral("下载不完整（%1/%2）").arg(m_bytes).arg(m_totalBytes));
        return;
    }
    finishDownload();
}

void StreamCacheSession::finishDownload()
{
    m_complete = true;
    m_phase = Phase::Done;
    if (!tryFinalize()) {
        if (m_strategy == Strategy::WaitForComplete) {
            // 等完整播的会话没有转正路径就没有可播文件：按失败上报，Playback 回退直连
            m_complete = false;
            failSession(QStringLiteral("缓存文件转正失败"));
            return;
        }
        // Streamed：数据已完整落在 .part（Windows 上可能被解码器占用转正不了），
        // 转正留到 release 归零后再试
    }
    emit completeChanged();
    emit progressed();   // feeding → false 的属性通知
    if (!m_readyEmitted) {
        m_readyEmitted = true;
        emit ready();
    }
    emit completed();
}

void StreamCacheSession::failSession(const QString &reason)
{
    if (m_failed)
        return;
    m_failed = true;
    m_phase = Phase::Done;
    abortProbeQuietly();
    abortFetchQuietly();
    closePartFile();
    m_manager->forgetSession(this);   // 失败会话不再复用；下次 obtain 重新探测
    qWarning() << "[stream-cache] 下载失败:" << reason << m_url.toString(QUrl::FullyEncoded);
    emit progressed();   // feeding → false
    emit failed(reason);
}

// .part → <sha1>.<ext>；目标已存在（陈旧缓存）先删。失败不删数据，
// Streamed 会话留到 release 后再试。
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
    if (m_localPath != m_finalPath) {
        m_localPath = m_finalPath;
        emit localPathChanged();
    }
    return true;
}

void StreamCacheSession::initDirect(qint64 fileSize)
{
    m_strategy = Strategy::Direct;
    m_complete = true;
    m_finalized = true;
    m_readyEmitted = true;   // ready()/completed() 由调用方按时机补发（见 obtain）
    m_phase = Phase::Done;
    m_localPath = m_finalPath;
    m_totalBytes = fileSize;
    m_bytes = fileSize;
    emit strategyChanged();
    emit localPathChanged();
    emit completeChanged();
    emit totalBytesChanged();
    emit progressed();
}

void StreamCacheSession::closePartFile()
{
    if (QFile *file = std::exchange(m_partFile, nullptr)) {
        file->close();   // close 含 flush；完整性由 onFetchFinished 的长度校验兜底
        file->deleteLater();
    }
}

void StreamCacheSession::abortProbeQuietly()
{
    if (QNetworkReply *reply = std::exchange(m_probeReply, nullptr)) {
        reply->disconnect(this);   // 与 DownloadManager::abortCurrentDownload 同款：先断回调再 abort
        reply->abort();
        reply->deleteLater();
    }
}

void StreamCacheSession::abortFetchQuietly()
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

// ---------------------------------------------------------------------------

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

StreamCacheSession *StreamCacheManager::obtain(const QUrl &url, const QVariantMap &headers)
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

    const QString key = cacheKeyFor(url);
    if (auto it = m_sessions.constFind(key); it != m_sessions.cend()) {
        StreamCacheSession *session = it.value();
        ++session->m_refCount;
        // 新接入方可能错过历史信号：已就绪 / 已完成的按 queued 补发
        if (session->m_readyEmitted)
            QMetaObject::invokeMethod(session, &StreamCacheSession::ready, Qt::QueuedConnection);
        if (session->m_complete)
            QMetaObject::invokeMethod(session, &StreamCacheSession::completed,
                                      Qt::QueuedConnection);
        if (session->m_stopped)
            session->resumeAfterPause();   // 引用归零被暂停的会话：从当前阶段继续
        return session;
    }

    const CachePaths paths = pathsFor(m_cacheDir, url);
    // LRU 在建会话前做：本次要用的文件必须先进保护名单
    pruneLru(QSet<QString>{ paths.partPath, paths.finalPath });

    const QFileInfo hitInfo(paths.finalPath);
    auto *session = new StreamCacheSession(this, url, key, paths.partPath, paths.finalPath);
    m_sessions.insert(key, session);
    session->m_refCount = 1;
    if (hitInfo.isFile() && hitInfo.size() > 0) {
        // 完整命中：直接播本地文件（可离线）
        session->initDirect(hitInfo.size());
        // LRU 按 mtime 淘汰：命中即视为最近使用。setFileTime 需要文件处于打开状态（Qt 文档），
        // 只读文件改不了 mtime 就放弃——LRU 是启发式，脏一次排序无碍正确性
        QFile touched(paths.finalPath);
        if (touched.open(QIODevice::ReadWrite)) {
            touched.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
            touched.close();
        }
        // obtain() 还没返回、监听方还没 connect：信号按 queued 补发
        QMetaObject::invokeMethod(session, &StreamCacheSession::ready, Qt::QueuedConnection);
        QMetaObject::invokeMethod(session, &StreamCacheSession::completed, Qt::QueuedConnection);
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
}

qint64 StreamCacheManager::totalBytes() const
{
    const QDir dir(m_cacheDir);
    qint64 total = 0;
    const QFileInfoList files = dir.entryInfoList(QDir::Files);
    for (const QFileInfo &fi : files)
        total += fi.size();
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
    paths.reserve(m_sessions.size() * 3);
    for (const StreamCacheSession *s : std::as_const(m_sessions)) {
        if (s->m_refCount <= 0 && !s->networkActive())
            continue;   // 空闲会话不占保护名额
        paths.insert(s->m_partPath);
        paths.insert(s->m_finalPath);
        paths.insert(s->m_localPath);
    }
    return paths;
}

// LRU：目录占用超 limit 时，按 mtime 从老到新删完整文件。
// .part（可能是唯一数据）与活跃会话文件绝不删；≤0 视为不限制。
void StreamCacheManager::pruneLru(const QSet<QString> &extraProtected)
{
    if (m_limitBytes <= 0)
        return;
    const QDir dir(m_cacheDir);
    if (!dir.exists())
        return;
    QSet<QString> protect = protectedSessionPaths();
    protect.unite(extraProtected);

    QMultiMap<qint64, QFileInfo> byMtime;   // key = mtime，老在前
    qint64 total = 0;
    const QFileInfoList files = dir.entryInfoList(QDir::Files);
    for (const QFileInfo &fi : files) {
        total += fi.size();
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
