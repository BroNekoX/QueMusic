// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "DownloadManager.h"
#include "daemon/ProcessMode.h"
#include "proxy/DownloadManagerRemote.h"

#include <QCborArray>
#include <QStandardPaths>
#include <QDir>
#include <QFileInfo>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QUrl>
#include <QDebug>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QRegularExpression>
#include <QScopedValueRollback>

namespace {

QCborMap taskToCbor(const DownloadTask &task)
{
    QCborMap map;
    map.insert(QStringLiteral("id"), task.id);
    map.insert(QStringLiteral("url"), task.url);
    map.insert(QStringLiteral("fileName"), task.fileName);
    map.insert(QStringLiteral("filePath"), task.filePath);
    map.insert(QStringLiteral("progress"), static_cast<double>(task.progress));
    map.insert(QStringLiteral("status"), static_cast<int>(task.status));
    map.insert(QStringLiteral("errorString"), task.errorString);
    map.insert(QStringLiteral("title"), task.title);
    map.insert(QStringLiteral("artist"), task.artist);
    map.insert(QStringLiteral("cover"), task.cover);
    map.insert(QStringLiteral("duration"), task.duration);
    map.insert(QStringLiteral("hash"), task.hash);
    return map;
}

DownloadTask taskFromCbor(const QCborMap &map)
{
    DownloadTask task;
    task.id = static_cast<int>(map.value(QStringLiteral("id")).toInteger(0));
    task.url = map.value(QStringLiteral("url")).toString();
    task.fileName = map.value(QStringLiteral("fileName")).toString();
    task.filePath = map.value(QStringLiteral("filePath")).toString();
    task.progress = map.value(QStringLiteral("progress")).toDouble(0.0);
    const int rawStatus = static_cast<int>(map.value(QStringLiteral("status")).toInteger(0));
    if (rawStatus >= DownloadTask::Queued && rawStatus <= DownloadTask::Error)
        task.status = static_cast<DownloadTask::Status>(rawStatus);
    task.errorString = map.value(QStringLiteral("errorString")).toString();
    task.title = map.value(QStringLiteral("title")).toString();
    task.artist = map.value(QStringLiteral("artist")).toString();
    task.cover = map.value(QStringLiteral("cover")).toString();
    task.duration = static_cast<int>(map.value(QStringLiteral("duration")).toInteger(0));
    task.hash = map.value(QStringLiteral("hash")).toString();
    return task;
}

// 远端标题可能带路径分隔符、Windows 非法字符或超长内容，落盘前统一清洗
QString sanitizeFileName(const QString &raw)
{
    QString name = QFileInfo(raw).fileName().trimmed();
    // Windows 上 QFileInfo 会同时处理两种分隔符，这里再兜一层，确保没有残留目录成分
    name = name.section(QLatin1Char('/'), -1).section(QLatin1Char('\\'), -1);
    static const QRegularExpression illegal(QStringLiteral("[<>:\"/\\\\|?*\\x00-\\x1F]"));
    name.replace(illegal, QStringLiteral("_"));
    // Windows 不允许文件名以点或空格结尾
    while (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' ')))
        name.chop(1);
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String(".."))
        return QStringLiteral("unknown");

    constexpr int kMaxNameLength = 120;
    if (name.size() > kMaxNameLength) {
        const QFileInfo fi(name);
        const QString suffix = fi.suffix();
        const int keep = qMax(1, kMaxNameLength - (suffix.isEmpty() ? 0 : suffix.size() + 1));
        const QString base = fi.completeBaseName().left(keep);
        name = suffix.isEmpty() ? base : base + QLatin1Char('.') + suffix;
    }
    return name;
}

} // namespace

DownloadManager::DownloadManager(QObject *parent)
    : QAbstractListModel(parent)
    , m_manager(isUiClient() ? nullptr : new QNetworkAccessManager(this))
{
    if (isUiClient())
        m_remote = new DownloadManagerRemote(this);
}

DownloadManager::~DownloadManager()
{
    abortCurrentDownload();
}

void DownloadManager::setDownloadPath(const QString &path)
{
    if (m_downloadPath == path)
        return;
    m_downloadPath = path;
    emit downloadPathChanged();
    if (isUiClient()) {
        if (m_remote && !m_applyingRemote)
            m_remote->setDownloadPath(path);
        return;
    }
    emitRemoteDownloadPath();
}

