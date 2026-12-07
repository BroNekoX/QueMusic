// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "DesktopLyricsWindow.h"

#include "AppSettings.h"
#include "Config.h"
#include "MusicApiService.h"
#include "audio/AudioEngine.h"
#include "playback/Playback.h"

#if defined(Q_OS_MACOS)
#include "platform/mac/MacAppLifecycle.h"
#endif

#include <QCloseEvent>
#include <QEasingCurve>
#include <QEnterEvent>
#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHideEvent>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QMoveEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QScreen>
#include <QShowEvent>
#include <QStringList>
#include <QTimer>
#include <QVariantAnimation>
#include <QVariantMap>
#include <QWindow>
#include <QtMath>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace {

// 悬浮工具条配色（与 DesktopLyrics.qml 保持一致）
const QColor kToolbarBg(0x00, 0x00, 0x00, 0x88);
const QColor kToolbarText(0xfa, 0xfa, 0xfa);
const QColor kToolbarIcon(0xfd, 0xfd, 0xfd);
const QColor kButtonHover(0xfa, 0xfa, 0xfa, 0x66);

// 歌词颜色常量
const QColor kUnsungKaraokeColor(0xff, 0xff, 0xff, 0xf2); // #f2ffffff 柔白
const QColor kNextLineColor(0xfc, 0xfc, 0xfc);            // 下一行文字

// 双层阴影参数（逻辑像素）
struct ShadowLayerSpec {
    qreal sigma = 0.0;
    qreal offsetX = 0.0;
    qreal offsetY = 0.0;
    QColor color;
};

const ShadowLayerSpec kCurrentAmbient{2.6, 0.0, 1.5, QColor(0, 0, 0, 130)};
const ShadowLayerSpec kCurrentContact{0.85, 0.0, 0.5, QColor(0, 0, 0, 125)};
const ShadowLayerSpec kNextAmbient{2.2, 0.0, 1.5, QColor(0, 0, 0, 140)};
const ShadowLayerSpec kNextContact{0.75, 0.0, 0.5, QColor(0, 0, 0, 135)};

constexpr qreal kKaraokeFeatherLogical = 12.0; // 卡拉OK柔边过渡宽度（逻辑像素）
constexpr int kLyricTopY = 60;
constexpr int kLineSpacing = 8;
constexpr int kHorizontalGuard = 12;

// 恢复保存的窗口几何时必须与某块屏幕相交，否则（如拔掉显示器）回退到系统默认位置
bool geometryIntersectsScreen(const QRect &geometry)
{
    const QList<QScreen *> screens = QGuiApplication::screens();
    for (const QScreen *screen : screens) {
        if (screen && screen->availableGeometry().intersects(geometry))
            return true;
    }
    return false;
}

inline qreal snapToDevicePixel(qreal coord, qreal dpr)
{
    return (dpr > 0.0) ? (std::round(coord * dpr) / dpr) : std::round(coord);
}

// Peter Kovesi 盒式宽度公式：3 次分离式 Box Blur 近似标准差为 sigma 的精确高斯模糊
std::array<int, 3> computeKovesiBoxRadii(qreal sigma)
{
    if (sigma <= 0.15)
        return {0, 0, 0};

    constexpr int n = 3;
    const double s2 = double(sigma) * double(sigma);
    const double wIdeal = std::sqrt((12.0 * s2) / double(n) + 1.0);
    int wl = int(std::floor(wIdeal));
    if ((wl & 1) == 0)
        --wl;
    wl = std::max(1, wl);
    const int wu = wl + 2;

    const double mIdeal =
        (12.0 * s2 - double(n * wl * wl) - double(4 * n * wl) - double(3 * n))
        / double(-4 * wl - 4);
    const int m = std::clamp(int(std::llround(mIdeal)), 0, n);

    std::array<int, 3> radii{};
    for (int i = 0; i < n; ++i) {
        const int w = (i < m) ? wl : wu;
        radii[size_t(i)] = std::max(0, (w - 1) / 2);
    }
    return radii;
}

// 水平方向 1D 滑动盒式模糊（O(W*H)，零外部分配，定点乘法消除内循环除法）
void boxBlurHorizontal(const QImage &src, QImage &dst, int radius)
{
    const int w = src.width();
    const int h = src.height();
    if (radius <= 0 || w <= 0 || h <= 0) {
        for (int y = 0; y < h; ++y)
            std::memcpy(dst.scanLine(y), src.constScanLine(y), size_t(w));
        return;
    }

    const uint32_t kernel = uint32_t(2 * radius + 1);
    constexpr uint32_t kShift = 20;
    constexpr uint32_t kHalf = 1u << (kShift - 1);
    const uint32_t inv = ((1u << kShift) + (kernel / 2u)) / kernel;

    for (int y = 0; y < h; ++y) {
        const uint8_t *sRow = src.constScanLine(y);
        uint8_t *dRow = dst.scanLine(y);

        uint32_t acc = 0;
        const int initEnd = std::min(radius, w - 1);
        for (int x = 0; x <= initEnd; ++x)
            acc += sRow[x];

        for (int x = 0; x < w; ++x) {
            const uint32_t v = (acc * inv + kHalf) >> kShift;
            dRow[x] = static_cast<uint8_t>(v > 255u ? 255u : v);

            const int outIdx = x - radius;
            if (outIdx >= 0)
                acc -= sRow[outIdx];
            const int inIdx = x + radius + 1;
            if (inIdx < w)
                acc += sRow[inIdx];
        }
    }
}

