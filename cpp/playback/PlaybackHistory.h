// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include <QAbstractListModel>
#include <QCborMap>
#include <QDateTime>
#include <QString>
#include <QVariantMap>
#include <QVector>
#include <QtQml/qqmlregistration.h>

class PlaybackHistoryRemote;

struct HistoryEntry {
    QString title;
    QString artist;
    QString path;
    QString cover;
    int source = -1;
    int duration = 0;
    qint64 time = 0;

    bool operator==(const HistoryEntry &other) const = default;
};

class PlaybackHistory : public QAbstractListModel
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged FINAL)

public:
    enum Roles {
        TitleRole = Qt::UserRole + 1,
        ArtistRole,
        PathRole,
        SourceRole,
        CoverRole,
        DurationRole,
        TimeRole
    };

    explicit PlaybackHistory(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE QVariantMap get(int index) const;
    Q_INVOKABLE void remove(int index, int count = 1);
    Q_INVOKABLE void clear();

    void add(const HistoryEntry &entry);
    void load();
    void save();
    void setLimit(int limit)
    {
        m_limit = qMax(20, limit);
        if (m_entries.size() > m_limit)
            trim();
    }

    // 序列化与远程镜像同步接口（供 Daemon RPC 与 UiClient Proxy 使用）
    static QCborMap entryToCbor(const HistoryEntry &entry);
    static HistoryEntry entryFromCbor(const QCborMap &map);
    QCborMap buildSnapshot() const;

    void applyRemoteReset(const QVector<HistoryEntry> &entries, int limit = -1);
    void applyRemoteAdd(const HistoryEntry &entry);
    void applyRemoteRemove(int index, int count = 1);
    void applyRemoteClear();

signals:
    void countChanged();

private:
    void trim();

    QVector<HistoryEntry> m_entries;
    int m_limit = 200;
    PlaybackHistoryRemote *m_remote = nullptr;
};