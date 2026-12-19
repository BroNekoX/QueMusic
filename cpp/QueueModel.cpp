// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "QueueModel.h"

#include "DbService.h"
#include "daemon/ProcessMode.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "proxy/QueueModelRemote.h"

#include <QCborValue>
#include <QDebug>
#include <QPointer>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QVariant>

namespace {

QString sqlError(const QString &prefix, const QSqlError &error)
{
    return prefix + QStringLiteral(": ") + error.text();
}

bool readPlaylist(QSqlDatabase &db, int id, QString &name, QVector<QueueTrack> &songs,
                  QString *error)
{
    QSqlQuery meta(db);
    meta.prepare(QStringLiteral("SELECT name FROM playlists WHERE id = :id"));
    meta.bindValue(QStringLiteral(":id"), id);
    if (!meta.exec()) {
        if (error)
            *error = sqlError(QStringLiteral("加载播放列表失败"), meta.lastError());
        return false;
    }
    if (!meta.next()) {
        if (error)
            *error = QStringLiteral("播放列表不存在");
        return false;
    }
    name = meta.value(0).toString();

    QSqlQuery query(db);
    query.prepare(QStringLiteral(
        "SELECT name, path, songer, source FROM playlist_songs "
        "WHERE playlist_id = :id ORDER BY position ASC"));
    query.bindValue(QStringLiteral(":id"), id);
    if (!query.exec()) {
        if (error)
            *error = sqlError(QStringLiteral("加载播放列表失败"), query.lastError());
        return false;
    }

    while (query.next()) {
        QueueTrack track;
        track.name = query.value(0).toString();
        track.path = query.value(1).toString();
        track.artist = query.value(2).toString();
        track.source = query.value(3).toInt();
        songs.append(track);
    }
    return true;
}

}

SavedPlaylistsModel::SavedPlaylistsModel(QObject *parent)
    : QAbstractListModel(parent)
{
    if (!isUiClient())
        reload();
}

int SavedPlaylistsModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_items.size());
}

QVariant SavedPlaylistsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
        return {};
    const Item &item = m_items.at(index.row());
    switch (role) {
    case PlaylistIdRole: return item.id;
    case NameRole:       return item.name;
    case SongCountRole:  return item.songCount;
    case CreatedAtRole:  return item.createdAt;
    default:             return {};
    }
}

QHash<int, QByteArray> SavedPlaylistsModel::roleNames() const
{
    return {
        {PlaylistIdRole, "playlistId"},
        {NameRole, "name"},
        {SongCountRole, "songCount"},
        {CreatedAtRole, "createdAt"}
    };
}

void SavedPlaylistsModel::reload()
{
    if (isUiClient())
        return;

    const quint64 generation = m_generation.fetch_add(1) + 1;
    QPointer<SavedPlaylistsModel> self(this);
    DbService::instance()->submit([self, generation](QSqlDatabase &db) {
        QVector<Item> rows;
        QSqlQuery query(db);
        if (query.exec(QStringLiteral(
                "SELECT p.id, p.name, COUNT(s.playlist_id), p.created_at "
                "FROM playlists p "
                "LEFT JOIN playlist_songs s ON s.playlist_id = p.id "
                "GROUP BY p.id "
                "ORDER BY p.updated_at DESC, p.id DESC"))) {
            while (query.next()) {
                Item item;
                item.id = query.value(0).toInt();
                item.name = query.value(1).toString();
                item.songCount = query.value(2).toInt();
                item.createdAt = query.value(3).toDateTime();
                rows.append(item);
            }
        } else {
            qWarning() << "[playlist] 读取保存列表失败:" << query.lastError().text();
        }
        DbService::post(self, [self, generation, rows] {
            if (self)
                self->applyRows(generation, rows);
        });
    });
}

void SavedPlaylistsModel::applyRows(quint64 generation, const QVector<Item> &rows)
{
    if (generation != m_generation.load())
        return;
    const int previousCount = int(m_items.size());
    beginResetModel();
    m_items = rows;
    endResetModel();
    if (previousCount != int(rows.size()))
        emit countChanged();
    emit loaded();
}

