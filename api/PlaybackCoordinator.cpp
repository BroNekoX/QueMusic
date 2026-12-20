// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "PlaybackCoordinator.h"

#include "ApiActions.h"
#include "ApiCommon.h"
#include "LocalLyricsReader.h"
#include "QualityHashCache.h"


#include <QDebug>
#include <QTimer>
#include <QFutureWatcher>
#include <QtConcurrent>

#include <algorithm>

namespace {

QString sizedCover(const QVariantMap &data, int size)
{
    QString cover = data.value("album_img").toString();
    cover.replace(QLatin1String("{size}"), QString::number(size));
    return cover;
}

int durationMsOf(const QVariantMap &data)
{
    const double length = data.value("timeLength").toDouble();
    return int(length * (length < 1000 ? 1000 : 1));
}

QVariantList placeholderLyrics()
{
    return {QVariantMap{{"time", 0}, {"text", QStringLiteral("纯音乐，请欣赏")}}};
}

} // namespace

PlaybackCoordinator::PlaybackCoordinator(QualityHashCache *qualityCache, QObject *parent)
    : QObject(parent), m_qualityCache(qualityCache)
{
}

QString PlaybackCoordinator::keywordOf(const QString &title, const QString &artist)
{
    return artist.isEmpty() ? title : title + QLatin1Char(' ') + artist;
}

int PlaybackCoordinator::beginPlay(const QString &hash, int source)
{
    invalidate();
    m_playHash = hash;
    m_playSource = source;
    m_playPending = true;
    return m_playGeneration;
}

void PlaybackCoordinator::invalidate()
{
    ++m_playGeneration;
    m_playHash.clear();
    m_playSource = -1;
    m_playPending = false;
    m_playLyrics = {};
    m_biliTrack = {};
    stopChain();
    m_chainLow = false;
    m_chainTrialUrl.clear();
}

void PlaybackCoordinator::expectPlaybackLyrics(const QString &hash, int source)
{
    m_playLyrics = {source, hash};
}

void PlaybackCoordinator::handleMusicInfo(const QVariantMap &data, int source)
{
    const int type = data.value("type").toInt();
    const QString playHash = data.value("hash").toString();
    const QString playUrl = ApiCommon::firstNonEmpty(data, {"url", "backup_url"});
    const bool fromPlugin = source >= ApiSource::PluginBase;

    if (type == 2) {
        emit playUrlReady(m_qualityCache->baseOf(playHash, source), playUrl,
                          data.value("songName").toString(),
                          data.value("author_name").toString(),
                          sizedCover(data, 512), durationMsOf(data), source);
        return;
    }

    if (type == 1) {
        if (playUrl.isEmpty())
            emit warned(QStringLiteral("无法获取下载地址"), 2);
        else
            playResolved(data, source, playHash, type);
        return;
    }

    if (type != 0 || !m_playPending || playHash != m_playHash)
        return;
    if (fromPlugin && data.value(ApiArg::PlayRequest).toInt() != m_playGeneration)
        return;

    if (fromPlugin && source != m_playSource) {
        if (!m_chainActive || !m_chainPending.remove(source))
            return;
        if (playUrl.isEmpty()) {
            if (m_chainPending.isEmpty())
                finishChain();
            return;
        }

        QVariantMap payload = m_chainData;
        payload.insert("url", playUrl);
        payload.insert("backup_url", playUrl);
        payload.remove("errReason");
        payload.remove("error");
        stopChain();
        playResolved(payload, m_chainSource, playHash, type);
        return;
    }

    if (source != m_playSource || m_chainActive)
        return;

    // 试听片段先交给音源查找流程，保留原本的试听回退行为。
    if (ApiSource::isBuiltin(source) && (playUrl.isEmpty() || ApiCommon::isTrial(data))) {
        if (m_chainLow)
            finishChain();
        else
            startChain(data, playHash, source);
    } else if (playUrl.isEmpty()) {
        failPlay(data, playHash, source);
    } else {
        playResolved(data, source, playHash, type);
    }
}

