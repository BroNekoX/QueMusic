// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2025-2026 QueMusic Contributors
#include "CoverHelper.h"
#include "MediaSidecar.h"
#include "DbService.h"
#include "Config.h"

#include <QtConcurrent/QtConcurrentRun>

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHash>
#include <QImage>
#include <QMultiMap>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSqlError>
#include <QSqlQuery>
#include <QUrl>

#include <fileref.h>
#include <tag.h>
#include <mpegfile.h>
#include <id3v2tag.h>
#include <attachedpictureframe.h>
#include <flacfile.h>
#include <flacpicture.h>
#include <mp4file.h>
#include <mp4tag.h>
#include <mp4coverart.h>
#include <tpropertymap.h>

namespace {

QString metadataCacheKey(const QFileInfo &fi)
{
    const QByteArray seed = (fi.absoluteFilePath() + QLatin1Char('@')
                             + QString::number(fi.lastModified().toMSecsSinceEpoch()))
                                .toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(seed, QCryptographicHash::Sha1).toHex());
}

// 旧版带尺寸后缀的缓存名，如 cover-<sha1>-64.jpg
const QRegularExpression kSizedCoverName(
    QStringLiteral("^cover-[0-9a-f]{40}-\\d+\\.(?:jpg|png)$"));

const QRegularExpression kCoverName(
    QStringLiteral("^cover-[0-9a-f]{40}(?:-\\d+)?\\.(?:jpg|png)$"));

bool isCoverCacheDir(const QString &path)
{
    const QFileInfo dir(path);
    return QDir::isAbsolutePath(path) && dir.isDir() && dir.isReadable()
           && !dir.isSymLink() && !dir.isJunction()
           && dir.fileName() == QLatin1String("QueMusic-CoverCache");
}

QString coverCacheDirFor(const QString &folder)
{
    const QString base = folder.isEmpty() ? DbService::cacheDir() : folder;
    if (!QDir::isAbsolutePath(base))
        return {};
    return QDir(base).filePath(QStringLiteral("QueMusic-CoverCache"));
}

QFileInfoList coverCacheFiles(const QString &path)
{
    QFileInfoList result;
    if (!isCoverCacheDir(path))
        return result;
    for (const QFileInfo &file : QDir(path).entryInfoList(QDir::Files | QDir::NoSymLinks)) {
        if (kCoverName.match(file.fileName()).hasMatch())
            result.append(file);
    }
    return result;
}

// TagLib 字符串统一转 UTF-8，避免中文乱码
QString tagToQString(const TagLib::String &value)
{
    return value.isEmpty() ? QString() : QString::fromUtf8(value.toCString(true));
}

QString jsonFirst(const QJsonObject &object, std::initializer_list<const char *> keys)
{
    for (const char *key : keys) {
        const QString value = object.value(QLatin1String(key)).toString().trimmed();
        if (!value.isEmpty())
            return value;
    }
    return QString();
}

QString propertyFirst(const TagLib::PropertyMap &properties, std::initializer_list<const char *> keys)
{
    for (const char *key : keys) {
        for (const TagLib::String &value : properties.value(key)) {
            const QString text = tagToQString(value);
            if (!text.isEmpty())
                return text;
        }
    }
    return QString();
}

// file:/// 形式的 URL 还原成本地路径；本身已是路径时原样返回
QString localPathFromSource(const QString &sourcePath)
{
    const QUrl url(sourcePath);
    return url.isLocalFile() ? url.toLocalFile() : sourcePath;
}

} // namespace

CoverHelper::CoverHelper(QObject *parent)
    : QObject(parent)
{
}

QString CoverHelper::cacheDir()
{
    return coverCacheDirFor(Config::instance()->cacheUrl());
}

bool CoverHelper::selectCacheFolder(const QUrl &folder)
{
    const QString path = folder.toLocalFile();
    if (!QDir::isAbsolutePath(path) || !QFileInfo(path).isDir())
        return false;

    const QString storage = coverCacheDirFor(path);
    const QFileInfo dir(storage);
    if (dir.isSymLink() || dir.isJunction() || !QDir().mkpath(storage)
        || !isCoverCacheDir(storage) || !QFileInfo(storage).isWritable())
        return false;

    Config::instance()->set_cacheUrl(QDir::cleanPath(path));
    return true;
}