QCborMap SavedPlaylistsModel::itemToCbor(const Item &item)
{
    return {
        {QStringLiteral("id"), item.id},
        {QStringLiteral("name"), item.name},
        {QStringLiteral("songCount"), item.songCount},
        {QStringLiteral("createdAt"), item.createdAt.isValid() ? item.createdAt.toMSecsSinceEpoch() : qint64(0)}
    };
}

SavedPlaylistsModel::Item SavedPlaylistsModel::itemFromCbor(const QCborMap &map)
{
    Item item;
    item.id = int(map.value(QStringLiteral("id")).toInteger(-1));
    item.name = map.value(QStringLiteral("name")).toString();
    item.songCount = int(map.value(QStringLiteral("songCount")).toInteger(0));
    const QCborValue createdVal = map.value(QStringLiteral("createdAt"));
    if (createdVal.isInteger()) {
        const qint64 ms = createdVal.toInteger(0);
        if (ms > 0)
            item.createdAt = QDateTime::fromMSecsSinceEpoch(ms);
    } else if (createdVal.isString()) {
        item.createdAt = QDateTime::fromString(createdVal.toString(), Qt::ISODate);
    }
    return item;
}

QCborArray SavedPlaylistsModel::toCborArray() const
{
    QCborArray array;
    for (const Item &item : m_items)
        array.append(itemToCbor(item));
    return array;
}

QVector<SavedPlaylistsModel::Item> SavedPlaylistsModel::fromCborArray(const QCborArray &array)
{
    QVector<Item> rows;
    rows.reserve(array.size());
    for (const QCborValue &value : array) {
        if (value.isMap())
            rows.append(itemFromCbor(value.toMap()));
    }
    return rows;
}

void SavedPlaylistsModel::applyRemoteRows(const QVector<Item> &rows)
{
    m_generation.fetch_add(1);
    if (m_items == rows) {
        emit loaded();
        return;
    }
    const int previousCount = int(m_items.size());
    beginResetModel();
    m_items = rows;
    endResetModel();
    if (previousCount != int(rows.size()))
        emit countChanged();
    emit loaded();
}

PlaylistPreviewModel::PlaylistPreviewModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int PlaylistPreviewModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_songs.size());
}

QVariant PlaylistPreviewModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_songs.size())
        return {};
    const QueueTrack &song = m_songs.at(index.row());
    switch (role) {
    case NameRole:   return song.name;
    case PathRole:   return song.path;
    case ArtistRole: return song.artist;
    case SourceRole: return song.source;
    default:         return {};
    }
}

QHash<int, QByteArray> PlaylistPreviewModel::roleNames() const
{
    return {
        {NameRole, "name"},
        {PathRole, "path"},
        {ArtistRole, "artist"},
        {SourceRole, "source"}
    };
}

void PlaylistPreviewModel::load(int playlistId)
{
    if (playlistId <= 0) {
        clear();
        return;
    }

    const quint64 generation = m_generation.fetch_add(1) + 1;
    if (!m_songs.isEmpty()) {
        beginResetModel();
        m_songs.clear();
        endResetModel();
        emit countChanged();
    }

    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::QueuePreviewPlaylist, {
            {QStringLiteral("id"), playlistId}
        });
        return;
    }

    QPointer<PlaylistPreviewModel> self(this);
    DbService::instance()->submit([self, generation, playlistId](QSqlDatabase &db) {
        QString name;
        QVector<QueueTrack> songs;
        readPlaylist(db, playlistId, name, songs, nullptr);

        DbService::post(self, [self, generation, playlistId, name, songs] {
            if (self)
                self->applySongs(generation, playlistId, name, songs);
        });
    });
}

void PlaylistPreviewModel::clear()
{
    m_generation.fetch_add(1);
    if (!m_songs.isEmpty()) {
        beginResetModel();
        m_songs.clear();
        endResetModel();
        emit countChanged();
    }
    m_name.clear();
    m_playlistId = -1;
    emit loaded();
}

void PlaylistPreviewModel::applySongs(quint64 generation, int playlistId,
                                      const QString &name, const QVector<QueueTrack> &songs)
{
    if (generation != m_generation.load())
        return;
    beginResetModel();
    m_songs = songs;
    m_name = name;
    m_playlistId = playlistId;
    endResetModel();
    emit countChanged();
    emit loaded();
}

