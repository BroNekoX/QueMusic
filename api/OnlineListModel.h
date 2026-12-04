// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 列式 OnlineListModel：行内单元格连续存放，data() 是一次下标访问，
// 且行尾整段空列不占内存（一首歌通常只填一半 role）。

#ifndef ONLINELISTMODEL_H
#define ONLINELISTMODEL_H

#include <QAbstractListModel>
#include <QHash>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>
#include <QtQmlIntegration/qqmlintegration.h>

class OnlineListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged FINAL)

public:
    explicit OnlineListModel(QObject *parent = nullptr);
    ~OnlineListModel() override = default;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE QVariantMap get(int index) const;
    Q_INVOKABLE void clear();
    Q_INVOKABLE void append(const QVariant &items);
    Q_INVOKABLE void remove(int index, int count = 1);

signals:
    void countChanged();

private:
    void appendItems(const QVariantList &items);
    int columnFor(const QString &name);
    void ensureColumns(const QVector<QVariantMap> &items);

    QVector<QVariant> m_cells;   // 所有行共用一块连续存储
    QVector<int> m_rowOffsets;   // 行 i 的起始下标，末尾多存一个总长度
    QStringList m_columns;
    QHash<QString, int> m_columnIndex;
    QHash<int, QByteArray> m_roleNames;
};

#endif // ONLINELISTMODEL_H