void PlaybackCoordinator::playResolved(const QVariantMap &payload, int source,
                                       const QString &playHash, int type)
{
    const QString playUrl = ApiCommon::firstNonEmpty(payload, {"url", "backup_url"});
    const QString outName = payload.value("songName").toString();
    const QString outAuthor = payload.value("author_name").toString();
    const QString identityHash = m_qualityCache->baseOf(playHash, source);
    const double timeLength = payload.value("timeLength").toDouble();
    const int durationSeconds = int(timeLength);
    const int timeMs = int(timeLength * (timeLength < 1000 ? 1000 : 1));

    if (type == 0) {
        m_playPending = false;
        if (source == ApiSource::Bilibili)
            m_biliTrack = BiliTrack{playHash, outName, outAuthor, durationSeconds};
        const int generation = m_playGeneration;
        expectPlaybackLyrics(playHash, source);
        QString solve = payload.value("album_img").toString();
        solve.replace(QLatin1String("{size}"), "128");
        emit urlplay(playUrl, outName, outAuthor, sizedCover(payload, 512), solve, identityHash,
                     source);

        if (generation == m_playGeneration)
            emit lyricRequested(playHash, timeMs, source);
    } else if (type == 1) {
        QVariantMap meta;
        meta.insert("title", outName);
        meta.insert("artist", outAuthor);
        meta.insert("cover", sizedCover(payload, 512));
        meta.insert("duration", durationSeconds);
        meta.insert("hash", playHash);
        meta.insert("url", playUrl);
        meta.insert("fileName", payload.value("fileName").toString());

        const MediaKey key{source, playHash};
        auto &pending = m_pendingDownloads[key];
        pending.downloads.append(meta);
        if (pending.downloads.size() != 1)
            return;

        const quint64 request = ++m_downloadRequest;
        pending.request = request;
        QTimer::singleShot(5000, this, [this, key, request] {
            const auto it = m_pendingDownloads.constFind(key);
            if (it != m_pendingDownloads.cend() && it->request == request)
                finishDownloads(key, {}, {});
        });
        emit lyricRequested(playHash, timeMs, source);
    }
}

void PlaybackCoordinator::startChain(const QVariantMap &data, const QString &hash, int source)
{
    m_chainData = data;
    m_chainHash = hash;
    m_chainSource = source;
    m_chainActive = true;
    m_chainLow = false;
    m_chainTrialUrl = ApiCommon::isTrial(data)
                          ? ApiCommon::firstNonEmpty(data, {"url", "backup_url"})
                          : QString();

    m_chainPending.clear();
    for (int id : std::as_const(m_sourcePlugins)) {
        if (id > 0)
            m_chainPending.insert(id);
    }
    if (m_chainPending.isEmpty()) {
        finishChain();
        return;
    }

    if (!m_chainTimer) {
        m_chainTimer = new QTimer(this);
        m_chainTimer->setSingleShot(true);
        connect(m_chainTimer, &QTimer::timeout, this, [this] {
            if (m_chainActive)
                finishChain();
        });
    }
    m_chainTimer->start(5000);

    const QVariantMap args{{ApiArg::Hash, hash}, {ApiArg::Id, hash}, {ApiArg::Type, 0},
                           {QStringLiteral("platform"), source},
                           {QStringLiteral("quality"), m_soundQuality},
                           {ApiArg::PlayRequest, m_playGeneration}};
    const QSet<int> pending = m_chainPending;
    for (int id : pending)
        emit searchRequested(ApiAction::MusicInfo, args, id);
}

void PlaybackCoordinator::stopChain()
{
    m_chainActive = false;
    m_chainPending.clear();
    if (m_chainTimer)
        m_chainTimer->stop();
}

void PlaybackCoordinator::finishChain()
{
    stopChain();
    if (!m_chainLow) {
        m_chainLow = true;
        emit lowQualityRequested(m_chainHash, m_chainSource);
        return;
    }
    if (!m_chainTrialUrl.isEmpty()) {
        QVariantMap payload = m_chainData;
        payload.insert("url", m_chainTrialUrl);
        payload.insert("backup_url", m_chainTrialUrl);
        payload.remove("errReason");
        playResolved(payload, m_chainSource, m_chainHash, 0);
        emit warned(QStringLiteral("版权限制，仅能试听 30 秒"), 1);
        return;
    }
    failPlay(m_chainData, m_chainHash, m_chainSource);
}

