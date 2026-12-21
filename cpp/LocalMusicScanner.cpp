// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "LocalMusicScanner.h"

#include "module/CoverHelper.h"
#include "SearchResultModel.h"
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QSet>
#include <QUrl>
#include <algorithm>

namespace {
// QML 可能传本地路径或 file:// URL，统一成绝对路径再与模型比较
QString toLocalPath(const QString &raw)
{
    if (raw.isEmpty())
        return {};
    const QUrl url(raw);
    if (url.isLocalFile())
        return QDir::cleanPath(url.toLocalFile());
    return QDir::cleanPath(QFileInfo(raw).absoluteFilePath());
}
} // namespace

void LocalScanWorker::run(const ScanRequest &request)
{
    const quint64 gen = request.generation;
    const auto cancelled = [this, gen] { return generation.load() != gen; };
    if (cancelled())
        return;

    m_index.clear();
    m_indexGeneration = gen;
    m_enrichedRows = 0;
    m_coverCacheDir = request.cacheDir;
    m_sidecars.clear();
    const QString &path = request.folder;
    if (path.isEmpty()) {
        emit failed(gen, QStringLiteral("empty folder"));
        return;
    }
    QDir dir(path);
    if (!dir.exists()) {
        emit failed(gen, path);
        return;
    }
    QDir::Filters filters = QDir::Files | QDir::NoDotAndDotDot;
    if (request.showDirs)
        filters |= QDir::Dirs;
    QDirIterator::IteratorFlags itFlags = QDirIterator::NoIteratorFlags;
    if (request.recursive)
        itFlags |= QDirIterator::Subdirectories;
    QDirIterator it(dir.absolutePath(), request.nameFilters, filters, itFlags);

    QList<LocalFileEntry> list;
    list.reserve(1024);
    int reported = 0;
    int count = 0;
    while (it.hasNext()) {
        if (cancelled())
            return;
        it.next();
        const QFileInfo fi = it.fileInfo();
        LocalFileEntry e;
        e.name = fi.fileName();
        e.path = fi.absoluteFilePath();
        e.size = fi.size();
        e.modified = fi.lastModified();
        list.append(e);
        if ((++count - reported) >= 200) {
            reported = count;
            emit progress(gen, count);
        }
    }
    const bool rev = request.sortReversed;
    switch (request.sortField) {
    case 1:
        std::sort(list.begin(), list.end(), [rev](const LocalFileEntry &a, const LocalFileEntry &b) { return rev ? a.name > b.name : a.name < b.name; });
        break;
    case 2:
        std::sort(list.begin(), list.end(), [rev](const LocalFileEntry &a, const LocalFileEntry &b) { return rev ? a.modified > b.modified : a.modified < b.modified; });
        break;
    case 3:
        std::sort(list.begin(), list.end(), [rev](const LocalFileEntry &a, const LocalFileEntry &b) { return rev ? a.size > b.size : a.size < b.size; });
        break;
    default:
        break;
    }
    if (cancelled())
        return;
    m_index = std::move(list);
    emit finished(gen, m_index);
    scheduleEnrichment(gen);
}

void LocalScanWorker::scheduleEnrichment(quint64 gen)
{
    // 批次之间回到事件循环，让按文件名搜索和删除可以及时执行。
    QMetaObject::invokeMethod(this, [this, gen] { enrichBatch(gen); }, Qt::QueuedConnection);
}

void LocalScanWorker::enrichBatch(quint64 gen)
{
    if (m_indexGeneration != gen)
        return;
    if (generation.load() != gen) {
        m_sidecars.clear();
        return;
    }

    constexpr qsizetype kMaxBatchSize = 50;
    constexpr int kBatchBudgetMs = 20;
    const qsizetype first = m_enrichedRows;
    QElapsedTimer elapsed;
    elapsed.start();
    while (m_enrichedRows < m_index.size()
           && m_enrichedRows - first < kMaxBatchSize
           && generation.load() == gen) {
        CoverHelper::Metadata meta;
        LocalFileEntry &e = m_index[m_enrichedRows++];
        e.coverUrl = CoverHelper::readCoverFromTag(e.path, m_coverCacheDir, &meta, nullptr, &m_sidecars);
        e.title = meta.title;
        e.artist = meta.artist;
        e.duration = meta.duration;
        if (elapsed.elapsed() >= kBatchBudgetMs)
            break;
    }
    if (generation.load() != gen) {
        m_sidecars.clear();
        return;
    }
    if (m_enrichedRows > first) {
        emit enriched(gen, first, m_index.mid(first, m_enrichedRows - first));
        emit progress(gen, m_enrichedRows);
    }
    if (m_enrichedRows < m_index.size()) {
        scheduleEnrichment(gen);
    } else {
        m_sidecars.clear();
        emit enrichDone(gen, m_index.size());
    }
}

