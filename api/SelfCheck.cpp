// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "SelfCheck.h"

#include "ApiActions.h"
#include "ApiCommon.h"
#include "ApiResultRouter.h"
#include "DbService.h"
#include "LyricTimeline.h"
#include "MusicSource.h"
#include "OnlineListModel.h"
#include "PlaybackCoordinator.h"
#include "PlaybackCursor.h"
#include "QualityHashCache.h"
#include "SearchRequests.h"
#include "audio/AudioDsp.h"
#include "audio/FfmpegDecoder.h"
#include "module/StreamCacheManager.h"
#include "playback/PlaybackHistory.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QMetaObject>
#include <QModelIndex>
#include <QSet>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QtEndian>

#include <cmath>
#include <vector>

namespace {

class Report
{
public:
    void check(bool ok, const QString &name, const QString &detail = QString())
    {
        if (ok) {
            ++passed;
            return;
        }
        ++failed;
        issues.append(detail.isEmpty() ? name : name + ": " + detail);
    }

    int passed = 0;
    int failed = 0;
    QStringList issues;
};

class ProbeSource : public MusicSource
{
public:
    ProbeSource() : MusicSource(9999) {}
    QString sourceName() const override { return "probe"; }

protected:
    void onSearchSongs(const QString &keyword, int type, int page, int pageSize) override
    {
        deliver(ApiAction::SearchSongs,
                QVariantMap{{"keyword", keyword},
                            {"type", type},
                            {"page", page},
                            {"pageSize", pageSize}},
                9999);
    }
};

void checkSourceList(const SelfCheckContext &context, Report &report)
{
    report.check(!context.sources.isEmpty(), "source list is empty");
    report.check(context.sourceIds.size() == context.sources.size(),
                 "sourceIds size mismatch");
    report.check(context.sourceNames.size() == context.sources.size(),
                 "sourceNames size mismatch");

    QSet<int> ids;
    QSet<int> declaredIds;
    for (const QVariant &value : context.sourceIds)
        declaredIds.insert(value.toInt());
    report.check(declaredIds.size() == context.sourceIds.size(),
                 "duplicate sourceIds");
    for (int i = 0; i < context.sources.size(); ++i) {
        const QVariantMap source = context.sources.at(i).toMap();
        const int id = source.value("id").toInt();
        const QString name = source.value("name").toString();
        report.check(id >= 0, "negative source id");
        report.check(!ids.contains(id), "duplicate source id", QString::number(id));
        report.check(!name.isEmpty(), "empty source name", QString::number(id));
        if (i < context.sourceNames.size())
            report.check(context.sourceNames.at(i) == name,
                         "source name mismatch", QString::number(id));
        ids.insert(id);
        report.check(declaredIds.contains(id), "sourceIds missing source",
                     QString::number(id));
        if (context.registry)
            report.check(context.registry->contains(id),
                         "source not registered", QString::number(id));
    }
    report.check(ids == declaredIds, "sourceIds/source list mismatch");

    if (context.registry) {
        for (int builtin : {ApiSource::Kugou, ApiSource::Netease, ApiSource::Bilibili,
                            ApiSource::QQMusic, ApiSource::Spotify, ApiSource::AppleMusic})
            report.check(context.registry->source(builtin) != nullptr,
                         "builtin source missing", QString::number(builtin));
        if (auto *source = context.registry->source(ApiSource::Spotify))
            report.check(source->sourceName() == "Spotify", "spotify source name");
        if (auto *source = context.registry->source(ApiSource::AppleMusic))
            report.check(source->sourceName() == "Apple Music", "apple source name");

        if (context.currentSource >= 0 && context.currentSource < ApiSource::PluginBase)
            report.check(context.registry->contains(context.currentSource),
                         "current source not registered",
                         QString::number(context.currentSource));
    }

    for (const QVariant &value : context.plugins) {
        const QVariantMap plugin = value.toMap();
        const int id = plugin.value("id").toInt();
        report.check(id >= ApiSource::PluginBase, "invalid plugin id",
                     QString::number(id));
        report.check(!ApiSource::isBuiltin(id), "plugin id collides with builtin",
                     QString::number(id));
        report.check(context.registry && context.registry->contains(id),
                     "plugin id not registered", QString::number(id));
    }

    report.check(context.pendingRequests >= 0, "negative pending request count");
    report.check(context.lyricTimesSorted, "lyric timeline is not sorted");
}

void checkNormalization(Report &report)
{
    const QVariantMap item = ApiCommon::normalizeItem(
        QVariantMap{{"name", "title"},
                    {"singer", "artist"},
                    {"pic", "cover"},
                    {"id", "hash"}});
    report.check(item.value(ApiCommon::kTitle).toString() == "title",
                 "normalize title");
    report.check(item.value(ApiCommon::kArtist).toString() == "artist",
                 "normalize artist");
    report.check(item.value(ApiCommon::kCover).toString() == "cover",
                 "normalize cover");
    report.check(item.value(ApiCommon::kHash).toString() == "hash",
                 "normalize hash");
    report.check(item.value(ApiCommon::kHashHq).toString() == "hash",
                 "normalize hashhq fallback");
}

void checkModel(Report &report)
{
    OnlineListModel model;
    model.append(QVariantList{
        QVariantMap{{"title", "a"},
                    {"hash", "h1"},
                    {"extra", "x"}},
        QVariantMap{{"title", "b"},
                    {"artist", "c"}}
    });
    report.check(model.rowCount() == 2, "model append count");
    const auto roles = model.roleNames();
    const int titleRole = roles.key(QByteArrayLiteral("title"));
    report.check(titleRole > 0, "model title role missing");
    report.check(model.data(model.index(1), titleRole).toString() == "b",
                 "model data lookup");
    report.check(model.get(0).value("extra").toString() == "x",
                 "model dynamic column");
    model.remove(0, 1);
    report.check(model.rowCount() == 1, "model remove count");
    model.clear();
    report.check(model.rowCount() == 0, "model clear count");
}

void checkRouter(const SelfCheckContext &context, Report &report)
{
    if (!context.qualityCache) {
        report.check(false, "quality cache missing");
        return;
    }

    OnlineListModel songs;
    OnlineListModel menu;
    OnlineListModel comments;
    OnlineModels models;
    models.playlistSongs = &songs;
    models.playlistMenu = &menu;
    models.comments = &comments;

    ApiResultRouter router(models, context.qualityCache);
    router.setSongFilter(1);

    bool hasMore = false;
    QObject::connect(&router, &ApiResultRouter::commentsHasMoreChanged,
                     [&hasMore](bool value) { hasMore = value; });

    const QVariantList tracks{
        QVariantMap{{"title", "free"},
                    {"hash", "free-hash"},
                    {"paytype", ApiCommon::kPaytypeFree}},
        QVariantMap{{"title", "vip"},
                    {"hash", "vip-hash"},
                    {"paytype", ApiCommon::kPaytypePaid}}
    };
    report.check(router.route(ApiAction::PlaylistSongs,
                              QVariantMap{{"info", tracks}}, 0),
                 "router playlist route");
    report.check(songs.rowCount() == 1, "router paytype filter",
                 QString::number(songs.rowCount()));

    router.route(ApiAction::PlaylistMenu,
                 QVariantMap{{"info", QVariantList{
                     QVariantMap{{"title", "menu"},
                                 {"category", "cat"},
                                 {"id", 7}}}}},
                 0);
    report.check(menu.rowCount() == 1, "router menu size");
    report.check(menu.rowCount() == 0
                     || menu.get(0).value("id").toInt() == 7,
                 "router menu id");

    router.route(ApiAction::Comments,
                 QVariantMap{{"info", QVariantList{
                     QVariantMap{{"user", "u"},
                                 {"content", "c"}}}},
                             {"hasMore", true}},
                 0);
    report.check(comments.rowCount() == 1, "router comments count");
    report.check(hasMore, "router comments hasMore");
    report.check(!router.route("unknownAction", {}, 0),
                 "router unknown action should fail");
}

void checkDispatch(Report &report)
{
    ProbeSource source;
    QString action;
    QVariantMap payload;
    int resultSource = -1;
    QObject::connect(&source, &MusicSource::resultReady,
                     [&](const QString &value, const QVariant &data, int id) {
                         action = value;
                         payload = data.toMap();
                         resultSource = id;
                     });

    source.request(9999, ApiAction::SearchSongs,
                   QVariantMap{{ApiArg::Keyword, "k"},
                               {ApiArg::Type, 1},
                               {ApiArg::Page, 2},
                               {ApiArg::PageSize, 9}});
    report.check(action == ApiAction::SearchSongs, "dispatch action");
    report.check(resultSource == 9999, "dispatch source");
    report.check(payload.value("keyword").toString() == "k",
                 "dispatch keyword");
    report.check(payload.value("page").toInt() == 2,
                 "dispatch page");

    action.clear();
    source.request(9999, "unknownAction", {});
    report.check(action == "unknownAction", "dispatch unknown action");
    report.check(payload.contains("error"),
                 "dispatch unknown should return error");
}

void checkLyrics(Report &report)
{
    report.check(LyricTimeline::indexAt({}, 0) == 0, "lyric empty");
    const QList<qlonglong> times{100, 200, 300};
    report.check(LyricTimeline::indexAt(times, -1) == 0, "lyric before first");
    report.check(LyricTimeline::indexAt(times, 100) == 0, "lyric first");
    report.check(LyricTimeline::indexAt(times, 150) == 0, "lyric between");
    report.check(LyricTimeline::indexAt(times, 200) == 1, "lyric second");
    report.check(LyricTimeline::indexAt(times, 999) == 2, "lyric last");
}

QVector<QueueTrack> cursorTracks(int count)
{
    QVector<QueueTrack> tracks;
    tracks.reserve(count);
    for (int i = 0; i < count; ++i) {
        QueueTrack track;
        track.name = QStringLiteral("t%1").arg(i);
        track.path = QStringLiteral("/tmp/selfcheck/%1.flac").arg(i);
        tracks.append(track);
    }
    return tracks;
}

void checkFfmpegDecoder(Report &report)
{
    constexpr int inputRate = 8000;
    constexpr int inputSamples = inputRate; // 1 秒
    QByteArray pcm(inputSamples * 2, '\0');
    for (int i = 0; i < inputSamples; ++i) {
        const qint16 sample = qint16(qRound(12000.0 * qSin(2.0 * 3.141592653589793 * 440.0 * i / inputRate)));
        qToLittleEndian(sample, pcm.data() + i * 2);
    }
    QByteArray wav("RIFF");
    auto put32 = [&wav](quint32 v) {
        char b[4];
        qToLittleEndian(v, b);
        wav.append(b, 4);
    };
    auto put16 = [&wav](quint16 v) {
        char b[2];
        qToLittleEndian(v, b);
        wav.append(b, 2);
    };
    put32(36u + quint32(pcm.size()));
    wav.append("WAVEfmt ");
    put32(16);
    put16(1);            // PCM
    put16(1);            // mono
    put32(inputRate);
    put32(inputRate * 2); // byte rate
    put16(2);            // block align
    put16(16);           // bits per sample
    wav.append("data");
    put32(quint32(pcm.size()));
    wav.append(pcm);

    QTemporaryFile file(QDir::tempPath() + QStringLiteral("/quemusic-selfcheck-XXXXXX.wav"));
    if (!file.open()) {
        report.check(false, "ffmpeg decoder: temp file", file.errorString());
        return;
    }
    file.write(wav);
    file.flush();

    FfmpegDecoder decoder;
    QString error;
    const bool opened = decoder.open(file.fileName(), &error);
    report.check(opened, "ffmpeg decoder open", error);
    if (!opened)
        return;
    decoder.setTargetFormat(48000, 2);

    std::vector<float> buffer(1024 * 2);
    qint64 frames = 0;
    bool earlyEnd = false;
    for (int guard = 0; guard < 10000; ++guard) {
        const int got = decoder.readFrames(buffer.data(), 1024);
        if (got < 0) {
            report.check(false, "ffmpeg decoder read", QStringLiteral("returned -1"));
            return;
        }
        if (got == 0)
            break;
        frames += got;
        if (frames < 40000 && decoder.atEnd())
            earlyEnd = true;
    }
    report.check(!earlyEnd, "ffmpeg decoder natural end waits for all frames");
    report.check(frames > 47000 && frames < 49000,
                 "ffmpeg decoder duration", QStringLiteral("frames=%1").arg(frames));
    report.check(decoder.atEnd(), "ffmpeg decoder reports true EOF");

    decoder.seekTo(0);
    report.check(!decoder.atEnd(), "ffmpeg decoder seek clears EOF");
    report.check(decoder.readFrames(buffer.data(), 1024) > 0, "ffmpeg decoder read after seek");
}

void checkStreamCache(Report &report)
{
    QTemporaryDir tmp;
    report.check(tmp.isValid(), "stream cache temporary directory");
    if (!tmp.isValid())
        return;

    StreamCacheManager cache;
    cache.setCacheDir(tmp.path());
    const auto seed = [](const QString &path, int size) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.resize(size);
    };
    const auto key = [](const QByteArray &id) {
        return QString::fromLatin1(QCryptographicHash::hash("id:" + id, QCryptographicHash::Sha1).toHex());
    };
    const QString music = tmp.filePath("original.wav");
    const QString other = tmp.filePath("other.part");
    const QString track = tmp.filePath(key("track") + ".mp3");
    const QString partial = tmp.filePath(key("skipped") + ".part");
    if (!seed(music, 128) || !seed(other, 64) || !seed(track, 16) || !seed(partial, 32)) {
        report.check(false, "stream cache seed files");
        return;
    }