QString CoverHelper::findLocalCover(const QString &sourcePath)
{
    if (sourcePath.isEmpty())
        return QString();

    const QString localPath = localPathFromSource(sourcePath);

    const QFileInfo fi(localPath);
    if (!fi.isFile())
        return QString();

    const QDir dir = fi.absoluteDir();

    // 探测顺序：同名 -> cover/folder/AlbumArt
    const QStringList names = { fi.completeBaseName(), QStringLiteral("cover"),
                                QStringLiteral("folder"), QStringLiteral("AlbumArt") };
    const QStringList extensions = { QStringLiteral("jpg"), QStringLiteral("jpeg"),
                                     QStringLiteral("png"), QStringLiteral("webp"),
                                     QStringLiteral("bmp"), QStringLiteral("gif") };

    // 先直接探测，命中就不枚举目录
    for (const QString &name : names) {
        for (const QString &ext : extensions) {
            const QString candidate = dir.filePath(name + QLatin1Char('.') + ext);
            if (QFileInfo(candidate).isFile())
                return QUrl::fromLocalFile(candidate).toString();
        }
    }

    // 大小写不敏感匹配
    const QStringList entries = dir.entryList(QDir::Files);
    if (entries.isEmpty())
        return QString();

    QHash<QString, QString> byLowerName;
    byLowerName.reserve(entries.size());
    for (const QString &entry : entries)
        byLowerName.insert(entry.toLower(), entry);

    for (const QString &name : names) {
        for (const QString &ext : extensions) {
            const auto it = byLowerName.constFind((name + QLatin1Char('.') + ext).toLower());
            if (it != byLowerName.constEnd())
                return QUrl::fromLocalFile(dir.filePath(it.value())).toString();
        }
    }

    return QString();
}

QString CoverHelper::readCoverFromTag(const QString &sourcePath, const QString &cacheDir,
                                      Metadata *metaOut, bool *failedOut,
                                      MediaSidecar::DirectoryIndex *sidecars)
{
    if (failedOut)
        *failedOut = false;
    const QString localPath = localPathFromSource(sourcePath);
    const QFileInfo fi(localPath);
    if (metaOut)
        *metaOut = Metadata();
    if (!fi.isFile()) {
        if (failedOut)
            *failedOut = true;   // 文件暂时不可用，留待重试
        return QString();
    }

    const QFileInfo dir(cacheDir);
    if (!QDir::isAbsolutePath(cacheDir) || dir.isSymLink() || dir.isJunction()
        || !QDir().mkpath(cacheDir) || !isCoverCacheDir(cacheDir)) {
        if (metaOut)
            *metaOut = readMetadata(fi, nullptr, sidecars);
        if (failedOut)
            *failedOut = true;
        return {};
    }

    // 一首歌只有一个封面缓存文件（JPEG，写不出去才退 PNG），与用途无关
    const QString base = cacheDir + QStringLiteral("/cover-") + metadataCacheKey(fi);
    const QString cachedJpg = base + QStringLiteral(".jpg");
    const QString cachedPng = base + QStringLiteral(".png");
    const bool hasJpg = QFileInfo::exists(cachedJpg);
    if (hasJpg || QFileInfo::exists(cachedPng)) {
        if (metaOut)
            *metaOut = readMetadata(fi, nullptr, sidecars);
        return QUrl::fromLocalFile(hasJpg ? cachedJpg : cachedPng).toString();
    }

    const QByteArray encodedPath = QFile::encodeName(localPath);
    TagLib::FileRef ref(encodedPath.constData());
    if (ref.isNull() || ref.file() == nullptr) {
        if (failedOut)
            *failedOut = true;
        return QString();
    }
    if (metaOut)
        *metaOut = readMetadata(fi, &ref, sidecars);

    TagLib::ByteVector coverData;

    if (auto *mpeg = dynamic_cast<TagLib::MPEG::File *>(ref.file())) {
        if (auto *id3v2 = mpeg->ID3v2Tag()) {
            const auto frames = id3v2->frameList("APIC");
            for (auto *frame : frames) {
                auto *pic = dynamic_cast<TagLib::ID3v2::AttachedPictureFrame *>(frame);
                if (!pic || pic->picture().isEmpty())
                    continue;
                if (pic->type() == TagLib::ID3v2::AttachedPictureFrame::FrontCover) {
                    coverData = pic->picture();
                    break;
                }
                if (coverData.isEmpty())
                    coverData = pic->picture();
            }
        }
    } else if (auto *flac = dynamic_cast<TagLib::FLAC::File *>(ref.file())) {
        const auto pictures = flac->pictureList();
        for (auto *pic : pictures) {
            if (!pic || pic->data().isEmpty())
                continue;
            if (pic->type() == TagLib::FLAC::Picture::FrontCover) {
                coverData = pic->data();
                break;
            }
            if (coverData.isEmpty())
                coverData = pic->data();
        }
    } else if (auto *mp4 = dynamic_cast<TagLib::MP4::File *>(ref.file())) {
        if (mp4->tag()) {
            const TagLib::MP4::CoverArtList covers = mp4->tag()->item("covr").toCoverArtList();
            for (const auto &cover : covers) {
                if (!cover.data().isEmpty()) {
                    coverData = cover.data();
                    break;
                }
            }
        }
    }

    if (coverData.isEmpty())   // 没有内嵌封面是常见情况，不值得刷日志，也不需要重试
        return QString();

    QImage image;
    image.loadFromData(QByteArray(coverData.data(), coverData.size()));
    if (image.isNull()) {
        qWarning() << "[cover] 内嵌封面解码失败:" << localPath;
        if (failedOut)
            *failedOut = true;
        return QString();
    }

    // 覆盖式缩放：短边不小于目标值，配合 QML 的 PreserveAspectCrop 不会被拉糊
    if (qMax(image.width(), image.height()) > kCoverSize)
        image = image.scaled(kCoverSize, kCoverSize, Qt::KeepAspectRatioByExpanding,
                             Qt::SmoothTransformation);
    // JPEG 没有 alpha 通道，带透明通道的封面先转 RGB，免得存出来发黑
    if (image.hasAlphaChannel())
        image = image.convertToFormat(QImage::Format_RGB32);

    QSaveFile out(cachedJpg);
    if (out.open(QIODevice::WriteOnly) && image.save(&out, "JPEG", 88) && out.commit())
        return QUrl::fromLocalFile(cachedJpg).toString();

    QSaveFile png(cachedPng);   // 构建里万一没有 JPEG 支持
    if (png.open(QIODevice::WriteOnly) && image.save(&png, "PNG") && png.commit())
        return QUrl::fromLocalFile(cachedPng).toString();

    qWarning() << "[cover] 封面缓存写入失败:" << cachedJpg;
    if (failedOut)
        *failedOut = true;
    return QString();
}