// worker 线程执行；分批 emit 让 UI 边收边显示
void LocalScanWorker::search(const QString &needle, quint64 searchGeneration)
{
    if (searchGeneration != latestSearchGeneration.load(std::memory_order_acquire))
        return;
    const int total = m_index.size();
    if (needle.isEmpty() || total == 0 || m_indexGeneration != generation.load()) {
        emit searchDone(searchGeneration, 0, true);
        return;
    }

    constexpr int kChunk = 512;
    QList<int> batch;
    batch.reserve(kChunk);
    int hits = 0;
    for (int i = 0; i < total; ++i) {
        if ((i & 63) == 0
            && searchGeneration != latestSearchGeneration.load(std::memory_order_acquire))
            return;
        const LocalFileEntry &e = m_index.at(i);
        if (!e.name.contains(needle, Qt::CaseInsensitive)
                && !e.title.contains(needle, Qt::CaseInsensitive)
                && !e.artist.contains(needle, Qt::CaseInsensitive)) {
            continue;
        }
        batch.append(i);
        ++hits;
        if (batch.size() >= kChunk) {
            emit searchBatch(searchGeneration, batch);
            batch.clear();
        }
    }
    if (!batch.isEmpty())
        emit searchBatch(searchGeneration, batch);
    emit searchDone(searchGeneration, hits, m_enrichedRows == m_index.size());
}

// 不检查 cancel：删除是用户确认过的操作，中途被取消会出现「删一半」
void LocalScanWorker::deleteFiles(const QStringList &paths)
{
    const int total = paths.size();
    int processed = 0;
    QStringList removed;
    QStringList failed;
    removed.reserve(total);
    for (const QString &raw : paths) {
        const QString local = toLocalPath(raw);
        // 文件已不在磁盘上也算处理完成
        bool ok = false;
        if (!local.isEmpty()) {
            QFile file(local);
            ok = !file.exists() || file.moveToTrash();
        }
        if (ok)
            removed.append(local);
        else
            failed.append(raw);
        ++processed;
        emit deleteProgress(generation.load(), processed, total);
    }

    // 同步收缩索引：UI 侧按同样规则摘行，下标必须继续对齐
    if (!removed.isEmpty()) {
        QSet<QString> targets;
        for (const QString &path : removed)
            targets.insert(path);
        QList<LocalFileEntry> kept;
        kept.reserve(m_index.size());
        qsizetype enrichedRows = 0;
        for (qsizetype i = 0; i < m_index.size(); ++i) {
            const LocalFileEntry &entry = m_index.at(i);
            if (!targets.contains(entry.path)) {
                kept.append(entry);
                if (i < m_enrichedRows)
                    ++enrichedRows;
            }
        }
        m_index = std::move(kept);
        m_enrichedRows = enrichedRows;
        m_sidecars.clear();
    }

    emit deleteFinished(generation.load(), removed, failed);
}

