#include "virtualscreens.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QRectF>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "hyprland.h"

namespace {

const QString kPrefix = QStringLiteral("TAILVIEW-");

bool answeredOk(bool ok, const QByteArray &reply) {
    return ok && reply.trimmed() == "ok";
}

QString why(bool ok, const QByteArray &reply) {
    if (!ok)
        return QStringLiteral("Hyprland didn't answer.");
    return QStringLiteral("Hyprland said: %1").arg(QString::fromUtf8(reply.trimmed()));
}

// As few digits as give the value back exactly.
QByteArray number(double value) {
    return QByteArray::number(value, 'g', QLocale::FloatingPointShortest);
}

QByteArray mode(QSize pixels, double refreshRate) {
    QByteArray text = QByteArray::number(pixels.width()) + 'x' + QByteArray::number(pixels.height());
    if (refreshRate > 0)
        text += '@' + QByteArray::number(refreshRate, 'f', 3);
    return text;
}

// What a monitor had, saved inside Hyprland so the exact values come back,
// and a config reload, which starts Lua over, forgets it with the rules. A
// color mode Hyprland won't take back is left to its default.
QByteArray mirrorScript(const QStringList &monitors, const QString &target) {
    QByteArray names;
    for (const QString &monitor : monitors)
        names += Hyprland::lua(monitor) + ", ";
    return "eval __tailview = __tailview or {} "
           "for _, name in ipairs({ " + names + "}) do "
           "local m = hl.get_monitor(name) "
           "if m and not m.is_mirror then "
           "if not __tailview[name] then __tailview[name] = { output = name, "
           "mode = string.format(\"%dx%d@%.3f\", m.width, m.height, m.refresh_rate), "
           "position = string.format(\"%dx%d\", m.x, m.y), scale = m.scale, transform = m.transform, cm = m.cm } end "
           "local rule = { mirror = " + Hyprland::lua(target) + " } "
           "for k, v in pairs(__tailview[name]) do rule[k] = v end "
           "if not pcall(hl.monitor, rule) then rule.cm = nil hl.monitor(rule) end "
           "end end";
}

bool sameWorkspace(const QJsonObject &a, const QJsonObject &b) {
    if (a.contains("id") && b.contains("id"))
        return a.value("id").toInteger() == b.value("id").toInteger();
    return !a.value("name").toString().isEmpty() && a.value("name") == b.value("name");
}

// The window last in use on the workspace a monitor shows, from what
// monitors -j and clients -j say; empty when it has none. A window keeps its
// address wherever its workspace goes, where the workspace's number may
// change: Omarchy, for one, numbers workspaces by monitor.
QString lastWindow(const QJsonArray &clients, const QJsonObject &monitor) {
    const QJsonObject workspace = monitor.value("activeWorkspace").toObject();
    QString address;
    qint64 latest = std::numeric_limits<qint64>::max();
    for (const QJsonValue &value : clients) {
        const QJsonObject client = value.toObject();
        // Those never in use come last.
        qint64 order = client.value("focusHistoryID").toInteger(-1);
        if (order < 0)
            order = std::numeric_limits<qint64>::max() - 1;
        if (client.value("mapped").toBool(true) && sameWorkspace(client.value("workspace").toObject(), workspace)
            && order < latest) {
            address = client.value("address").toString();
            latest = order;
        }
    }
    return address;
}

// A rule without a mirror keeps the one before: it is cleared by name.
const QByteArray kRestoreScript = "eval if __tailview then for _, rule in pairs(__tailview) do rule.mirror = \"\" "
                                  "if not pcall(hl.monitor, rule) then rule.cm = nil pcall(hl.monitor, rule) end "
                                  "end __tailview = nil end";

// The same for a Hyprland that takes keywords, from what monitors -j said.
QByteArray monitorKeyword(const QJsonObject &monitor, const QString &mirror) {
    QByteArray line = "keyword monitor " + monitor.value("name").toString().toUtf8() + ','
                      + mode({monitor.value("width").toInt(), monitor.value("height").toInt()},
                             monitor.value("refreshRate").toDouble())
                      + ',' + QByteArray::number(monitor.value("x").toInt()) + 'x'
                      + QByteArray::number(monitor.value("y").toInt()) + ',' + number(monitor.value("scale").toDouble(1))
                      + ",transform," + QByteArray::number(monitor.value("transform").toInt());
    if (!mirror.isEmpty())
        line += ",mirror," + mirror.toUtf8();
    return line;
}

// Brings a window's workspace to front on its monitor, and the window in use.
QByteArray focusWindow(bool lua, const QString &address) {
    const QString window = QStringLiteral("address:") + address;
    return lua ? "eval hl.dispatch(hl.dsp.focus({ window = " + Hyprland::lua(window) + " }))"
               : "dispatch focuswindow " + window.toUtf8();
}

QByteArray focusMonitor(bool lua, const QString &monitor) {
    return lua ? "eval hl.dispatch(hl.dsp.focus({ monitor = " + Hyprland::lua(monitor) + " }))"
               : "dispatch focusmonitor " + monitor.toUtf8();
}

QByteArray moveCursor(bool lua, QPoint to) {
    const QByteArray x = QByteArray::number(to.x());
    const QByteArray y = QByteArray::number(to.y());
    return lua ? "eval hl.dispatch(hl.dsp.cursor.move({ x = " + x + ", y = " + y + " }))"
               : "dispatch movecursor " + x + ' ' + y;
}

// Where a monitor is in the layout, as monitors -j has it: its pixels at its
// scale, as it stands when turned.
QRectF layoutRect(const QJsonObject &monitor) {
    const double scale = monitor.value("scale").toDouble(1);
    QSizeF size(monitor.value("width").toDouble() / scale, monitor.value("height").toDouble() / scale);
    if (monitor.value("transform").toInt() % 2)
        size.transpose();
    return {QPointF(monitor.value("x").toDouble(), monitor.value("y").toDouble()), size};
}

// Hyprland applies a monitor's rule on its next frame: how often to look
// again for it, and how many times at most.
constexpr int kLookAgainMs = 25;
constexpr int kLooks = 80;

QStringList namesOf(const QList<QJsonObject> &monitors) {
    QStringList names;
    for (const QJsonObject &monitor : monitors)
        names << monitor.value("name").toString();
    return names;
}

QJsonObject monitorNamed(const QJsonArray &monitors, const QString &name) {
    for (const QJsonValue &value : monitors) {
        if (value.toObject().value("name").toString() == name)
            return value.toObject();
    }
    return {};
}

// Whether each of names mirrors output, as monitors -j has them; so too
// once output is gone, with nothing to mirror.
bool mirrorEach(const QJsonArray &monitors, const QStringList &names, const QString &output) {
    const QJsonObject made = monitorNamed(monitors, output);
    if (!made.contains("id"))
        return true;
    const QString id = QString::number(made.value("id").toInteger());
    for (const QJsonValue &value : monitors) {
        const QJsonObject monitor = value.toObject();
        if (names.contains(monitor.value("name").toString())
            && monitor.value("mirrorOf").toVariant().toString() != id)
            return false;
    }
    return true;
}

// Whether each monitor, as monitors -j had it before it mirrored, has its own
// place in the layout back.
bool backInPlace(const QJsonArray &monitors, const QList<QJsonObject> &before) {
    for (const QJsonObject &was : before) {
        const QJsonObject now = monitorNamed(monitors, was.value("name").toString());
        if (!now.isEmpty() && (now.value("mirrorOf").toVariant().toString() != "none" || layoutRect(now) != layoutRect(was)))
            return false;
    }
    return true;
}

// Whether a monitor mirrors one of the screens made, as monitors -j all has
// them.
bool mirrorsMade(const QJsonArray &monitors) {
    QSet<QString> made;
    for (const QJsonValue &value : monitors) {
        const QJsonObject monitor = value.toObject();
        if (VirtualScreens::isMade(monitor.value("name").toString()))
            made.insert(QString::number(monitor.value("id").toInteger()));
    }
    for (const QJsonValue &value : monitors) {
        if (made.contains(value.toObject().value("mirrorOf").toVariant().toString()))
            return true;
    }
    return false;
}

// Whether Hyprland can bring window to front, as monitors -j all and
// clients -j have it: a monitor is in use, and the window is on one that
// shows workspaces. Hyprland brings a workspace to front through the monitor
// in use, and has none for a moment when one goes that every other mirrors.
bool canShow(const QJsonArray &monitors, const QJsonArray &clients, const QString &window) {
    bool inUse = false;
    QSet<qint64> showing;
    for (const QJsonValue &value : monitors) {
        const QJsonObject monitor = value.toObject();
        inUse = inUse || monitor.value("focused").toBool();
        if (!monitor.value("disabled").toBool() && monitor.value("mirrorOf").toVariant().toString() == "none")
            showing.insert(monitor.value("id").toInteger(-1));
    }
    for (const QJsonValue &value : clients) {
        const QJsonObject client = value.toObject();
        if (client.value("address").toString() == window)
            return inUse && showing.contains(client.value("monitor").toInteger(-1));
    }
    return false;
}

void finish(const std::function<void()> &done) {
    if (done)
        done();
}

} // namespace