// 垂直方向 1D 滑动盒式模糊（O(W*H)，定点乘法消除内循环除法）
void boxBlurVertical(const QImage &src, QImage &dst, int radius)
{
    const int w = src.width();
    const int h = src.height();
    if (radius <= 0 || w <= 0 || h <= 0) {
        for (int y = 0; y < h; ++y)
            std::memcpy(dst.scanLine(y), src.constScanLine(y), size_t(w));
        return;
    }

    const uint32_t kernel = uint32_t(2 * radius + 1);
    constexpr uint32_t kShift = 20;
    constexpr uint32_t kHalf = 1u << (kShift - 1);
    const uint32_t inv = ((1u << kShift) + (kernel / 2u)) / kernel;

    const ptrdiff_t sStride = src.bytesPerLine();
    const ptrdiff_t dStride = dst.bytesPerLine();
    const uint8_t *sBase = src.constBits();
    uint8_t *dBase = dst.bits();

    for (int x = 0; x < w; ++x) {
        const uint8_t *sCol = sBase + x;
        uint8_t *dCol = dBase + x;

        uint32_t acc = 0;
        const int initEnd = std::min(radius, h - 1);
        for (int y = 0; y <= initEnd; ++y)
            acc += sCol[ptrdiff_t(y) * sStride];

        for (int y = 0; y < h; ++y) {
            const uint32_t v = (acc * inv + kHalf) >> kShift;
            dCol[ptrdiff_t(y) * dStride] = static_cast<uint8_t>(v > 255u ? 255u : v);

            const int outIdx = y - radius;
            if (outIdx >= 0)
                acc -= sCol[ptrdiff_t(outIdx) * sStride];
            const int inIdx = y + radius + 1;
            if (inIdx < h)
                acc += sCol[ptrdiff_t(inIdx) * sStride];
        }
    }
}

QImage gaussianBlurAlpha8(const QImage &alphaMask, qreal sigmaPhys)
{
    const int w = alphaMask.width();
    const int h = alphaMask.height();
    QImage cur = alphaMask.copy();
    if (w <= 0 || h <= 0)
        return cur;

    const auto radii = computeKovesiBoxRadii(sigmaPhys);
    QImage tmp(w, h, QImage::Format_Alpha8);
    for (int r : radii) {
        if (r <= 0)
            continue;
        boxBlurHorizontal(cur, tmp, r);
        boxBlurVertical(tmp, cur, r);
    }
    return cur;
}

// 从预乘 ARGB32 白色字形图提取单通道 Alpha8 掩码
QImage extractAlpha8(const QImage &argbMask)
{
    const int w = argbMask.width();
    const int h = argbMask.height();
    QImage alpha(w, h, QImage::Format_Alpha8);
    for (int y = 0; y < h; ++y) {
        const auto *sRow = reinterpret_cast<const QRgb *>(argbMask.constScanLine(y));
        uint8_t *dRow = alpha.scanLine(y);
        for (int x = 0; x < w; ++x)
            dRow[x] = static_cast<uint8_t>(qAlpha(sRow[x]));
    }
    return alpha;
}

// 将单通道 Alpha8 字形掩码着色为预乘 ARGB32 图层（保证阴影/已唱/未唱像素级严格对齐）
QImage tintAlpha8ToPremultiplied(const QImage &alphaMask, const QColor &color, qreal dpr)
{
    const int w = alphaMask.width();
    const int h = alphaMask.height();
    QImage out(w, h, QImage::Format_ARGB32_Premultiplied);
    out.setDevicePixelRatio(dpr);

    const uint32_t cr = uint32_t(color.red());
    const uint32_t cg = uint32_t(color.green());
    const uint32_t cb = uint32_t(color.blue());
    const uint32_t ca = uint32_t(color.alpha());

    for (int y = 0; y < h; ++y) {
        const uint8_t *mRow = alphaMask.constScanLine(y);
        auto *dRow = reinterpret_cast<QRgb *>(out.scanLine(y));
        for (int x = 0; x < w; ++x) {
            const uint32_t ma = mRow[x];
            if (ma == 0u) {
                dRow[x] = 0u;
                continue;
            }
            const uint32_t a = (ma * ca + 127u) / 255u;
            const uint32_t pr = (cr * a + 127u) / 255u;
            const uint32_t pg = (cg * a + 127u) / 255u;
            const uint32_t pb = (cb * a + 127u) / 255u;
            dRow[x] = qRgba(int(pr), int(pg), int(pb), int(a));
        }
    }
    return out;
}

// 将 Ambient 与 Contact 两层阴影精确 SourceOver 预合成到同一张 shadowLayer
QImage buildDualShadowLayer(const QImage &alphaMask,
                            const ShadowLayerSpec &ambient,
                            const ShadowLayerSpec &contact,
                            qreal dpr)
{
    const int w = alphaMask.width();
    const int h = alphaMask.height();
    const QImage ambientBlur = gaussianBlurAlpha8(alphaMask, ambient.sigma * dpr);
    const QImage contactBlur = gaussianBlurAlpha8(alphaMask, contact.sigma * dpr);

    const int dx1 = qRound(ambient.offsetX * dpr);
    const int dy1 = qRound(ambient.offsetY * dpr);
    const int dx2 = qRound(contact.offsetX * dpr);
    const int dy2 = qRound(contact.offsetY * dpr);

    const uint32_t alpha1Scale = uint32_t(ambient.color.alpha());
    const uint32_t alpha2Scale = uint32_t(contact.color.alpha());

    QImage shadow(w, h, QImage::Format_ARGB32_Premultiplied);
    shadow.setDevicePixelRatio(dpr);

    for (int y = 0; y < h; ++y) {
        const int sy1 = y - dy1;
        const int sy2 = y - dy2;
        const uint8_t *row1 = (sy1 >= 0 && sy1 < h) ? ambientBlur.constScanLine(sy1) : nullptr;
        const uint8_t *row2 = (sy2 >= 0 && sy2 < h) ? contactBlur.constScanLine(sy2) : nullptr;
        auto *dst = reinterpret_cast<QRgb *>(shadow.scanLine(y));

        for (int x = 0; x < w; ++x) {
            uint32_t a1 = 0;
            if (row1) {
                const int sx1 = x - dx1;
                if (sx1 >= 0 && sx1 < w)
                    a1 = (uint32_t(row1[sx1]) * alpha1Scale + 127u) / 255u;
            }
            uint32_t a2 = 0;
            if (row2) {
                const int sx2 = x - dx2;
                if (sx2 >= 0 && sx2 < w)
                    a2 = (uint32_t(row2[sx2]) * alpha2Scale + 127u) / 255u;
            }
            // 两层均为纯黑阴影，Premultiplied SourceOver 仅需合并 Alpha 通道
            const uint32_t aOut = a1 + a2 - (a1 * a2 + 127u) / 255u;
            dst[x] = (aOut == 0u) ? 0u : qRgba(0, 0, 0, int(aOut));
        }
    }
    return shadow;
}

} // namespace

