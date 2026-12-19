// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// UI 客户端侧下载管理器远端代理：监听 Daemon 的 download.snapshot / download.changed 事件，
// 镜像到本地 DownloadManager 模型，并将用户操作转发为 download.* IPC 通知。
#pragma once

#include <QCborMap>
#include <QObject>
#include <QString>

class DownloadManager;

class DownloadManagerRemote : public QObject
{
    Q_OBJECT
public:
    explicit DownloadManagerRemote(DownloadManager *owner);
    ~DownloadManagerRemote() override = default;

    void retryTask(int taskId);
    void removeTask(int taskId);
    void setDownloadPath(const QString &path);

private:
    void onIpcEvent(const QString &event, const QCborMap &payload);

    DownloadManager *m_owner = nullptr;
};