VirtualScreens::VirtualScreens(Hyprland *hyprland, const QString &drm, QObject *parent)
    : QObject(parent), m_hyprland(hyprland), m_drm(drm) {
    connect(&m_events, &QLocalSocket::readyRead, this, &VirtualScreens::eventsArrived);
}

VirtualScreens::~VirtualScreens() = default;

bool VirtualScreens::isMade(const QString &output) {
    return output.startsWith(kPrefix);
}

QStringList VirtualScreens::outputs() const {
    QStringList names;
    for (const Screen &screen : m_screens)
        names << screen.output;
    return names;
}

bool VirtualScreens::isOwn(const QString &monitor) const {
    return !monitor.isEmpty() && !isMade(monitor)
           && !QDir(m_drm).entryList({"card*-" + monitor}, QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot).isEmpty();
}

void VirtualScreens::whenIdle(std::function<void()> then) {
    if (m_hyprland->isIdle()) {
        then();
        return;
    }
    auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = connect(m_hyprland, &Hyprland::idle, this, [connection, then] {
        disconnect(*connection);
        then();
    });
}

void VirtualScreens::whenMonitors(std::function<bool(const QJsonArray &)> ready,
                                  std::function<void(const QJsonArray &)> then, int looks) {
    m_hyprland->request("j/monitors all", [this, ready, then, looks](bool ok, const QByteArray &reply) {
        const QJsonArray monitors = ok ? QJsonDocument::fromJson(reply).array() : QJsonArray();
        if (!ok || looks <= 1 || ready(monitors)) {
            then(monitors);
            return;
        }
        QTimer::singleShot(kLookAgainMs, this, [this, ready, then, looks] { whenMonitors(ready, then, looks - 1); });
    });
}