DesktopLyricsWindow::DesktopLyricsWindow(QWidget *parent)
    : QWidget(parent)
{
    setWindowTitle(QStringLiteral("QueMusic 桌面歌词"));
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground);
#if defined(Q_OS_MACOS)
    setAttribute(Qt::WA_MacAlwaysShowToolWindow, true);
#endif
    setMouseTracking(true);
    resize(640, 160);
    setMinimumSize(480, 120);

    // 位置/尺寸持久化：拖动/缩放防抖保存，关闭与隐藏时立即落盘
    m_geometrySaveTimer = new QTimer(this);
    m_geometrySaveTimer->setSingleShot(true);
    m_geometrySaveTimer->setInterval(600);
    connect(m_geometrySaveTimer, &QTimer::timeout,
            this, &DesktopLyricsWindow::saveWidgetGeometry);
    restoreWidgetGeometry();

    m_playback = Playback::create(nullptr, nullptr);
    m_player = m_playback ? m_playback->player() : nullptr;
    m_iconFamily = DesktopWidgetTheme::iconFontFamily();

    // 悬停工具条 120ms 平滑淡入淡出动画
    m_hoverAnim = new QVariantAnimation(this);
    m_hoverAnim->setDuration(120);
    m_hoverAnim->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_hoverAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        m_hoverOpacity = v.toReal();
        update();
    });

    // 240ms 歌词行下标推进定时器（仅在有媒体且可见时运行）
    m_tickTimer = new QTimer(this);
    m_tickTimer->setInterval(240);
    connect(m_tickTimer, &QTimer::timeout, this, [this] { updateLyricIndex(false); });

    // 60Hz 卡拉OK逐字推进定时器（仅在可见、播放中且当前行存在逐字 info 时运行）
    m_karaokeTimer = new QTimer(this);
    m_karaokeTimer->setInterval(16);
    connect(m_karaokeTimer, &QTimer::timeout, this, [this] {
        if (!m_currentCache.valid || !m_currentCache.hasKaraoke)
            return;
        const qreal splitX = computeKaraokeSplitX(m_currentCache, interpolatedPositionMs());
        const qreal dpr = qMax<qreal>(1.0, devicePixelRatioF());
        if (m_lastKaraokeSplitX < 0.0 || std::abs(splitX - m_lastKaraokeSplitX) >= (0.25 / dpr)) {
            m_lastKaraokeSplitX = splitX;
            update(currentLinePaintRect());
        }
    });

    if (auto *api = MusicApiService::instance()) {
        connect(api, &MusicApiService::lyricsDataChanged, this, [this] {
            ++m_lyricsRevision;
            invalidateLineCaches();
            updateLyricIndex(true);
        });
        connect(api, &MusicApiService::lyricOffsetMsChanged, this, [this] {
            updateLyricIndex(true);
        });
    }

    if (m_player) {
        connect(m_player, &AudioEngine::positionChanged, this, [this] {
            anchorPlaybackClock();
            // 禁止无条件全窗重绘：仅当工具条可见且格式化时间文本确实变化时刷新工具条
            if (m_hoverOpacity > 0.001) {
                const QString timeStr = formattedTimeText();
                if (timeStr != m_lastToolbarTimeText) {
                    m_lastToolbarTimeText = timeStr;
                    update(toolbarRect());
                }
            }
        });
        connect(m_player, &AudioEngine::durationChanged, this, [this] {
            if (m_hoverOpacity > 0.001) {
                const QString timeStr = formattedTimeText();
                if (timeStr != m_lastToolbarTimeText) {
                    m_lastToolbarTimeText = timeStr;
                    update(toolbarRect());
                }
            }
        });
        connect(m_player, &AudioEngine::mediaStatusChanged,
                this, &DesktopLyricsWindow::updateTickTimer);
        connect(m_player, &AudioEngine::playbackRateChanged, this, [this] {
            anchorPlaybackClock();
        });
    }

    if (m_playback) {
        connect(m_playback, &Playback::musicTitleChanged, this, [this] {
            if (m_hoverOpacity > 0.001)
                update(toolbarRect());
        });
        connect(m_playback, &Playback::musicArtistChanged, this, [this] {
            if (m_hoverOpacity > 0.001)
                update(toolbarRect());
        });
        connect(m_playback, &Playback::inplayChanged, this, [this] {
            anchorPlaybackClock();
            updateKaraokeTimer();
            if (m_hoverOpacity > 0.001)
                update(toolbarRect());
        });
    }

    anchorPlaybackClock();
    updateLyricIndex(true);
}

DesktopLyricsWindow::~DesktopLyricsWindow() = default;

void DesktopLyricsWindow::applyPalette(const DesktopWidgetPalette &palette)
{
    if (m_palette == palette)
        return;
    m_palette = palette;
    invalidateLineCaches();
    update();
}

// ---------------------------------------------------------------------------
// 窗口几何持久化（DesktopWidgets 组：lyricsX/lyricsY/lyricsW/lyricsH）
// ---------------------------------------------------------------------------
void DesktopLyricsWindow::restoreWidgetGeometry()
{
    constexpr int kUnset = std::numeric_limits<int>::min();
    const int x = AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "lyricsX", kUnset);
    const int y = AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "lyricsY", kUnset);
    if (x == kUnset || y == kUnset)
        return; // 首次使用：位置交给窗口管理器，拖动后才开始记录

    const int w = qMax(minimumWidth(),
                       AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "lyricsW", width()));
    const int h = qMax(minimumHeight(),
                       AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "lyricsH", height()));
    const QRect saved(x, y, w, h);
    if (geometryIntersectsScreen(saved))
        setGeometry(saved);
}

void DesktopLyricsWindow::saveWidgetGeometry()
{
    if (m_geometrySaveTimer)
        m_geometrySaveTimer->stop();
    const QRect g = geometry();
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("lyricsX"), g.x());
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("lyricsY"), g.y());
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("lyricsW"), g.width());
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("lyricsH"), g.height());
}

void DesktopLyricsWindow::scheduleGeometrySave()
{
    if (m_geometrySaveTimer)
        m_geometrySaveTimer->start();
}

