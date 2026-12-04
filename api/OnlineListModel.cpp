// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "OnlineListModel.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace {

// 预置常用字段，保证 roleNames 在模型第一次被 QML 使用前就稳定。
// 脚本音源返回的额外字段会在 append 时自动追加为新的 role。
const char *const kSeedColumns[] = {
    "title", "artist", "album", "cover", "hash", "hashhq", "hashsq",
    "duration", "source", "playcount", "paytype", "category", "id", "tagid",
    "url", "fileName", "author_name", "user", "avatar", "content", "liked",
    "replies", "time"
};

} // namespace

OnlineListModel::OnlineListModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_rowOffsets.append(0);   // 行数恒等于 offsets.size() - 1
    m_columns.reserve(int(std::size(kSeedColumns)) + 8);
    for (const char *column : kSeedColumns)
        columnFor(QString::fromLatin1(column));
}

int OnlineListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : qMax(0, int(m_rowOffsets.size()) - 1);
}

QVariant OnlineListModel::data(const QModelIndex &index, int role) const
{
    const int column = role - int(Qt::UserRole);
    const int row = index.row();
    if (!index.isValid() || column < 0 || row < 0 || row + 1 >= int(m_rowOffsets.size()))
        return QVariant();
    const int begin = m_rowOffsets.at(row);
    return column < (m_rowOffsets.at(row + 1) - begin) ? m_cells.at(begin + column)
                                                       : QVariant();
}

QHash<int, QByteArray> OnlineListModel::roleNames() const
{
    return m_roleNames;
}

int OnlineListModel::columnFor(const QString &name)
{
    const auto it = m_columnIndex.constFind(name);
    if (it != m_columnIndex.constEnd())
        return it.value();

    constexpr int kMaxColumns = 64;
    if (m_columns.size() >= kMaxColumns)
        return -1;

    const int column = int(m_columns.size());
    m_columns.append(name);
    m_columnIndex.insert(name, column);
    m_roleNames.insert(int(Qt::UserRole) + column, name.toLatin1());
    // 不回填历史行：data() 对短行直接返回空值，避免新增字段时 O(rows) 停顿
    return column;
}

void OnlineListModel::ensureColumns(const QVector<QVariantMap> &items)
{
    for (const QVariantMap &item : items)
        for (auto it = item.constBegin(); it != item.constEnd(); ++it)
            if (!m_columnIndex.contains(it.key()))
                columnFor(it.key());
}

QVariantMap OnlineListModel::get(int index) const
{
    if (index < 0 || index + 1 >= int(m_rowOffsets.size()))
        return {};

    const int begin = m_rowOffsets.at(index);
    const int end = m_rowOffsets.at(index + 1);
    QVariantMap item;
    for (int cell = begin; cell < end; ++cell) {
        const QVariant &value = m_cells.at(cell);
        if (value.isValid())
            item.insert(m_columns.at(cell - begin), value);
    }
    return item;
}

void OnlineListModel::clear()
{
    if (rowCount() == 0) return;
    beginResetModel();
    m_cells.clear();
    m_rowOffsets.clear();
    m_rowOffsets.append(0);
    endResetModel();
    emit countChanged();
}

void OnlineListModel::append(const QVariant &items)
{
    QVariantList list;
    if (items.canConvert<QVariantMap>())
        list.append(items.toMap());
    else if (items.canConvert<QVariantList>())
        list = items.toList();
    appendItems(list);
}

void OnlineListModel::appendItems(const QVariantList &items)
{
    if (items.isEmpty())
        return;

    QVector<QVariantMap> maps;
    maps.reserve(items.size());
    for (const QVariant &value : items)
        maps.append(value.toMap());

    ensureColumns(maps);

    const int width = int(m_columns.size());
    const int start = rowCount();
    QVector<QVariant> row(width);

    beginInsertRows(QModelIndex(), start, start + int(maps.size()) - 1);
    for (const QVariantMap &item : std::as_const(maps)) {
        row.fill(QVariant());
        for (auto it = item.constBegin(); it != item.constEnd(); ++it) {
            const int column = m_columnIndex.value(it.key(), -1);
            if (column >= 0 && column < width)
                row[column] = it.value();
        }
        int used = width;
        while (used > 0 && !row.at(used - 1).isValid())
            --used;

        for (int cell = 0; cell < used; ++cell)
            m_cells.append(row.at(cell));
        m_rowOffsets.append(int(m_cells.size()));
    }
    endInsertRows();
    emit countChanged();
}

void OnlineListModel::remove(int index, int count)
{
    const int rows = rowCount();
    if (count <= 0 || index < 0 || index >= rows)
        return;

    const int last = std::min(index + count, rows);
    const int cellBegin = m_rowOffsets.at(index);
    const int cellCount = m_rowOffsets.at(last) - cellBegin;

    beginRemoveRows(QModelIndex(), index, last - 1);
    m_cells.remove(cellBegin, cellCount);
    m_rowOffsets.remove(index + 1, last - index);
    for (int i = index + 1; i < int(m_rowOffsets.size()); ++i)
        m_rowOffsets[i] -= cellCount;
    endRemoveRows();
    emit countChanged();
}