void VirtualScreens::start(std::function<void(const QString &error)> done) {
    if (!m_hyprland->eventsSocket().isEmpty())
        m_events.connectToServer(m_hyprland->eventsSocket(), QIODevice::ReadOnly);
    // A Lua statement that changes nothing: Hyprland that knows eval says ok.
    m_hyprland->request("eval __tailview = __tailview", [this, done](bool ok, const QByteArray &reply) {
        if (!ok) {
            done(why(ok, reply));
            return;
        }
        m_lua = answeredOk(ok, reply);
        // What a host before this one had mirrored gets its own settings
        // back before the screens it left go, as when one goes now.
        if (m_lua)
            m_hyprland->request(kRestoreScript);
        whenMonitors([this](const QJsonArray &monitors) { return !m_lua || !mirrorsMade(monitors); },
                     [this, done](const QJsonArray &monitors) {
                         for (const QJsonValue &value : monitors) {
                             const QString name = value.toObject().value("name").toString();
                             if (isMade(name))
                                 m_hyprland->request("output remove " + name.toUtf8());
                         }
                         whenIdle([done] { done({}); });
                     },
                     kLooks);
    });
}

QByteArray VirtualScreens::rule(const QString &output, const ScreenSpec &spec) const {
    if (m_lua)
        return "eval hl.monitor({ output = " + Hyprland::lua(output) + ", mode = \"" + mode(spec.pixels, spec.refreshRate)
               + "\", position = \"auto\", scale = " + number(spec.scale) + " })";
    return "keyword monitor " + output.toUtf8() + ',' + mode(spec.pixels, spec.refreshRate) + ",auto,"
           + number(spec.scale);
}