LocalMusicScanner::LocalMusicScanner(QObject *parent)
    : QAbstractListModel(parent)
{
    qRegisterMetaType<QList<LocalFileEntry>>("QList<LocalFileEntry>");
    qRegisterMetaType<QList<int>>("QList<int>");

    m_worker = new LocalScanWorker;
    m_worker->moveToThread(&m_thread);

    m_searchResults = new SearchResultModel({SearchResultModel::FileNameRole,
                                             SearchResultModel::FileUrlRole,
                                             SearchResultModel::FileSizeRole,
                                             SearchResultModel::FileModifiedRole,
                                             SearchResultModel::TitleRole,
                                             SearchResultModel::ArtistRole,
                                             SearchResultModel::CoverUrlRole,
                                             SearchResultModel::DurationRole}, this);

    connect(m_worker, &LocalScanWorker::searchBatch, this, &LocalMusicScanner::onWorkerSearchBatch);
    connect(m_worker, &LocalScanWorker::searchDone, this, &LocalMusicScanner::onWorkerSearchDone);
    connect(m_worker, &LocalScanWorker::progress, this, &LocalMusicScanner::onWorkerProgress);
    connect(m_worker, &LocalScanWorker::finished, this, &LocalMusicScanner::onWorkerFinished);
    connect(m_worker, &LocalScanWorker::enriched, this, &LocalMusicScanner::onWorkerEnriched);
    connect(m_worker, &LocalScanWorker::enrichDone, this, &LocalMusicScanner::onWorkerEnrichDone);
    connect(m_worker, &LocalScanWorker::failed, this, &LocalMusicScanner::onWorkerFailed);
    connect(m_worker, &LocalScanWorker::deleteProgress, this, &LocalMusicScanner::onWorkerDeleteProgress);
    connect(m_worker, &LocalScanWorker::deleteFinished, this, &LocalMusicScanner::onWorkerDeleteFinished);

    m_thread.start();
}

LocalMusicScanner::~LocalMusicScanner()
{
    m_worker->generation.fetch_add(1);
    m_worker->latestSearchGeneration.fetch_add(1);
    m_thread.quit();
    m_thread.wait();
    delete m_worker;
    m_worker = nullptr;
}

int LocalMusicScanner::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid())
        return 0;
    return m_entries.size();
}

QVariant LocalMusicScanner::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const auto &e = m_entries.at(index.row());
    switch (role) {
    case FileNameRole:     return e.name;
    case FileSizeRole:     return e.size;
    case FileModifiedRole: return e.modified;
    case FileUrlRole:      return QUrl::fromLocalFile(e.path);
    case TitleRole:        return e.title;
    case ArtistRole:       return e.artist;
    case CoverUrlRole:     return e.coverUrl;
    case DurationRole:     return e.duration;
    default:               return {};
    }
}

QHash<int, QByteArray> LocalMusicScanner::roleNames() const
{
    return {
        {FileNameRole,     "fileName"},
        {FileSizeRole,     "fileSize"},
        {FileModifiedRole, "fileModified"},
        {FileUrlRole,      "fileUrl"},
        {TitleRole,        "title"},
        {ArtistRole,       "artist"},
        {CoverUrlRole,     "cover"},
        {DurationRole,     "duration"}
    };
}

QVariant LocalMusicScanner::get(int index, const QString &role) const
{
    if (index < 0 || index >= m_entries.size())
        return {};
    const auto &e = m_entries.at(index);
    const QString r = role;
    if (r == QStringLiteral("fileName") || r == QStringLiteral("name"))
        return e.name;
    if (r == QStringLiteral("fileUrl") || r == QStringLiteral("url"))
        return QUrl::fromLocalFile(e.path);
    if (r == QStringLiteral("fileSize") || r == QStringLiteral("size"))
        return e.size;
    if (r == QStringLiteral("fileModified") || r == QStringLiteral("modified"))
        return e.modified;
    if (r == QStringLiteral("title"))
        return e.title;
    if (r == QStringLiteral("artist"))
        return e.artist;
    if (r == QStringLiteral("cover"))
        return e.coverUrl;
    if (r == QStringLiteral("duration"))
        return e.duration;
    return {};
}

void LocalMusicScanner::clearEntries()
{
    if (m_entries.isEmpty())
        return;
    beginResetModel();
    m_entries.clear();
    endResetModel();
    emit countChanged();
}

void LocalMusicScanner::setFolder(const QUrl &folder)
{
    if (m_folder == folder)
        return;
    m_folder = folder;
    clearEntries();
    emit folderChanged();
    startScan();
}

void LocalMusicScanner::setNameFilters(const QStringList &filters)
{
    if (m_nameFilters == filters)
        return;
    m_nameFilters = filters;
    emit nameFiltersChanged();
    if (!m_folder.isEmpty())
        startScan();
}

void LocalMusicScanner::setShowDirs(bool v)
{
    if (m_showDirs == v)
        return;
    m_showDirs = v;
    emit showDirsChanged();
    if (!m_folder.isEmpty())
        startScan();
}

