/*
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "gtkshell.h"
#include "clientconnection.h"
#include "display.h"
#include "surface.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QPointer>

namespace KWin
{
using namespace Qt::StringLiterals;

static const auto proxyService = u"org.kde.GMenuDBusMenuProxy"_s;
static const auto proxyPath = u"/GMenuDBusMenuProxy"_s;

static void releaseMenu(const QString &service, const QDBusObjectPath &path)
{
    auto message = QDBusMessage::createMethodCall(service, proxyPath, proxyService, u"Release"_s);
    message << QVariant::fromValue(path);
    QDBusConnection::sessionBus().asyncCall(message);
}

class GtkMenuSurface : public QObject, private QtWaylandServer::gtk_surface1
{
public:
    GtkMenuSurface(SurfaceInterface *surface, wl_resource *resource, GtkShell *shell)
        : QtWaylandServer::gtk_surface1(resource)
        , m_shell(shell)
        , m_surface(surface)
    {
        m_watcher.setConnection(QDBusConnection::sessionBus());
        m_watcher.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
        connect(&m_watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this] {
            clearMenu();
        });
        connect(surface, &QObject::destroyed, this, [this] {
            clearMenu();
        });
    }

    ~GtkMenuSurface() override
    {
        clearMenu();
    }

    std::pair<QString, QString> address() const
    {
        return {m_converter, m_menu.path()};
    }

private:
    void clearMenu()
    {
        ++m_generation;
        if (!m_converter.isEmpty()) {
            releaseMenu(m_converter, m_menu);
            m_converter.clear();
            m_menu = QDBusObjectPath();
            if (m_surface) {
                Q_EMIT m_shell->menuChanged(m_surface);
            }
        }
        m_watcher.setWatchedServices({});
    }

    void gtk_surface1_destroy_resource(Resource *) override
    {
        delete this;
    }

    void gtk_surface1_release(Resource *resource) override
    {
        wl_resource_destroy(resource->handle);
    }

    void gtk_surface1_set_dbus_properties(Resource *,
                                          const QString &,
                                          const QString &,
                                          const QString &menubar,
                                          const QString &windowPath,
                                          const QString &appPath,
                                          const QString &source) override
    {
        clearMenu();
        if (!m_surface || !source.startsWith(u':') || !menubar.startsWith(u'/')) {
            return;
        }
        const QDBusObjectPath menu(menubar);
        const QDBusObjectPath app(appPath.isEmpty() ? u"/"_s : appPath);
        const QDBusObjectPath window(windowPath.isEmpty() ? u"/"_s : windowPath);
        if (menu.path().isEmpty() || app.path().isEmpty() || window.path().isEmpty()) {
            return;
        }

        // Match credentials to the endpoint explicitly declared by this surface.
        // A PID is never used to discover which menu belongs to a surface.
        auto bus = QDBusConnection::sessionBus();
        auto credentials = QDBusMessage::createMethodCall(u"org.freedesktop.DBus"_s,
                                                         u"/org/freedesktop/DBus"_s,
                                                         u"org.freedesktop.DBus"_s,
                                                         u"GetConnectionUnixProcessID"_s);
        credentials << source;
        const auto generation = m_generation;
        auto watcher = new QDBusPendingCallWatcher(bus.asyncCall(credentials), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, bus, source, menu, app, window, generation](QDBusPendingCallWatcher *watcher) {
            const QDBusPendingReply<uint> reply = *watcher;
            watcher->deleteLater();
            if (!m_surface || generation != m_generation || reply.isError()
                || reply.value() != uint(m_surface->client()->processId())) {
                return;
            }
            m_watcher.addWatchedService(source);
            auto convert = QDBusMessage::createMethodCall(proxyService, proxyPath, proxyService, u"Convert"_s);
            convert << source << QVariant::fromValue(menu) << QVariant::fromValue(app) << QVariant::fromValue(window);
            auto conversion = new QDBusPendingCallWatcher(bus.asyncCall(convert), m_shell);
            connect(conversion, &QDBusPendingCallWatcher::finished, m_shell, [surface = QPointer(this), generation](QDBusPendingCallWatcher *watcher) {
                const QDBusPendingReply<QDBusObjectPath, QString> reply = *watcher;
                watcher->deleteLater();
                if (reply.isError()) {
                    return;
                }
                const QString converter = reply.argumentAt<1>();
                const auto path = reply.value();
                if (converter.isEmpty() || path.path().isEmpty()) {
                    return;
                }
                if (!surface || !surface->m_surface || generation != surface->m_generation) {
                    releaseMenu(converter, path);
                    return;
                }
                surface->m_converter = converter;
                surface->m_menu = path;
                surface->m_watcher.addWatchedService(converter);
                Q_EMIT surface->m_shell->menuChanged(surface->m_surface);
            });
        });
    }

    GtkShell *m_shell;
    QPointer<SurfaceInterface> m_surface;
    QDBusServiceWatcher m_watcher;
    QString m_converter;
    QDBusObjectPath m_menu;
    uint m_generation = 0;
};

GtkShell::GtkShell(Display *display)
    : QObject(display)
    , QtWaylandServer::gtk_shell1(*display, 4)
{
}

std::pair<QString, QString> GtkShell::menuAddress(SurfaceInterface *surface) const
{
    if (const auto gtkSurface = m_surfaces.value(surface)) {
        return gtkSurface->address();
    }
    return {};
}

void GtkShell::gtk_shell1_bind_resource(Resource *resource)
{
    send_capabilities(resource->handle, 0);
}

void GtkShell::gtk_shell1_get_gtk_surface(Resource *resource, uint32_t id, wl_resource *surfaceResource)
{
    auto surface = SurfaceInterface::get(surfaceResource);
    if (!surface || m_surfaces.contains(surface)) {
        wl_resource_post_error(resource->handle, 0, "Invalid or duplicate GTK surface");
        return;
    }
    auto handle = wl_resource_create(resource->client(), &gtk_surface1_interface, resource->version(), id);
    if (!handle) {
        wl_client_post_no_memory(resource->client());
        return;
    }
    auto gtkSurface = new GtkMenuSurface(surface, handle, this);
    m_surfaces.insert(surface, gtkSurface);
    connect(surface, &QObject::destroyed, gtkSurface, [this, surface] {
        m_surfaces.remove(surface);
    });
    connect(gtkSurface, &QObject::destroyed, surface, [this, surface] {
        m_surfaces.remove(surface);
    });
}
}