    report.check(cache.cacheUsageBytes() == 48, "stream cache counts only managed files");
    cache.setLimitBytes(16);
    // 命中预置文件，不依赖外部音源。
    const QUrl url(QStringLiteral("http://127.0.0.1:1/track.mp3"));
    auto *first = cache.obtain(url, {}, "track");
    auto *second = cache.obtain(url, {}, "track");
    report.check(first && first == second && first->complete(), "stream cache shared active hit");
    report.check(!QFile::exists(partial) && QFile::exists(music) && QFile::exists(other),
                 "stream cache evicts only idle cache entries");
    report.check(cache.clearCache(), "stream cache clear");
    cache.release(first);
    report.check(QFile::exists(track), "stream cache keeps active file");
    cache.release(second);
    report.check(!QFile::exists(track) && QFile::exists(music) && QFile::exists(other),
                 "stream cache deferred clear preserves unrelated files");

    if (!seed(track, 8)) {
        report.check(false, "stream cache replace file");
        return;
    }
    auto *again = cache.obtain(url, {}, "track");
    report.check(again && again->complete() && again->totalBytes() == 8,
                 "stream cache rechecks disk after release");
    cache.release(again);
    report.check(cache.clearCache() && !QFile::exists(track) && QFile::exists(music)
                 && QFile::exists(other), "stream cache clears only owned files");
}

