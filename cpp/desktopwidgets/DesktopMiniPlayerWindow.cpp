// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#include "DesktopMiniPlayerWindow.h"

#include "AppSettings.h"
#include "Config.h"
#include "audio/AudioEngine.h"
#include "playback/Playback.h"

#if defined(Q_OS_MACOS)
#include "platform/mac/MacAppLifecycle.h"
#endif

#include <QCloseEvent>
#include <QEnterEvent>
#include <QEvent>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHideEvent>
#include <QImageReader>
#include <QMouseEvent>
#include <QMoveEvent>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QResizeEvent>
#include <QScreen>
#include <QShowEvent>
#include <QTimer>
#include <QUrl>
#include <QWindow>
#include <QtMath>

#include <cmath>
#include <cstdint>
#include <limits>

namespace {

constexpr char kFallbackCoverPath[] = ":/QueMusic/resources/app/rainbowMusicIcon.jpg";

// 封面解码像素上限：在线封面原始尺寸可达 3000~4000px，全尺寸 ARGB32 解码会产生
// 36~64MB 的单块脏内存；libmalloc 释放后仍把大块区域保留为脏页（等内存压力才归还），
// 表现为常驻进程虚高且关掉部件也降不下去。解码时直接降采样（与 CoverHelper::kCoverSize
// 同为 512px，小窗封面 64pt@2x 仅需 128px，余量充足）。
constexpr int kMaxCoverPixel = 512;

inline qreal snapToDevicePixel(qreal coord, qreal dpr)
{
    return (dpr > 0.0) ? (std::round(coord * dpr) / dpr) : std::round(coord);
}

// 解码时降采样：先廉价读取图像尺寸，超限则让解码器边解码边缩（JPEG/WebP 原生支持，
// 内存峰值只取决于目标尺寸）。读不出尺寸的格式按原样解码。
QImage readScaledCover(QImageReader &reader)
{
    const QSize original = reader.size();
    if (original.isValid()
        && qMax(original.width(), original.height()) > kMaxCoverPixel) {
        const qreal scale = qreal(kMaxCoverPixel)
            / qreal(qMax(original.width(), original.height()));
        reader.setScaledSize(QSize(qRound(original.width() * scale),
                                   qRound(original.height() * scale)));
    }
    return reader.read();
}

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

} // namespace

DesktopMiniPlayerWindow::DesktopMiniPlayerWindow(QWidget *parent)
    : QWidget(parent)
{
    setWindowTitle(QStringLiteral("QueMusic 桌面播放器"));
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground);
#if defined(Q_OS_MACOS)
    setAttribute(Qt::WA_MacAlwaysShowToolWindow, true);
#endif
    setMouseTracking(true);
    resize(340, 148);
    setMinimumSize(320, 72);
    setMaximumSize(480, 160);

    // 位置/尺寸持久化：拖动/缩放防抖保存，关闭与隐藏时立即落盘
    m_geometrySaveTimer = new QTimer(this);
    m_geometrySaveTimer->setSingleShot(true);
    m_geometrySaveTimer->setInterval(600);
    connect(m_geometrySaveTimer, &QTimer::timeout,
            this, &DesktopMiniPlayerWindow::saveWidgetGeometry);
    restoreWidgetGeometry();

    m_playback = Playback::create(nullptr, nullptr);
    m_player = m_playback ? m_playback->player() : nullptr;
    m_iconFamily = DesktopWidgetTheme::iconFontFamily();
    m_networkManager = new QNetworkAccessManager(this);

    if (m_playback) {
        connect(m_playback, &Playback::musicTitleChanged, this, [this] { update(); });
        connect(m_playback, &Playback::musicArtistChanged, this, [this] { update(); });
        connect(m_playback, &Playback::inplayChanged, this, [this] { update(); });
        connect(m_playback, &Playback::cycleIndexChanged, this, [this] { update(); });
    }

    if (m_player) {
        // 仅当进度条像素位置或格式化后的秒数文本确实改变时才重绘，减少无效重绘
        connect(m_player, &AudioEngine::positionChanged, this, [this] {
            if (m_seekDragging)
                return;
            const QRect slider = sliderRect();
            const qint64 pixelPos = slider.width() > 0
                ? qRound64(sliderRatio() * qreal(slider.width()))
                : 0;
            const QString timeStr = currentTimeText();
            if (pixelPos != m_lastSliderPixelPos || timeStr != m_lastTimeText) {
                m_lastSliderPixelPos = pixelPos;
                m_lastTimeText = timeStr;
                update();
            }
        });
        connect(m_player, &AudioEngine::durationChanged, this, [this] {
            m_lastSliderPixelPos = -1;
            m_lastTimeText.clear();
            update();
        });
        connect(m_player, &AudioEngine::urlStrChanged,
                this, &DesktopMiniPlayerWindow::refreshCoverImage);
    }

    refreshCoverImage();
}

