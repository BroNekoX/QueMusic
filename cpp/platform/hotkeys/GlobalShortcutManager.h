// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
//
// 系统级全局快捷键门面：动作表 / 配置读取 / 注册编排 / 动作分发，接一次线按平台选后端。
// 必须在持有 Playback 的进程（daemon / 单进程宿主）创建，UI 关闭后托盘播放仍可被系统键
// 控制；UI 客户端进程不注册。应用内快捷键（components/ShortCut.qml + main.qml）与本模块
// 互不影响。动作键位持久化在 Config::osHotkeys（JSON），总开关 Config::openOsHotkey。
#pragma once

#include <QHash>
#include <QKeySequence>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVector>

class FavoritesModel;
class GlobalShortcutBackend;
class Playback;

class GlobalShortcutManager final : public QObject
{
    Q_OBJECT

public:
    struct ActionDef
    {
        QString id;
        QString defaultKey;  // PortableText 记法；空串 = 默认不设置，由用户自行录制
    };

    // 动作表（单一事实源）：设置页经 Config::osHotkeyActions() 取同一份数据渲染
    static const QVector<ActionDef> &actions();
    // 平台后端名（不可用平台返回空串），随注册状态同步给设置页
    static QString backendName();

    explicit GlobalShortcutManager(QObject *parent = nullptr);
    ~GlobalShortcutManager() override;

    // 退出路径显式注销（quitAll / ~App），析构时兜底
    void shutdown();

signals:
    // 收藏切换在 daemon 侧落库后广播：UI 客户端的收藏模型跨进程，需要 reload 提示
    void favoriteToggled();
    // 主窗口显隐切换：窗口真实状态只有 UI 进程知道（daemon 侧经 AppToggleMainWindow
    // 事件转交，单进程宿主由 App 直连本信号），隐藏动作在 UI 侧复用 requestClose 关窗逻辑
    void mainWindowToggleRequested();

private:
    void bindPlayback();
    void apply();
    void dispatch(const QString &id);
    void toggleFavorite();

    GlobalShortcutBackend *m_backend = nullptr;
    QPointer<Playback> m_playback;
    FavoritesModel *m_favorites = nullptr;  // 收藏切换用，首次触发时懒创建
    QHash<QString, QString> m_status;       // 动作 id → registered / failed / off / unset / unsupported
};
