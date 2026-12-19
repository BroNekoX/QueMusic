// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
// 每个 .js 音源在独立线程的 QJSEngine 中运行。可选入口：
// meta = {id,name,version,author,description,capabilities:[]}; search(q) -> 歌曲数组;
// musicUrl(t)/getMusicInfo(t) -> URL 或 {url,...}; lyrics(t)/getLyricInfo(t) -> {info,translate};
// 其它 action 同名函数存在即调用；返回值统一走内置音源的归一化与结果路由。

#ifndef SCRIPTSOURCEHOST_H
#define SCRIPTSOURCEHOST_H

#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>

#include "MusicSource.h"

class QJSEngine;
class QNetworkAccessManager;

class ScriptSourceWorker : public QObject
{
    Q_OBJECT
public:
    ~ScriptSourceWorker() override;

public slots:
    void reload(const QString &dir);
    void call(int source, const QString &action, const QVariantMap &args);

signals:
    void plugins(const QVariantList &list);
    void result(const QString &action, const QVariant &data, int source);

private:
    struct Entry
    {
        int id = 0;
        QString name;
        QString file;
        QJSEngine *js = nullptr;
    };
    struct PendingCall
    {
        int source = -1;
        QString action;
        QVariantMap args;
    };

    Entry *find(int id) const;
    QNetworkAccessManager *network();
    void reloadNow(const QString &dir);
    void callNow(int source, const QString &action, const QVariantMap &args);
    void drain();

    QList<Entry *> m_entries;
    QNetworkAccessManager *m_nam = nullptr;
    QList<PendingCall> m_pending;
    bool m_inCall = false;
    bool m_reloadPending = false;
    QString m_reloadDir;
};

class ScriptSourceHost : public MusicSource
{
    Q_OBJECT
public:
    static constexpr int kPluginSourceBase = ApiSource::PluginBase;

    explicit ScriptSourceHost(QObject *parent = nullptr);
    ~ScriptSourceHost() override;

    QString sourceName() const override { return QStringLiteral("脚本音源"); }
    bool isPlugin() const override { return true; }

    void setPluginDir(const QString &dir);
    void reload();
    void request(int sourceId, const QString &action, const QVariantMap &args) override;

    QVariantList plugins() const { return m_plugins; }

signals:
    void pluginsChanged();

private:
    QString m_dir;
    QVariantList m_plugins;
    QThread m_thread;
    ScriptSourceWorker *m_worker = nullptr;
};

#endif // SCRIPTSOURCEHOST_H