DesktopMiniPlayerWindow::~DesktopMiniPlayerWindow()
{
    if (m_coverReply) {
        m_coverReply->disconnect(this);
        m_coverReply->abort();
        m_coverReply->deleteLater();
        m_coverReply = nullptr;
    }
}

void DesktopMiniPlayerWindow::applyPalette(const DesktopWidgetPalette &palette)
{
    if (m_palette == palette)
        return;
    m_palette = palette;
    if (m_coverSource.isNull())
        invalidateCoverCache();
    update();
}

// ---------------------------------------------------------------------------
// 布局几何
// ---------------------------------------------------------------------------
bool DesktopMiniPlayerWindow::isSmallMode() const
{
    return height() < 132;
}

QRect DesktopMiniPlayerWindow::coverRect() const
{
    if (isSmallMode())
        return QRect(16, (height() - 52) / 2, 52, 52);
    return QRect(16, 16, 64, 64);
}

QRect DesktopMiniPlayerWindow::sliderRect() const
{
    if (!isSmallMode())
        return QRect(96, coverRect().y() + 35, width() - 112, 16);
    const QFontMetrics metrics(timeLabelFont());
    const int left = 84 + metrics.horizontalAdvance(currentTimeText()) + 6;
    const int right = width() - 16 - metrics.horizontalAdvance(totalTimeText()) - 6;
    return QRect(left, coverRect().y() + 35, qMax(0, right - left), 16);
}

QRect DesktopMiniPlayerWindow::controlButtonRect(ControlButton button) const
{
    const int size = isSmallMode() ? 28 : 36;
    const int rowWidth = size * 5;
    const int x = isSmallMode() ? width() - rowWidth - 44 : (width() - rowWidth) / 2;
    const int y = isSmallMode() ? coverRect().y() + 2 : height() - 52;
    int offset = 0;
    switch (button) {
    case ButtonCycle:
        offset = 0;
        break;
    case ButtonPrevious:
        offset = size;
        break;
    case ButtonPlayPause:
        offset = size * 2;
        break;
    case ButtonNext:
        offset = size * 3;
        break;
    case ButtonPinTop:
        offset = size * 4;
        break;
    case ButtonClose: {
        const bool small = isSmallMode();
        const int closeSize = small ? 28 : 32;
        return QRect(width() - 44, small ? coverRect().y() + 2 : 12, closeSize, closeSize);
    }
    case ButtonNone:
        return QRect();
    }
    return QRect(x + offset, y, size, size);
}

DesktopMiniPlayerWindow::ControlButton
DesktopMiniPlayerWindow::controlButtonAt(const QPoint &pos) const
{
    const ControlButton buttons[] = {ButtonCycle, ButtonPrevious, ButtonPlayPause,
                                     ButtonNext, ButtonPinTop, ButtonClose};
    for (ControlButton button : buttons) {
        if (controlButtonRect(button).contains(pos))
            return button;
    }
    return ButtonNone;
}

