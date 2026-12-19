// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include "DesktopWidgetTheme.h"

#include <QElapsedTimer>
#include <QImage>
#include <QPoint>
#include <QRect>
#include <QString>
#include <QVariantList>
#include <QVector>
#include <QWidget>

class AudioEngine;
class Playback;
class QCloseEvent;
class QEnterEvent;
class QEvent;
class QHideEvent;
class QMouseEvent;
class QMoveEvent;
class QPaintEvent;
class QPainter;
class QResizeEvent;
class QShowEvent;
class QTimer;
class QVariantAnimation;

// 桌面歌词悬浮窗（纯 Qt Widgets 实现，无 QML 依赖）：
// - 物理像素双层离屏阴影（Ambient 悬浮投影 + Contact Halo 接触影），3-Pass Box Blur 近似高斯模糊；
// - 行级离屏缓存 + 物理像素网格 1:1 对齐输出，跨 1x/2x 屏幕自动重建；
// - 支持卡拉OK逐字柔边染色（60Hz 插值仅重绘当前行区域，三段式硬区 + 12px DestinationIn 渐变过渡）；
// - 无边框半透明置顶工具窗、五向缩放热区、120ms 悬停工具条淡入淡出，零空转刷新。
class DesktopLyricsWindow : public QWidget
{
    Q_OBJECT

public:
    explicit DesktopLyricsWindow(QWidget *parent = nullptr);
    ~DesktopLyricsWindow() override;

    // 响应主题/字体变更并失效离屏行缓存
    void applyPalette(const DesktopWidgetPalette &palette);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void moveEvent(QMoveEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool event(QEvent *event) override;

private:
    enum ToolbarButton {
        ButtonNone,
        ButtonPrevious,
        ButtonPlayPause,
        ButtonNext,
        ButtonClose
    };

    struct KaraokeSpan {
        qint64 offsetMs = 0;
        qint64 durationMs = 0;
        qreal startX = 0.0; // 逻辑像素（相对文本起点）
        qreal endX = 0.0;
    };

    struct LineRenderCache {
        bool valid = false;
        quint64 lyricsRevision = 0;
        int lineIndex = -1;
        QString rawText;
        QString elidedText;
        int maxTextWidth = 0;
        int fontPixelSize = 0;
        int fontWeight = 600;
        QString fontFamily;
        QColor sungColor;
        QColor unsungColor;
        qreal dpr = 1.0;

        int padLogical = 0;
        int textOriginX = 0;
        int textLogicalWidth = 0;
        int textLogicalHeight = 0;
        int canvasLogicalWidth = 0;
        int canvasLogicalHeight = 0;

        bool hasKaraoke = false;
        qint64 lineStartMs = 0;
        QVector<KaraokeSpan> spans;

        QImage shadowLayer; // 双层预合成阴影（永不因逐字推进重算）
        QImage sungLayer;   // 已唱/整行正文层
        QImage unsungLayer; // 卡拉OK未唱正文层
    };

    void updateLyricIndex(bool forceRedraw);
    void updateTickTimer();
    void updateKaraokeTimer();
    void anchorPlaybackClock();
    qint64 interpolatedPositionMs() const;
    qreal computeKaraokeSplitX(const LineRenderCache &cache, qint64 positionMs) const;

    void invalidateLineCaches();
    QFont makeLyricFont(int pixelSize) const;
    int lyricBasePixelSize() const;
    void ensureLineCache(LineRenderCache &cache, bool isCurrentLine, int lineIndex,
                         const QString &text, const QVariantList &karaokeInfo,
                         qint64 lineStartMs, int pixelSize, int maxTextWidth, qreal dpr);

    void restoreWidgetGeometry();
    void saveWidgetGeometry();
    void scheduleGeometrySave();

    void drawCachedLine(QPainter *painter, const LineRenderCache &cache,
                        int lineTopY, qreal dpr, qreal karaokeSplitX);
    void drawKaraokeLine(QPainter *painter, const LineRenderCache &cache,
                         qreal drawX, qreal drawY, qreal dpr, qreal splitX);
    void drawToolbarButton(QPainter *painter, const QRect &rect, const QString &glyph,
                           int iconSize, bool hovered) const;

    QRect toolbarRect() const;
    QRect toolbarButtonRect(ToolbarButton button) const;
    ToolbarButton toolbarButtonAt(const QPoint &pos) const;
    bool resizeEdgesAt(const QPoint &pos, Qt::Edges *edgesOut) const;
    QRect currentLinePaintRect() const;
    QString formattedTimeText() const;

    void setHoverTarget(qreal targetOpacity);
    void activateToolbarButton(ToolbarButton button);
    void requestClose();

    Playback *m_playback = nullptr;
    AudioEngine *m_player = nullptr;
    QTimer *m_tickTimer = nullptr;
    QTimer *m_karaokeTimer = nullptr;
    QTimer *m_geometrySaveTimer = nullptr; // 拖动/缩放防抖保存（关闭与隐藏时立即落盘）
    QVariantAnimation *m_hoverAnim = nullptr;

    DesktopWidgetPalette m_palette;
    QString m_iconFamily;

    quint64 m_lyricsRevision = 1;
    int m_currentIndex = -1;
    int m_nextIndex = -1;
    bool m_currentHasKaraoke = false;

    // 60Hz 卡拉OK时钟锚点（规避 AudioEngine 20Hz positionChanged 步进卡顿）
    QElapsedTimer m_anchorTimer;
    qint64 m_anchorPositionMs = 0;
    bool m_anchorValid = false;
    qreal m_lastKaraokeSplitX = -1.0;

    // 悬停工具条与交互状态
    qreal m_hoverOpacity = 0.0;
    QString m_lastToolbarTimeText;
    ToolbarButton m_pressedButton = ButtonNone;
    ToolbarButton m_hoveredButton = ButtonNone;
    bool m_manualDragging = false;
    QPoint m_dragOffset;

    // 双行离屏缓存 + 卡拉OK 12px 柔边过渡复用的临时条带缓冲（零逐帧分配）
    LineRenderCache m_currentCache;
    LineRenderCache m_nextCache;
    QImage m_karaokeSungStrip;
    QImage m_karaokeUnsungStrip;
};
