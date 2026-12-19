#include "Config.h"

#include "daemon/ProcessMode.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"
#include "platform/hotkeys/GlobalShortcutManager.h"
#include "playback/Playback.h"

#include <QCborValue>
#include <QDir>
#include <QFileInfo>
#include <QQmlEngine>
#include <QScopedValueRollback>
#include <QStandardPaths>
#include <QVariantList>

namespace {

template <typename T>
T convertConfigValue(const QVariant &value)
{
    return value.value<T>();
}

template <>
QStringList convertConfigValue<QStringList>(const QVariant &value)
{
    if (value.metaType().id() == QMetaType::QStringList)
        return value.toStringList();
    const QVariantList list = value.toList();
    QStringList out;
    out.reserve(list.size());
    for (const QVariant &item : list)
        out.append(item.toString());
    return out;
}

} // namespace

Config *Config::instance()
{
    static Config *instance = nullptr;
    if (!instance) {
        instance = new Config();
        QQmlEngine::setObjectOwnership(instance, QQmlEngine::CppOwnership);
    }
    return instance;
}

Config *Config::create(QQmlEngine *, QJSEngine *)
{
    return instance();
}

Config::RenderOptions Config::readRenderOptions(const QString &configDir)
{
    QString iniPath = configDir + QStringLiteral("/BroNekoX/QueMusic.ini");
#if defined(Q_OS_MACOS)
    // macOS 上 QSettings::IniFormat 优先用 organizationDomain（com.bronekox.quemusic）建目录
    const QString macPath = configDir + QStringLiteral("/com.bronekox.quemusic/QueMusic.ini");
    if (QFileInfo::exists(macPath))
        iniPath = macPath;
#endif
    const SettingsFile file(iniPath);
    RenderOptions options;
    options.gpuRenderMode = file.value(QStringLiteral("Options"), QStringLiteral("gpuRenderMode"), 0).toInt();
    options.timerAnimator = file.value(QStringLiteral("Options"), QStringLiteral("timerAnimator"), false).toBool();
    options.qmlAnimator = file.value(QStringLiteral("Options"), QStringLiteral("qmlAnimator"), false).toBool();
    return options;
}

Config::Config(QObject *parent)
    : QObject(parent)
{
#define QUE_MUSIC_LOAD(TYPE, NAME, DEFAULT) m_##NAME = AppSettings::get<TYPE>(QStringLiteral("Options"), #NAME, DEFAULT);
    QUE_MUSIC_OPTIONS(QUE_MUSIC_LOAD)
#undef QUE_MUSIC_LOAD

    // 在线音乐缓存三项持久化在独立 StreamCache 分组，不能与 Options 混读
#define QUE_MUSIC_STREAM_CACHE_LOAD(TYPE, NAME, DEFAULT) m_##NAME = AppSettings::get<TYPE>(QStringLiteral("StreamCache"), #NAME, DEFAULT);
    QUE_MUSIC_STREAM_CACHE_OPTIONS(QUE_MUSIC_STREAM_CACHE_LOAD)
#undef QUE_MUSIC_STREAM_CACHE_LOAD
    // 上限加载后同样收敛到合法区间，防御手改配置文件产生的越界值
    m_streamCacheLimitMb = qBound(128, m_streamCacheLimitMb, 16384);
    // 旧版在 Unix 上可能保存了丢失首个斜杠的相对路径，不能按进程工作目录解释。
    if (!QDir::isAbsolutePath(m_streamCacheDir))
        m_streamCacheDir.clear();

    // 兼容旧版 LastMedia 记录；没有 hash 就不迁移，省去无意义的读取
    if (m_lastSongHash.isEmpty()) {
        const QString oldHash = AppSettings::get<QString>(QStringLiteral("LastMedia"), "hash", QString());
        if (!oldHash.isEmpty()) {
            m_lastSongName = AppSettings::get<QString>(QStringLiteral("LastMedia"), "name", QString());
            m_lastSongArtist = AppSettings::get<QString>(QStringLiteral("LastMedia"), "artist", QString());
            m_lastSongCover = AppSettings::get<QString>(QStringLiteral("LastMedia"), "cover", QString());
            m_lastSongHash = oldHash;
            m_lastSongSource = AppSettings::get<int>(QStringLiteral("LastMedia"), "source", -1);
        }
    }

    if (isUiClient()) {
        connect(IpcClient::instance(), &IpcClient::eventReceived, this, &Config::onIpcEvent);
    }
}

