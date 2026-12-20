// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "DownloadedMusicModel.h"
#include "module/CoverHelper.h"
#include "MediaSidecar.h"
#include "MediaTypes.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QStringList>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>

namespace {

QVariantMap readMetadataFile(const QString &jsonPath)
{
    QFile file(jsonPath);
    if (jsonPath.isEmpty() || !file.open(QIODevice::ReadOnly))
        return {};

    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject())
        return {};
    return doc.object().toVariantMap();
}

// 目录枚举 + 逐文件读同名 .json：全部在工作线程执行
QVector<DownloadedItem> scanDownloads(const QString &downloadDir)
{
    QVector<DownloadedItem> items;
    if (downloadDir.isEmpty())
        return items;

    const QFileInfoList files = QDir(downloadDir).entryInfoList(QDir::Files, QDir::Name);
    items.reserve(files.size());
    QHash<QString, qsizetype> baseCounts;
    QSet<QString> audioNames;
    for (const QFileInfo &fi : files) {
        if (MediaTypes::isAudioFile(fi)) {
            ++baseCounts[fi.completeBaseName().toCaseFolded()];
            audioNames.insert(fi.fileName().toCaseFolded());
        }
    }

    for (const QFileInfo &fi : files) {
        if (!MediaTypes::isAudioFile(fi))
            continue;

        DownloadedItem item;
        item.fileName = fi.fileName();
        item.fileUrl = QUrl::fromLocalFile(fi.absoluteFilePath()).toString();

        QString jsonPath = MediaSidecar::qualifiedPath(fi, QStringLiteral(".json"));
        const QString base = fi.completeBaseName().toCaseFolded();
        if (!QFileInfo::exists(jsonPath) && baseCounts.value(base) == 1 && !audioNames.contains(base))
            jsonPath = MediaSidecar::legacyPath(fi, QStringLiteral(".json"));
        const QVariantMap meta = readMetadataFile(jsonPath);
        item.title = meta.value(QStringLiteral("title")).toString();
        item.artist = meta.value(QStringLiteral("artist")).toString();
        item.cover = meta.value(QStringLiteral("cover")).toString();
        item.duration = meta.value(QStringLiteral("duration")).toInt();
        item.hash = meta.value(QStringLiteral("hash")).toString();
        item.lyrics = meta.value(QStringLiteral("lyrics")).toList();
        item.translate = meta.value(QStringLiteral("translate")).toList();
        if (item.title.isEmpty())
            item.title = fi.completeBaseName();

        items.append(item);
    }
    return items;
}

} // namespace

DownloadedMusicModel::DownloadedMusicModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

void DownloadedMusicModel::setDownloadDir(const QString &dir)
{
    if (m_downloadDir == dir)
        return;
    m_downloadDir = dir;
    emit downloadDirChanged();
}

int DownloadedMusicModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_items.size());
}

QVariant DownloadedMusicModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_items.size())
        return {};

    const DownloadedItem &item = m_items.at(index.row());
    switch (role) {
    case TitleRole:     return item.title;
    case ArtistRole:    return item.artist;
    case CoverRole:     return item.cover;
    case DurationRole:  return item.duration;
    case HashRole:      return item.hash;
    case FileNameRole:  return item.fileName;
    case FileUrlRole:   return item.fileUrl;
    case LyricsRole:    return item.lyrics;
    case TranslateRole: return item.translate;
    case PaytypeRole:   return 0;   // 线上付费类型：下载页无此信息，恒免费
    default:            return {};
    }
}

QHash<int, QByteArray> DownloadedMusicModel::roleNames() const
{
    return {
        { TitleRole,      "title" },
        { ArtistRole,     "artist" },
        { CoverRole,      "cover" },
        { DurationRole,   "duration" },
        { HashRole,       "hash" },
        { FileNameRole,   "fileName" },
        { FileUrlRole,    "fileUrl" },
        { LyricsRole,     "lyrics" },
        { TranslateRole,  "translate" },
        { PaytypeRole,    "paytype" }
    };
}

QVariantMap DownloadedMusicModel::get(int row) const
{
    if (row < 0 || row >= m_items.size())
        return {};

    const DownloadedItem &item = m_items.at(row);
    QVariantMap m;
    m.insert(QStringLiteral("title"), item.title);
    m.insert(QStringLiteral("artist"), item.artist);
    m.insert(QStringLiteral("cover"), item.cover);
    m.insert(QStringLiteral("duration"), item.duration);
    m.insert(QStringLiteral("hash"), item.hash);
    m.insert(QStringLiteral("fileName"), item.fileName);
    m.insert(QStringLiteral("fileUrl"), item.fileUrl);
    m.insert(QStringLiteral("lyrics"), item.lyrics);
    m.insert(QStringLiteral("translate"), item.translate);
    m.insert(QStringLiteral("paytype"), 0);
    return m;
}