void VirtualScreens::create(const ScreenSpec &spec, Made done) {
    m_wanted.append({spec, std::move(done)});
    makeNext();
}

void VirtualScreens::makeNext() {
    if (m_making || m_removing > 0 || m_wanted.isEmpty())
        return;
    m_making = true;
    const Wanted wanted = m_wanted.takeFirst();
    make(wanted.spec, [this, done = wanted.done](const QString &output, const QString &error) {
        m_making = false;
        done(output, error);
        makeNext();
    });
}

void VirtualScreens::make(const ScreenSpec &spec, Made done) {
    m_hyprland->request("j/monitors all", [this, spec, done](bool ok, const QByteArray &reply) {
        if (!ok) {
            done({}, why(ok, reply));
            return;
        }
        QSet<QString> taken;
        // This computer's own monitors, the one in use first, which mirror
        // the first screen made. And the monitors a screen may take the place
        // of, the one in use first: those that mirror it, and any Hyprland
        // lets go for it, as it does the output it stands in with while there
        // is no other.
        QList<QJsonObject> own;
        QList<QJsonObject> before;
        for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
            const QJsonObject monitor = value.toObject();
            const QString name = monitor.value("name").toString();
            taken.insert(name);
            if (isMade(name) || monitor.value("disabled").toBool()
                || monitor.value("mirrorOf").toVariant().toString() != "none")
                continue;
            const bool focused = monitor.value("focused").toBool();
            if (isOwn(name)) {
                if (focused)
                    own.prepend(monitor);
                else
                    own.append(monitor);
            }
            if (focused)
                before.prepend(monitor);
            else if (isOwn(name))
                before.append(monitor);
        }
        for (const Screen &screen : std::as_const(m_screens))
            taken.insert(screen.output);
        QString output;
        for (int n = 1; output.isEmpty() || taken.contains(output); ++n)
            output = kPrefix + QString::number(n);

        const auto makeIt = [this, output, spec, own, done](const QList<Front> &fronts) {
            // The rule first, so the screen starts at its size.
            m_hyprland->request(rule(output, spec), [this, output, spec, own, fronts, done](bool ok,
                                                                                           const QByteArray &reply) {
                if (!answeredOk(ok, reply)) {
                    done({}, why(ok, reply));
                    return;
                }
                m_hyprland->request("output create headless " + output.toUtf8(),
                                    [this, output, spec, own, fronts, done](bool ok, const QByteArray &reply) {
                                        if (!answeredOk(ok, reply)) {
                                            done({}, why(ok, reply));
                                            return;
                                        }
                                        m_screens.append({output, spec});
                                        QStringList mirroring;
                                        if (m_mirrored.isEmpty() && !own.isEmpty()) {
                                            mirror(output, own);
                                            mirroring = namesOf(own);
                                        }
                                        takeFront(output, fronts, mirroring, [this, output, done] {
                                            whenIdle([output, done] { done(output, {}); });
                                        });
                                    });
            });
        };
        if (before.isEmpty()) {
            makeIt({});
            return;
        }
        m_hyprland->request("j/clients", [before, makeIt](bool ok, const QByteArray &reply) {
            const QJsonArray clients = ok ? QJsonDocument::fromJson(reply).array() : QJsonArray();
            QList<Front> fronts;
            for (const QJsonObject &monitor : before)
                fronts.append({monitor.value("name").toString(), lastWindow(clients, monitor)});
            makeIt(fronts);
        });
    });
}