QCborMap PlaylistPreviewModel::buildSnapshot() const
{
    QCborArray songs;
    for (const QueueTrack &track : m_songs)
        songs.append(QueueModel::itemToCbor(track));
    return {
        {QStringLiteral("playlistId"), m_playlistId},
        {QStringLiteral("name"), m_name},
        {QStringLiteral("songs"), songs}
    };
}

void PlaylistPreviewModel::applyRemoteSongs(int playlistId, const QString &name,
                                            const QVector<QueueTrack> &songs)
{
    m_generation.fetch_add(1);
    const int previousCount = int(m_songs.size());
    if (m_songs != songs) {
        beginResetModel();
        m_songs = songs;
        endResetModel();
    }
    m_name = name;
    m_playlistId = playlistId;
    if (previousCount != int(m_songs.size()))
        emit countChanged();
    emit loaded();
}

QueueModel::QueueModel(QObject *parent)
    : QAbstractListModel(parent)
    , m_savedPlaylists(new SavedPlaylistsModel(this))
    , m_preview(new PlaylistPreviewModel(this))
{
    if (isUiClient())
        m_remote = new QueueModelRemote(this, this);
}

int QueueModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_items.size());
}

QVariant QueueModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
        return {};
    const QueueTrack &track = m_items.at(index.row());
    switch (role) {
    case NameRole:   return track.name;
    case PathRole:   return track.path;
    case ArtistRole: return track.artist;
    case SourceRole: return track.source;
    default:         return {};
    }
}

QHash<int, QByteArray> QueueModel::roleNames() const
{
    return {
        {NameRole, "name"},
        {PathRole, "path"},
        {ArtistRole, "artist"},
        {SourceRole, "source"}
    };
}

QVariantMap QueueModel::get(int index) const
{
    if (index < 0 || index >= m_items.size())
        return {};
    return m_items.at(index).toMap();
}

QueueTrack QueueModel::trackAt(int index) const
{
    return index >= 0 && index < m_items.size() ? m_items.at(index) : QueueTrack();
}

void QueueModel::append(const QVariantMap &item)
{
    appendTrack(QueueTrack::fromMap(item));
}

void QueueModel::appendTrack(const QueueTrack &track)
{
    applyRemoteAppend(track);
    if (isUiClient()) {
        if (m_remote)
            m_remote->noteOptimisticAppend(track.path);
        IpcClient::instance()->notify(IpcMethod::QueueAppend, {
            {QStringLiteral("item"), itemToCbor(track)}
        });
    }
}

void QueueModel::applyOptimisticAppend(const QueueTrack &track)
{
    applyRemoteAppend(track);
    if (isUiClient() && m_remote)
        m_remote->noteOptimisticAppend(track.path);
}

int QueueModel::appendBatch(const QVariantList &items, bool skipExisting)
{
    QVector<QueueTrack> tracks;
    tracks.reserve(items.size());
    for (const QVariant &entry : items)
        tracks.append(QueueTrack::fromMap(entry.toMap()));
    return appendTracks(tracks, skipExisting);
}

int QueueModel::appendTracks(const QVector<QueueTrack> &source, bool skipExisting)
{
    if (source.isEmpty())
        return 0;

    QVector<QueueTrack> tracks;
    tracks.reserve(source.size());
    QSet<QString> seen;
    for (const QueueTrack &track : source) {
        if (track.path.isEmpty())
            continue;
        if (skipExisting) {
            if (m_indexOfPath.contains(track.path) || seen.contains(track.path))
                continue;
            seen.insert(track.path);
        }
        tracks.append(track);
    }
    if (tracks.isEmpty())
        return 0;

    const int first = int(m_items.size());
    beginInsertRows(QModelIndex(), first, first + int(tracks.size()) - 1);
    m_items += tracks;
    endInsertRows();
    appendIndex(first);
    emit countChanged();
    emit contentsChanged();

    if (isUiClient()) {
        if (m_remote)
            m_remote->noteOptimisticAppendBatch(int(tracks.size()), tracks.first().path, tracks.last().path);
        QCborArray items;
        for (const QueueTrack &track : tracks)
            items.append(itemToCbor(track));
        IpcClient::instance()->notify(IpcMethod::QueueAppendBatch, {
            {QStringLiteral("items"), items},
            {QStringLiteral("skipExisting"), skipExisting}
        });
    }
    return int(tracks.size());
}