bool DesktopMiniPlayerWindow::resizeEdgesAt(const QPoint &pos, Qt::Edges *edgesOut) const
{
    const int w = width();
    const int h = height();
    Qt::Edges edges;
    if (pos.x() >= w - 10 && pos.y() >= h - 10)
        edges = Qt::RightEdge | Qt::BottomEdge;
    else if (pos.x() >= w - 10 && pos.y() < h - 10)
        edges = Qt::RightEdge;
    else if (pos.y() >= h - 10 && pos.x() < w - 10)
        edges = Qt::BottomEdge;
    if (edgesOut)
        *edgesOut = edges;
    return edges != Qt::Edges();
}

// ---------------------------------------------------------------------------
// 关闭 / 按钮 / 进度条行为
// ---------------------------------------------------------------------------
void DesktopMiniPlayerWindow::requestClose()
{
    if (Config *config = Config::instance(); config && config->desktopMiniPlayerOn())
        config->set_desktopMiniPlayerOn(false);
    else
        hide();
}

void DesktopMiniPlayerWindow::updateTopmostWindow()
{
#if defined(Q_OS_MACOS)
    // macOS 上直接修改原生 NSWindow level，避免 setWindowFlag 触发隐藏闪烁
    if (isVisible())
        MacAppLifecycle::configureFloatingWindow(static_cast<std::uintptr_t>(winId()),
                                                 m_topWindow, true);
#else
    setWindowFlag(Qt::WindowStaysOnTopHint, m_topWindow);
    show();
#endif
}

void DesktopMiniPlayerWindow::activateButton(ControlButton button)
{
    if (!m_playback)
        return;
    switch (button) {
    case ButtonCycle:
        m_playback->setCycleIndex(m_playback->cycleIndex() < 3 ? m_playback->cycleIndex() + 1 : 0);
        break;
    case ButtonPrevious:
        m_playback->previous();
        break;
    case ButtonPlayPause:
        m_playback->togglePlay();
        break;
    case ButtonNext:
        m_playback->next(false);
        break;
    case ButtonPinTop:
        m_topWindow = !m_topWindow;
        updateTopmostWindow();
        update();
        break;
    case ButtonClose:
        requestClose();
        break;
    case ButtonNone:
        break;
    }
}

qreal DesktopMiniPlayerWindow::sliderRatio() const
{
    const qint64 to = m_player && m_player->duration() > 0 ? m_player->duration() : 1;
    const qint64 value = m_seekDragging ? m_seekValue : (m_player ? m_player->position() : 0);
    return qBound(0.0, qreal(value) / qreal(to), 1.0);
}

void DesktopMiniPlayerWindow::seekToPixel(int x)
{
    const QRect rect = sliderRect();
    if (rect.width() <= 0 || !m_player)
        return;
    const qint64 to = m_player->duration() > 0 ? m_player->duration() : 1;
    const qreal ratio = qBound(0.0, qreal(x - rect.x()) / qreal(rect.width()), 1.0);
    const qint64 value = qint64(ratio * qreal(to));
    if (value != m_seekValue) {
        m_seekValue = value;
        m_player->setPosition(value);
        update();
    }
}

// ---------------------------------------------------------------------------
// 封面加载与 DPR 对齐圆角缓存
// ---------------------------------------------------------------------------
void DesktopMiniPlayerWindow::invalidateCoverCache()
{
    m_coverCache = QImage();
    m_coverCacheKeySize = QSize();
    m_coverCacheDpr = 0.0;
}

// ---------------------------------------------------------------------------
// 窗口几何持久化（DesktopWidgets 组：miniX/miniY/miniW/miniH）
// ---------------------------------------------------------------------------
void DesktopMiniPlayerWindow::restoreWidgetGeometry()
{
    constexpr int kUnset = std::numeric_limits<int>::min();
    const int x = AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "miniX", kUnset);
    const int y = AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "miniY", kUnset);
    if (x == kUnset || y == kUnset)
        return; // 首次使用：位置交给窗口管理器，拖动后才开始记录

    const int w = qBound(minimumWidth(),
                         AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "miniW", width()),
                         maximumWidth());
    const int h = qBound(minimumHeight(),
                         AppSettings::get<int>(QStringLiteral("DesktopWidgets"), "miniH", height()),
                         maximumHeight());
    const QRect saved(x, y, w, h);
    if (geometryIntersectsScreen(saved))
        setGeometry(saved);
}