void VirtualScreens::takeFront(const QString &output, const QList<Front> &fronts, const QStringList &mirroring,
                               std::function<void()> then) {
    if (fronts.isEmpty()) {
        then();
        return;
    }
    // Hyprland mirrors on its next frame, and puts in use then the first
    // monitor it has, the one that now mirrors: once it has.
    whenMonitors([output, mirroring](const QJsonArray &monitors) { return mirrorEach(monitors, mirroring, output); },
                 [this, output, fronts, then](const QJsonArray &monitors) {
                     const QJsonObject made = monitorNamed(monitors, output);
                     if (!made.contains("id")) {
                         then();
                         return;
                     }
                     const qint64 id = made.value("id").toInteger();
                     const auto front = std::find_if(fronts.cbegin(), fronts.cend(), [&](const Front &front) {
                         const QJsonObject monitor = monitorNamed(monitors, front.monitor);
                         return monitor.isEmpty()
                                || monitor.value("mirrorOf").toVariant().toString() == QString::number(id);
                     });
                     if (front == fronts.cend()) {
                         then();
                         return;
                     }
                     // The screen is the one in use now.
                     m_hyprland->request(focusMonitor(m_lua, output));
                     if (front->window.isEmpty()) {
                         then();
                         return;
                     }
                     // Hyprland gives a new screen a new workspace, and what the
                     // monitor showed goes behind it: in front with its window,
                     // when it came to this screen.
                     m_hyprland->request("j/clients", [this, window = front->window, id, then](bool ok,
                                                                                             const QByteArray &reply) {
                         for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
                             const QJsonObject client = value.toObject();
                             if (ok && client.value("address").toString() == window
                                 && client.value("monitor").toInteger(-1) == id) {
                                 m_hyprland->request(focusWindow(m_lua, window));
                                 break;
                             }
                         }
                         then();
                     });
                 },
                 kLooks);
}

void VirtualScreens::mirror(const QString &output, const QList<QJsonObject> &monitors) {
    m_mirrored = output;
    m_mirrors = monitors;
    if (m_lua) {
        m_hyprland->request(mirrorScript(namesOf(monitors), output));
        return;
    }
    for (const QJsonObject &monitor : monitors)
        m_hyprland->request(monitorKeyword(monitor, output));
}

void VirtualScreens::unmirror(const QString &output, const QJsonObject &made, const QString &window,
                              std::optional<QPointF> cursor, std::function<void()> done) {
    const QList<QJsonObject> mirrors = m_mirrors;
    m_mirrored.clear();
    m_mirrors.clear();
    if (m_lua) {
        m_hyprland->request(kRestoreScript);
    } else {
        for (const QJsonObject &monitor : mirrors)
            m_hyprland->request(monitorKeyword(monitor, {}));
    }
    // The screen goes once the monitors have their places back, on Hyprland's
    // next frame. While every other monitor mirrors a screen that goes,
    // Hyprland has none to put in use, and bringing a workspace to front then,
    // as Omarchy does when a monitor goes, brings Hyprland down.
    whenMonitors(
        [mirrors](const QJsonArray &monitors) { return backInPlace(monitors, mirrors); },
        [this, output, made, window, cursor, mirrors, done](const QJsonArray &) {
            // Its workspaces go to the monitor in use, which shows a new, empty
            // one meanwhile.
            m_hyprland->request("output remove " + output.toUtf8());
            whenMonitors(
                [output](const QJsonArray &monitors) { return monitorNamed(monitors, output).isEmpty(); },
                [this, made, window, cursor, mirrors, done](const QJsonArray &monitors) {
                    // The pointer goes where it was on the screen, now on the
                    // monitor that was in use, and the window in use on the
                    // screen is in front again, wherever it went.
                    const QRectF from = layoutRect(made);
                    const QRectF to = mirrors.isEmpty() ? QRectF() : layoutRect(mirrors.first());
                    if (cursor && from.contains(*cursor) && !to.isEmpty()) {
                        const double x = to.x() + (cursor->x() - from.x()) / from.width() * to.width();
                        const double y = to.y() + (cursor->y() - from.y()) / from.height() * to.height();
                        const QPoint at(int(std::clamp(std::floor(x), to.left(), std::ceil(to.right()) - 1)),
                                        int(std::clamp(std::floor(y), to.top(), std::ceil(to.bottom()) - 1)));
                        m_hyprland->request(moveCursor(m_lua, at));
                    }
                    if (window.isEmpty()) {
                        whenIdle([done] { finish(done); });
                        return;
                    }
                    m_hyprland->request("j/clients", [this, monitors, window, done](bool ok, const QByteArray &reply) {
                        if (ok && canShow(monitors, QJsonDocument::fromJson(reply).array(), window))
                            m_hyprland->request(focusWindow(m_lua, window));
                        whenIdle([done] { finish(done); });
                    });
                },
                kLooks);
        },
        kLooks);
}

