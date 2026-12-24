/*
 * This file is part of the PXView project.
 *
 * Copyright (C) 2026 DreamSourceLab <support@dreamsourcelab.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <QPoint>
#include <QSize>
#include <algorithm>

namespace pv {
namespace view {

// Clamp a popup's top-left position (`anchor`, host-local logical coordinates)
// so the popup of size `popup` stays inside a host of size `host`, keeping
// `margin` px from every edge.
//
// Deliberately screen-independent: on mixed-DPI Windows desktops Qt's
// QScreen::availableGeometry() origin and the global coordinates returned by
// mapToGlobal() use different spaces (physical origin vs. logical size). The
// old code clamped a global anchor against availableGeometry(), which on a
// 2K primary + 1080p secondary setup could compute a negative Y and pin the
// glitch-filter popup to the top edge of the screen (only its last rows
// visible). Clamping in the host's local coordinate space is DPI-agnostic.
//
// If the host is smaller than the popup, the top-left falls back to `margin`
// so the popup's top-left stays reachable instead of going negative.
inline QPoint clamp_popup_position(const QPoint &anchor, const QSize &popup,
                                   const QSize &host, int margin = 8)
{
    const int m = std::max(0, margin);
    int x = anchor.x();
    int y = anchor.y();

    if (host.width() > 2 * m) {
        if (x + popup.width() > host.width() - m)
            x = host.width() - m - popup.width();
        if (x < m)
            x = m;
    } else {
        x = m;
    }

    if (host.height() > 2 * m) {
        if (y + popup.height() > host.height() - m)
            y = host.height() - m - popup.height();
        if (y < m)
            y = m;
    } else {
        y = m;
    }

    return QPoint(x, y);
}

} // namespace view
} // namespace pv
