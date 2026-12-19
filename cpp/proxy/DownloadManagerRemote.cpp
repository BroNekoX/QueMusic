// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
#include "DownloadManagerRemote.h"

#include "DownloadManager.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"

DownloadManagerRemote::DownloadManagerRemote(DownloadManager *owner)
    : QObject(owner)
    , m_owner(owner)
{
    connect(IpcClient::instance(), &IpcClient::eventReceived,
            this, &DownloadManagerRemote::onIpcEvent);
}

void DownloadManagerRemote::retryTask(int taskId)
{
    IpcClient::instance()->notify(
        IpcMethod::DownloadRetryTask,
        {{QStringLiteral("taskId"), taskId}});
}

void DownloadManagerRemote::removeTask(int taskId)
{
    IpcClient::instance()->notify(
        IpcMethod::DownloadRemoveTask,
        {{QStringLiteral("taskId"), taskId}});
}

void DownloadManagerRemote::setDownloadPath(const QString &path)
{
    IpcClient::instance()->notify(
        IpcMethod::DownloadSetDownloadPath,
        {{QStringLiteral("path"), path}});
}

void DownloadManagerRemote::onIpcEvent(const QString &event, const QCborMap &payload)
{
    if (!m_owner)
        return;

    if (event == IpcEvent::DownloadSnapshot) {
        m_owner->applyRemoteSnapshot(payload);
    } else if (event == IpcEvent::DownloadChanged) {
        m_owner->applyRemoteChange(payload);
    }
}