void QueueModel::insert(int index, const QVariantMap &item)
{
    insertTrack(index, QueueTrack::fromMap(item));
}

void QueueModel::insertTrack(int index, const QueueTrack &track)
{
    const int target = qBound(0, index, int(m_items.size()));
    const int appendedIdx = int(m_items.size());
    applyRemoteInsert(target, track);

    if (isUiClient()) {
        if (m_remote) {
            m_remote->noteOptimisticAppend(track.path);
            if (target < appendedIdx)
                m_remote->noteOptimisticMove(appendedIdx, target);
        }
        IpcClient::instance()->notify(IpcMethod::QueueAppend, {
            {QStringLiteral("item"), itemToCbor(track)}
        });
        if (target < appendedIdx) {
            IpcClient::instance()->notify(IpcMethod::QueueMoveTo, {
                {QStringLiteral("from"), appendedIdx},
                {QStringLiteral("to"), target}
            });
        }
    }
}

void QueueModel::moveTo(int from, int to)
{
    if (from < 0 || from >= m_items.size())
        return;
    const int last = int(m_items.size()) - 1;
    const int dest = qBound(0, to > from ? to - 1 : to, last);
    if (dest == from)
        return;
    applyRemoteMoveTo(from, to);

    if (isUiClient()) {
        if (m_remote)
            m_remote->noteOptimisticMove(from, to);
        IpcClient::instance()->notify(IpcMethod::QueueMoveTo, {
            {QStringLiteral("from"), from},
            {QStringLiteral("to"), to}
        });
    }
}

void QueueModel::remove(int index, int count)
{
    if (index < 0 || count <= 0 || index >= m_items.size())
        return;
    count = qMin(count, int(m_items.size()) - index);
    applyRemoteRemove(index, count);

    if (isUiClient()) {
        if (m_remote)
            m_remote->noteOptimisticRemove(index, count);
        IpcClient::instance()->notify(IpcMethod::QueueRemove, {
            {QStringLiteral("index"), index},
            {QStringLiteral("count"), count}
        });
    }
}

void QueueModel::clear()
{
    if (m_items.isEmpty())
        return;
    applyRemoteClear();

    if (isUiClient()) {
        if (m_remote)
            m_remote->noteOptimisticClear();
        IpcClient::instance()->notify(IpcMethod::QueueClear);
    }
}

int QueueModel::indexOfPath(const QString &path) const
{
    return m_indexOfPath.value(path, -1);
}

void QueueModel::rebuildIndex()
{
    m_indexOfPath.clear();
    m_indexOfPath.reserve(m_items.size());
    for (int i = 0; i < m_items.size(); ++i) {
        const QString &path = m_items.at(i).path;
        if (!path.isEmpty() && !m_indexOfPath.contains(path))
            m_indexOfPath.insert(path, i);
    }
}

void QueueModel::appendIndex(int first)
{
    for (int i = first; i < m_items.size(); ++i) {
        const QString &path = m_items.at(i).path;
        if (!path.isEmpty() && !m_indexOfPath.contains(path))
            m_indexOfPath.insert(path, i);
    }
}

void QueueModel::reindexFrom(int index)
{
    QSet<QString> handled;
    handled.reserve(int(m_items.size()) - index);
    for (int i = index; i < m_items.size(); ++i) {
        const QString &path = m_items.at(i).path;
        if (path.isEmpty() || handled.contains(path))
            continue;
        auto it = m_indexOfPath.find(path);
        if (it == m_indexOfPath.end()) {
            m_indexOfPath.insert(path, i);
            handled.insert(path);
        } else if (it.value() >= index) {
            it.value() = i;
            handled.insert(path);
        }
    }
}

void QueueModel::setPlayListIndex(int index)
{
    const int size = int(m_items.size());
    const int clamped = size == 0 ? -1 : qBound(-1, index, size - 1);
    if (m_playListIndex == clamped)
        return;
    m_playListIndex = clamped;
    emit playListIndexChanged();
    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::QueueSetPlayListIndex, {
            {QStringLiteral("index"), clamped}
        });
    }
}