// 实际保存音频/元数据的目录：自定义目录或系统音乐目录下统一挂 QueMusic 子目录
QString DownloadManager::effectiveDownloadDir() const
{
    QString dir = m_downloadPath;
    if (dir.isEmpty())
        dir = QStandardPaths::writableLocation(QStandardPaths::MusicLocation);
    return dir + QLatin1String("/QueMusic");
}


int DownloadManager::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_tasks.size());
}

QVariant DownloadManager::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_tasks.size())
        return {};

    const DownloadTask &task = m_tasks.at(index.row());

    switch (role) {
    case IdRole:          return task.id;
    case UrlRole:         return task.url;
    case FileNameRole:    return task.fileName;
    case FilePathRole:    return task.filePath;
    case ProgressRole:    return task.progress;
    case StatusRole:      return static_cast<int>(task.status);
    case ErrorStringRole: return task.errorString;
    // QListView 兼容别名：优先用真实元数据，缺失时才退回文件名
    case TitleRole:       return task.title.isEmpty() ? task.fileName : task.title;
    case ArtistRole:      return task.artist;
    case CoverRole:       return task.cover;
    case DurationRole:    return task.duration;
    case HashRole:        return task.hash;
    default:              return {};
    }
}

QHash<int, QByteArray> DownloadManager::roleNames() const
{
    return {
        { IdRole,          "taskId" },
        { UrlRole,         "url" },
        { FileNameRole,    "fileName" },
        { FilePathRole,    "filePath" },
        { ProgressRole,    "progress" },
        { StatusRole,      "status" },
        { ErrorStringRole, "errorString" },
        { TitleRole,       "title" },
        { ArtistRole,      "artist" },
        { CoverRole,       "cover" },
        { DurationRole,    "duration" },
        { HashRole,        "hash" }
    };
}


void DownloadManager::addDownload(const QString &url, const QString &fileName,
                                  const QVariantMap &meta)
{
    if (isUiClient())
        return;

    for (const auto &t : m_tasks) {
        if (t.url == url && t.fileName == fileName &&
            (t.status == DownloadTask::Queued || t.status == DownloadTask::Downloading)) {
            return;
        }
    }

    int id = nextTaskId();
    DownloadTask task;
    task.id = id;
    task.url = url;
    task.fileName = sanitizeFileName(fileName);
    task.title = meta.value(QStringLiteral("title")).toString();
    task.artist = meta.value(QStringLiteral("artist")).toString();
    task.cover = meta.value(QStringLiteral("cover")).toString();
    task.duration = meta.value(QStringLiteral("duration")).toInt();
    task.hash = meta.value(QStringLiteral("hash")).toString();
    task.lyrics = meta.value(QStringLiteral("lyrics")).toList();
    task.translate = meta.value(QStringLiteral("translate")).toList();

    int row = m_tasks.size();
    beginInsertRows(QModelIndex(), row, row);
    m_tasks.append(task);
    endInsertRows();

    emit taskCountChanged();
    emitRemoteTaskChange(QStringLiteral("added"), task);

    if (!hasActiveTasks())
        startNextTask();
}

void DownloadManager::retryTask(int taskId)
{
    if (isUiClient()) {
        if (m_remote)
            m_remote->retryTask(taskId);
        return;
    }

    int idx = findTaskById(taskId);
    if (idx < 0) return;

    DownloadTask &task = m_tasks[idx];
    if (task.status == DownloadTask::Completed)
        return;

    task.progress = 0.0;
    task.errorString.clear();
    task.status = DownloadTask::Queued;
    task.filePath.clear();

    QModelIndex mi = index(idx);
    emit dataChanged(mi, mi, { ProgressRole, StatusRole, ErrorStringRole, FilePathRole });
    emitRemoteTaskChange(QStringLiteral("updated"), task);

    if (!hasActiveTasks())
        startNextTask();
}

