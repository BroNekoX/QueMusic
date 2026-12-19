// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "DesktopWidgetTheme.h"

#include "AppFont.h"
#include "AppSettings.h"

#include <QFontDatabase>
#include <QGuiApplication>
#include <QList>
#include <QMetaType>
#include <QStyleHints>

#include <algorithm>

namespace DesktopWidgetTheme {
namespace {

QList<QColor> defaultColorList()
{
    return {
        QColor(0x34, 0x81, 0xfa),
        QColor(0x34, 0xfa, 0x4a),
        QColor(0xfa, 0xad, 0x34),
        QColor(0xad, 0x34, 0xfa),
    };
}

// 对齐 QML Qt.hsva(h, s, v, a)：无彩色时 hsvHueF() < 0，必须钳位到 0.0 避免 QColor::fromHsvF 产生无效色
QColor hsva(float h, float s, float v, float a = 1.0f)
{
    const float clampedH = (h < 0.0f) ? 0.0f : std::clamp(h, 0.0f, 1.0f);
    const float clampedS = std::clamp(s, 0.0f, 1.0f);
    const float clampedV = std::clamp(v, 0.0f, 1.0f);
    const float clampedA = std::clamp(a, 0.0f, 1.0f);
    return QColor::fromHsvF(clampedH, clampedS, clampedV, clampedA);
}

QColor rgbaF(float r, float g, float b, float a)
{
    return QColor::fromRgbF(std::clamp(r, 0.0f, 1.0f),
                            std::clamp(g, 0.0f, 1.0f),
                            std::clamp(b, 0.0f, 1.0f),
                            std::clamp(a, 0.0f, 1.0f));
}

} // namespace

DesktopWidgetPalette loadPalette()
{
    qRegisterMetaType<QList<QColor>>("QList<QColor>");

    const QString group = QStringLiteral("Style");
    const int theme = AppSettings::get<int>(group, "theme", 0);
    int colorIndex = AppSettings::get<int>(group, "color", 0);
    QList<QColor> colorList = AppSettings::get<QList<QColor>>(group, "colorList", defaultColorList());
    const int colorStyle = AppSettings::get<int>(group, "colorStyle", 0);
    const QString fontFamily = AppSettings::get<QString>(group, "fontFamily", QString()).trimmed();
    const int textWidth = std::clamp(AppSettings::get<int>(group, "textWidth", 600), 100, 900);

    if (colorList.isEmpty())
        colorList = defaultColorList();
    if (colorIndex < 0 || colorIndex >= colorList.size())
        colorIndex = 0;

    QColor seed = colorList.at(colorIndex);
    if (!seed.isValid())
        seed = QColor(0x34, 0x81, 0xfa);

    bool dark = false;
    if (theme == 1) {
        dark = true;
    } else if (theme == 2) {
        if (const QStyleHints *hints = QGuiApplication::styleHints())
            dark = (hints->colorScheme() == Qt::ColorScheme::Dark);
    }

    const float hue = (seed.hsvHueF() < 0.0f) ? 0.0f : seed.hsvHueF();
    const float seedSat = std::clamp(seed.hsvSaturationF(), 0.0f, 1.0f);

    DesktopWidgetPalette palette;
    palette.dark = dark;
    palette.closeHoverColor = QColor(0xff, 0x66, 0x66, 0x66);
    palette.lyricFontFamily = fontFamily;
    palette.lyricFontWeight = textWidth;

    switch (colorStyle) {
    case 1: {
        // Material 3（对齐 components/Options.qml case 1）
        const QColor m3PrimaryLight = hsva(hue, seedSat * 0.9f, 0.40f);
        const QColor m3PrimaryDark = hsva(hue, seedSat * 0.35f, 0.96f);
        palette.themeColor = dark ? m3PrimaryDark : m3PrimaryLight;

        if (dark) {
            palette.cardColor = hsva(hue, 0.04f, 0.14f);
            palette.cardBorder = hsva(hue, 0.06f, 0.27f);
            palette.titleColor = hsva(hue, 0.03f, 0.91f);
            palette.textColor = hsva(hue, 0.06f, 0.78f);
            palette.grooveColor = hsva(hue, 0.03f, 0.075f);
            palette.playButtonBg = hsva(hue, 0.03f, 0.075f, 0.82f);
            palette.hoverColor = rgbaF(1.0f, 1.0f, 1.0f, 0.08f);
        } else {
            palette.cardColor = hsva(hue, 0.04f, 0.97f);
            palette.cardBorder = hsva(hue, 0.08f, 0.90f);
            palette.titleColor = hsva(hue, 0.04f, 0.12f);
            palette.textColor = hsva(hue, 0.08f, 0.30f);
            palette.grooveColor = hsva(hue, 0.04f, 0.94f);
            palette.playButtonBg = hsva(hue, 0.04f, 0.94f, 0.72f);
            palette.hoverColor = rgbaF(0.0f, 0.0f, 0.0f, 0.06f);
        }
        break;
    }

    case 2: {
        // Fluent WinUI 3（对齐 components/Options.qml case 2）
        if (dark) {
            palette.themeColor = hsva(hue, 0.52f, 0.96f);
            palette.cardColor = QColor(0x2c, 0x2c, 0x2c);
            palette.cardBorder = QColor(0x2a, 0x2a, 0x2a);
            palette.titleColor = rgbaF(1.0f, 1.0f, 1.0f, 0.94f);
            palette.textColor = rgbaF(1.0f, 1.0f, 1.0f, 0.74f);
            palette.grooveColor = QColor(0x20, 0x20, 0x20);
            palette.playButtonBg = rgbaF(0.125f, 0.125f, 0.125f, 0.82f);
            palette.hoverColor = rgbaF(1.0f, 1.0f, 1.0f, 0.06f);
        } else {
            palette.themeColor = hsva(hue, 1.0f, 0.72f);
            palette.cardColor = QColor(0xf3, 0xf3, 0xf3);
            palette.cardBorder = QColor(0xea, 0xea, 0xea);
            palette.titleColor = rgbaF(0.0f, 0.0f, 0.0f, 0.90f);
            palette.textColor = rgbaF(0.0f, 0.0f, 0.0f, 0.60f);
            palette.grooveColor = QColor(0xf9, 0xf9, 0xf9);
            palette.playButtonBg = rgbaF(0.98f, 0.98f, 0.98f, 0.72f);
            palette.hoverColor = rgbaF(0.0f, 0.0f, 0.0f, 0.04f);
        }
        break;
    }

    case 3: {
        // Quiet UI（对齐 components/Options.qml case 3）
        if (dark) {
            palette.themeColor = hsva(hue, 0.20f, 0.78f);
            palette.cardColor = hsva(hue, 0.06f, 0.16f);
            palette.cardBorder = hsva(hue, 0.06f, 0.21f);
            palette.titleColor = hsva(hue, 0.04f, 0.90f);
            palette.textColor = hsva(hue, 0.06f, 0.70f);
            palette.grooveColor = hsva(hue, 0.05f, 0.105f);
            palette.playButtonBg = hsva(hue, 0.05f, 0.105f, 0.82f);
            palette.hoverColor = rgbaF(1.0f, 1.0f, 1.0f, 0.05f);
        } else {
            palette.themeColor = hsva(hue, 0.22f, 0.52f);
            palette.cardColor = hsva(hue, 0.03f, 0.97f);
            palette.cardBorder = hsva(hue, 0.06f, 0.90f);
            palette.titleColor = hsva(hue, 0.06f, 0.16f);
            palette.textColor = hsva(hue, 0.08f, 0.42f);
            palette.grooveColor = hsva(hue, 0.04f, 0.94f);
            palette.playButtonBg = hsva(hue, 0.04f, 0.94f, 0.72f);
            palette.hoverColor = rgbaF(0.0f, 0.0f, 0.0f, 0.04f);
        }
        break;
    }

    case 4: {
        // Material You（对齐 components/Options.qml case 4）
        palette.themeColor = dark
            ? hsva(hue, seedSat * 0.42f, 0.96f)
            : hsva(hue, seedSat * 0.95f, 0.44f);
        if (dark) {
            palette.cardColor = hsva(hue, 0.07f, 0.155f);
            palette.cardBorder = hsva(hue, 0.09f, 0.29f);
            palette.titleColor = hsva(hue, 0.04f, 0.92f);
            palette.textColor = hsva(hue, 0.07f, 0.80f);
            palette.grooveColor = hsva(hue, 0.06f, 0.085f);
            palette.playButtonBg = hsva(hue, 0.06f, 0.085f, 0.82f);
            palette.hoverColor = rgbaF(1.0f, 1.0f, 1.0f, 0.08f);
        } else {
            palette.cardColor = hsva(hue, 0.06f, 0.98f);
            palette.cardBorder = hsva(hue, 0.09f, 0.88f);
            palette.titleColor = hsva(hue, 0.06f, 0.12f);
            palette.textColor = hsva(hue, 0.08f, 0.34f);
            palette.grooveColor = hsva(hue, 0.05f, 0.95f);
            palette.playButtonBg = hsva(hue, 0.05f, 0.95f, 0.72f);
            palette.hoverColor = rgbaF(0.0f, 0.0f, 0.0f, 0.06f);
        }
        break;
    }

    case 0:
    default: {
        // 默认配色（对齐 components/Options.qml case 0）
        palette.titleColor = dark ? QColor(0xe9, 0xea, 0xee) : QColor(0x1d, 0x1d, 0x1f);
        palette.textColor = dark ? QColor(0xa6, 0xab, 0xb6) : QColor(0x5e, 0x5e, 0x61);
        palette.hoverColor = dark ? QColor(0xff, 0xff, 0xff, 0x12) : QColor(0x00, 0x00, 0x00, 0x0a);
        palette.cardBorder = dark ? hsva(hue, 0.05f, 0.26f) : QColor(0xe9, 0xe9, 0xee);
        palette.themeColor = dark ? hsva(hue, std::min(seedSat * 0.63f, 0.55f), 0.96f) : seed;
        palette.cardColor = dark ? hsva(hue, 0.06f, 0.185f) : hsva(hue, 0.01f, 1.0f);
        palette.grooveColor = dark ? hsva(hue, 0.05f, 0.115f) : hsva(hue, 0.015f, 0.973f);
        palette.playButtonBg = dark ? hsva(hue, 0.05f, 0.115f, 0.82f) : hsva(hue, 0.015f, 0.973f, 0.72f);
        break;
    }
    }

    return palette;
}

void applyDaemonGlobalFont()
{
    const QString group = QStringLiteral("Style");
    const int globalFont = AppSettings::get<int>(group, "globalFont", 1);
    const QString fontStyle = AppSettings::get<QString>(group, "fontStyle", QString());
    AppFont::apply(globalFont, fontStyle);
}

QString iconFontFamily()
{
    static const QString family = []() -> QString {
        const int fontId = QFontDatabase::addApplicationFont(
            QStringLiteral(":/QueMusic/resources/fonts/feather.ttf"));
        const QString loaded = fontId >= 0
            ? QFontDatabase::applicationFontFamilies(fontId).value(0)
            : QString();
        return loaded.isEmpty() ? QStringLiteral("feather") : loaded;
    }();
    return family;
}

} // namespace DesktopWidgetTheme