void DesktopMiniPlayerWindow::saveWidgetGeometry()
{
    if (m_geometrySaveTimer)
        m_geometrySaveTimer->stop();
    const QRect g = geometry();
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("miniX"), g.x());
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("miniY"), g.y());
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("miniW"), g.width());
    AppSettings::setValue(QStringLiteral("DesktopWidgets"), QStringLiteral("miniH"), g.height());
}

void DesktopMiniPlayerWindow::scheduleGeometrySave()
{
    if (m_geometrySaveTimer)
        m_geometrySaveTimer->start();
}

void DesktopMiniPlayerWindow::refreshCoverImage()
{
    if (m_coverReply) {
        m_coverReply->disconnect(this);
        m_coverReply->abort();
        m_coverReply->deleteLater();
        m_coverReply = nullptr;
    }
    ++m_coverRequestId;

    m_coverSource = QImage();
    const QString source = m_player ? m_player->urlStr() : QString();
    if (!source.isEmpty()) {
        const QUrl url(source);
        const QString scheme = url.scheme().toLower();
        if (scheme == QLatin1String("http") || scheme == QLatin1String("https")) {
            // 拉取期间先展示回退占位图，避免残留上一首封面
            m_coverSource.load(QString::fromLatin1(kFallbackCoverPath));
            invalidateCoverCache();
            update();

            QNetworkRequest request(url);
            request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                                 QNetworkRequest::NoLessSafeRedirectPolicy);
            const quint64 requestId = m_coverRequestId;
            QNetworkReply *reply = m_networkManager->get(request);
            m_coverReply = reply;
            connect(reply, &QNetworkReply::finished, this, [this, reply, requestId] {
                if (m_coverReply == reply)
                    m_coverReply = nullptr;
                const bool stale = (requestId != m_coverRequestId);
                QImage decoded;
                if (!stale && reply->error() == QNetworkReply::NoError) {
                    QImageReader reader(reply);
                    reader.setAutoTransform(true);
                    decoded = readScaledCover(reader);
                }
                reply->deleteLater();
                if (!stale)
                    applyLoadedCover(decoded);
            });
            return;
        }

        QString localPath;
        if (scheme == QLatin1String("qrc"))
            localPath = QLatin1Char(':') + url.path();
        else if (scheme == QLatin1String("file"))
            localPath = url.toLocalFile();
        else if (scheme.isEmpty())
            localPath = source;

        if (!localPath.isEmpty()) {
            QImageReader reader(localPath);
            reader.setAutoTransform(true);
            m_coverSource = readScaledCover(reader);
        }
    }

    if (m_coverSource.isNull())
        m_coverSource.load(QString::fromLatin1(kFallbackCoverPath));
    invalidateCoverCache();
    update();
}

void DesktopMiniPlayerWindow::applyLoadedCover(const QImage &decoded)
{
    if (!decoded.isNull())
        m_coverSource = decoded;
    else
        m_coverSource = QImage(QString::fromLatin1(kFallbackCoverPath));
    invalidateCoverCache();
    update(coverRect());
}