void DownloadManager::removeTask(int taskId)
{
    if (isUiClient()) {
        if (m_remote)
            m_remote->removeTask(taskId);
        return;
    }

    int idx = findTaskById(taskId);
    if (idx < 0) return;

    const bool wasCurrent = (taskId == m_currentTaskId);
    if (wasCurrent)
        abortCurrentDownload();

    beginRemoveRows(QModelIndex(), idx, idx);
    m_tasks.removeAt(idx);
    endRemoveRows();

    emit taskCountChanged();
    emit completedCountChanged();

    if (wasCurrent) {
        m_currentTaskId = -1;
        emit currentTaskIdChanged();
        emit hasActiveTasksChanged();
        emitRemoteTaskRemoved(taskId);
        startNextTask();
    } else {
        emitRemoteTaskRemoved(taskId);
    }
}


void DownloadManager::startNextTask()
{
    int nextIdx = -1;
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks[i].status == DownloadTask::Queued) {
            nextIdx = i;
            break;
        }
    }

    if (nextIdx < 0)
        return;

    DownloadTask &task = m_tasks[nextIdx];
    task.status = DownloadTask::Downloading;
    m_currentTaskId = task.id;

    const QModelIndex mi = index(nextIdx);

    // 准备保存路径：先定 filePath 再发 dataChanged，否则 QML 会拿到空的 filePath
    const QString downloadDir = effectiveDownloadDir();
    QDir().mkpath(downloadDir);
    const QString rootDir = QDir(downloadDir).absolutePath();

    const QString basePath = rootDir + QLatin1Char('/') + task.fileName;
    const QFileInfo baseInfo(basePath);
    const QString baseName = baseInfo.completeBaseName();
    const QString suffix = baseInfo.suffix();
    QString savePath = basePath;
    for (int counter = 1; QFile::exists(savePath) || QFile::exists(savePath + QStringLiteral(".json"));
         ++counter) {
        savePath = rootDir + QLatin1Char('/') + baseName
                   + QStringLiteral("(%1)").arg(counter);
        if (!suffix.isEmpty())
            savePath += QLatin1Char('.') + suffix;
    }

    const auto failTask = [&](const QString &message) {
        task.status = DownloadTask::Error;
        task.errorString = message;
        emit dataChanged(mi, mi, { StatusRole, ErrorStringRole });
        if (m_file) {
            m_file->deleteLater();
            m_file = nullptr;
        }
        m_currentTaskId = -1;
        emit currentTaskIdChanged();
        emit hasActiveTasksChanged();
        emitRemoteTaskChange(QStringLiteral("updated"), task);
        startNextTask();
    };

    // 文件名已在 addDownload() 清洗；这里再校验最终路径仍在下载目录内
    if (!QFileInfo(savePath).absoluteFilePath().startsWith(rootDir + QLatin1Char('/'))) {
        failTask(tr("Invalid file name: %1").arg(task.fileName));
        return;
    }
    task.filePath = savePath;

    emit dataChanged(mi, mi, { StatusRole, FilePathRole });
    emit currentTaskIdChanged();
    emit hasActiveTasksChanged();
    emitRemoteTaskChange(QStringLiteral("updated"), task);

    m_file = new QTemporaryFile(QDir(rootDir).filePath(QStringLiteral(".quemusic-download-XXXXXX.part")), this);
    if (!m_file->open()) {
        failTask(tr("Cannot open file: %1").arg(m_file->errorString()));
        return;
    }

    QNetworkRequest request;
    request.setUrl(QUrl(task.url));
    // B 站 CDN 会校验 Referer / UA，缺失时返回 403
    if (task.url.contains(QLatin1String("bilivideo"), Qt::CaseInsensitive)
        || task.url.contains(QLatin1String("bilibili"), Qt::CaseInsensitive)) {
        request.setRawHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                                           "AppleWebKit/537.36 (KHTML, like Gecko) "
                                           "Chrome/120.0.0.0 Safari/537.36");
        request.setRawHeader("Referer", "https://www.bilibili.com");
    }
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    // 队列是严格串行的：没有空闲超时，一个卡死的 CDN 会让所有下载永久停摆
    request.setTransferTimeout(15000);
    m_reply = m_manager->get(request);

    connect(m_reply, &QNetworkReply::readyRead, this, &DownloadManager::onReadyRead);
    connect(m_reply, &QNetworkReply::finished, this, &DownloadManager::onFinished);
    connect(m_reply, &QNetworkReply::downloadProgress, this, &DownloadManager::onDownloadProgress);
    connect(m_reply, &QNetworkReply::errorOccurred, this, &DownloadManager::onErrorOccurred);
}

