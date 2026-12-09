// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors
#include "GlobalShortcutManager.h"

#include "Config.h"
#include "Favorites.h"
#include "GlobalShortcutBackend.h"
#include "playback/Playback.h"

#if defined(Q_OS_WIN)
#include "WindowsHotkeyBackend.h"
#elif defined(Q_OS_MACOS)
#include "MacHotkeyBackend.h"
#elif defined(QUEMUSIC_HAS_X11)
#include "X11HotkeyBackend.h"
#else
#include "NullHotkeyBackend.h"
#endif

#include <QJsonDocument>
#include <QJsonObject>
#include <QVariantMap>

namespace {

GlobalShortcutBackend *createBackend(QObject *parent)
{
#if defined(Q_OS_WIN)
    return new WindowsHotkeyBackend(parent);
#elif defined(Q_OS_MACOS)
    return new MacHotkeyBackend(parent);
#elif defined(QUEMUSIC_HAS_X11)
    return new X11HotkeyBackend(parent);
#else
    Q_UNUSED(parent);
    return new NullHotkeyBackend(parent);
#endif
}

struct OsBinding
{
    QString key;
    bool enabled = true;
};

// Config::osHotkeys 的 JSON 结构：{"play":{"key":"Ctrl+Alt+P","enabled":true},...}
// 条目缺省时回退到动作表默认键位且启用——与设置页展示的"预填键位"一致
QHash<QString, OsBinding> readBindings()
{
    QHash<QString, OsBinding> out;
    const QJsonDocument doc = QJsonDocument::fromJson(Config::instance()->osHotkeys().toUtf8());
    if (!doc.isObject())
        return out;
    const QJsonObject root = doc.object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        const QJsonObject entry = it.value().toObject();
        OsBinding binding;
        binding.key = entry.value(QStringLiteral("key")).toString();
        binding.enabled = entry.value(QStringLiteral("enabled")).toBool(true);
        out.insert(it.key(), binding);
    }
    return out;
}

// 全局键必须带 Ctrl/Alt/Meta 修饰（裸键会劫持系统内所有正常输入）；裸 F1-F12 允许。
// 管理器在此统一校验，各后端不再重复判断修饰键。
bool isRegisterableSequence(const QKeySequence &sequence)
{
    if (sequence.isEmpty())
        return false;
    const QKeyCombination combo = sequence[0];
    if (combo.keyboardModifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))
        return true;
    const Qt::Key key = combo.key();
    return key >= Qt::Key_F1 && key <= Qt::Key_F12;
}

} // namespace

const QVector<GlobalShortcutManager::ActionDef> &GlobalShortcutManager::actions()
{
    static const QVector<ActionDef> table = {
        {QStringLiteral("play"),        QStringLiteral("Ctrl+Alt+P")},
        {QStringLiteral("back"),        QStringLiteral("Ctrl+Alt+Left")},
        {QStringLiteral("forward"),     QStringLiteral("Ctrl+Alt+Right")},
        {QStringLiteral("volumeUp"),    QStringLiteral("Ctrl+Alt+Up")},
        {QStringLiteral("volumeDown"),  QStringLiteral("Ctrl+Alt+Down")},
        {QStringLiteral("mute"),        QStringLiteral("Ctrl+Alt+M")},
        {QStringLiteral("seekBack"),    QString()},
        {QStringLiteral("seekForward"), QString()},
        {QStringLiteral("abLoop"),      QStringLiteral("Ctrl+Alt+B")},
        {QStringLiteral("favorite"),    QStringLiteral("Ctrl+Alt+F")},
        // 主窗口显隐：分发不依赖 Playback，经 mainWindowToggleRequested 转交宿主/UI
        {QStringLiteral("mainWindow"),  QStringLiteral("Ctrl+Alt+W")},
    };
    return table;
}

QString GlobalShortcutManager::backendName()
{
#if defined(Q_OS_WIN)
    return QStringLiteral("RegisterHotKey");
#elif defined(Q_OS_MACOS)
    return QStringLiteral("Carbon RegisterEventHotKey");
#elif defined(QUEMUSIC_HAS_X11)
    return QStringLiteral("X11 GrabKey");
#else
    return QString();
#endif
}

GlobalShortcutManager::GlobalShortcutManager(QObject *parent)
    : QObject(parent)
{
    m_backend = createBackend(this);
    bindPlayback();
    if (m_backend)
        connect(m_backend, &GlobalShortcutBackend::shortcutTriggered,
                this, &GlobalShortcutManager::dispatch);

    // 键位 / 总开关变动即时重注册：UI 客户端经 IPC 改到本进程 Config（单进程则进程内直达）
    connect(Config::instance(), &Config::optionChanged, this,
            [this](const QString &key, const QVariant &) {
                if (key == QLatin1String("openOsHotkey") || key == QLatin1String("osHotkeys"))
                    apply();
            });
    apply();
}