void DesktopMiniPlayerWindow::drawCoverImage(QPainter *painter, const QRect &rect)
{
    const qreal dpr = qMax<qreal>(1.0, devicePixelRatioF());
    const QSize keySize = rect.size();

    // 物理像素圆角封面缓存：仅在封面/尺寸/DPR 变化时重建，绝不在 paintEvent 中重复缩放
    if (m_coverCache.isNull() || m_coverCacheKeySize != keySize
        || !qFuzzyCompare(m_coverCacheDpr, dpr)) {
        const int physW = qMax(1, qCeil(rect.width() * dpr));
        const int physH = qMax(1, qCeil(rect.height() * dpr));

        m_coverCache = QImage(physW, physH, QImage::Format_ARGB32_Premultiplied);
        m_coverCache.fill(Qt::transparent);
        m_coverCache.setDevicePixelRatio(dpr);
        m_coverCacheKeySize = keySize;
        m_coverCacheDpr = dpr;

        QPainter cachePainter(&m_coverCache);
        cachePainter.setRenderHint(QPainter::Antialiasing, true);
        QPainterPath clip;
        clip.addRoundedRect(QRectF(0.0, 0.0, rect.width(), rect.height()), 8.0, 8.0);
        cachePainter.setClipPath(clip);

        if (!m_coverSource.isNull()) {
            QImage scaled = m_coverSource.scaled(
                physW, physH, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
            scaled.setDevicePixelRatio(dpr);
            const qreal offsetX = (qreal(physW - scaled.width()) * 0.5) / dpr;
            const qreal offsetY = (qreal(physH - scaled.height()) * 0.5) / dpr;
            cachePainter.setRenderHint(QPainter::SmoothPixmapTransform, false);
            cachePainter.drawImage(QPointF(offsetX, offsetY), scaled);
        } else {
            cachePainter.setPen(Qt::NoPen);
            cachePainter.setBrush(m_palette.grooveColor);
            cachePainter.drawRect(QRectF(0.0, 0.0, rect.width(), rect.height()));
        }
    }

    const QPointF dst(snapToDevicePixel(rect.x(), dpr), snapToDevicePixel(rect.y(), dpr));
    painter->save();
    painter->setRenderHint(QPainter::SmoothPixmapTransform, false);
    painter->drawImage(dst, m_coverCache);
    painter->restore();
}

QString DesktopMiniPlayerWindow::currentTimeText() const
{
    const qint64 position = m_seekDragging ? m_seekValue : (m_player ? m_player->position() : 0);
    return m_playback ? m_playback->fmt(position) : QStringLiteral("0:00");
}

QString DesktopMiniPlayerWindow::totalTimeText() const
{
    return m_playback ? m_playback->fmt(m_player ? m_player->duration() : 0)
                      : QStringLiteral("0:00");
}

QFont DesktopMiniPlayerWindow::timeLabelFont() const
{
    QFont labelFont = font();
    labelFont.setPixelSize(11);
    return labelFont;
}

QFont DesktopMiniPlayerWindow::iconFont(int pixelSize) const
{
    QFont f;
    f.setFamily(m_iconFamily);
    f.setPixelSize(pixelSize);
    return f;
}

// ---------------------------------------------------------------------------
// 绘制（全部配色来自 m_palette，实时跟随主题）
// ---------------------------------------------------------------------------
void DesktopMiniPlayerWindow::paintEvent(QPaintEvent *)
{
    if (!m_playback)
        return;

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    // 播放器卡片
    painter.setPen(QPen(m_palette.cardBorder, 1.0));
    painter.setBrush(m_palette.cardColor);
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);

    const bool small = isSmallMode();
    const QRect cover = coverRect();
    drawCoverImage(&painter, cover);

    // ---- 标题 / 歌手 ----
    const int textX = small ? 84 : 96;
    const int textRightLimit = small
        ? controlButtonRect(ButtonCycle).left() - 8
        : controlButtonRect(ButtonClose).left() - 8;
    const int textWidth = qMax(0, textRightLimit - textX);

    QFont titleFont = font();
    titleFont.setPixelSize(14);
    titleFont.setBold(true);
    painter.setFont(titleFont);
    painter.setPen(m_palette.titleColor);
    painter.drawText(QRect(textX, cover.y(), textWidth, 18), Qt::AlignVCenter,
                     painter.fontMetrics().elidedText(m_playback->musicTitle(),
                                                      Qt::ElideRight, textWidth));

    QFont artistFont = font();
    artistFont.setPixelSize(12);
    painter.setFont(artistFont);
    painter.setPen(m_palette.textColor);
    painter.drawText(QRect(textX, cover.y() + 18, textWidth, 16), Qt::AlignVCenter,
                     painter.fontMetrics().elidedText(m_playback->musicArtist(),
                                                      Qt::ElideRight, textWidth));

    // ---- 进度条 ----
    const QRect slider = sliderRect();
    if (slider.width() > 0) {
        const qreal ratio = sliderRatio();
        m_lastSliderPixelPos = qRound64(ratio * qreal(slider.width()));
        const QRectF groove(slider.x(), slider.y() + (slider.height() - 4) / 2.0,
                            slider.width(), 4);
        painter.setPen(Qt::NoPen);
        painter.setBrush(m_palette.grooveColor);
        painter.drawRoundedRect(groove, 2, 2);
        painter.setBrush(m_palette.themeColor);
        painter.drawRoundedRect(QRectF(groove.x(), groove.y(), groove.width() * ratio, 4), 2, 2);
        const QRectF handle(slider.x() + ratio * (slider.width() - 12),
                            slider.y() + (slider.height() - 12) / 2.0, 12, 12);
        painter.setBrush(m_palette.themeColor);
        painter.setPen(QPen(m_palette.cardColor, 3.0));
        painter.drawEllipse(handle);
    }

    // ---- 时间标签 ----
    const int timeY = small ? cover.y() + 35 : 70;
    painter.setFont(timeLabelFont());
    painter.setPen(m_palette.textColor);
    const QFontMetrics timeMetrics = painter.fontMetrics();
    m_lastTimeText = currentTimeText();
    painter.drawText(QRect(small ? 84 : 96, timeY,
                           timeMetrics.horizontalAdvance(m_lastTimeText) + 4, 16),
                     Qt::AlignVCenter, m_lastTimeText);
    const QString totalText = totalTimeText();
    const int fullX = width() - 16 - timeMetrics.horizontalAdvance(totalText);
    painter.drawText(QRect(fullX, timeY,
                           timeMetrics.horizontalAdvance(totalText) + 4, 16),
                     Qt::AlignVCenter, totalText);

    // ---- 控制按钮行 ----
    const int controlSize = small ? 28 : 36;
    const ControlButton order[] = {ButtonCycle, ButtonPrevious, ButtonPlayPause,
                                   ButtonNext, ButtonPinTop};
    for (ControlButton button : order) {
        const QRect buttonRect = controlButtonRect(button);
        if (button == ButtonPlayPause) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(m_palette.playButtonBg);
            painter.drawRoundedRect(buttonRect, controlSize / 2, controlSize / 2);
        }
        if (m_hoveredButton == button) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(m_palette.hoverColor);
            painter.drawRoundedRect(buttonRect, controlSize / 2, controlSize / 2);
        }
        QString glyph;
        int iconSize = 16;
        switch (button) {
        case ButtonCycle:
            glyph = m_playback->cycleIcon();
            iconSize = 14;
            break;
        case ButtonPrevious:
            glyph = QStringLiteral("\uF0DC");
            iconSize = 16;
            break;
        case ButtonPlayPause:
            glyph = m_playback->inplay() ? QStringLiteral("\uF02F") : QStringLiteral("\uF00E");
            iconSize = 18;
            break;
        case ButtonNext:
            glyph = QStringLiteral("\uF0D9");
            iconSize = 16;
            break;
        case ButtonPinTop:
            glyph = m_topWindow ? QStringLiteral("\uF003") : QStringLiteral("\uF05C");
            iconSize = 14;
            break;
        case ButtonNone:
        case ButtonClose:
            break;
        }
        painter.setFont(iconFont(iconSize));
        painter.setPen(m_palette.textColor);
        painter.drawText(buttonRect, Qt::AlignCenter, glyph);
    }

    // ---- 关闭按钮 ----
    const QRect closeRect = controlButtonRect(ButtonClose);
    const int closeSize = closeRect.width();
    if (m_hoveredButton == ButtonClose) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(m_palette.closeHoverColor);
        painter.drawRoundedRect(closeRect, closeSize / 2, closeSize / 2);
    }
    painter.setFont(iconFont(16));
    painter.setPen(m_palette.textColor);
    painter.drawText(closeRect, Qt::AlignCenter, QStringLiteral("\uF025"));
}