QCborMap QueueModel::itemToCbor(const QueueTrack &track)
{
    return {
        {QStringLiteral("name"), track.name},
        {QStringLiteral("path"), track.path},
        {QStringLiteral("songer"), track.artist},
        {QStringLiteral("source"), track.source}
    };
}

QueueTrack QueueModel::itemFromCbor(const QCborMap &map)
{
    QueueTrack track;
    track.name = map.value(QStringLiteral("name")).toString();
    track.path = map.value(QStringLiteral("path")).toString();
    track.artist = map.value(QStringLiteral("songer")).toString();
    track.source = int(map.value(QStringLiteral("source")).toInteger(-1));
    return track;
}

QCborMap QueueModel::buildSnapshot() const
{
    QCborArray items;
    for (const QueueTrack &track : m_items)
        items.append(itemToCbor(track));
    QCborMap snapshot{
        {QStringLiteral("items"), items},
        {QStringLiteral("playListIndex"), m_playListIndex}
    };
    if (m_savedPlaylists)
        snapshot.insert(QStringLiteral("savedPlaylists"), m_savedPlaylists->toCborArray());
    if (m_preview && m_preview->playlistId() > 0)
        snapshot.insert(QStringLiteral("preview"), m_preview->buildSnapshot());
    return snapshot;
}

void QueueModel::applyRemoteReset(const QVector<QueueTrack> &tracks, int playListIndex,
                                  bool hasPlayListIndex)
{
    if (m_items != tracks) {
        const int prevCount = int(m_items.size());
        beginResetModel();
        m_items = tracks;
        rebuildIndex();
        endResetModel();
        if (prevCount != int(m_items.size()))
            emit countChanged();
        emit contentsChanged();
    }
    if (hasPlayListIndex) {
        applyRemotePlayListIndex(playListIndex);
    } else if (m_playListIndex >= int(m_items.size())) {
        applyRemotePlayListIndex(m_items.isEmpty() ? -1 : int(m_items.size()) - 1);
    }
}

void QueueModel::applyRemoteAppend(const QueueTrack &track)
{
    const int index = int(m_items.size());
    beginInsertRows(QModelIndex(), index, index);
    m_items.append(track);
    endInsertRows();
    if (!track.path.isEmpty() && !m_indexOfPath.contains(track.path))
        m_indexOfPath.insert(track.path, index);
    emit countChanged();
    emit contentsChanged();
}

void QueueModel::applyRemoteAppendBatch(const QVector<QueueTrack> &source, bool skipExisting)
{
    if (source.isEmpty())
        return;

    QVector<QueueTrack> tracks;
    tracks.reserve(source.size());
    QSet<QString> seen;
    for (const QueueTrack &track : source) {
        if (track.path.isEmpty())
            continue;
        if (skipExisting) {
            if (m_indexOfPath.contains(track.path) || seen.contains(track.path))
                continue;
            seen.insert(track.path);
        }
        tracks.append(track);
    }
    if (tracks.isEmpty())
        return;

    const int first = int(m_items.size());
    beginInsertRows(QModelIndex(), first, first + int(tracks.size()) - 1);
    m_items += tracks;
    endInsertRows();
    appendIndex(first);
    emit countChanged();
    emit contentsChanged();
}

void QueueModel::applyRemoteInsert(int index, const QueueTrack &track)
{
    index = qBound(0, index, int(m_items.size()));
    beginInsertRows(QModelIndex(), index, index);
    m_items.insert(index, track);
    endInsertRows();
    reindexFrom(index);
    if (m_playListIndex >= 0 && index <= m_playListIndex) {
        ++m_playListIndex;
        emit playListIndexChanged();
    }
    emit countChanged();
    emit contentsChanged();
}

void QueueModel::applyRemoteMoveTo(int from, int to)
{
    if (from < 0 || from >= m_items.size())
        return;
    const int last = int(m_items.size()) - 1;
    const int dest = qBound(0, to > from ? to - 1 : to, last);
    if (dest == from)
        return;
    if (!beginMoveRows(QModelIndex(), from, from, QModelIndex(), dest > from ? dest + 1 : dest))
        return;
    m_items.move(from, dest);
    endMoveRows();
    rebuildIndex();
    emit contentsChanged();

    if (m_playListIndex >= 0) {
        int moved = m_playListIndex;
        if (moved == from)
            moved = dest;
        else if (from < moved && dest >= moved)
            moved -= 1;
        else if (from > moved && dest <= moved)
            moved += 1;
        if (moved != m_playListIndex) {
            m_playListIndex = moved;
            emit playListIndexChanged();
        }
    }
}