void DownloadManager::abortCurrentDownload()
{
    // abort() 会同步触发 finished：先断开回调并清空成员，
    // 否则 onFinished() 会顺手启动下一个任务，回来后这里又把新任务的 reply/file 删一遍
    QNetworkReply *reply = m_reply;
    QTemporaryFile *file = m_file;
    m_reply = nullptr;
    m_file = nullptr;

    if (reply) {
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
    if (file) {
        file->close(); // 临时文件由 QTemporaryFile 回收。
        file->deleteLater();
    }
}

int DownloadManager::findTaskById(int id) const
{
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks[i].id == id)
            return i;
    }
    return -1;
}

int DownloadManager::nextTaskId()
{
    return m_nextId++;
}

int DownloadManager::completedCount() const
{
    int count = 0;
    for (const auto &t : m_tasks)
        if (t.status == DownloadTask::Completed)
            count++;
    return count;
}

// 元数据使用完整音频文件名，例如 Song.flac.json。
void DownloadManager::writeMetadata(const DownloadTask &task)
{
    if (task.filePath.isEmpty())
        return;

    const QString jsonPath = task.filePath + QStringLiteral(".json");

    QJsonObject root;
    root.insert(QStringLiteral("title"), task.title);
    root.insert(QStringLiteral("artist"), task.artist);
    root.insert(QStringLiteral("cover"), task.cover);
    root.insert(QStringLiteral("duration"), task.duration);
    root.insert(QStringLiteral("hash"), task.hash);

    QJsonArray lyricsArr;
    for (const QVariant &v : task.lyrics) {
        const QVariantMap m = v.toMap();
        QJsonObject line;
        line.insert(QStringLiteral("time"), m.value(QStringLiteral("time")).toInt());
        line.insert(QStringLiteral("text"), m.value(QStringLiteral("text")).toString());
        lyricsArr.append(line);
    }
    root.insert(QStringLiteral("lyrics"), lyricsArr);

    QJsonArray transArr;
    for (const QVariant &v : task.translate)
        transArr.append(QJsonValue::fromVariant(v));
    root.insert(QStringLiteral("translate"), transArr);

    QSaveFile f(jsonPath);
    if (!f.open(QIODevice::WriteOnly)) {
        qWarning() << "[download] 无法写入元数据文件:" << jsonPath;
        return;
    }
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (f.write(payload) != payload.size() || !f.commit())
        qWarning() << "[download] 元数据写入不完整:" << jsonPath;
}


void DownloadManager::failCurrentTask(const QString &message)
{
    const int idx = findTaskById(m_currentTaskId);
    if (idx < 0)
        return;

    DownloadTask &task = m_tasks[idx];
    task.status = DownloadTask::Error;
    task.errorString = message;

    const QModelIndex mi = index(idx);
    emit dataChanged(mi, mi, { StatusRole, ErrorStringRole });
    emit completedCountChanged();
    emitRemoteTaskChange(QStringLiteral("updated"), task);

    if (m_file) {
        m_file->close();
        m_file->remove();
        m_file->deleteLater();
        m_file = nullptr;
    }
}

void DownloadManager::onReadyRead()
{
    // 只认当前 reply：旧 reply 的延迟回调不能写进新任务的文件
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_reply || !m_file)
        return;

    const QByteArray chunk = reply->readAll();
    if (chunk.isEmpty())
        return;
    // 短写（磁盘满 / 权限 / 设备被拔出）必须让任务失败，否则会留下截断文件还标记完成
    if (m_file->write(chunk) != chunk.size()) {
        failCurrentTask(tr("写入失败：%1").arg(m_file->errorString()));
        if (!reply->isFinished())
            reply->abort();
    }
}