// 目录枚举与逐文件读 .json 放到线程池，避免阻塞界面
void DownloadedMusicModel::reload()
{
    // 同一时刻只跑一次扫描：删除多个文件不该触发同样多次全目录枚举
    if (m_scanRunning) {
        m_rescanPending = true;
        return;
    }
    m_scanRunning = true;
    const QString downloadDir = m_downloadDir;
    const quint64 generation = ++m_generation;

    auto *watcher = new QFutureWatcher<QVector<DownloadedItem>>(this);
    connect(watcher, &QFutureWatcher<QVector<DownloadedItem>>::finished, this,
            [this, watcher, generation] {
        watcher->deleteLater();
        m_scanRunning = false;
        if (generation == m_generation)
            applyItems(watcher->result());
        if (m_rescanPending) {
            m_rescanPending = false;
            reload();
        }
    });
    watcher->setFuture(QtConcurrent::run([downloadDir] { return scanDownloads(downloadDir); }));
}

void DownloadedMusicModel::scheduleReload()
{
    if (m_reloadScheduled)
        return;
    m_reloadScheduled = true;
    QMetaObject::invokeMethod(this, [this] {
        m_reloadScheduled = false;
        reload();
    }, Qt::QueuedConnection);
}

void DownloadedMusicModel::removeFile(const QString &fileUrl)
{
    const QString path = QUrl(fileUrl).toLocalFile();
    if (path.isEmpty())
        return;

    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher] {
        const QString error = watcher->result();
        watcher->deleteLater();
        if (!error.isEmpty())
            emit trashFailed(error);
        scheduleReload();
    });
    watcher->setFuture(QtConcurrent::run([path]() -> QString {
        QFile audio(path);
        if (!audio.moveToTrash())
            return tr("无法移入回收站：%1").arg(audio.errorString());

        const QFileInfo fi(path);
        const bool sharedLegacy = MediaSidecar::hasOtherAudio(fi);
        QString error;
        for (const QString &suffix : {QStringLiteral(".json"), QStringLiteral(".lrc")}) {
            QStringList candidates{MediaSidecar::qualifiedPath(fi, suffix)};
            if (!sharedLegacy)
                candidates.append(MediaSidecar::legacyPath(fi, suffix));
            for (const QString &candidate : candidates) {
                QFile sidecar(candidate);
                if (QFileInfo(candidate).isFile() && !sidecar.moveToTrash())
                    error = sidecar.errorString();
            }
        }
        return error.isEmpty() ? QString() : tr("音频已移入回收站，但无法移动配套文件：%1").arg(error);
    }));
}

void DownloadedMusicModel::syncSidecar(const QString &fileUrl)
{
    const QString path = QUrl(fileUrl).toLocalFile();
    if (path.isEmpty())
        return;

    auto *watcher = new QFutureWatcher<void>(this);
    connect(watcher, &QFutureWatcher<void>::finished, this, [this, watcher] {
        watcher->deleteLater();
        scheduleReload();
    });
    watcher->setFuture(QtConcurrent::run([path] {
        const QFileInfo fi(path);
        const QString jsonPath = MediaSidecar::existingPath(fi, QStringLiteral(".json"));
        if (jsonPath.isEmpty())
            return;

        const CoverHelper::Metadata meta = CoverHelper::readMetadata(fi);
        QVariantMap map = readMetadataFile(jsonPath);
        if (!meta.title.isEmpty())
            map.insert(QStringLiteral("title"), meta.title);
        if (!meta.artist.isEmpty())
            map.insert(QStringLiteral("artist"), meta.artist);
        if (meta.duration > 0)
            map.insert(QStringLiteral("duration"), meta.duration);

        QSaveFile out(jsonPath);
        if (!out.open(QIODevice::WriteOnly))
            return;
        const QByteArray data = QJsonDocument(QJsonObject::fromVariantMap(map)).toJson();
        if (out.write(data) == data.size())
            out.commit();
    }));
}

void DownloadedMusicModel::applyItems(const QVector<DownloadedItem> &items)
{
    // 行集合没变时只发 dataChanged：整表 reset 会重建所有 delegate
    if (items.size() == m_items.size()) {
        bool sameOrder = true;
        for (int i = 0; i < items.size(); ++i) {
            if (items.at(i).fileUrl != m_items.at(i).fileUrl) {
                sameOrder = false;
                break;
            }
        }
        if (sameOrder) {
            m_items = items;
            if (!items.isEmpty())
                emit dataChanged(index(0), index(int(items.size()) - 1));
            emit countChanged();
            return;
        }
    }

    beginResetModel();
    m_items = items;
    endResetModel();
    emit countChanged();
}