// ---------------------------------------------------------------------------
// 歌词下标推进与定时控制
// ---------------------------------------------------------------------------
void DesktopLyricsWindow::updateLyricIndex(bool forceRedraw)
{
    auto *api = MusicApiService::instance();
    const QVariantList data = api ? api->lyricsData() : QVariantList();
    const int offsetMs = api ? api->lyricOffsetMs() : 0;
    const qint64 pos = (m_player ? m_player->position() : 0) + offsetMs;

    int newCurrent = -1;
    int newNext = -1;
    bool newHasKaraoke = false;

    if (!data.isEmpty()) {
        int idx = m_currentIndex;
        if (idx < 0 || idx >= data.size()
            || data.at(idx).toMap().value(QStringLiteral("time")).toLongLong() > pos) {
            idx = 0; // 换歌或往回 seek 时从头扫
        }
        while (idx + 1 < data.size()
               && pos >= data.at(idx + 1).toMap().value(QStringLiteral("time")).toLongLong()) {
            ++idx;
        }
        newCurrent = idx;
        newNext = (idx + 1 < data.size()) ? (idx + 1) : -1;
        newHasKaraoke = !data.at(idx).toMap().value(QStringLiteral("info")).toList().isEmpty();
    }

    const bool changed = (newCurrent != m_currentIndex)
        || (newNext != m_nextIndex)
        || (newHasKaraoke != m_currentHasKaraoke);
    if (!forceRedraw && !changed)
        return;

    m_currentIndex = newCurrent;
    m_nextIndex = newNext;
    m_currentHasKaraoke = newHasKaraoke;
    m_lastKaraokeSplitX = -1.0;

    updateKaraokeTimer();
    update();
}

void DesktopLyricsWindow::updateTickTimer()
{
    const bool shouldRun = m_player && m_player->onMedia() && isVisible();
    if (shouldRun && !m_tickTimer->isActive())
        m_tickTimer->start();
    else if (!shouldRun && m_tickTimer->isActive())
        m_tickTimer->stop();
}

void DesktopLyricsWindow::updateKaraokeTimer()
{
    const bool shouldRun = isVisible() && m_playback && m_playback->inplay() && m_currentHasKaraoke;
    if (shouldRun && !m_karaokeTimer->isActive()) {
        anchorPlaybackClock();
        m_karaokeTimer->start();
    } else if (!shouldRun && m_karaokeTimer->isActive()) {
        m_karaokeTimer->stop();
    }
}

void DesktopLyricsWindow::anchorPlaybackClock()
{
    if (!m_player) {
        m_anchorValid = false;
        return;
    }
    m_anchorPositionMs = m_player->position();
    m_anchorTimer.restart();
    m_anchorValid = true;
}

qint64 DesktopLyricsWindow::interpolatedPositionMs() const
{
    auto *api = MusicApiService::instance();
    const int offsetMs = api ? api->lyricOffsetMs() : 0;
    if (!m_player)
        return offsetMs;

    qint64 base = m_anchorValid ? m_anchorPositionMs : m_player->position();
    if (m_playback && m_playback->inplay() && m_anchorValid) {
        const qreal rate = m_player->playbackRate() > 0.0 ? m_player->playbackRate() : 1.0;
        const qint64 elapsed = qMin<qint64>(m_anchorTimer.elapsed(), 500);
        base += qint64(qreal(elapsed) * rate);
    }
    return base + offsetMs;
}

qreal DesktopLyricsWindow::computeKaraokeSplitX(const LineRenderCache &cache,
                                                qint64 positionMs) const
{
    if (!cache.hasKaraoke || cache.spans.isEmpty())
        return qreal(cache.textLogicalWidth);

    const qint64 elapsed = positionMs - cache.lineStartMs;
    if (elapsed <= 0)
        return 0.0;

    qreal splitX = 0.0;
    for (const KaraokeSpan &span : cache.spans) {
        if (elapsed <= span.offsetMs)
            return splitX;
        if (span.durationMs <= 0 || elapsed >= span.offsetMs + span.durationMs) {
            splitX = span.endX;
            continue;
        }
        const qreal progress = qBound<qreal>(
            0.0, qreal(elapsed - span.offsetMs) / qreal(span.durationMs), 1.0);
        return span.startX + (span.endX - span.startX) * progress;
    }
    return qreal(cache.textLogicalWidth);
}

// ---------------------------------------------------------------------------
// 离屏行缓存构建
// ---------------------------------------------------------------------------
void DesktopLyricsWindow::invalidateLineCaches()
{
    m_currentCache.valid = false;
    m_nextCache.valid = false;
    m_lastKaraokeSplitX = -1.0;
}

QFont DesktopLyricsWindow::makeLyricFont(int pixelSize) const
{
    QFont lyricFont = QGuiApplication::font();
    if (!m_palette.lyricFontFamily.isEmpty()) {
        QStringList families;
        families.append(m_palette.lyricFontFamily);
        const QString appFamily = lyricFont.family();
        if (!appFamily.isEmpty() && appFamily != m_palette.lyricFontFamily)
            families.append(appFamily);
        lyricFont.setFamilies(families);
    }
    lyricFont.setPixelSize(qMax(1, pixelSize));
    lyricFont.setWeight(static_cast<QFont::Weight>(std::clamp(m_palette.lyricFontWeight, 100, 900)));
    lyricFont.setStyleStrategy(QFont::PreferAntialias);
    lyricFont.setHintingPreference(QFont::PreferNoHinting);
    return lyricFont;
}

int DesktopLyricsWindow::lyricBasePixelSize() const
{
    return qMax(1, height() / 4 - 18);
}