void VirtualScreens::resize(const QString &output, const ScreenSpec &spec, std::function<void(const QString &)> done) {
    m_hyprland->request(rule(output, spec), [this, output, spec, done](bool ok, const QByteArray &reply) {
        if (!answeredOk(ok, reply)) {
            done(why(ok, reply));
            return;
        }
        for (Screen &screen : m_screens) {
            if (screen.output == output)
                screen.spec = spec;
        }
        done({});
    });
}

void VirtualScreens::remove(const QString &output) {
    m_screens.removeIf([&](const Screen &screen) { return screen.output == output; });
    ++m_removing;
    const auto done = [this] {
        if (--m_removing > 0)
            return;
        const QList<std::function<void()>> waiting = std::exchange(m_whenRemoved, {});
        for (const auto &then : waiting)
            then();
        makeNext();
    };
    if (output != m_mirrored) {
        m_hyprland->request("output remove " + output.toUtf8(), [done](bool, const QByteArray &) { finish(done); });
        return;
    }
    // What this computer's monitors showed as they mirrored it, and where.
    m_hyprland->request("j/monitors", [this, output, done](bool ok, const QByteArray &reply) {
        const QJsonObject made = ok ? monitorNamed(QJsonDocument::fromJson(reply).array(), output) : QJsonObject();
        m_hyprland->request("j/clients", [this, output, made, done](bool ok, const QByteArray &reply) {
            const QString window = ok ? lastWindow(QJsonDocument::fromJson(reply).array(), made) : QString();
            m_hyprland->request("j/cursorpos", [this, output, made, window, done](bool ok, const QByteArray &reply) {
                const QJsonObject position = QJsonDocument::fromJson(reply).object();
                std::optional<QPointF> cursor;
                if (ok && position.contains("x") && position.contains("y"))
                    cursor = QPointF(position.value("x").toDouble(), position.value("y").toDouble());
                unmirror(output, made, window, cursor, done);
            });
        });
    });
}

void VirtualScreens::removeAll(std::function<void()> done) {
    // Those not begun yet aren't made at all.
    for (const Wanted &wanted : std::exchange(m_wanted, {}))
        wanted.done({}, QStringLiteral("The host is stopping."));
    for (const QString &output : outputs())
        remove(output);
    if (m_removing == 0)
        finish(done);
    else if (done)
        m_whenRemoved << done;
}

void VirtualScreens::eventsArrived() {
    m_eventBuffer += m_events.readAll();
    bool reloaded = false;
    for (qsizetype end; (end = m_eventBuffer.indexOf('\n')) >= 0;) {
        if (m_eventBuffer.startsWith("configreloaded>>"))
            reloaded = true;
        m_eventBuffer.remove(0, end + 1);
    }
    if (reloaded)
        reapply();
}

void VirtualScreens::reapply() {
    for (const Screen &screen : std::as_const(m_screens))
        m_hyprland->request(rule(screen.output, screen.spec));
    if (m_mirrored.isEmpty())
        return;
    const QString output = m_mirrored;
    const QList<QJsonObject> monitors = m_mirrors;
    // The reload stopped the mirroring, and mirroring again brings what the
    // monitors show now, a new workspace, to front on the screen: what the
    // screen showed comes back after.
    m_hyprland->request("j/monitors", [this, output, monitors](bool ok, const QByteArray &reply) {
        const QJsonObject made = ok ? monitorNamed(QJsonDocument::fromJson(reply).array(), output) : QJsonObject();
        m_hyprland->request("j/clients", [this, output, monitors, made](bool ok, const QByteArray &reply) {
            // Unless the screen has gone meanwhile.
            if (m_mirrored != output || !outputs().contains(output))
                return;
            const QString window = ok ? lastWindow(QJsonDocument::fromJson(reply).array(), made) : QString();
            mirror(output, monitors);
            takeFront(output, {{monitors.first().value("name").toString(), window}}, namesOf(monitors), [] {});
        });
    });
}