void DownloadManager::onFinished()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_reply)
        return;

    int taskId = m_currentTaskId;
    int idx = findTaskById(taskId);

    if (idx >= 0) {
        DownloadTask &task = m_tasks[idx];
        if (reply->error() == QNetworkReply::NoError && task.status == DownloadTask::Downloading) {
            // finished 时仍可能有最后一段未被 readyRead 处理。
            onReadyRead();
            if (m_file && (!m_file->flush() || m_file->size() == 0)) {
                failCurrentTask(tr("下载文件为空或无法写入磁盘"));
            } else if (m_file && !m_file->rename(task.filePath)) {
                failCurrentTask(tr("无法保存下载文件：%1").arg(m_file->errorString()));
            } else if (m_file) {
                m_file->setAutoRemove(false);
                task.status = DownloadTask::Completed;
                task.progress = 1.0;
                writeMetadata(task);
            }
        }

        QModelIndex mi = index(idx);
        emit dataChanged(mi, mi, { StatusRole, ProgressRole });
        emit completedCountChanged();
    }

    if (m_file) {
        m_file->deleteLater();
        m_file = nullptr;
    }
    m_reply = nullptr;
    reply->deleteLater();

    m_currentTaskId = -1;
    emit currentTaskIdChanged();
    emit hasActiveTasksChanged();

    if (idx >= 0 && idx < m_tasks.size())
        emitRemoteTaskChange(QStringLiteral("updated"), m_tasks.at(idx));

    startNextTask();
}

void DownloadManager::onDownloadProgress(qint64 bytesReceived, qint64 bytesTotal)
{
    int idx = findTaskById(m_currentTaskId);
    if (idx < 0) return;

    qreal progress = (bytesTotal > 0)
        ? static_cast<qreal>(bytesReceived) / bytesTotal
        : 0.0;

    DownloadTask &task = m_tasks[idx];
    if (qFuzzyCompare(task.progress, progress))
        return;

    task.progress = progress;

    if (progress < 1.0 && m_progressClock.isValid() && m_progressClock.elapsed() < 100)
        return;
    m_progressClock.restart();

    QModelIndex mi = index(idx);
    emit dataChanged(mi, mi, { ProgressRole });
    emitRemoteTaskChange(QStringLiteral("updated"), task);
}

void DownloadManager::onErrorOccurred(QNetworkReply::NetworkError code)
{
    Q_UNUSED(code)
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || reply != m_reply) return;

    // m_currentTaskId 会在 onFinished 中被清除
    failCurrentTask(reply->errorString());
}

QCborMap DownloadManager::buildSnapshot() const
{
    QCborArray tasks;
    for (const DownloadTask &task : m_tasks)
        tasks.append(taskToCbor(task));

    QCborMap map;
    map.insert(QStringLiteral("tasks"), tasks);
    map.insert(QStringLiteral("currentTaskId"), m_currentTaskId);
    map.insert(QStringLiteral("hasActiveTasks"), hasActiveTasks());
    map.insert(QStringLiteral("completedCount"), completedCount());
    map.insert(QStringLiteral("taskCount"), m_tasks.size());
    map.insert(QStringLiteral("downloadPath"), m_downloadPath);
    return map;
}

void DownloadManager::applyRemoteSnapshot(const QCborMap &payload)
{
    const int prevCurrentTaskId = m_currentTaskId;
    const bool prevHasActive = hasActiveTasks();
    const int prevCompleted = completedCount();
    const int prevTaskCount = m_tasks.size();

    QList<DownloadTask> nextTasks;
    const QCborArray arr = payload.value(QStringLiteral("tasks")).toArray();
    nextTasks.reserve(arr.size());
    for (const QCborValue &v : arr)
        nextTasks.append(taskFromCbor(v.toMap()));

    beginResetModel();
    m_tasks = std::move(nextTasks);
    m_currentTaskId = static_cast<int>(payload.value(QStringLiteral("currentTaskId")).toInteger(-1));
    endResetModel();

    if (payload.contains(QStringLiteral("downloadPath"))) {
        const QScopedValueRollback<bool> guard(m_applyingRemote, true);
        const QString nextPath = payload.value(QStringLiteral("downloadPath")).toString();
        if (m_downloadPath != nextPath) {
            m_downloadPath = nextPath;
            emit downloadPathChanged();
        }
    }

    if (m_currentTaskId != prevCurrentTaskId)
        emit currentTaskIdChanged();
    if (hasActiveTasks() != prevHasActive)
        emit hasActiveTasksChanged();
    if (completedCount() != prevCompleted)
        emit completedCountChanged();
    if (m_tasks.size() != prevTaskCount)
        emit taskCountChanged();
}