void DesktopLyricsWindow::ensureLineCache(LineRenderCache &cache, bool isCurrentLine,
                                          int lineIndex, const QString &text,
                                          const QVariantList &karaokeInfo, qint64 lineStartMs,
                                          int pixelSize, int maxTextWidth, qreal dpr)
{
    const QColor sungColor = isCurrentLine ? m_palette.themeColor : kNextLineColor;
    const QColor unsungColor = kUnsungKaraokeColor;
    const bool wantKaraoke = isCurrentLine && !karaokeInfo.isEmpty();

    if (cache.valid
        && cache.lyricsRevision == m_lyricsRevision
        && cache.lineIndex == lineIndex
        && cache.rawText == text
        && cache.maxTextWidth == maxTextWidth
        && cache.fontPixelSize == pixelSize
        && cache.fontWeight == m_palette.lyricFontWeight
        && cache.fontFamily == m_palette.lyricFontFamily
        && cache.sungColor == sungColor
        && cache.unsungColor == unsungColor
        && cache.hasKaraoke == wantKaraoke
        && qFuzzyCompare(cache.dpr, dpr)) {
        return;
    }

    cache = LineRenderCache{};
    cache.lyricsRevision = m_lyricsRevision;
    cache.lineIndex = lineIndex;
    cache.rawText = text;
    cache.maxTextWidth = maxTextWidth;
    cache.fontPixelSize = pixelSize;
    cache.fontWeight = m_palette.lyricFontWeight;
    cache.fontFamily = m_palette.lyricFontFamily;
    cache.sungColor = sungColor;
    cache.unsungColor = unsungColor;
    cache.dpr = dpr;
    cache.lineStartMs = lineStartMs;

    if (text.isEmpty() || maxTextWidth <= 0) {
        cache.valid = true;
        return;
    }

    const QFont lyricFont = makeLyricFont(pixelSize);
    const QFontMetrics fm(lyricFont);
    const QString elided = fm.elidedText(text, Qt::ElideRight, maxTextWidth);
    cache.elidedText = elided;

    // 结合 horizontalAdvance 与 boundingRect 避免斜体或边缘字形被裁切
    const int advanceW = qCeil(fm.horizontalAdvance(elided));
    const QRect tightRect = fm.boundingRect(elided);
    const int leftBear = qMax(0, -tightRect.left());
    const int textW = qMax(1, qMin(maxTextWidth, qMax(advanceW, tightRect.right() + leftBear + 1)));
    const int textH = qMax(1, fm.height());

    const ShadowLayerSpec &ambient = isCurrentLine ? kCurrentAmbient : kNextAmbient;
    const ShadowLayerSpec &contact = isCurrentLine ? kCurrentContact : kNextContact;
    const int pad = qCeil(3.0 * ambient.sigma + std::abs(ambient.offsetY)) + 2;

    const int canvasW = textW + 2 * pad;
    const int canvasH = textH + 2 * pad;
    const int physW = qMax(1, qCeil(canvasW * dpr));
    const int physH = qMax(1, qCeil(canvasH * dpr));

    cache.padLogical = pad;
    cache.textOriginX = pad + leftBear;
    cache.textLogicalWidth = textW;
    cache.textLogicalHeight = textH;
    cache.canvasLogicalWidth = canvasW;
    cache.canvasLogicalHeight = canvasH;

    // 1) 在物理像素尺寸下渲染纯白字形掩码（仅栅格化一次）
    QImage maskArgb(physW, physH, QImage::Format_ARGB32_Premultiplied);
    maskArgb.fill(Qt::transparent);
    maskArgb.setDevicePixelRatio(dpr);
    {
        QPainter maskPainter(&maskArgb);
        maskPainter.setRenderHint(QPainter::Antialiasing, true);
        maskPainter.setRenderHint(QPainter::TextAntialiasing, true);
        maskPainter.setFont(lyricFont);
        maskPainter.setPen(Qt::white);
        maskPainter.drawText(QPointF(qreal(pad + leftBear), qreal(pad + fm.ascent())), elided);
    }

    // 2) 提取单通道 Alpha8 掩码并预合成双层阴影
    const QImage alphaMask = extractAlpha8(maskArgb);
    cache.shadowLayer = buildDualShadowLayer(alphaMask, ambient, contact, dpr);

    // 3) 着色正文图层
    cache.sungLayer = tintAlpha8ToPremultiplied(alphaMask, sungColor, dpr);

    if (wantKaraoke) {
        cache.spans.reserve(karaokeInfo.size());
        QString prefix;
        qreal prevX = 0.0;
        for (const QVariant &entry : karaokeInfo) {
            const QVariantMap word = entry.toMap();
            const QString wordText = word.value(QStringLiteral("text")).toString();
            if (wordText.isEmpty())
                continue;
            prefix += wordText;
            const qreal nextX = qBound<qreal>(0.0, qreal(fm.horizontalAdvance(prefix)), qreal(textW));
            KaraokeSpan span;
            span.offsetMs = word.value(QStringLiteral("offset")).toLongLong();
            span.durationMs = word.value(QStringLiteral("duration")).toLongLong();
            span.startX = prevX;
            span.endX = nextX;
            cache.spans.append(span);
            prevX = nextX;
        }
        cache.hasKaraoke = !cache.spans.isEmpty();
        if (cache.hasKaraoke)
            cache.unsungLayer = tintAlpha8ToPremultiplied(alphaMask, unsungColor, dpr);
    }

    cache.valid = true;
}