bool CoverHelper::isLegacyCover(const QString &coverUrl)
{
    if (coverUrl.isEmpty())
        return false;
    return kSizedCoverName.match(QFileInfo(QUrl(coverUrl).toLocalFile()).fileName()).hasMatch();
}

QString CoverHelper::findEmbeddedCover(const QString &sourcePath)
{
    const QString localPath = localPathFromSource(sourcePath);
    if (!QFileInfo(localPath).isFile())
        return QString();
    return readCoverFromTag(localPath, cacheDir());
}

QString CoverHelper::cachedCover(const QString &sourcePath) const
{
    const QFileInfo fi(localPathFromSource(sourcePath));
    if (!fi.isFile())
        return QString();
    const QString dir = cacheDir();
    if (!isCoverCacheDir(dir))
        return {};
    const QString base = dir + QStringLiteral("/cover-") + metadataCacheKey(fi);
    for (const QString &ext : {QStringLiteral(".jpg"), QStringLiteral(".png")}) {
        const QString path = base + ext;
        if (QFileInfo::exists(path))
            return QUrl::fromLocalFile(path).toString();
    }
    return QString();
}

void CoverHelper::findEmbeddedCoverAsync(const QString &sourcePath)
{
    const QString localPath = localPathFromSource(sourcePath);
    const QString cachePath = cacheDir();

    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, sourcePath]() {
        const QString coverUrl = watcher->result();
        watcher->deleteLater();
        // 空结果也要回传：QML 据此决定保留 json 封面还是回退占位图
        emit localCoverReady(sourcePath, coverUrl);
    });
    watcher->setFuture(QtConcurrent::run([localPath, cachePath]() {
        return readCoverFromTag(localPath, cachePath);
    }));
}