// ---------------------------------------------------------------------------
// 交互：缩放热区 > 控制按钮 > 进度条 > 全卡片拖动
// ---------------------------------------------------------------------------
void DesktopMiniPlayerWindow::mousePressEvent(QMouseEvent *event)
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

    const ControlButton button = controlButtonAt(pos);
    if (button != ButtonNone) {
        m_pressedButton = button;
        update();
        return;
    }

    if (sliderRect().contains(pos)) {
        m_seekDragging = true;
        seekToPixel(pos.x());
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

void DesktopMiniPlayerWindow::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton)
        return;

    if (m_manualDragging) {
        m_manualDragging = false;
        return;
    }

    if (m_seekDragging) {
        m_seekDragging = false;
        if (m_player)
            m_player->setPosition(m_seekValue);
        update();
        return;
    }

    const ControlButton button = m_pressedButton;
    m_pressedButton = ButtonNone;
    update();
    if (button != ButtonNone && controlButtonAt(event->position().toPoint()) == button)
        activateButton(button);
}

void DesktopMiniPlayerWindow::mouseMoveEvent(QMouseEvent *event)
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
    ControlButton hovered = ButtonNone;
    if (resizeEdgesAt(pos, &edges)) {
        Qt::CursorShape shape = Qt::SizeVerCursor;
        if ((edges & (Qt::LeftEdge | Qt::RightEdge))
            && (edges & (Qt::TopEdge | Qt::BottomEdge))) {
            shape = Qt::SizeFDiagCursor;
        } else if (edges & (Qt::LeftEdge | Qt::RightEdge)) {
            shape = Qt::SizeHorCursor;
        }
        setCursor(shape);
    } else if (m_seekDragging) {
        seekToPixel(pos.x());
        return;
    } else {
        hovered = controlButtonAt(pos);
        setCursor(hovered != ButtonNone || sliderRect().contains(pos)
                      ? Qt::PointingHandCursor
                      : Qt::ArrowCursor);
    }

    if (hovered != m_hoveredButton) {
        m_hoveredButton = hovered;
        update();
    }
}