void LocalMusicScanner::setSortField(int v)
{
    if (m_sortField == v)
        return;
    m_sortField = v;
    emit sortFieldChanged();
    if (!m_entries.isEmpty() && !m_folder.isEmpty())
        startScan();
}

void LocalMusicScanner::setSortReversed(bool v)
{
    if (m_sortReversed == v)
        return;
    m_sortReversed = v;
    emit sortReversedChanged();
    if (!m_entries.isEmpty() && !m_folder.isEmpty())
        startScan();
}

void LocalMusicScanner::startScan()
{
    clearSearch();
    const quint64 gen = m_generation.fetch_add(1) + 1;
    m_worker->generation.store(gen);

    if (m_folder.isEmpty()) {
        clearEntries();
        if (m_scanning) {
            m_scanning = false;
            emit scanningChanged();
        }
        emit scanFinished(0);
        return;
    }

    const LocalScanWorker::ScanRequest request{m_folder.toLocalFile(), m_nameFilters, m_showDirs,
                                                m_recursive, m_sortField, m_sortReversed,
                                                CoverHelper::cacheDir(), gen};

    if (!m_scanning) {
        m_scanning = true;
        emit scanningChanged();
    }
    LocalScanWorker *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, request] { worker->run(request); }, Qt::QueuedConnection);
}

void LocalMusicScanner::rescan()
{
    if (!m_folder.isEmpty())
        startScan();
}

void LocalMusicScanner::deleteFiles(const QVariantList &paths)
{
    QStringList list;
    list.reserve(paths.size());
    for (const QVariant &value : paths) {
        const QString path = value.toString();
        if (!path.isEmpty())
            list.append(path);
    }
    if (list.isEmpty()) {
        // 空列表也要回信号：QML 的模态进度框靠它关闭，否则整个窗口卡死
        emit deleteFinished(0, 0);
        return;
    }

    if (!m_deleting) {
        m_deleting = true;
        emit deletingChanged();
    }
    emit deleteProgress(0, list.size()); // 立刻让进度条显示 0 / N
    QMetaObject::invokeMethod(m_worker, "deleteFiles", Qt::QueuedConnection,
                              Q_ARG(QStringList, list));
}

void LocalMusicScanner::startSearch(const QString &text)
{
    m_searchText = text.trimmed();
    m_searchNeedsRefresh = false;
    m_searchResults->clearRows();

    if (m_searchText.isEmpty()) {
        const quint64 generation = m_searchGeneration.fetch_add(1) + 1;
        if (m_worker)
            m_worker->latestSearchGeneration.store(generation, std::memory_order_release);
        if (m_searchActive) {
            m_searchActive = false;
            emit searchActiveChanged();
        }
        emit searchFinished(0);
        return;
    }

    if (!m_searchActive) {
        m_searchActive = true;
        emit searchActiveChanged();
    }

    const quint64 searchGeneration = m_searchGeneration.fetch_add(1) + 1;
    const QString needle = m_searchText;
    LocalScanWorker *worker = m_worker;
    worker->latestSearchGeneration.store(searchGeneration, std::memory_order_release);
    // 匹配丢给扫描线程；旧结果靠 generation 失效
    QMetaObject::invokeMethod(worker, [worker, needle, searchGeneration] {
        worker->search(needle, searchGeneration);
    }, Qt::QueuedConnection);
}

void LocalMusicScanner::clearSearch()
{
    const quint64 generation = m_searchGeneration.fetch_add(1) + 1;
    if (m_worker)
        m_worker->latestSearchGeneration.store(generation, std::memory_order_release);
    m_searchText.clear();
    m_searchNeedsRefresh = false;
    m_searchResults->clearRows();
    if (m_searchActive) {
        m_searchActive = false;
        emit searchActiveChanged();
    }
}

void LocalMusicScanner::onWorkerSearchBatch(quint64 searchGeneration, const QList<int> &rows)
{
    if (searchGeneration != m_searchGeneration.load())
        return;

    QList<SearchResultModel::Row> batch;
    batch.reserve(rows.size());
    for (int i : rows) {
        if (i < 0 || i >= m_entries.size())
            continue;
        const LocalFileEntry &e = m_entries.at(i);
        SearchResultModel::Row row;
        row.name = e.name;
        row.path = e.path;
        row.fileUrl = QUrl::fromLocalFile(e.path);
        row.size = e.size;
        row.modified = e.modified;
        row.title = e.title;
        row.artist = e.artist;
        row.coverUrl = e.coverUrl;
        row.duration = e.duration;
        batch.append(row);
    }
    if (!batch.isEmpty())
        m_searchResults->appendBatch(batch);
}