CoverHelper::Metadata CoverHelper::readMetadata(const QFileInfo &fileInfo, TagLib::FileRef *openRef,
                                                MediaSidecar::DirectoryIndex *sidecars)
{
    Metadata meta;

    // 同名.json:人工补全=>TAG
    QFile json(MediaSidecar::existingPath(fileInfo, QStringLiteral(".json"), sidecars));
    if (!json.fileName().isEmpty() && json.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(json.readAll());
        if (doc.isObject()) {
            const QJsonObject object = doc.object();
            meta.title = jsonFirst(object, { "title", "name", "TITLE" });
            meta.artist = jsonFirst(object, { "artist", "singer", "songer", "ARTIST" });
            const QJsonValue duration = object.value(QStringLiteral("duration"));
            meta.duration = duration.isString() ? duration.toString().toInt() : duration.toInt();
        }
    }

    if (!meta.title.isEmpty() && !meta.artist.isEmpty() && meta.duration > 0)
        return meta;

    Metadata fromTag;
    if (openRef) {
        fromTag = metadataFromTag(*openRef);
    } else {
        const QByteArray encodedPath = QFile::encodeName(fileInfo.absoluteFilePath());
        TagLib::FileRef ref(encodedPath.constData());
        fromTag = metadataFromTag(ref);
    }

    if (meta.title.isEmpty()) meta.title = fromTag.title;
    if (meta.artist.isEmpty()) meta.artist = fromTag.artist;
    if (meta.duration <= 0) meta.duration = fromTag.duration;
    return meta;
}

CoverHelper::Metadata CoverHelper::metadataFromTag(TagLib::FileRef &ref)
{
    Metadata meta;
    if (ref.isNull() || ref.file() == nullptr)
        return meta;

    if (const TagLib::Tag *tag = ref.tag()) {
        meta.title = tagToQString(tag->title());
        meta.artist = tagToQString(tag->artist());
    }

    if (meta.title.isEmpty() || meta.artist.isEmpty()) {
        const TagLib::PropertyMap properties = ref.file()->properties();
        if (meta.title.isEmpty())
            meta.title = propertyFirst(properties, { "TITLE" });
        if (meta.artist.isEmpty())
            meta.artist = propertyFirst(properties, { "ARTIST", "ALBUMARTIST" });
    }

    if (const TagLib::AudioProperties *audio = ref.audioProperties())
        meta.duration = audio->lengthInSeconds();
    return meta;
}

bool CoverHelper::clearCache()
{
    const QString path = cacheDir();
    const QFileInfo dir(path);
    if (path.isEmpty() || dir.isSymLink() || dir.isJunction()
        || (dir.exists() && !isCoverCacheDir(path)))
        return false;

    bool ok = true;
    for (const QFileInfo &file : coverCacheFiles(path)) {
        if (!isCoverCacheDir(path) || !QFile::remove(file.absoluteFilePath()))
            ok = false;
    }

    // 文件删了，DB 里存的封面路径就成了死链：清掉引用并标记未提取，下次打开列表时重新提取
    DbService::instance()->submit([](QSqlDatabase &db) {
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral("UPDATE songs SET tagged = 0, tag_cover = ''")))
            qWarning() << "！无法在数据库重设封面缓存:" << query.lastError().text();
    });
    return ok;
}

// 放到线程池：启动时会调用一次，不能占着 UI 线程
// 按 mtime 从旧到新删，新写入的缓存排在最末，不会被误删
void CoverHelper::pruneCache(int maxMB)
{
    if (maxMB <= 0)
        return;
    const QString cachePath = cacheDir();
    (void)QtConcurrent::run([cachePath, maxMB] {
        const qint64 limit = qint64(maxMB) * 1024 * 1024;
        QMultiMap<qint64, QFileInfo> entries;
        qint64 total = 0;
        const QFileInfoList files = coverCacheFiles(cachePath);
        for (const QFileInfo &fi : files) {
            total += fi.size();
            entries.insert(fi.lastModified().toMSecsSinceEpoch(), fi);
        }

        while (total > limit && !entries.isEmpty()) {
            auto it = entries.begin();
            const QFileInfo fi = it.value();
            entries.erase(it);
            if (!isCoverCacheDir(cachePath))
                return;
            if (QFile::remove(fi.absoluteFilePath()))
                total -= fi.size();
        }
    });
}