void QueueModel::applyRemoteRemove(int index, int count)
{
    if (index < 0 || count <= 0 || index >= m_items.size())
        return;
    count = qMin(count, int(m_items.size()) - index);
    beginRemoveRows(QModelIndex(), index, index + count - 1);
    m_items.remove(index, count);
    endRemoveRows();
    rebuildIndex();

    int nextIndex = m_playListIndex;
    if (nextIndex >= 0) {
        if (nextIndex >= index + count)
            nextIndex -= count;
        else if (nextIndex >= index)
            nextIndex = -1;
    }
    if (m_items.isEmpty())
        nextIndex = -1;
    if (nextIndex != m_playListIndex) {
        m_playListIndex = nextIndex;
        emit playListIndexChanged();
    }
    emit countChanged();
    emit contentsChanged();
}

void QueueModel::applyRemoteClear()
{
    if (m_items.isEmpty())
        return;
    beginResetModel();
    m_items.clear();
    m_indexOfPath.clear();
    endResetModel();
    if (m_playListIndex != -1) {
        m_playListIndex = -1;
        emit playListIndexChanged();
    }
    emit countChanged();
    emit contentsChanged();
}

void QueueModel::applyRemotePlayListIndex(int index)
{
    const int size = int(m_items.size());
    const int clamped = size == 0 ? -1 : qBound(-1, index, size - 1);
    if (m_playListIndex == clamped)
        return;
    m_playListIndex = clamped;
    emit playListIndexChanged();
}

void QueueModel::savePlaylist(const QString &name)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        emit playlistError(QStringLiteral("请输入播放列表名称"));
        return;
    }
    if (m_items.isEmpty()) {
        emit playlistError(QStringLiteral("当前播放列表为空"));
        return;
    }

    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::QueueSavePlaylist, {
            {QStringLiteral("name"), trimmed}
        });
        return;
    }

    const QVector<QueueTrack> songs = m_items;
    const int count = int(songs.size());
    QPointer<QueueModel> self(this);
    DbService::instance()->submit([self, trimmed, songs, count](QSqlDatabase &db) {
        QString error;
        int id = -1;
        const bool inTransaction = db.transaction();
        if (!inTransaction) {
            DbService::markWriteFailed(db.lastError());
            error = sqlError(QStringLiteral("保存播放列表失败"), db.lastError());
        }

        if (error.isEmpty()) {
            QSqlQuery query(db);
            if (!query.prepare(QStringLiteral("INSERT INTO playlists (name) VALUES (:name)"))) {
                error = sqlError(QStringLiteral("保存播放列表失败"), query.lastError());
            } else {
                query.bindValue(QStringLiteral(":name"), trimmed);
                if (!query.exec()) {
                    DbService::markWriteFailed(query.lastError());
                    error = sqlError(QStringLiteral("保存播放列表失败"), query.lastError());
                } else {
                    id = int(query.lastInsertId().toLongLong());
                    if (id <= 0)
                        error = QStringLiteral("保存播放列表失败");
                }
            }
        }

        if (error.isEmpty()) {
            QSqlQuery query(db);
            if (!query.prepare(QStringLiteral(
                    "INSERT INTO playlist_songs "
                    "(playlist_id, position, name, path, songer, source) "
                    "VALUES (:playlist, :position, :name, :path, :songer, :source)"))) {
                error = sqlError(QStringLiteral("保存播放列表失败"), query.lastError());
            } else {
                for (int i = 0; i < songs.size(); ++i) {
                    const QueueTrack &track = songs.at(i);
                    query.bindValue(QStringLiteral(":playlist"), id);
                    query.bindValue(QStringLiteral(":position"), i);
                    query.bindValue(QStringLiteral(":name"), track.name);
                    query.bindValue(QStringLiteral(":path"), track.path);
                    query.bindValue(QStringLiteral(":songer"), track.artist);
                    query.bindValue(QStringLiteral(":source"), track.source);
                    if (!query.exec()) {
                        DbService::markWriteFailed(query.lastError());
                        error = sqlError(QStringLiteral("保存播放列表失败"), query.lastError());
                        break;
                    }
                }
            }
        }

        if (error.isEmpty() && !db.commit()) {
            DbService::markWriteFailed(db.lastError());
            error = sqlError(QStringLiteral("保存播放列表失败"), db.lastError());
        }
        if (!error.isEmpty() && inTransaction)
            db.rollback();

        DbService::post(self, [self, id, trimmed, count, error] {
            if (!self)
                return;
            if (!error.isEmpty()) {
                emit self->playlistError(error);
                return;
            }
            self->m_savedPlaylists->reload();
            emit self->playlistSaved(id, trimmed, count);
        });
    });
}

