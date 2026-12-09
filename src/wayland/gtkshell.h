/*
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#pragma once

#include <QHash>
#include <QObject>

#include "qwayland-server-gtk-shell.h"

namespace KWin
{
class Display;
class GtkMenuSurface;
class SurfaceInterface;

class GtkShell : public QObject, private QtWaylandServer::gtk_shell1
{
    Q_OBJECT

public:
    explicit GtkShell(Display *display);
    std::pair<QString, QString> menuAddress(SurfaceInterface *surface) const;

Q_SIGNALS:
    void menuChanged(SurfaceInterface *surface);

private:
    void gtk_shell1_bind_resource(Resource *resource) override;
    void gtk_shell1_get_gtk_surface(Resource *resource, uint32_t id, wl_resource *surface) override;

    QHash<SurfaceInterface *, GtkMenuSurface *> m_surfaces;
};
}
