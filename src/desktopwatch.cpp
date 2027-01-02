#include "desktopwatch.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "hyprland.h"
#include "log.h"

namespace {

const char *kLogin = "org.freedesktop.login1";

QDBusMessage getProperty(const QString &path, const QString &interface, const QString &name) {
    QDBusMessage message = QDBusMessage::createMethodCall(QLatin1String(kLogin), path,
                                                          QStringLiteral("org.freedesktop.DBus.Properties"),
                                                          QStringLiteral("Get"));
    message << interface << name;
    return message;
}

} // namespace

DesktopWatch::DesktopWatch(Hyprland *hyprland, QObject *parent) : QObject(parent), m_hyprland(hyprland) {
    connect(&m_timer, &QTimer::timeout, this, &DesktopWatch::poll);
}

void DesktopWatch::start(int everyMs) {
    m_timer.start(everyMs);
    poll();
}

DesktopState DesktopWatch::state(const QString &display) const {
    DesktopState state;
    state.locked = m_locked;
    if (const auto on = m_screensOn.constFind(display); on != m_screensOn.constEnd())
        state.screenOn = *on ? 1 : 0;
    return state;
}

void DesktopWatch::setLocked(int locked, const char *how) {
    if (locked == m_locked)
        return;
    // The first answer says how it is; later ones, what changed.
    const bool first = m_locked < 0;
    if (locked < 0)
        Log::line(QStringLiteral("Can't tell any more whether the session is locked."));
    else if (first)
        Log::line((locked ? QStringLiteral("The session is locked (as %1 says).")
                          : QStringLiteral("The session is unlocked (as %1 says)."))
                      .arg(QLatin1String(how)));
    else
        Log::line((locked ? QStringLiteral("The session locked (as %1 says).")
                          : QStringLiteral("The session unlocked (as %1 says)."))
                      .arg(QLatin1String(how)));
    m_locked = locked;
    emit lockedChanged(locked == 1);
}

void DesktopWatch::poll() {
    // One round at a time: a compositor that hangs gets no pile of questions.
    if (m_pending > 0)
        return;
    if (!m_hyprland || !m_hyprland->isAvailable()) {
        askLogind();
        return;
    }
    m_pending = 2;
    m_hyprland->request("j/locked", [this](bool ok, const QByteArray &reply) {
        --m_pending;
        const QJsonValue locked = QJsonDocument::fromJson(reply).object().value("locked");
        if (ok && locked.isBool())
            setLocked(locked.toBool() ? 1 : 0, "Hyprland");
        else
            askLogind(); // a Hyprland before "locked"
    });
    m_hyprland->request("j/monitors", [this](bool ok, const QByteArray &reply) {
        --m_pending;
        if (ok)
            readMonitors(reply);
    });
}

void DesktopWatch::readMonitors(const QByteArray &json) {
    const QJsonDocument document = QJsonDocument::fromJson(json);
    if (!document.isArray())
        return;
    QHash<QString, bool> screens;
    for (const QJsonValue &value : document.array()) {
        const QJsonObject monitor = value.toObject();
        const QJsonValue on = monitor.value("dpmsStatus");
        if (on.isBool())
            screens.insert(monitor.value("name").toString(), on.toBool());
    }
    for (auto it = screens.cbegin(); it != screens.cend(); ++it) {
        const auto was = m_screensOn.constFind(it.key());
        if (was == m_screensOn.constEnd()) {
            if (!it.value())
                Log::line(QStringLiteral("Screen %1 is asleep.").arg(it.key()));
        } else if (*was != it.value()) {
            Log::line(it.value() ? QStringLiteral("Screen %1 woke up.").arg(it.key())
                                 : QStringLiteral("Screen %1 went to sleep.").arg(it.key()));
        }
    }
    m_screensOn = screens;
}

void DesktopWatch::askLogind() {
    if (m_logindFailed)
        return;
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        m_logindFailed = true;
        return;
    }
    if (m_loginSession.isEmpty()) {
        // The user's graphical session, which a service isn't part of.
        ++m_pending;
        auto *watcher = new QDBusPendingCallWatcher(
            bus.asyncCall(getProperty(QStringLiteral("/org/freedesktop/login1/user/self"),
                                      QStringLiteral("org.freedesktop.login1.User"), QStringLiteral("Display"))),
            this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
            watcher->deleteLater();
            --m_pending;
            const QDBusPendingReply<QDBusVariant> reply = *watcher;
            if (reply.isError()) {
                m_logindFailed = true;
                return;
            }
            const QDBusArgument argument = reply.value().variant().value<QDBusArgument>();
            QString id;
            QDBusObjectPath path;
            argument.beginStructure();
            argument >> id >> path;
            argument.endStructure();
            if (path.path().isEmpty() || path.path() == QLatin1String("/")) {
                setLocked(-1, "logind");
                return;
            }
            m_loginSession = path.path();
            askLogind();
        });
        return;
    }
    ++m_pending;
    auto *watcher = new QDBusPendingCallWatcher(
        bus.asyncCall(getProperty(m_loginSession, QStringLiteral("org.freedesktop.login1.Session"),
                                  QStringLiteral("LockedHint"))),
        this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
        watcher->deleteLater();
        --m_pending;
        const QDBusPendingReply<QDBusVariant> reply = *watcher;
        if (reply.isError()) {
            // The session ended; the next one is looked up again.
            m_loginSession.clear();
            setLocked(-1, "logind");
            return;
        }
        setLocked(reply.value().variant().toBool() ? 1 : 0, "logind");
    });
}

#include "moc_desktopwatch.cpp"