// ---------------------------------------------------------------------------
// 绘制
// ---------------------------------------------------------------------------
void DesktopLyricsWindow::paintEvent(QPaintEvent *)
{
    if (!m_playback)
        return;

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    const QRect bounds = rect();
    const qreal dpr = qMax<qreal>(1.0, devicePixelRatioF());

    // ---- 悬浮工具条（120ms 平滑淡入淡出）----
    if (m_hoverOpacity > 0.001) {
        painter.save();
        painter.setOpacity(m_hoverOpacity);

        painter.setPen(Qt::NoPen);
        painter.setBrush(kToolbarBg);
        painter.drawRoundedRect(bounds, 12, 12);

        // 左侧：歌名 - 歌手
        QFont labelFont = font();
        labelFont.setPixelSize(12);
        const QRect titleRect(20, 12, qMax(0, bounds.width() / 2 - 80), 36);
        const QString artist = m_playback->musicArtist();
        const QString titleText = artist.isEmpty()
            ? m_playback->musicTitle()
            : (m_playback->musicTitle() + QStringLiteral(" - ") + artist);
        painter.setFont(labelFont);
        painter.setPen(kToolbarText);
        painter.drawText(titleRect, Qt::AlignVCenter,
                         painter.fontMetrics().elidedText(titleText, Qt::ElideRight,
                                                          titleRect.width()));

        // 中间：上一首 / 播放暂停 / 下一首
        drawToolbarButton(&painter, toolbarButtonRect(ButtonPrevious),
                          QStringLiteral("\uF0DC"), 15, m_hoveredButton == ButtonPrevious);
        drawToolbarButton(&painter, toolbarButtonRect(ButtonPlayPause),
                          m_playback->inplay() ? QStringLiteral("\uF02F")
                                               : QStringLiteral("\uF00E"),
                          16, m_hoveredButton == ButtonPlayPause);
        drawToolbarButton(&painter, toolbarButtonRect(ButtonNext),
                          QStringLiteral("\uF0D9"), 15, m_hoveredButton == ButtonNext);

        // 右侧：已播 / 总长
        QFont timeFont = font();
        timeFont.setPixelSize(13);
        const QString timeText = formattedTimeText();
        m_lastToolbarTimeText = timeText;
        painter.setFont(timeFont);
        painter.setPen(kToolbarIcon);
        const int timeWidth = painter.fontMetrics().horizontalAdvance(timeText);
        painter.drawText(QRect(bounds.width() - 68 - timeWidth, 12, timeWidth, 36),
                         Qt::AlignVCenter, timeText);

        // 关闭按钮
        drawToolbarButton(&painter, toolbarButtonRect(ButtonClose),
                          QStringLiteral("\uF025"), 15, m_hoveredButton == ButtonClose);

        painter.restore();
    }

    // ---- 双行离屏缓存歌词 ----
    auto *api = MusicApiService::instance();
    const QVariantList data = api ? api->lyricsData() : QVariantList();
    const int baseSize = lyricBasePixelSize();
    const int currentPixelSize = qMax(1, int(baseSize * 1.2));
    const int maxTextWidth = qMax(1, bounds.width() - 2 * kHorizontalGuard);

    QString currentText;
    QVariantList currentInfo;
    qint64 currentStartMs = 0;
    if (m_currentIndex >= 0 && m_currentIndex < data.size()) {
        const QVariantMap curMap = data.at(m_currentIndex).toMap();
        currentText = curMap.value(QStringLiteral("text")).toString();
        currentInfo = curMap.value(QStringLiteral("info")).toList();
        currentStartMs = curMap.value(QStringLiteral("time")).toLongLong();
    } else {
        currentText = QStringLiteral("纯音乐，请欣赏");
    }

    ensureLineCache(m_currentCache, true, m_currentIndex, currentText, currentInfo,
                    currentStartMs, currentPixelSize, maxTextWidth, dpr);

    qreal splitX = qreal(m_currentCache.textLogicalWidth);
    if (m_currentCache.hasKaraoke) {
        splitX = computeKaraokeSplitX(m_currentCache, interpolatedPositionMs());
        m_lastKaraokeSplitX = splitX;
    }
    drawCachedLine(&painter, m_currentCache, kLyricTopY, dpr, splitX);

    // 下一行：仅存在且非空时绘制
    if (m_nextIndex >= 0 && m_nextIndex < data.size()) {
        const QVariantMap nextMap = data.at(m_nextIndex).toMap();
        const QString nextText = nextMap.value(QStringLiteral("text")).toString();
        if (!nextText.isEmpty()) {
            const int nextTopY = kLyricTopY + m_currentCache.textLogicalHeight + kLineSpacing;
            ensureLineCache(m_nextCache, false, m_nextIndex, nextText, QVariantList(),
                            0, baseSize, maxTextWidth, dpr);
            drawCachedLine(&painter, m_nextCache, nextTopY, dpr,
                           qreal(m_nextCache.textLogicalWidth));
        }
    }
}

void DesktopLyricsWindow::drawCachedLine(QPainter *painter, const LineRenderCache &cache,
                                         int lineTopY, qreal dpr, qreal karaokeSplitX)
{
    if (!cache.valid || cache.shadowLayer.isNull() || cache.sungLayer.isNull())
        return;

    // 水平居中并吸附到物理像素网格，1:1 像素对齐输出
    const qreal rawX = (qreal(width()) - qreal(cache.canvasLogicalWidth)) * 0.5;
    const qreal rawY = qreal(lineTopY - cache.padLogical);
    const qreal drawX = snapToDevicePixel(rawX, dpr);
    const qreal drawY = snapToDevicePixel(rawY, dpr);

    painter->save();
    painter->setRenderHint(QPainter::SmoothPixmapTransform, false);

    // 1) 双层预合成阴影（永不重算）
    painter->drawImage(QPointF(drawX, drawY), cache.shadowLayer);

    // 2) 正文层：有卡拉OK逐字 info 走三段式柔边推进，否则直接整行绘制
    if (cache.hasKaraoke && !cache.unsungLayer.isNull())
        drawKaraokeLine(painter, cache, drawX, drawY, dpr, karaokeSplitX);
    else
        painter->drawImage(QPointF(drawX, drawY), cache.sungLayer);

    painter->restore();
}