void DesktopMiniPlayerWindow::enterEvent(QEnterEvent *)
{
    // 悬停高亮由 mouseMoveEvent 按 m_hoveredButton 逐按钮处理
}

void DesktopMiniPlayerWindow::leaveEvent(QEvent *)
{
    m_hoveredButton = ButtonNone;
    m_pressedButton = ButtonNone;
    update();
}

void DesktopMiniPlayerWindow::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
#if defined(Q_OS_MACOS)
    MacAppLifecycle::configureFloatingWindow(static_cast<std::uintptr_t>(winId()),
                                             m_topWindow, true);
#endif
}

void DesktopMiniPlayerWindow::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    saveWidgetGeometry();   // 关闭即销毁前把最终位置落盘
}

void DesktopMiniPlayerWindow::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    invalidateCoverCache();
    scheduleGeometrySave();
}

void DesktopMiniPlayerWindow::moveEvent(QMoveEvent *event)
{
    QWidget::moveEvent(event);
    scheduleGeometrySave();
}

void DesktopMiniPlayerWindow::closeEvent(QCloseEvent *event)
{
    saveWidgetGeometry();
    event->ignore();
    requestClose();
}

bool DesktopMiniPlayerWindow::event(QEvent *event)
{
    if (event->type() == QEvent::DevicePixelRatioChange) {
        invalidateCoverCache();
        update();
    }
    return QWidget::event(event);
}