void DownloadManager::applyRemoteChange(const QCborMap &payload)
{
    const QString op = payload.value(QStringLiteral("op")).toString();
    if (op.isEmpty() || op == QLatin1String("snapshot") || payload.contains(QStringLiteral("tasks"))) {
        applyRemoteSnapshot(payload);
        return;
    }

    if (op == QLatin1String("downloadPath")) {
        const QScopedValueRollback<bool> guard(m_applyingRemote, true);
        const QString nextPath = payload.value(QStringLiteral("downloadPath")).toString();
        if (m_downloadPath != nextPath) {
            m_downloadPath = nextPath;
            emit downloadPathChanged();
        }
        return;
    }

    const int prevCurrentTaskId = m_currentTaskId;
    const bool prevHasActive = hasActiveTasks();
    const int prevCompleted = completedCount();
    const int prevTaskCount = m_tasks.size();

    if (op == QLatin1String("added") || op == QLatin1String("updated")) {
        const DownloadTask incoming = taskFromCbor(payload.value(QStringLiteral("task")).toMap());
        const int idx = findTaskById(incoming.id);
        if (idx >= 0) {
            m_tasks[idx] = incoming;
            const QModelIndex mi = index(idx);
            emit dataChanged(mi, mi, { UrlRole, FileNameRole, FilePathRole, ProgressRole,
                                       StatusRole, ErrorStringRole, TitleRole, ArtistRole });
        } else {
            const int row = m_tasks.size();
            beginInsertRows(QModelIndex(), row, row);
            m_tasks.append(incoming);
            endInsertRows();
        }
    } else if (op == QLatin1String("removed")) {
        const int taskId = static_cast<int>(payload.value(QStringLiteral("taskId")).toInteger(-1));
        const int idx = findTaskById(taskId);
        if (idx >= 0) {
            beginRemoveRows(QModelIndex(), idx, idx);
            m_tasks.removeAt(idx);
            endRemoveRows();
        }
    }

    if (payload.contains(QStringLiteral("currentTaskId")))
        m_currentTaskId = static_cast<int>(payload.value(QStringLiteral("currentTaskId")).toInteger(-1));

    if (m_currentTaskId != prevCurrentTaskId)
        emit currentTaskIdChanged();
    if (hasActiveTasks() != prevHasActive)
        emit hasActiveTasksChanged();
    if (completedCount() != prevCompleted)
        emit completedCountChanged();
    if (m_tasks.size() != prevTaskCount)
        emit taskCountChanged();
}

void DownloadManager::emitRemoteTaskChange(const QString &op, const DownloadTask &task)
{
    if (!isDaemon())
        return;
    QCborMap payload;
    payload.insert(QStringLiteral("op"), op);
    payload.insert(QStringLiteral("task"), taskToCbor(task));
    payload.insert(QStringLiteral("currentTaskId"), m_currentTaskId);
    payload.insert(QStringLiteral("hasActiveTasks"), hasActiveTasks());
    payload.insert(QStringLiteral("completedCount"), completedCount());
    payload.insert(QStringLiteral("taskCount"), m_tasks.size());
    emit remoteChangeReady(payload);
}

void DownloadManager::emitRemoteTaskRemoved(int taskId)
{
    if (!isDaemon())
        return;
    QCborMap payload;
    payload.insert(QStringLiteral("op"), QStringLiteral("removed"));
    payload.insert(QStringLiteral("taskId"), taskId);
    payload.insert(QStringLiteral("currentTaskId"), m_currentTaskId);
    payload.insert(QStringLiteral("hasActiveTasks"), hasActiveTasks());
    payload.insert(QStringLiteral("completedCount"), completedCount());
    payload.insert(QStringLiteral("taskCount"), m_tasks.size());
    emit remoteChangeReady(payload);
}

void DownloadManager::emitRemoteDownloadPath()
{
    if (!isDaemon())
        return;
    QCborMap payload;
    payload.insert(QStringLiteral("op"), QStringLiteral("downloadPath"));
    payload.insert(QStringLiteral("downloadPath"), m_downloadPath);
    emit remoteChangeReady(payload);
}