void checkSearchRequests(Report &report)
{
    SearchRequests requests;
    const auto args = [](const QString &keyword, int page = 1) {
        return QVariantMap{{ApiArg::Keyword, keyword}, {ApiArg::Page, page}};
    };
    report.check(requests.submit(ApiAction::SearchSongs, args("old"), 0).has_value(),
                 "dispatch initial search");
    report.check(!requests.submit(ApiAction::SearchSongs, args("latest"), 0),
                 "serialize searches for the same provider and action");
    const auto old = requests.complete(ApiAction::SearchSongs, 0);
    report.check(old && !old->current && old->followUp
                 && old->followUp->args.value(ApiArg::Keyword).toString() == QLatin1String("latest"),
                 "discard old results and dispatch latest search");

    report.check(requests.submit(ApiAction::SearchMvs, args("latest"), 0).has_value(),
                 "new search tab can dispatch while old tab is pending");
    const auto mv = requests.complete(ApiAction::SearchMvs, 0);
    const auto song = requests.complete(ApiAction::SearchSongs, 0);
    report.check(mv && mv->current && song && !song->current,
                 "song results cannot arrive in an active MV search");
    report.check(!requests.submit(ApiAction::SearchMvs, args("old", 2), 0)
                 && requests.submit(ApiAction::SearchMvs, args("latest", 2), 0),
                 "pagination belongs to the active query");
}