GlobalShortcutManager::~GlobalShortcutManager()
{
    shutdown();
}

void GlobalShortcutManager::shutdown()
{
    if (m_backend)
        m_backend->unregisterAll();
}

void GlobalShortcutManager::bindPlayback()
{
    Playback *playback = Playback::create(nullptr, nullptr);
    if (!playback)
        return;
    m_playback = playback;
}

void GlobalShortcutManager::apply()
{
    if (!m_backend)
        return;
    m_backend->unregisterAll();

    QHash<QString, QString> next;
    if (!m_backend->available()) {
        for (const ActionDef &def : actions())
            next.insert(def.id, QStringLiteral("unsupported"));
    } else {
        const bool master = Config::instance()->openOsHotkey();
        const QHash<QString, OsBinding> bindings = readBindings();
        for (const ActionDef &def : actions()) {
            const OsBinding binding = bindings.value(def.id, OsBinding{def.defaultKey, true});
            QString status;
            if (binding.key.isEmpty())
                status = QStringLiteral("unset");
            else if (!master || !binding.enabled)
                status = QStringLiteral("off");
            else {
                const QKeySequence sequence(binding.key, QKeySequence::PortableText);
                status = (isRegisterableSequence(sequence)
                          && m_backend->registerShortcut(def.id, sequence))
                             ? QStringLiteral("registered")
                             : QStringLiteral("failed");
            }
            next.insert(def.id, status);
        }
    }
    if (next == m_status)
        return;
    m_status = next;

    // 注册状态是运行时信息（不落盘）：daemon 内写入后经 optionChanged 广播到 UI 客户端，
    // 单进程宿主下 QML 直接读本进程 Config
    QVariantMap payload;
    payload.insert(QStringLiteral("backend"), backendName());
    QVariantMap actionStatus;
    for (auto it = next.cbegin(); it != next.cend(); ++it)
        actionStatus.insert(it.key(), it.value());
    payload.insert(QStringLiteral("actions"), actionStatus);
    Config::instance()->set_osHotkeyStatus(payload);
}

// 动作语义与 main.qml 应用内快捷键模型保持一致（播放/音量/快进快退/A-B/静音）
void GlobalShortcutManager::dispatch(const QString &id)
{
    // 主窗口显隐不依赖 Playback（UI 关闭后托盘态也要能拉起），先于 m_playback 判空分发
    if (id == QLatin1String("mainWindow")) {
        emit mainWindowToggleRequested();
        return;
    }
    if (!m_playback)
        return;
    if (id == QLatin1String("play"))
        m_playback->togglePlay();
    else if (id == QLatin1String("back"))
        m_playback->previous();
    else if (id == QLatin1String("forward"))
        m_playback->next(false);
    else if (id == QLatin1String("volumeUp"))
        m_playback->stepVolume(m_playback->volumeStep());
    else if (id == QLatin1String("volumeDown"))
        m_playback->stepVolume(-m_playback->volumeStep());
    else if (id == QLatin1String("mute"))
        m_playback->toggleMute();
    else if (id == QLatin1String("seekBack"))
        m_playback->seekBack();
    else if (id == QLatin1String("seekForward"))
        m_playback->seekForward();
    else if (id == QLatin1String("abLoop"))
        m_playback->setAbPoint(m_playback->abA() < 0 || m_playback->abArmed() ? 0 : 1);
    else if (id == QLatin1String("favorite"))
        toggleFavorite();
}

// 收藏切换在 daemon 侧直接落库（不开窗、不依赖 UI）：曲目信息取自 Playback，
// 收藏读写走 FavoritesModel → DbService。封面沿用 saveLastSong 的取法（引擎 urlStr）。
// daemon 内改动只影响本进程模型实例，跨进程同步交给 favoriteToggled 信号由宿主广播。
void GlobalShortcutManager::toggleFavorite()
{
    if (!m_playback || m_playback->musicHash().isEmpty())
        return;
    if (!m_favorites)
        m_favorites = new FavoritesModel(this);
    const QString type = QStringLiteral("song");
    const QString hash = m_playback->musicHash();
    if (m_favorites->isFavorite(hash, type)) {
        m_favorites->removeFavorite(hash, type);
    } else {
        m_favorites->addFavorite(hash, m_playback->musicTitle(), m_playback->musicArtist(),
                                 m_playback->player()->urlStr(), m_playback->musicSource(),
                                 int(m_playback->player()->duration()), type);
    }
    emit favoriteToggled();
}