QCborMap Config::buildSnapshot() const
{
    QCborMap map;
#define QUE_MUSIC_SNAPSHOT(TYPE, NAME, DEFAULT) \
    map.insert(QStringLiteral(#NAME), QCborValue::fromVariant(QVariant::fromValue(m_##NAME)));
    QUE_MUSIC_OPTIONS(QUE_MUSIC_SNAPSHOT)
    QUE_MUSIC_STREAM_CACHE_OPTIONS(QUE_MUSIC_SNAPSHOT)
#undef QUE_MUSIC_SNAPSHOT
    // 全局快捷键注册状态（运行时信息）随快照带出：UI 客户端握手时就能拿到初始状态
    map.insert(QStringLiteral("osHotkeyStatus"),
               QCborValue::fromVariant(QVariant::fromValue(m_osHotkeyStatus)));
    return map;
}

bool Config::applyRemoteValue(const QString &key, const QVariant &value)
{
    // 全局快捷键注册状态：只接受宿主进程推送（applySnapshot / ConfigChanged 均带
    // m_applyingRemote 守卫），不落盘、也不再转发
    if (key == QLatin1String("osHotkeyStatus")) {
        if (m_applyingRemote)
            set_osHotkeyStatus(value.toMap());
        return true;
    }
#define QUE_MUSIC_APPLY(TYPE, NAME, DEFAULT) \
    if (key == QLatin1String(#NAME)) { \
        set_##NAME(convertConfigValue<TYPE>(value)); \
        return true; \
    }
    QUE_MUSIC_OPTIONS(QUE_MUSIC_APPLY)
    QUE_MUSIC_STREAM_CACHE_OPTIONS(QUE_MUSIC_APPLY)
#undef QUE_MUSIC_APPLY
    return false;
}

void Config::applySnapshot(const QCborMap &snapshot)
{
    const QCborMap entries = (snapshot.contains(QStringLiteral("options"))
                              && snapshot.value(QStringLiteral("options")).isMap())
                                 ? snapshot.value(QStringLiteral("options")).toMap()
                                 : snapshot;
    const QScopedValueRollback<bool> guard(m_applyingRemote, true);
    for (auto it = entries.constBegin(); it != entries.constEnd(); ++it) {
        const QString key = it.key().toString();
        if (!key.isEmpty())
            applyRemoteValue(key, it.value().toVariant());
    }
}

// 在线音乐缓存三项：同步机制与通用项一致（setter → persistOrForwardOption + optionChanged），
// 仅多出 limitMb 上限收敛与目录默认值回退两处额外逻辑
QString Config::streamCacheDir() const
{
    // 未自定义时回退 <configDir>/stream_cache，与 QueMusic.ini 同一配置根目录
    static const QString defaultDir = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
                                      + QStringLiteral("/stream_cache");
    return m_streamCacheDir.isEmpty() ? defaultDir : m_streamCacheDir;
}

QString Config::streamCacheStorageDir() const
{
    // 默认目录已专用。自定义目录只操作其下的专用子目录，旧版混放的文件保持原样。
    return m_streamCacheDir.isEmpty() ? streamCacheDir()
                                      : QDir(m_streamCacheDir).filePath(QStringLiteral("QueMusic-StreamCache"));
}

bool Config::selectStreamCacheFolder(const QUrl &folder)
{
    const QString path = folder.toLocalFile();
    if (!QDir::isAbsolutePath(path) || !QFileInfo(path).isDir())
        return false;
    const QString storage = QDir(path).filePath(QStringLiteral("QueMusic-StreamCache"));
    if (QFileInfo(storage).isSymLink() || QFileInfo(storage).isJunction() || !QDir().mkpath(storage)
        || !QFileInfo(storage).isWritable())
        return false;
    set_streamCacheDir(QDir::cleanPath(path));
    refreshStreamCacheUsage();
    return true;
}

void Config::set_streamCacheEnabled(bool enabled)
{
    if (m_streamCacheEnabled == enabled)
        return;
    m_streamCacheEnabled = enabled;
    const QVariant boxed = QVariant::fromValue(enabled);
    persistOrForwardOption("streamCacheEnabled", boxed);
    emit streamCacheEnabledChanged();
    emit optionChanged(QStringLiteral("streamCacheEnabled"), boxed);
}

void Config::set_streamCacheLimitMb(int limitMb)
{
    // 缓存上限只允许 [128, 16384] MB，越界值直接收敛
    limitMb = qBound(128, limitMb, 16384);
    if (m_streamCacheLimitMb == limitMb)
        return;
    m_streamCacheLimitMb = limitMb;
    const QVariant boxed = QVariant::fromValue(limitMb);
    persistOrForwardOption("streamCacheLimitMb", boxed);
    emit streamCacheLimitMbChanged();
    emit optionChanged(QStringLiteral("streamCacheLimitMb"), boxed);
}

void Config::set_streamCacheDir(const QString &dir)
{
    if (!dir.isEmpty() && !QDir::isAbsolutePath(dir))
        return;
    if (m_streamCacheDir == dir)
        return;
    m_streamCacheDir = dir;
    const QVariant boxed = QVariant::fromValue(dir);
    persistOrForwardOption("streamCacheDir", boxed);
    emit streamCacheDirChanged();
    emit optionChanged(QStringLiteral("streamCacheDir"), boxed);
}

// 系统全局快捷键注册状态：宿主进程（daemon / 单进程）由 GlobalShortcutManager 写入；
// 仅宿主对外广播（ApiRpcHandler 把 optionChanged 转 ConfigChanged 推给 UI 客户端），
// 不走 persistOrForwardOption——这是运行时状态，不落盘
void Config::set_osHotkeyStatus(const QVariantMap &status)
{
    if (m_osHotkeyStatus == status)
        return;
    m_osHotkeyStatus = status;
    emit osHotkeyStatusChanged();
    if (!isUiClient())
        emit optionChanged(QStringLiteral("osHotkeyStatus"), QVariant::fromValue(status));
}

// 全局快捷键动作表：直接透出 GlobalShortcutManager::actions()，设置页据此渲染行与默认键位
QVariantList Config::osHotkeyActions() const
{
    QVariantList out;
    for (const GlobalShortcutManager::ActionDef &def : GlobalShortcutManager::actions()) {
        QVariantMap entry;
        entry.insert(QStringLiteral("id"), def.id);
        entry.insert(QStringLiteral("defaultKey"), def.defaultKey);
        out.append(entry);
    }
    return out;
}

// 「在线音乐缓存」占用查询/清除：UiClient 经 IPC；单进程直接读缓存管理器
void Config::refreshStreamCacheUsage()
{
    if (isUiClient()) {
        const auto result = IpcClient::instance()->call(
            IpcMethod::StreamCacheManage,
            {{QStringLiteral("action"), QStringLiteral("usage")}},
            2000);
        // 查询失败/超时时保持 -1（UI 显示 "--"），避免误报成 0
        m_streamCacheUsageBytes =
            result.ok
                ? static_cast<qint64>(result.payload.value(QStringLiteral("usageBytes")).toInteger())
                : -1;
    } else {
        auto *playback = Playback::instance();
        m_streamCacheUsageBytes = playback && playback->streamCacheManager()
                                      ? playback->streamCacheManager()->cacheUsageBytes()
                                      : -1;
    }
    emit streamCacheUsageChanged();
}

bool Config::clearStreamCache()
{
    bool ok = false;
    if (isUiClient()) {
        const auto result = IpcClient::instance()->call(
            IpcMethod::StreamCacheManage, {{QStringLiteral("action"), QStringLiteral("clear")}}, 2000);
        ok = result.ok && result.payload.value(QStringLiteral("ok")).toBool();
    } else if (auto *playback = Playback::instance(); playback && playback->streamCacheManager()) {
        ok = playback->streamCacheManager()->clearCache();
    }
    refreshStreamCacheUsage();
    return ok;
}

void Config::persistOrForwardOption(const char *key, const QVariant &value)
{
    if (isUiClient()) {
        if (!m_applyingRemote) {
            IpcClient::instance()->notify(
                IpcMethod::ConfigSet,
                {{QStringLiteral("key"), QString::fromLatin1(key)},
                 {QStringLiteral("value"), QCborValue::fromVariant(value)}});
        }
        return;
    }

    // 在线音乐缓存三项（key 以 streamCache 开头）持久化在独立 StreamCache 分组，其余仍在 Options
    if (qstrncmp(key, "streamCache", sizeof("streamCache") - 1) == 0)
        AppSettings::setValue(QStringLiteral("StreamCache"), QString::fromLatin1(key), value);
    else
        AppSettings::setValue(QStringLiteral("Options"), QString::fromLatin1(key), value);
}

void Config::onIpcEvent(const QString &event, const QCborMap &payload)
{
    if (event == IpcEvent::ConfigSnapshot) {
        applySnapshot(payload);
    } else if (event == IpcEvent::ConfigChanged) {
        const QScopedValueRollback<bool> guard(m_applyingRemote, true);
        if (payload.contains(QStringLiteral("values"))
            && payload.value(QStringLiteral("values")).isMap()) {
            const QCborMap values = payload.value(QStringLiteral("values")).toMap();
            for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
                const QString key = it.key().toString();
                if (!key.isEmpty())
                    applyRemoteValue(key, it.value().toVariant());
            }
            return;
        }
        const QString key = payload.value(QStringLiteral("key")).toString();
        if (!key.isEmpty())
            applyRemoteValue(key, payload.value(QStringLiteral("value")).toVariant());
    }
}