void QueueModel::loadPlaylist(int id)
{
    if (id <= 0) {
        emit playlistError(QStringLiteral("播放列表不存在"));
        return;
    }

    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::QueueLoadPlaylist, {
            {QStringLiteral("id"), id}
        });
        return;
    }

    QPointer<QueueModel> self(this);
    DbService::instance()->submit([self, id](QSqlDatabase &db) {
        QString error;
        QString name;
        QVector<QueueTrack> songs;
        if (!readPlaylist(db, id, name, songs, &error)) {
            DbService::post(self, [self, error] {
                if (self)
                    emit self->playlistError(error);
            });
            return;
        }

        DbService::post(self, [self, id, name, songs] {
            if (!self)
                return;
            self->beginResetModel();
            self->m_items = songs;
            self->rebuildIndex();
            self->endResetModel();
            if (self->m_playListIndex != -1) {
                self->m_playListIndex = -1;
                emit self->playListIndexChanged();
            }
            emit self->countChanged();
            emit self->contentsChanged();
            emit self->playlistLoaded(id, name, int(songs.size()));
        });
    });
}

void QueueModel::renamePlaylist(int id, const QString &name)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        emit playlistError(QStringLiteral("请输入播放列表名称"));
        return;
    }

    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::QueueRenamePlaylist, {
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), trimmed}
        });
        return;
    }

    QPointer<QueueModel> self(this);
    DbService::instance()->submit([self, id, trimmed](QSqlDatabase &db) {
        QString error;
        QSqlQuery query(db);
        query.prepare(QStringLiteral(
            "UPDATE playlists SET name = :name, updated_at = CURRENT_TIMESTAMP "
            "WHERE id = :id"));
        query.bindValue(QStringLiteral(":name"), trimmed);
        query.bindValue(QStringLiteral(":id"), id);
        if (!query.exec()) {
            DbService::markWriteFailed(query.lastError());
            error = sqlError(QStringLiteral("重命名失败"), query.lastError());
        } else if (query.numRowsAffected() == 0) {
            error = QStringLiteral("播放列表不存在");
        }

        DbService::post(self, [self, id, trimmed, error] {
            if (!self)
                return;
            if (!error.isEmpty()) {
                emit self->playlistError(error);
                return;
            }
            self->m_savedPlaylists->reload();
            emit self->playlistRenamed(id, trimmed);
        });
    });
}

void QueueModel::deletePlaylist(int id)
{
    if (isUiClient()) {
        IpcClient::instance()->notify(IpcMethod::QueueDeletePlaylist, {
            {QStringLiteral("id"), id}
        });
        return;
    }

    QPointer<QueueModel> self(this);
    DbService::instance()->submit([self, id](QSqlDatabase &db) {
        QString error;
        QSqlQuery query(db);
        query.prepare(QStringLiteral("DELETE FROM playlists WHERE id = :id"));
        query.bindValue(QStringLiteral(":id"), id);
        if (!query.exec()) {
            DbService::markWriteFailed(query.lastError());
            error = sqlError(QStringLiteral("删除失败"), query.lastError());
        } else if (query.numRowsAffected() == 0) {
            error = QStringLiteral("播放列表不存在");
        }

        DbService::post(self, [self, id, error] {
            if (!self)
                return;
            if (!error.isEmpty()) {
                emit self->playlistError(error);
                return;
            }
            self->m_savedPlaylists->reload();
            if (self->m_preview->playlistId() == id)
                self->m_preview->clear();
            emit self->playlistRemoved(id);
        });
    });
}

void QueueModel::previewPlaylist(int id)
{
    m_preview->load(id);
}