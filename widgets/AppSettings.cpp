#include "AppSettings.h"

#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QMetaType>
#include <QSaveFile>

namespace {

void ensureSettingsMetaTypesRegistered()
{
    // QSettings::IniFormat 读盘时会解析全部键（包括 Style/colorList 的 @Variant(QList<QColor>)）；
    // 任意进程在打开 QSettings 前必须先注册该元类型，避免 QVariant::load 报 unknown user type
    // 并在后续 sync() 时把 colorList 覆写成 @Invalid()。
    static const int colorListTypeId = qRegisterMetaType<QList<QColor>>("QList<QColor>");
    Q_UNUSED(colorListTypeId);
}

const QString &prepareSettingsPath(const QString &path)
{
    ensureSettingsMetaTypesRegistered();
    return path;
}

} // namespace

QSettings &AppSettings::settings()
{
    ensureSettingsMetaTypesRegistered();
    static QSettings *instance = nullptr;
    if (!instance)
        instance = new QSettings();
    return *instance;
}

QVariant AppSettings::value(const QString &group, const QString &key, const QVariant &def)
{
    return settings().value(group + QLatin1Char('/') + key, def);
}

void AppSettings::setValue(const QString &group, const QString &key, const QVariant &value)
{
    settings().setValue(group + QLatin1Char('/') + key, value);
}

void AppSettings::remove(const QString &group, const QString &key)
{
    settings().remove(group + QLatin1Char('/') + key);
}

void AppSettings::sync()
{
    settings().sync();
}

QJsonDocument AppSettings::loadPlaybackState(const QString &fileName)
{
    QFile file(QFileInfo(settings().fileName()).absoluteDir().filePath(fileName));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll());
}

bool AppSettings::savePlaybackState(const QString &fileName, const QJsonDocument &state)
{
    const QDir dir = QFileInfo(settings().fileName()).absoluteDir();
    if (!QDir().mkpath(dir.absolutePath()))
        return false;
    QSaveFile file(dir.filePath(fileName));
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const QByteArray data = state.toJson(QJsonDocument::Compact);
    return file.write(data) == data.size() && file.commit();
}

SettingsFile::SettingsFile(const QString &path)
    : m_settings(prepareSettingsPath(path), QSettings::IniFormat)
{
}

QVariant SettingsFile::value(const QString &group, const QString &key, const QVariant &def) const
{
    return m_settings.value(group + QLatin1Char('/') + key, def);
}

void SettingsFile::setValue(const QString &group, const QString &key, const QVariant &value)
{
    m_settings.setValue(group + QLatin1Char('/') + key, value);
}

void SettingsFile::remove(const QString &group, const QString &key)
{
    m_settings.remove(group + QLatin1Char('/') + key);
}

void SettingsFile::sync()
{
    m_settings.sync();
}