void checkFavoritesSchema(Report &report)
{
    const QString connection = QStringLiteral("selfcheck_favorites_schema");
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(QStringLiteral(":memory:"));
        const bool opened = db.open();
        QSqlQuery query(db);
        // 模拟升级前的收藏表和一条具有收藏夹与时间的原始记录。
        const bool seeded = opened && query.exec(QStringLiteral(
            "CREATE TABLE favorites (id TEXT NOT NULL, title TEXT NOT NULL,"
            "artist TEXT, cover TEXT, source INTEGER NOT NULL, duration INTEGER DEFAULT 0,"
            "type TEXT NOT NULL, folder_id INTEGER, created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "PRIMARY KEY (type, id))"))
            && query.exec(QStringLiteral(
                "INSERT INTO favorites VALUES ('123','Original','Artist','cover',1,12,"
                "'song',42,'2026-01-02 03:04:05')"));
        report.check(seeded, "seed legacy favorites schema");
        if (seeded) {
            DbService::ensureSchema(db);
            DbService::ensureSchema(db);
            report.check(query.exec(QStringLiteral(
                "SELECT 1 FROM favorites WHERE id='123' AND type='song' AND source=1 "
                "AND title='Original' AND artist='Artist' AND cover='cover' AND duration=12 "
                "AND folder_id=42 AND created_at='2026-01-02 03:04:05'")) && query.next(),
                "migration keeps original favorite fields");
            query.finish();
            report.check(query.exec(QStringLiteral(
                "INSERT INTO favorites (id,title,source,type) VALUES ('123','Other',5,'song')")),
                "same favorite ID from a second source can be inserted");
            report.check(!query.exec(QStringLiteral(
                "INSERT INTO favorites (id,title,source,type) VALUES ('123','Duplicate',1,'song')")),
                "same favorite ID from the same source remains unique");
        }
    }
    QSqlDatabase::removeDatabase(connection);
}