void DesktopLyricsWindow::drawKaraokeLine(QPainter *painter, const LineRenderCache &cache,
                                          qreal drawX, qreal drawY, qreal dpr, qreal splitX)
{
    const qreal canvasW = qreal(cache.canvasLogicalWidth);
    const qreal canvasH = qreal(cache.canvasLogicalHeight);
    const qreal halfFeather = kKaraokeFeatherLogical * 0.5;

    if (splitX <= 0.0) {
        painter->drawImage(QPointF(drawX, drawY), cache.unsungLayer);
        return;
    }
    if (splitX >= qreal(cache.textLogicalWidth) + halfFeather) {
        painter->drawImage(QPointF(drawX, drawY), cache.sungLayer);
        return;
    }

    // 将三段分割线对齐到物理像素边界，杜绝 1x/1.5x/2x 屏幕上的接缝或重影
    const qreal edgeCanvasX = qreal(cache.textOriginX) + splitX;
    const qreal fadeLeft = std::clamp(snapToDevicePixel(edgeCanvasX - halfFeather, dpr), 0.0, canvasW);
    const qreal fadeRight = std::clamp(snapToDevicePixel(edgeCanvasX + halfFeather, dpr), fadeLeft, canvasW);

    const int physH = cache.sungLayer.height();
    const int physW = cache.sungLayer.width();
    const int fadeLeftPhys = std::clamp(int(std::llround(fadeLeft * dpr)), 0, physW);
    const int fadeRightPhys = std::clamp(int(std::llround(fadeRight * dpr)), fadeLeftPhys, physW);

    // 第一段：已唱硬区 [0, fadeLeft]
    if (fadeLeftPhys > 0) {
        painter->drawImage(QRectF(drawX, drawY, fadeLeft, canvasH),
                           cache.sungLayer,
                           QRectF(0.0, 0.0, qreal(fadeLeftPhys), qreal(physH)));
    }

    // 第三段：未唱硬区 [fadeRight, canvasW]
    if (fadeRightPhys < physW) {
        const qreal rightLogicalW = canvasW - fadeRight;
        painter->drawImage(QRectF(drawX + fadeRight, drawY, rightLogicalW, canvasH),
                           cache.unsungLayer,
                           QRectF(qreal(fadeRightPhys), 0.0,
                                  qreal(physW - fadeRightPhys), qreal(physH)));
    }

    // 第二段：12px 宽柔边过渡区 [fadeLeft, fadeRight]（DestinationIn 线性渐变交叉混合）
    const int stripPhysW = fadeRightPhys - fadeLeftPhys;
    if (stripPhysW > 0 && physH > 0) {
        const qreal stripLogicalW = qreal(stripPhysW) / dpr;

        if (m_karaokeSungStrip.width() != stripPhysW || m_karaokeSungStrip.height() != physH) {
            m_karaokeSungStrip = QImage(stripPhysW, physH, QImage::Format_ARGB32_Premultiplied);
            m_karaokeUnsungStrip = QImage(stripPhysW, physH, QImage::Format_ARGB32_Premultiplied);
        }
        m_karaokeSungStrip.setDevicePixelRatio(dpr);
        m_karaokeUnsungStrip.setDevicePixelRatio(dpr);

        const QRectF srcPhysRect(qreal(fadeLeftPhys), 0.0, qreal(stripPhysW), qreal(physH));
        const QRectF dstLogicalRect(0.0, 0.0, stripLogicalW, canvasH);

        // 已唱部分：左不透明 -> 右透明
        {
            QPainter sp(&m_karaokeSungStrip);
            sp.setRenderHint(QPainter::SmoothPixmapTransform, false);
            sp.setCompositionMode(QPainter::CompositionMode_Source);
            sp.drawImage(dstLogicalRect, cache.sungLayer, srcPhysRect);
            sp.setCompositionMode(QPainter::CompositionMode_DestinationIn);
            QLinearGradient sungGrad(0.0, 0.0, stripLogicalW, 0.0);
            sungGrad.setColorAt(0.0, QColor(0, 0, 0, 255));
            sungGrad.setColorAt(1.0, QColor(0, 0, 0, 0));
            sp.fillRect(dstLogicalRect, sungGrad);
        }

        // 未唱部分：左透明 -> 右不透明，随后 Plus 线性相加得无双倍边缘光晕的精确插值
        {
            QPainter up(&m_karaokeUnsungStrip);
            up.setRenderHint(QPainter::SmoothPixmapTransform, false);
            up.setCompositionMode(QPainter::CompositionMode_Source);
            up.drawImage(dstLogicalRect, cache.unsungLayer, srcPhysRect);
            up.setCompositionMode(QPainter::CompositionMode_DestinationIn);
            QLinearGradient unsungGrad(0.0, 0.0, stripLogicalW, 0.0);
            unsungGrad.setColorAt(0.0, QColor(0, 0, 0, 0));
            unsungGrad.setColorAt(1.0, QColor(0, 0, 0, 255));
            up.fillRect(dstLogicalRect, unsungGrad);
            up.setCompositionMode(QPainter::CompositionMode_Plus);
            up.drawImage(QPointF(0.0, 0.0), m_karaokeSungStrip);
        }

        painter->drawImage(QPointF(drawX + fadeLeft, drawY), m_karaokeUnsungStrip);
    }
}

void DesktopLyricsWindow::drawToolbarButton(QPainter *painter, const QRect &rect,
                                            const QString &glyph, int iconSize,
                                            bool hovered) const
{
    if (rect.isEmpty())
        return;
    if (hovered) {
        painter->setPen(Qt::NoPen);
        painter->setBrush(kButtonHover);
        painter->drawRoundedRect(rect, 12, 12);
    }
    QFont iconFont = font();
    iconFont.setFamily(m_iconFamily);
    iconFont.setPixelSize(iconSize);
    painter->setFont(iconFont);
    painter->setPen(kToolbarIcon);
    painter->drawText(rect, Qt::AlignCenter, glyph);
}

// ---------------------------------------------------------------------------
// 几何与热区
// ---------------------------------------------------------------------------
QRect DesktopLyricsWindow::toolbarRect() const
{
    return QRect(0, 0, width(), 56);
}

QRect DesktopLyricsWindow::toolbarButtonRect(ToolbarButton button) const
{
    const int rowWidth = 36 * 3 + 6 * 2;
    const int startX = (width() - rowWidth) / 2;
    switch (button) {
    case ButtonPrevious:
        return QRect(startX, 12, 36, 36);
    case ButtonPlayPause:
        return QRect(startX + 42, 12, 36, 36);
    case ButtonNext:
        return QRect(startX + 84, 12, 36, 36);
    case ButtonClose:
        return QRect(width() - 54, 12, 36, 36);
    case ButtonNone:
        break;
    }
    return QRect();
}

DesktopLyricsWindow::ToolbarButton DesktopLyricsWindow::toolbarButtonAt(const QPoint &pos) const
{
    const ToolbarButton buttons[] = {ButtonPrevious, ButtonPlayPause, ButtonNext, ButtonClose};
    for (ToolbarButton button : buttons) {
        if (toolbarButtonRect(button).contains(pos))
            return button;
    }
    return ButtonNone;
}

bool DesktopLyricsWindow::resizeEdgesAt(const QPoint &pos, Qt::Edges *edgesOut) const
{
    const int w = width();
    const int h = height();
    Qt::Edges edges;
    if (pos.x() >= w - 12 && pos.y() >= h - 12)
        edges = Qt::RightEdge | Qt::BottomEdge;
    else if (pos.x() >= w - 10 && pos.y() < h - 12)
        edges = Qt::RightEdge;
    else if (pos.x() < 10 && pos.y() < h - 10)
        edges = Qt::LeftEdge;
    else if (pos.y() >= h - 10 && pos.x() < w - 12)
        edges = Qt::BottomEdge;
    else if (pos.y() < 10 && pos.x() < w - 10)
        edges = Qt::TopEdge;
    if (edgesOut)
        *edgesOut = edges;
    return edges != Qt::Edges();
}

