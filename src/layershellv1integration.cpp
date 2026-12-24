/*
    SPDX-FileCopyrightText: 2020 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "layershellv1integration.h"
#include "core/output.h"
#include "layershellv1window.h"
#include "wayland/display.h"
#include "wayland/layershell_v1_interface.h"
#include "wayland/output_interface.h"
#include "wayland_server.h"
#include "workspace.h"

#include <QTimer>

#include <algorithm>
#include <cmath>
#include <limits>

using namespace KWaylandServer;

namespace KWin
{

static const Qt::Edges AnchorHorizontal = Qt::LeftEdge | Qt::RightEdge;
static const Qt::Edges AnchorVertical = Qt::TopEdge | Qt::BottomEdge;

LayerShellV1Integration::LayerShellV1Integration(QObject *parent)
    : WaylandShellIntegration(parent)
{
    LayerShellV1Interface *shell = new LayerShellV1Interface(waylandServer()->display(), this);
    connect(shell, &KWaylandServer::LayerShellV1Interface::surfaceCreated,
            this, &LayerShellV1Integration::createWindow);

    m_rearrangeTimer = new QTimer(this);
    m_rearrangeTimer->setSingleShot(true);
    connect(m_rearrangeTimer, &QTimer::timeout, this, &LayerShellV1Integration::rearrange);
}

void LayerShellV1Integration::createWindow(LayerSurfaceV1Interface *shellSurface)
{
    Output *output = shellSurface->output() ? shellSurface->output()->handle() : workspace()->activeOutput();
    if (!output) {
        qCWarning(KWIN_CORE) << "Could not find any suitable output for a layer surface";
        shellSurface->sendClosed();
        return;
    }

    Q_EMIT windowCreated(new LayerShellV1Window(shellSurface, output, this));
}

void LayerShellV1Integration::recreateWindow(LayerSurfaceV1Interface *shellSurface)
{
    destroyWindow(shellSurface);
    createWindow(shellSurface);
}

void LayerShellV1Integration::destroyWindow(LayerSurfaceV1Interface *shellSurface)
{
    const QList<Window *> windows = waylandServer()->windows();
    for (Window *window : windows) {
        LayerShellV1Window *layerShellWindow = qobject_cast<LayerShellV1Window *>(window);
        if (layerShellWindow && layerShellWindow->shellSurface() == shellSurface) {
            layerShellWindow->destroyWindow();
            break;
        }
    }
}

static void adjustWorkArea(const LayerSurfaceV1Interface *shellSurface, QRectF *workArea)
{
    switch (shellSurface->exclusiveEdge()) {
    case Qt::LeftEdge:
        workArea->adjust(qreal(shellSurface->leftMargin()) + shellSurface->exclusiveZone(), 0, 0, 0);
        break;
    case Qt::RightEdge:
        workArea->adjust(0, 0, -qreal(shellSurface->rightMargin()) - shellSurface->exclusiveZone(), 0);
        break;
    case Qt::TopEdge:
        workArea->adjust(0, qreal(shellSurface->topMargin()) + shellSurface->exclusiveZone(), 0, 0);
        break;
    case Qt::BottomEdge:
        workArea->adjust(0, 0, 0, -qreal(shellSurface->bottomMargin()) - shellSurface->exclusiveZone());
        break;
    }
}

static void rearrangeLayer(const QList<LayerShellV1Window *> &windows, QRectF *workArea,
                           LayerSurfaceV1Interface::Layer layer, bool exclusive)
{
    for (LayerShellV1Window *window : windows) {
        LayerSurfaceV1Interface *shellSurface = window->shellSurface();

        if (shellSurface->layer() != layer) {
            continue;
        }
        if (exclusive != (shellSurface->exclusiveZone() > 0)) {
            continue;
        }

        // The desktop background covers the output even when the client uses zone zero.
        const bool isDesktopBackground = window->isDesktop()
            && layer == LayerSurfaceV1Interface::BackgroundLayer && shellSurface->exclusiveZone() == 0;
        QRectF bounds = shellSurface->exclusiveZone() == -1 || isDesktopBackground
            ? QRectF(window->desiredOutput()->geometry())
            : *workArea;

        const Qt::Edges anchors = shellSurface->anchor();
        bounds.adjust(anchors.testFlag(Qt::LeftEdge) ? shellSurface->leftMargin() : 0,
                      anchors.testFlag(Qt::TopEdge) ? shellSurface->topMargin() : 0,
                      anchors.testFlag(Qt::RightEdge) ? -qreal(shellSurface->rightMargin()) : 0,
                      anchors.testFlag(Qt::BottomEdge) ? -qreal(shellSurface->bottomMargin()) : 0);

        QSizeF size = shellSurface->desiredSize();
        if (size.width() == 0) {
            size.setWidth(bounds.width());
        }
        if (size.height() == 0) {
            size.setHeight(bounds.height());
        }
        QRectF geometry(QPointF(), size);

        if ((anchors & AnchorHorizontal) == Qt::LeftEdge) {
            geometry.moveLeft(bounds.left());
        } else if ((anchors & AnchorHorizontal) == Qt::RightEdge) {
            geometry.moveRight(bounds.right());
        } else {
            geometry.moveLeft(bounds.left() + std::trunc((bounds.width() - geometry.width()) / 2));
        }

        if ((anchors & AnchorVertical) == Qt::TopEdge) {
            geometry.moveTop(bounds.top());
        } else if ((anchors & AnchorVertical) == Qt::BottomEdge) {
            geometry.moveBottom(bounds.bottom());
        } else {
            geometry.moveTop(bounds.top() + std::trunc((bounds.height() - geometry.height()) / 2));
        }

        // Move the window's bottom if its virtual keyboard is overlapping it
        const QRectF keyboard = window->virtualKeyboardGeometry();
        if (shellSurface->exclusiveZone() >= 0 && !keyboard.isEmpty()) {
            geometry.setBottom(std::min(geometry.bottom(), keyboard.top() + 1));
        }

        const auto inRange = [](qreal coordinate) {
            return coordinate >= std::numeric_limits<int>::min() && coordinate <= std::numeric_limits<int>::max();
        };
        if (geometry.isValid() && inRange(geometry.left()) && inRange(geometry.top())
            && inRange(geometry.right()) && inRange(geometry.bottom())
            && inRange(geometry.width()) && inRange(geometry.height())) {
            window->moveResize(geometry);
        } else {
            qCWarning(KWIN_CORE) << "Closing a layer shell window due to invalid geometry";
            window->closeWindow();
            continue;
        }

        if (exclusive) {
            adjustWorkArea(shellSurface, workArea);
        }
    }
}

static QList<LayerShellV1Window *> windowsForOutput(Output *output)
{
    QList<LayerShellV1Window *> result;
    const QList<Window *> windows = waylandServer()->windows();
    for (Window *window : windows) {
        LayerShellV1Window *layerShellWindow = qobject_cast<LayerShellV1Window *>(window);
        if (!layerShellWindow || layerShellWindow->desiredOutput() != output) {
            continue;
        }
        if (layerShellWindow->shellSurface()->isCommitted()) {
            result.append(layerShellWindow);
        }
    }
    return result;
}

static void rearrangeOutput(Output *output)
{
    const QList<LayerShellV1Window *> windows = windowsForOutput(output);
    if (!windows.isEmpty()) {
        QRectF workArea = output->geometry();

        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::OverlayLayer, true);
        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::TopLayer, true);
        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::BottomLayer, true);
        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::BackgroundLayer, true);

        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::OverlayLayer, false);
        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::TopLayer, false);
        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::BottomLayer, false);
        rearrangeLayer(windows, &workArea, LayerSurfaceV1Interface::BackgroundLayer, false);
    }
}

void LayerShellV1Integration::rearrange()
{
    m_rearrangeTimer->stop();

    const QList<Output *> outputs = workspace()->outputs();
    for (Output *output : outputs) {
        rearrangeOutput(output);
    }

    if (workspace()) {
        workspace()->updateClientArea();
    }
}

void LayerShellV1Integration::scheduleRearrange()
{
    m_rearrangeTimer->start();
}

} // namespace KWin
