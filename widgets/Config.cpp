#include "Config.h"

#include "daemon/ProcessMode.h"
#include "ipc/IpcClient.h"
#include "ipc/IpcProtocol.h"

#include <QCborValue>
#include <QFileInfo>
#include <QQmlEngine>
#include <QScopedValueRollback>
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
#undef QUE_MUSIC_SNAPSHOT
    return map;
}

bool Config::applyRemoteValue(const QString &key, const QVariant &value)
{
#define QUE_MUSIC_APPLY(TYPE, NAME, DEFAULT) \
    if (key == QLatin1String(#NAME)) { \
        set_##NAME(convertConfigValue<TYPE>(value)); \
        return true; \
    }
    QUE_MUSIC_OPTIONS(QUE_MUSIC_APPLY)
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