void PlaybackCoordinator::failPlay(const QVariantMap &data, const QString &hash, int source)
{
    stopChain();
    m_playPending = false;
    m_chainLow = false;
    const bool networkFailed = data.contains("error");
    const QString reason = data.value("errReason").toString();
    const bool kugouNotLoggedIn = source == ApiSource::Kugou && !m_kugouLoggedIn;
    const QString message = networkFailed
        ? QStringLiteral("网络请求失败，请检查网络后重试")
        : reason == QLatin1String("vip")
            ? (kugouNotLoggedIn
                   ? QStringLiteral("该歌曲需要 VIP，请登录酷狗或启用音源插件")
                   : QStringLiteral("该歌曲需要 VIP，可登录对应平台或启用音源插件"))
            : (kugouNotLoggedIn
                   ? QStringLiteral("暂无可用播放地址，可登录酷狗或启用音源插件")
                   : QStringLiteral("该歌曲受版权限制，可启用音源插件后重试"));
    qDebug() << "[api] 无法播放:" << message << "hash:" << hash.left(8);
    emit playFailed(m_qualityCache->baseOf(hash, source), source);
    emit warned(message, 2);
}

void PlaybackCoordinator::finishDownloads(const MediaKey &key, const QVariantList &lyrics,
                                          const QVariantList &translate)
{
    const auto pending = m_pendingDownloads.take(key);
    for (QVariantMap meta : pending.downloads) {
        meta.insert("lyrics", lyrics);
        meta.insert("translate", translate);
        const QString fileName = meta.value("fileName").toString();
        emit downloadRequested(meta.value("url").toString(), fileName, meta);
        emit warned(QStringLiteral("已添加下载: ") + fileName, 1);
    }
}

void PlaybackCoordinator::handleLyricInfo(const QVariantMap &data, int source)
{
    const QString hash = data.value("hash").toString();
    if (hash.isEmpty())
        return;

    const MediaKey key{source, hash};
    const bool failed = data.contains("error");
    const QVariantList lyrics = failed ? QVariantList{} : data.value("info").toList();
    const QVariantList translate = failed ? QVariantList{} : data.value("translate").toList();

    // 一个响应可能同时满足播放、文件搜词和多个下载请求。
    finishDownloads(key, lyrics, translate);
    const auto local = m_pendingLocalLyrics.take(key);
    if (!local.filePath.isEmpty()) {
        if (lyrics.isEmpty())
            emit localLyricsFailed(local.filePath);
        else
            emit localLyricsReady(local.filePath, lyrics, translate);
    }

    if (m_playLyrics != key)
        return;
    m_playLyrics = {};
    if (failed) {
        emit warned(QStringLiteral("歌词加载失败，请检查网络后重试"), 0);
        return;
    }

    emit lyricsReady(lyrics.isEmpty() ? placeholderLyrics() : lyrics, translate);
    if (source == ApiSource::Bilibili && hash == m_biliTrack.hash && lyrics.isEmpty())
        findOnlineLyrics(m_biliTrack.title, m_biliTrack.artist, m_biliTrack.duration);
}

void PlaybackCoordinator::findLocalLyrics(const QString &filePath, const QString &title,
                                          const QString &artist, int duration, int source)
{
    const QString cleanTitle = title.trimmed();
    if (filePath.trimmed().isEmpty() || cleanTitle.isEmpty()) {
        emit localLyricsFailed(filePath);
        return;
    }

    const int resolved = resolveSource(source);
    LyricSearch request;
    request.filePath = filePath;
    request.title = cleanTitle;
    request.artist = artist.trimmed();
    request.duration = duration;
    m_localLyricSearches.insert(resolved, request);

    emit searchRequested(ApiAction::SearchLyrics,
                         QVariantMap{{ApiArg::Keyword, keywordOf(request.title, request.artist)},
                                     {ApiArg::Type, 0},
                                     {ApiArg::Page, 1},
                                     {ApiArg::PageSize, 10}},
                         resolved);
}

