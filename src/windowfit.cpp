#include "windowfit.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

#include "hyprland.h"

WindowFit::WindowFit(QObject *parent, Hyprland *hyprland)
    : QObject(parent), m_hyprland(hyprland ? hyprland : new Hyprland(Hyprland::instanceFolder(), this)) {}

WindowFit::~WindowFit() = default;

QSize WindowFit::fitted(QSize window, QSize picture, QSize room) {
    if (window.isEmpty() || picture.isEmpty() || room.isEmpty())
        return window;
    const double aspect = double(picture.width()) / picture.height();
    int width = window.width();
    int height = int(std::lround(width / aspect));
    if (height > room.height()) {
        height = room.height();
        width = int(std::lround(height * aspect));
    }
    if (width > room.width()) {
        width = room.width();
        height = int(std::lround(width / aspect));
    }
    return {width, height};
}

QPoint WindowFit::placed(QRect window, QSize size, QRect room) {
    const auto along = [](int start, int length, int wanted, int roomStart, int roomLength) {
        const int centered = start + (length - wanted) / 2;
        return std::max(roomStart, std::min(centered, roomStart + roomLength - wanted));
    };
    return {along(window.x(), window.width(), size.width(), room.x(), room.width()),
            along(window.y(), window.height(), size.height(), room.y(), room.height())};
}

void WindowFit::fit(QWindow *window, QSize picture) {
    if (!m_hyprland->isAvailable() || !window || picture.isEmpty() || window->visibility() != QWindow::Windowed)
        return;
    m_window = window;
    m_picture = picture;
    // A question already out answers for the latest picture, once more.
    if (m_asking) {
        m_again = true;
        return;
    }
    ask();
}

void WindowFit::ask() {
    m_asking = true;
    m_again = false;
    m_hyprland->request("j/clients", [this](bool ok, const QByteArray &reply) {
        QJsonObject client;
        for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
            if (value.toObject().value("pid").toInteger() == QCoreApplication::applicationPid()) {
                client = value.toObject();
                break;
            }
        }
        // Full screen and maximized both count as full screen to Hyprland.
        const QJsonValue fullscreen = client.value("fullscreen");
        if (!ok || client.isEmpty() || !client.value("floating").toBool() || fullscreen.toBool()
            || fullscreen.toInt() != 0)
            return answered();
        const QJsonArray at = client.value("at").toArray();
        const QJsonArray size = client.value("size").toArray();
        const QRect window(at.at(0).toInt(), at.at(1).toInt(), size.at(0).toInt(), size.at(1).toInt());
        const int monitorId = client.value("monitor").toInt(-1);
        const QString address = client.value("address").toString();

        m_hyprland->request("j/monitors", [this, window, monitorId, address](bool ok, const QByteArray &reply) {
            QJsonObject monitor;
            for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
                if (value.toObject().value("id").toInt(-2) == monitorId) {
                    monitor = value.toObject();
                    break;
                }
            }
            const double scale = monitor.value("scale").toDouble();
            if (!ok || monitor.isEmpty() || scale <= 0 || !m_window || m_window->visibility() != QWindow::Windowed)
                return answered();
            // The monitor in layout pixels, as a turned one stands, less what
            // bars and the like keep for themselves (left, top, right, bottom).
            int width = int(std::lround(monitor.value("width").toInt() / scale));
            int height = int(std::lround(monitor.value("height").toInt() / scale));
            if (monitor.value("transform").toInt() % 2)
                std::swap(width, height);
            const QJsonArray reserved = monitor.value("reserved").toArray();
            const QRect room(monitor.value("x").toInt() + reserved.at(0).toInt(),
                             monitor.value("y").toInt() + reserved.at(1).toInt(),
                             width - reserved.at(0).toInt() - reserved.at(2).toInt(),
                             height - reserved.at(1).toInt() - reserved.at(3).toInt());
            const QSize target = fitted(window.size(), m_picture, room.size());
            if (std::abs(target.width() - window.width()) <= 1 && std::abs(target.height() - window.height()) <= 1)
                return answered();
            const QPoint position = placed(window, target, room);

            const QByteArray which = Hyprland::lua("address:" + address);
            const QByteArray lua = "eval hl.dispatch(hl.dsp.window.resize({ x = " + QByteArray::number(target.width())
                                   + ", y = " + QByteArray::number(target.height())
                                   + ", relative = false, window = " + which + " })) "
                                   "hl.dispatch(hl.dsp.window.move({ x = " + QByteArray::number(position.x())
                                   + ", y = " + QByteArray::number(position.y())
                                   + ", relative = false, window = " + which + " }))";
            const QByteArray named = "[[BATCH]]dispatch resizewindowpixel exact " + QByteArray::number(target.width())
                                     + ' ' + QByteArray::number(target.height()) + ",address:" + address.toUtf8()
                                     + ";dispatch movewindowpixel exact " + QByteArray::number(position.x()) + ' '
                                     + QByteArray::number(position.y()) + ",address:" + address.toUtf8();
            m_hyprland->request(m_lua ? lua : named, [this, named](bool ok, const QByteArray &reply) {
                // A Hyprland before Lua doesn't know eval: ask it by name.
                if (ok && m_lua && reply.trimmed() == "unknown request") {
                    m_lua = false;
                    m_hyprland->request(named, [this](bool, const QByteArray &) { answered(); });
                    return;
                }
                answered();
            });
        });
    });
}

void WindowFit::answered() {
    m_asking = false;
    if (m_again)
        ask();
}

#include "moc_windowfit.cpp"