void checkHistorySource(Report &report)
{
    PlaybackHistory history;
    const HistoryEntry first{"Original", "", "123", "", ApiSource::Netease};
    const HistoryEntry other{"Other", "", "123", "", ApiSource::AppleMusic};
    history.applyRemoteAdd(first);
    history.applyRemoteAdd(other);
    history.applyRemoteAdd(first);
    report.check(history.rowCount() == 2, "history keeps shared IDs across sources");
    report.check(history.get(0).value(QStringLiteral("source")).toInt() == first.source,
                 "history moves only the matching source to the front");
}

void checkAudioDspLimiter(Report &report)
{
    AudioDsp dsp;
    dsp.prepare(48000.0);
    dsp.setLimiter(true, -12.0);
    std::vector<float> samples(4096, 1.0f);
    dsp.process(samples.data(), int(samples.size()), 1);
    report.check(samples.back() < 0.4f, "dsp limiter threshold applies",
                 QStringLiteral("sample=%1").arg(samples.back()));
}

void checkPlaybackCursor(Report &report)
{
    // 列表模式：上一首/下一首按队列下标走
    {
        PlaybackCursor cursor;
        cursor.setTracks(cursorTracks(5));
        cursor.setCycle(PlaybackCursor::List);
        cursor.setIndex(0);
        report.check(cursor.takeManual(false) == 1, "cursor list next");
        report.check(cursor.takePrevious() == 0, "cursor list previous");
    }

    // 随机模式：手动「下一首」也要换一首，不能原地不动
    {
        PlaybackCursor cursor;
        cursor.setTracks(cursorTracks(20));
        cursor.setCycle(PlaybackCursor::Shuffle);
        cursor.setIndex(7);
        for (int i = 0; i < 8; ++i) {
            const int before = cursor.index();
            const int next = cursor.takeManual(true);
            report.check(next >= 0 && next < 20 && next != before,
                         "cursor shuffle manual next", QString::number(i));
        }
    }

    // 随机模式：连续切歌后「上一首」按实际播放顺序回退
    {
        PlaybackCursor cursor;
        cursor.setTracks(cursorTracks(30));
        cursor.setCycle(PlaybackCursor::Shuffle);
        cursor.setIndex(3);
        QVector<int> played;
        played.append(3);
        for (int i = 0; i < 4; ++i)
            played.append(cursor.takeManual(true));
        report.check(cursor.takePrevious() == played.at(3), "cursor shuffle previous 1");
        report.check(cursor.takePrevious() == played.at(2), "cursor shuffle previous 2");
        report.check(cursor.takePrevious() == played.at(1), "cursor shuffle previous 3");
    }

    // 随机模式：上一首不能退到队列里的前一个下标
    {
        PlaybackCursor cursor;
        cursor.setTracks(cursorTracks(30));
        cursor.setCycle(PlaybackCursor::Shuffle);
        cursor.setIndex(10);
        cursor.takeManual(true);
        report.check(cursor.takePrevious() == 10, "cursor shuffle previous returns played track");
    }

    // 播放顺序最多保留 100 条，用完之后退回队列下标
    {
        PlaybackCursor cursor;
        cursor.setTracks(cursorTracks(200));
        cursor.setCycle(PlaybackCursor::Shuffle);
        cursor.setIndex(0);
        for (int i = 0; i < 150; ++i)
            cursor.takeManual(true);
        for (int i = 0; i < PlaybackCursor::kMaxPlayed; ++i)
            cursor.takePrevious();
        const int before = cursor.index();
        const int expected = before > 0 ? before - 1 : 199;
        report.check(cursor.takePrevious() == expected,
                     "cursor played history capped at 100");
    }

    // 单曲循环：上一首仍按队列下标走
    {
        PlaybackCursor cursor;
        cursor.setTracks(cursorTracks(5));
        cursor.setCycle(PlaybackCursor::One);
        cursor.setIndex(3);
        report.check(cursor.takePrevious() == 2, "cursor repeat-one previous");
    }
}