void LocalMusicScanner::onWorkerSearchDone(quint64 searchGeneration, int total, bool metadataComplete)
{
    if (searchGeneration != m_searchGeneration.load())
        return;
    m_searchNeedsRefresh = !metadataComplete;
    emit searchFinished(total);
}

void LocalMusicScanner::onWorkerProgress(quint64 gen, int count)
{
    if (gen != m_generation.load())
        return;
    emit scanProgress(count);
}

void LocalMusicScanner::onWorkerFinished(quint64 gen, QList<LocalFileEntry> entries)
{
    if (gen != m_generation.load())
        return;
    beginResetModel();
    m_entries = std::move(entries);
    endResetModel();
    if (m_scanning) {
        m_scanning = false;
        emit scanningChanged();
    }
    emit countChanged();
    emit scanFinished(m_entries.size());
}

void LocalMusicScanner::onWorkerEnriched(quint64 gen, int startIndex, QList<LocalFileEntry> chunk)
{
    if (gen != m_generation.load())
        return;
    const int last = qMin(startIndex + chunk.size(), m_entries.size()) - 1;
    if (startIndex < 0 || last < startIndex)
        return;
    for (int i = 0; i < chunk.size() && startIndex + i < m_entries.size(); ++i) {
        LocalFileEntry &dst = m_entries[startIndex + i];
        dst.title = chunk[i].title;
        dst.artist = chunk[i].artist;
        dst.coverUrl = chunk[i].coverUrl;
        dst.duration = chunk[i].duration;
    }
    emit dataChanged(index(startIndex), index(last),
                     {TitleRole, ArtistRole, CoverUrlRole, DurationRole});
}

void LocalMusicScanner::onWorkerEnrichDone(quint64 gen, int count)
{
    if (gen != m_generation.load())
        return;
    if (m_searchNeedsRefresh)
        startSearch(m_searchText);
    emit metadataReady(count);
}

void LocalMusicScanner::onWorkerFailed(quint64 gen, const QString &message)
{
    if (gen != m_generation.load())
        return;
    if (m_scanning) {
        m_scanning = false;
        emit scanningChanged();
    }
    clearEntries();
    qWarning() << "LocalMusicScanner: scan failed:" << message;
}

// 不参与 generation 过期判断：用户主动发起的删除，结果必须处理
void LocalMusicScanner::onWorkerDeleteProgress(quint64 gen, int processed, int total)
{
    Q_UNUSED(gen);
    emit deleteProgress(processed, total);
}

void LocalMusicScanner::onWorkerDeleteFinished(quint64 gen, const QStringList &removed,
                                               const QStringList &failed)
{
    Q_UNUSED(gen);
    if (m_deleting) {
        m_deleting = false;
        emit deletingChanged();
    }
    removeEntriesByPath(removed);
    if (!removed.isEmpty() && m_searchActive) {
        const QString text = m_searchText;
        startSearch(text);
    }
    emit deleteFinished(removed.size(), failed.size());
}

// 只摘掉被删行，不重扫目录、不重跑 TAG
void LocalMusicScanner::removeEntriesByPath(const QStringList &paths)
{
    if (paths.isEmpty() || m_entries.isEmpty())
        return;

    QSet<QString> targets;
    for (const QString &path : paths)
        targets.insert(toLocalPath(path));

    QList<LocalFileEntry> kept;
    kept.reserve(m_entries.size());
    for (const LocalFileEntry &entry : m_entries) {
        if (!targets.contains(entry.path))
            kept.append(entry);
    }
    if (kept.size() == m_entries.size())
        return; // 未命中（列表已刷新），跳过重绘

    beginResetModel();
    m_entries = std::move(kept);
    endResetModel();
    emit countChanged();
}

void LocalMusicScanner::setRecursive(bool v)
{
    if (m_recursive == v)
        return;
    m_recursive = v;
    emit recursiveChanged();
    if (!m_folder.isEmpty())
        startScan();
}
