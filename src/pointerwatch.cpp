#include "pointerwatch.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <iterator>
#include <utility>

#include "hyprland.h"

namespace {

// A key goes through the desktop's key remapper, whose macros wait ten
// milliseconds here and there, before it moves anything.
constexpr int kAfterKeyMs = 60;
// Several events come of one change; one look does for them all.
constexpr int kAfterEventMs = 5;

// What may move the pointer, or the screens under it.
bool matters(const QByteArray &line) {
    static const QByteArray kinds[] = {"activewindowv2>>", "workspacev2>>",      "focusedmonv2>>",  "movewindowv2>>",
                                       "monitoraddedv2>>", "monitorremovedv2>>", "configreloaded>>"};
    return std::any_of(std::begin(kinds), std::end(kinds), [&](const QByteArray &kind) { return line.startsWith(kind); });
}

} // namespace

PointerWatch::PointerWatch(Hyprland *hyprland, QObject *parent) : QObject(parent), m_hyprland(hyprland) {
    m_afterKey.setSingleShot(true);
    m_afterEvent.setSingleShot(true);
    connect(&m_afterKey, &QTimer::timeout, this, &PointerWatch::look);
    connect(&m_afterEvent, &QTimer::timeout, this, &PointerWatch::look);
    connect(&m_events, &QLocalSocket::readyRead, this, &PointerWatch::eventsArrived);
}

void PointerWatch::start() {
    if (m_hyprland && !m_hyprland->eventsSocket().isEmpty())
        m_events.connectToServer(m_hyprland->eventsSocket(), QIODevice::ReadOnly);
}

void PointerWatch::keyPressed() {
    m_afterKey.start(kAfterKeyMs);
}

void PointerWatch::lookAgain(int ms) {
    if (!m_afterEvent.isActive())
        m_afterEvent.start(ms);
}

void PointerWatch::eventsArrived() {
    m_buffer += m_events.readAll();
    bool look = false;
    for (qsizetype end; (end = m_buffer.indexOf('\n')) >= 0;) {
        look = look || matters(m_buffer);
        m_buffer.remove(0, end + 1);
    }
    if (look)
        m_afterEvent.start(kAfterEventMs);
}

void PointerWatch::look() {
    if (!m_hyprland)
        return;
    // One look at a time: a compositor that hangs gets no pile of questions.
    if (m_looking) {
        m_again = true;
        return;
    }
    m_looking = true;
    m_hyprland->request("j/monitors", [this](bool ok, const QByteArray &reply) {
        QHash<QString, QRectF> screens;
        QString focused;
        if (ok) {
            for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
                const QJsonObject monitor = value.toObject();
                QSizeF size(monitor.value("width").toDouble(), monitor.value("height").toDouble());
                if (monitor.value("transform").toInt() % 2 == 1)
                    size.transpose();
                if (monitor.value("focused").toBool())
                    focused = monitor.value("name").toString();
                const double scale = monitor.value("scale").toDouble(1);
                if (scale > 0)
                    screens.insert(monitor.value("name").toString(),
                                   QRectF({monitor.value("x").toDouble(), monitor.value("y").toDouble()}, size / scale));
            }
        }
        m_hyprland->request("j/cursorpos", [this, screens, focused](bool ok, const QByteArray &reply) {
            m_looking = false;
            const QJsonObject at = QJsonDocument::fromJson(reply).object();
            if (ok && at.contains("x") && at.contains("y") && !screens.isEmpty())
                emit seen({at.value("x").toDouble(), at.value("y").toDouble()}, screens, focused);
            if (std::exchange(m_again, false))
                look();
        });
    });
}

#include "moc_pointerwatch.cpp"