void checkPlaybackRequests(QualityHashCache *cache, Report &report)
{
    if (!cache)
        return;

    PlaybackCoordinator coordinator(cache);
    QStringList played;
    QStringList downloads;
    QStringList shownLyrics;
    int failures = 0;
    QObject::connect(&coordinator, &PlaybackCoordinator::urlplay, &coordinator,
                     [&](auto, auto, auto, auto, auto, const QString &hash, int) { played.append(hash); });
    QObject::connect(&coordinator, &PlaybackCoordinator::downloadRequested, &coordinator,
                     [&](auto, const QString &name, auto) { downloads.append(name); });
    QObject::connect(&coordinator, &PlaybackCoordinator::lyricsReady, &coordinator,
                     [&](const QVariantList &lyrics, auto) {
                         shownLyrics.append(lyrics.value(0).toMap().value("text").toString());
                     });
    QObject::connect(&coordinator, &PlaybackCoordinator::playFailed, &coordinator,
                     [&](auto, int) { ++failures; });

    const int source = ApiSource::Netease;
    auto info = [](const QString &hash, int type, bool available = true) {
        return QVariantMap{{"hash", hash}, {"type", type}, {"fileName", hash},
                           {"url", available ? QStringLiteral("file:///sample.mp3") : QString()}};
    };
    auto lyrics = [](const QString &hash) {
        return QVariantMap{{"hash", hash}, {"info", QVariantList{QVariantMap{{"text", hash}}}}};
    };

    coordinator.beginPlay("playing", source);
    coordinator.handleMusicInfo(info("playing", 0), source);
    coordinator.handleMusicInfo(info("playing", 1, false), source);
    coordinator.handleLyricInfo(lyrics("playing"), source);
    for (int i = 0; i < 34; ++i)
        coordinator.handleMusicInfo(info(QString::number(i), 1), source);
    for (int i = 0; i < 34; ++i)
        coordinator.handleLyricInfo(lyrics(QString::number(i)), source);
    report.check(shownLyrics == QStringList{"playing"}, "download lyrics stay off playback");
    report.check(failures == 0, "download failure stays off playback");
    report.check(downloads.size() == 34, "delayed lyrics preserve all download tasks");

    coordinator.expectPlaybackLyrics("shared", source);
    coordinator.handleMusicInfo(info("shared", 1), source);
    coordinator.handleLyricInfo(lyrics("shared"), ApiSource::Spotify);
    coordinator.beginPlay("next", source);
    report.check(downloads.size() == 34, "download lyrics match source");
    coordinator.handleLyricInfo(lyrics("shared"), source);
    report.check(downloads.size() == 35 && shownLyrics == QStringList{"playing"},
                 "expired playback lyrics still finish matching download");

    const int plugin = ApiSource::PluginBase;
    coordinator.setSourcePlugins({plugin, plugin + 1});
    auto pluginResult = info("same-track", 0);
    const int expired = coordinator.beginPlay("same-track", source);
    coordinator.handleMusicInfo(info("same-track", 0, false), source);
    coordinator.invalidate();
    const int active = coordinator.beginPlay("same-track", source);
    coordinator.handleMusicInfo(info("same-track", 0, false), source);
    pluginResult.insert(ApiArg::PlayRequest, expired);
    coordinator.handleMusicInfo(pluginResult, plugin);
    report.check(played.size() == 1, "stale plugin result for same song discarded");
    pluginResult.insert(ApiArg::PlayRequest, active);
    coordinator.handleMusicInfo(pluginResult, plugin);
    coordinator.handleMusicInfo(pluginResult, plugin + 1);
    report.check(played.size() == 2, "only one plugin result starts playback");

    coordinator.setSourcePlugins({});
    QObject::connect(&coordinator, &PlaybackCoordinator::lowQualityRequested, &coordinator,
                     [&coordinator](auto, int) { coordinator.expectPlayHash("standard"); });
    coordinator.beginPlay("high-quality", ApiSource::Kugou);
    coordinator.handleMusicInfo(info("high-quality", 0, false), ApiSource::Kugou);
    coordinator.handleMusicInfo(info("high-quality", 0), ApiSource::Kugou);
    coordinator.handleMusicInfo(info("standard", 0), ApiSource::Kugou);
    report.check(played.size() == 3 && played.last() == QStringLiteral("standard"),
                 "only current quality request can resolve playback");
}