QRect DesktopLyricsWindow::currentLinePaintRect() const
{
    if (!m_currentCache.valid || m_currentCache.canvasLogicalWidth <= 0)
        return rect();
    const qreal dpr = qMax<qreal>(1.0, devicePixelRatioF());
    const qreal drawX = snapToDevicePixel(
        (qreal(width()) - qreal(m_currentCache.canvasLogicalWidth)) * 0.5, dpr);
    const qreal drawY = snapToDevicePixel(qreal(kLyricTopY - m_currentCache.padLogical), dpr);
    return QRect(qFloor(drawX) - 1, qFloor(drawY) - 1,
                 m_currentCache.canvasLogicalWidth + 2,
                 m_currentCache.canvasLogicalHeight + 2)
        .intersected(rect());
}

QString DesktopLyricsWindow::formattedTimeText() const
{
    if (!m_playback)
        return QStringLiteral("0:00 / 0:00");
    return m_playback->fmt(m_player ? m_player->position() : 0)
        + QStringLiteral(" / ")
        + m_playback->fmt(m_player ? m_player->duration() : 0);
}

void DesktopLyricsWindow::setHoverTarget(qreal targetOpacity)
{
    if (qFuzzyCompare(m_hoverOpacity, targetOpacity)
        && m_hoverAnim->state() != QAbstractAnimation::Running) {
        return;
    }
    m_hoverAnim->stop();
    m_hoverAnim->setStartValue(m_hoverOpacity);
    m_hoverAnim->setEndValue(targetOpacity);
    m_hoverAnim->start();
}

void DesktopLyricsWindow::activateToolbarButton(ToolbarButton button)
{
    if (!m_playback)
        return;
    switch (button) {
    case ButtonPrevious:
        m_playback->previous();
        break;
    case ButtonPlayPause:
        m_playback->togglePlay();
        break;
    case ButtonNext:
        m_playback->next(false);
        break;
    case ButtonClose:
        requestClose();
        break;
    case ButtonNone:
        break;
    }
}

void DesktopLyricsWindow::requestClose()
{
    if (Config *config = Config::instance(); config && config->desktopLyricsOn())
        config->set_desktopLyricsOn(false);
    else
        hide();
}

// ---------------------------------------------------------------------------
// 交互与窗口生命周期事件
// ---------------------------------------------------------------------------
void DesktopLyricsWindow::mousePressEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton)
        return;

    const QPoint pos = event->position().toPoint();
    Qt::Edges edges;
    if (resizeEdgesAt(pos, &edges)) {
        if (QWindow *window = windowHandle())
            window->startSystemResize(edges);
        return;
    }

    const ToolbarButton button = toolbarButtonAt(pos);
    if (button != ButtonNone) {
        m_pressedButton = button;
        update(toolbarRect());
        return;
    }

    bool startedMove = false;
    if (QWindow *window = windowHandle())
        startedMove = window->startSystemMove();
    if (!startedMove) {
        m_manualDragging = true;
        m_dragOffset = event->globalPosition().toPoint() - frameGeometry().topLeft();
    }
}

void DesktopLyricsWindow::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton)
        return;

    if (m_manualDragging) {
        m_manualDragging = false;
        return;
    }

    const ToolbarButton button = m_pressedButton;
    m_pressedButton = ButtonNone;
    update(toolbarRect());
    if (button != ButtonNone && toolbarButtonAt(event->position().toPoint()) == button)
        activateToolbarButton(button);
}

void DesktopLyricsWindow::mouseMoveEvent(QMouseEvent *event)
{
    if (m_manualDragging) {
        if (event->buttons() & Qt::LeftButton)
            move(event->globalPosition().toPoint() - m_dragOffset);
        else
            m_manualDragging = false;
        return;
    }

    const QPoint pos = event->position().toPoint();
    Qt::Edges edges;
    ToolbarButton hovered = ButtonNone;
    if (resizeEdgesAt(pos, &edges)) {
        Qt::CursorShape shape = Qt::ArrowCursor;
        if ((edges & (Qt::LeftEdge | Qt::RightEdge))
            && (edges & (Qt::TopEdge | Qt::BottomEdge))) {
            shape = Qt::SizeFDiagCursor;
        } else if (edges & (Qt::LeftEdge | Qt::RightEdge)) {
            shape = Qt::SizeHorCursor;
        } else if (edges & (Qt::TopEdge | Qt::BottomEdge)) {
            shape = Qt::SizeVerCursor;
        }
        setCursor(shape);
    } else {
        hovered = toolbarButtonAt(pos);
        setCursor(hovered != ButtonNone ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }

    if (hovered != m_hoveredButton) {
        m_hoveredButton = hovered;
        update(toolbarRect());
    }
}

void DesktopLyricsWindow::enterEvent(QEnterEvent *)
{
    setHoverTarget(1.0);
}

void DesktopLyricsWindow::leaveEvent(QEvent *)
{
    m_hoveredButton = ButtonNone;
    m_pressedButton = ButtonNone;
    setHoverTarget(0.0);
}

void DesktopLyricsWindow::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
#if defined(Q_OS_MACOS)
    // 关闭 macOS WindowServer 原生窗口阴影，防止与自定义双层离屏阴影叠加发糊
    MacAppLifecycle::configureFloatingWindow(static_cast<std::uintptr_t>(winId()), true, false);
#endif
    anchorPlaybackClock();
    updateTickTimer();
    updateKaraokeTimer();
}

void DesktopLyricsWindow::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    saveWidgetGeometry();   // 关闭即销毁前把最终位置落盘
    updateTickTimer();
    updateKaraokeTimer();
}

void DesktopLyricsWindow::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    invalidateLineCaches();
    scheduleGeometrySave();
}

void DesktopLyricsWindow::moveEvent(QMoveEvent *event)
{
    QWidget::moveEvent(event);
    scheduleGeometrySave();
}

void DesktopLyricsWindow::closeEvent(QCloseEvent *event)
{
    saveWidgetGeometry();
    event->ignore();
    requestClose();
}

void DesktopLyricsWindow::changeEvent(QEvent *event)
{
    if (event->type() == QEvent::ApplicationFontChange || event->type() == QEvent::FontChange) {
        invalidateLineCaches();
        update();
    }
    QWidget::changeEvent(event);
}

bool DesktopLyricsWindow::event(QEvent *event)
{
    if (event->type() == QEvent::DevicePixelRatioChange) {
        invalidateLineCaches();
        update();
    }
    return QWidget::event(event);
}
