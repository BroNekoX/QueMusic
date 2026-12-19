// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include "DesktopWidgetTheme.h"

#include <QImage>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QSize>
#include <QString>
#include <QWidget>

class AudioEngine;
class Playback;
class QCloseEvent;
class QEnterEvent;
class QEvent;
class QHideEvent;
class QMouseEvent;
class QMoveEvent;
class QNetworkAccessManager;
class QNetworkReply;
class QPaintEvent;
class QResizeEvent;
class QShowEvent;
class QTimer;

// 桌面小窗播放器（Qt Widgets）：跟随主题、异步封面 + DPR 圆角缓存、无边框置顶窗、缩放热区、
// 可拖进度条与控制按钮。
class DesktopMiniPlayerWindow : public QWidget
{
    Q_OBJECT

public:
    explicit DesktopMiniPlayerWindow(QWidget *parent = nullptr);
    ~DesktopMiniPlayerWindow() override;

    // 响应主题/字体变更并失效封面缓存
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
    bool event(QEvent *event) override;

private:
    enum ControlButton {
        ButtonNone,
        ButtonCycle,
        ButtonPrevious,
        ButtonPlayPause,
        ButtonNext,
        ButtonPinTop,
        ButtonClose
    };

    bool isSmallMode() const;
    QRect coverRect() const;
    QRect sliderRect() const;
    QRect controlButtonRect(ControlButton button) const;
    ControlButton controlButtonAt(const QPoint &pos) const;
    bool resizeEdgesAt(const QPoint &pos, Qt::Edges *edgesOut) const;

    qreal sliderRatio() const;
    void seekToPixel(int x);
    void refreshCoverImage();
    void applyLoadedCover(const QImage &decoded);
    void invalidateCoverCache();
    void restoreWidgetGeometry();
    void saveWidgetGeometry();
    void scheduleGeometrySave();
    void requestClose();
    void activateButton(ControlButton button);
    void updateTopmostWindow();

    void drawCoverImage(QPainter *painter, const QRect &rect);
    QString currentTimeText() const;
    QString totalTimeText() const;
    QFont timeLabelFont() const;
    QFont iconFont(int pixelSize) const;

    Playback *m_playback = nullptr;
    AudioEngine *m_player = nullptr;
    QNetworkAccessManager *m_networkManager = nullptr;
    QPointer<QNetworkReply> m_coverReply;
    quint64 m_coverRequestId = 0;

    DesktopWidgetPalette m_palette;
    QString m_iconFamily;
    QImage m_coverSource;       // 解码后的封面（已降采样到 ≤512px，避免在线大图占内存）
    QImage m_coverCache;        // DPR 对齐圆角封面物理像素缓存
    QSize m_coverCacheKeySize;
    qreal m_coverCacheDpr = 0.0;

    QTimer *m_geometrySaveTimer = nullptr; // 拖动/缩放防抖保存（关闭与隐藏时立即落盘）

    bool m_topWindow = true;
    bool m_seekDragging = false;
    qint64 m_seekValue = 0;
    qint64 m_lastSliderPixelPos = -1;
    QString m_lastTimeText;

    ControlButton m_pressedButton = ButtonNone;
    ControlButton m_hoveredButton = ButtonNone;
    bool m_manualDragging = false;
    QPoint m_dragOffset;
};