void checkDatabaseMigration(Report &report)
{
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        report.check(false, "database migration test directory");
        return;
    }

    const QString target = tmp.filePath(QStringLiteral("target.db"));
    report.check(DbService::dbWritable(target) && !QFile::exists(target),
                 "writability probe leaves migration target unused");

    const QString seedConnection = QStringLiteral("selfcheck_migration_source");
    const QString source = tmp.filePath(QStringLiteral("source.db"));
    {
        auto seed = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), seedConnection);
        seed.setDatabaseName(source);
        const bool opened = seed.open();
        QSqlQuery query(seed);
        const bool written = opened && query.exec(QStringLiteral("PRAGMA journal_mode = WAL"))
                             && query.next() && query.value(0).toString() == QLatin1String("wal")
                             && query.exec(QStringLiteral("CREATE TABLE favorites (id INTEGER)"))
                             && query.exec(QStringLiteral("INSERT INTO favorites VALUES (42)"));
        report.check(written, "seed database migration with uncheckpointed WAL");
        if (written)
            report.check(DbService::migrateFrom(source, target), "migrate database snapshot");
    }
    QSqlDatabase::removeDatabase(seedConnection);

    const QString verifyConnection = QStringLiteral("selfcheck_migration_target");
    {
        auto copy = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), verifyConnection);
        copy.setDatabaseName(target);
        copy.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        const bool opened = copy.open();
        QSqlQuery query(copy);
        report.check(opened && query.exec(QStringLiteral("SELECT id FROM favorites"))
                         && query.next() && query.value(0).toInt() == 42,
                     "migration retains data from WAL");
    }
    QSqlDatabase::removeDatabase(verifyConnection);
}

} // namespace

QVariantMap ApiSelfCheck::run(const SelfCheckContext &context)
{
    QElapsedTimer timer;
    timer.start();

    Report report;
    checkSourceList(context, report);
    checkNormalization(report);
    checkModel(report);
    checkRouter(context, report);
    checkDispatch(report);
    checkLyrics(report);
    checkFfmpegDecoder(report);
    checkStreamCache(report);
    checkSearchRequests(report);
    checkFavoritesSchema(report);
    checkHistorySource(report);
    checkAudioDspLimiter(report);
    checkPlaybackCursor(report);
    checkPlaybackRequests(context.qualityCache, report);
    checkDatabaseMigration(report);

    if (context.qualityCache) {
        const QString probe = "__quemusic_selfcheck__";
        for (int quality = 0; quality <= 3; ++quality)
            report.check(context.qualityCache->resolve(probe, quality) == probe,
                         "quality cache passthrough");
        report.check(context.qualityCache->baseOf(probe, ApiSource::Kugou) == probe,
                     "quality cache base passthrough");
    } else {
        report.check(false, "quality cache missing");
    }

    QVariantMap result;
    result.insert("ok", report.failed == 0);
    result.insert("passed", report.passed);
    result.insert("failed", report.failed);
    result.insert("issues", report.issues);
    result.insert("elapsedMs", int(timer.elapsed()));
    return result;
}