void PlaybackCoordinator::findOnlineLyrics(const QString &title, const QString &artist,
                                           int duration)
{
    const QString cleanTitle = title.trimmed();
    if (cleanTitle.isEmpty())
        return;

    LyricSearch request;
    request.title = cleanTitle;
    request.artist = artist.trimmed();
    request.duration = duration;

    const int source = ApiSource::Kugou; // 历史回退源：酷狗
    request.playGeneration = m_playGeneration;
    m_onlineLyricSearches.insert(source, request);
    emit searchRequested(ApiAction::SearchLyrics,
                         QVariantMap{{ApiArg::Keyword, keywordOf(request.title, request.artist)},
                                     {ApiArg::Type, 0},
                                     {ApiArg::Page, 1},
                                     {ApiArg::PageSize, 10}},
                         source);
}

void PlaybackCoordinator::handleLyricSearchResult(const QVariant &info, int source, bool failed)
{
    const auto localIt = m_localLyricSearches.find(source);
    const auto onlineIt = m_onlineLyricSearches.find(source);
    const bool localLookup = localIt != m_localLyricSearches.end();
    if (!localLookup && onlineIt == m_onlineLyricSearches.end())
        return;

    const LyricSearch request = localLookup ? localIt.value() : onlineIt.value();
    if (localLookup)
        m_localLyricSearches.erase(localIt);
    else
        m_onlineLyricSearches.erase(onlineIt);

    if (!localLookup && request.playGeneration != m_playGeneration)
        return;

    if (failed) {
        if (!request.filePath.isEmpty())
            emit localLyricsFailed(request.filePath);
        return;
    }

    const QVariantList songs = ApiCommon::normalizeList(info);
    QVariantMap best;
    int bestScore = -1;
    for (const QVariant &value : songs) {
        const QVariantMap candidate = value.toMap();
        const QString title = candidate.value(ApiCommon::kTitle).toString();
        const QString artist = candidate.value(ApiCommon::kArtist).toString();
        int score = 0;
        if (title.compare(request.title, Qt::CaseInsensitive) == 0) {
            score += 4;
        } else if (title.contains(request.title, Qt::CaseInsensitive)
                   || request.title.contains(title, Qt::CaseInsensitive)) {
            score += 2;
        }
        if (!request.artist.isEmpty()
            && (artist.contains(request.artist, Qt::CaseInsensitive)
                || request.artist.contains(artist, Qt::CaseInsensitive))) {
            score += 2;
        }
        if (!candidate.value(ApiCommon::kHash).toString().isEmpty())
            score += 1;
        if (score > bestScore) {
            bestScore = score;
            best = candidate;
        }
    }

    const QString hash = best.value(ApiCommon::kHash).toString();
    if (hash.isEmpty()) {
        if (!request.filePath.isEmpty())
            emit localLyricsFailed(request.filePath);
        return;
    }
    if (!request.filePath.isEmpty()) {
        if (m_pendingLocalLyrics.size() > 32)
            m_pendingLocalLyrics.clear();
        m_pendingLocalLyrics.insert({source, hash}, request);
    } else {
        expectPlaybackLyrics(hash, source);
    }
    emit lyricRequested(hash, request.duration, source);
}

void PlaybackCoordinator::readLocalLyricsAsync(const QString &filePath, const QString &title,
                                               const QString &artist, int duration,
                                               bool allowOnlineSearch)
{
    if (filePath.trimmed().isEmpty()) {
        emit localLyricsFailed(filePath);
        return;
    }

    const int generation = ++m_localLyricsGeneration;

    auto *watcher = new QFutureWatcher<QVariantMap>(this);
    connect(watcher, &QFutureWatcher<QVariantMap>::finished, this,
            [this, watcher, generation, filePath, title, artist, duration, allowOnlineSearch]() {
                const QVariantMap result = watcher->result();
                watcher->deleteLater();

                if (generation != m_localLyricsGeneration)
                    return;

                const QVariantList lyrics = result.value("lyrics").toList();
                if (result.value("found").toBool() && !lyrics.isEmpty()) {
                    emit localLyricsReady(filePath, lyrics,
                                          result.value("translate").toList());
                    if (result.value("source").toString()
                        == QLatin1String("embedded-sylt")) {
                        findLocalLyrics(filePath, title, artist, duration);
                    }
                } else if (allowOnlineSearch) {
                    findLocalLyrics(filePath, title, artist, duration);
                }
            });
    watcher->setFuture(QtConcurrent::run(&LocalLyricsReader::read, filePath));
}
