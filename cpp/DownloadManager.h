// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#ifndef DOWNLOADMANAGER_H
#define DOWNLOADMANAGER_H

#include <QObject>
#include <QAbstractListModel>
#include <QCborMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QFile>
#include <QUrl>
#include <QList>
#include <QString>
#include <QVariant>
#include <QElapsedTimer>
#include <QtQmlIntegration/qqmlintegration.h>

class DownloadManagerRemote;
class QTemporaryFile;

struct DownloadTask {
    enum Status { Queued, Downloading, Completed, Error };
    int id = 0;
    QString url;
    QString fileName;
    QString filePath;
    qreal progress = 0.0;
    Status status = Queued;
    QString errorString;
    // 元数据：下载完成后写入同名 .json
    QString title;
    QString artist;
    QString cover;
    int duration = 0;
    QString hash;
    QVariantList lyrics;
    QVariantList translate;
};

class DownloadManager : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int currentTaskId READ currentTaskId NOTIFY currentTaskIdChanged FINAL)
    Q_PROPERTY(bool hasActiveTasks READ hasActiveTasks NOTIFY hasActiveTasksChanged FINAL)
    Q_PROPERTY(int completedCount READ completedCount NOTIFY completedCountChanged FINAL)
    Q_PROPERTY(int taskCount READ taskCount NOTIFY taskCountChanged FINAL)
    Q_PROPERTY(QString downloadPath READ downloadPath WRITE setDownloadPath NOTIFY downloadPathChanged FINAL)

public:
    enum Roles {
        IdRole = Qt::UserRole + 1,
        UrlRole,
        FileNameRole,
        FilePathRole,
        ProgressRole,
        StatusRole,
        ErrorStringRole,
        TitleRole,
        ArtistRole,
        CoverRole,
        DurationRole,
        HashRole
    };

    explicit DownloadManager(QObject *parent = nullptr);
    ~DownloadManager() override;

    // QAbstractListModel interface
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    // Public API
    Q_INVOKABLE void addDownload(const QString &url, const QString &fileName,
                                 const QVariantMap &meta);
    Q_INVOKABLE void retryTask(int taskId);
    Q_INVOKABLE void removeTask(int taskId);
    Q_INVOKABLE QString effectiveDownloadDir() const;

    int currentTaskId() const { return m_currentTaskId; }
    bool hasActiveTasks() const { return m_currentTaskId >= 0; }
    int completedCount() const;
    int taskCount() const { return m_tasks.size(); }
    QString downloadPath() const { return m_downloadPath; }
    void setDownloadPath(const QString &path);

    // 多进程 IPC 快照构建（Daemon 侧）与远端状态镜像（UI 客户端侧）
    QCborMap buildSnapshot() const;
    void applyRemoteSnapshot(const QCborMap &payload);
    void applyRemoteChange(const QCborMap &payload);

signals:
    void currentTaskIdChanged();
    void hasActiveTasksChanged();
    void completedCountChanged();
    void taskCountChanged();
    void downloadPathChanged();
    void remoteChangeReady(const QCborMap &payload);

private slots:
    void onReadyRead();
    void onFinished();
    void onDownloadProgress(qint64 bytesReceived, qint64 bytesTotal);
    void onErrorOccurred(QNetworkReply::NetworkError code);

private:
    void writeMetadata(const DownloadTask &task);
    void failCurrentTask(const QString &message);
    void startNextTask();
    void abortCurrentDownload();
    int findTaskById(int id) const;
    int nextTaskId();
    void emitRemoteTaskChange(const QString &op, const DownloadTask &task);
    void emitRemoteTaskRemoved(int taskId);
    void emitRemoteDownloadPath();

    QNetworkAccessManager *m_manager = nullptr;
    QNetworkReply *m_reply = nullptr;
    QTemporaryFile *m_file = nullptr;
    DownloadManagerRemote *m_remote = nullptr;
    bool m_applyingRemote = false;

    QList<DownloadTask> m_tasks;
    int m_currentTaskId = -1;
    int m_nextId = 1;
    QString m_downloadPath;
    QElapsedTimer m_progressClock; // 进度信号 10Hz 合并
};

#endif // DOWNLOADMANAGER_H