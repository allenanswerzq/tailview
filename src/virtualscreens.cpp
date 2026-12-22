#include "virtualscreens.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QRectF>
#include <QSet>

#include <algorithm>
#include <cmath>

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

// A workspace as Hyprland's dispatchers name it, from what monitors -j says
// a monitor shows; empty when it shows none.
QString workspaceName(const QJsonObject &monitor) {
    const QJsonObject workspace = monitor.value("activeWorkspace").toObject();
    const int id = workspace.value("id").toInt();
    const QString name = workspace.value("name").toString();
    if (id > 0)
        return QString::number(id);
    return name.isEmpty() ? QString() : QStringLiteral("name:") + name;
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

QByteArray showWorkspace(bool lua, const QString &workspace) {
    return lua ? "eval hl.dispatch(hl.dsp.focus({ workspace = " + Hyprland::lua(workspace) + " }))"
               : "dispatch workspace " + workspace.toUtf8();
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
        m_hyprland->request("j/monitors all", [this, done](bool ok, const QByteArray &reply) {
            for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
                const QString name = value.toObject().value("name").toString();
                if (ok && isMade(name))
                    m_hyprland->request("output remove " + name.toUtf8());
            }
            if (m_lua)
                m_hyprland->request(kRestoreScript);
            whenIdle([done] { done({}); });
        });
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
    m_hyprland->request("j/monitors all", [this, spec, done](bool ok, const QByteArray &reply) {
        if (!ok) {
            done({}, why(ok, reply));
            return;
        }
        QSet<QString> taken;
        // This computer's own monitors, the one in use first.
        QList<QJsonObject> own;
        for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
            const QJsonObject monitor = value.toObject();
            const QString name = monitor.value("name").toString();
            taken.insert(name);
            if (!monitor.value("disabled").toBool() && monitor.value("mirrorOf").toVariant().toString() == "none"
                && isOwn(name)) {
                if (monitor.value("focused").toBool())
                    own.prepend(monitor);
                else
                    own.append(monitor);
            }
        }
        for (const Screen &screen : std::as_const(m_screens))
            taken.insert(screen.output);
        QString output;
        for (int n = 1; output.isEmpty() || taken.contains(output); ++n)
            output = kPrefix + QString::number(n);

        // The rule first, so the screen starts at its size.
        m_hyprland->request(rule(output, spec), [this, output, spec, own, done](bool ok, const QByteArray &reply) {
            if (!answeredOk(ok, reply)) {
                done({}, why(ok, reply));
                return;
            }
            m_hyprland->request("output create headless " + output.toUtf8(),
                                [this, output, spec, own, done](bool ok, const QByteArray &reply) {
                                    if (!answeredOk(ok, reply)) {
                                        done({}, why(ok, reply));
                                        return;
                                    }
                                    m_screens.append({output, spec});
                                    if (!m_mirrored.isEmpty() || own.isEmpty()) {
                                        done(output, {});
                                        return;
                                    }
                                    mirror(output, own, [this, output, own, done] {
                                        // Hyprland gives a new screen a new workspace, and
                                        // what these monitors showed goes behind it: in front
                                        // with it, on the screen in use.
                                        if (const QString front = workspaceName(own.first()); !front.isEmpty()) {
                                            m_hyprland->request(focusMonitor(m_lua, output));
                                            m_hyprland->request(showWorkspace(m_lua, front));
                                        }
                                        whenIdle([output, done] { done(output, {}); });
                                    });
                                });
        });
    });
}

void VirtualScreens::mirror(const QString &output, const QList<QJsonObject> &monitors, std::function<void()> then) {
    m_mirrored = output;
    m_mirrors = monitors;
    if (m_lua) {
        QStringList names;
        for (const QJsonObject &monitor : monitors)
            names << monitor.value("name").toString();
        m_hyprland->request(mirrorScript(names, output), [then](bool, const QByteArray &) { then(); });
        return;
    }
    for (const QJsonObject &monitor : monitors)
        m_hyprland->request(monitorKeyword(monitor, output));
    whenIdle(then);
}

void VirtualScreens::unmirror(const QJsonObject &made, std::optional<QPointF> cursor) {
    if (m_lua) {
        m_hyprland->request(kRestoreScript);
    } else {
        for (const QJsonObject &monitor : std::as_const(m_mirrors))
            m_hyprland->request(monitorKeyword(monitor, {}));
    }
    // The workspaces come back with the monitors, but Hyprland shows each one
    // a new, empty workspace and focuses none of them: the pointer goes where
    // it was on the screen, now on the monitor that was in use, and that
    // monitor shows what the screen did.
    const QRectF from = layoutRect(made);
    const QRectF to = m_mirrors.isEmpty() ? QRectF() : layoutRect(m_mirrors.first());
    if (cursor && from.contains(*cursor) && !to.isEmpty()) {
        const double x = to.x() + (cursor->x() - from.x()) / from.width() * to.width();
        const double y = to.y() + (cursor->y() - from.y()) / from.height() * to.height();
        const QPoint at(int(std::clamp(std::floor(x), to.left(), std::ceil(to.right()) - 1)),
                        int(std::clamp(std::floor(y), to.top(), std::ceil(to.bottom()) - 1)));
        m_hyprland->request(moveCursor(m_lua, at));
    }
    if (const QString shown = workspaceName(made); !shown.isEmpty())
        m_hyprland->request(showWorkspace(m_lua, shown));
    m_mirrored.clear();
    m_mirrors.clear();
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
    if (output != m_mirrored) {
        m_hyprland->request("output remove " + output.toUtf8());
        return;
    }
    // What this computer's monitors showed as they mirrored it, and where.
    m_hyprland->request("j/monitors", [this, output](bool ok, const QByteArray &reply) {
        QJsonObject made;
        for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
            if (ok && value.toObject().value("name").toString() == output)
                made = value.toObject();
        }
        m_hyprland->request("j/cursorpos", [this, output, made](bool ok, const QByteArray &reply) {
            const QJsonObject position = QJsonDocument::fromJson(reply).object();
            std::optional<QPointF> cursor;
            if (ok && position.contains("x") && position.contains("y"))
                cursor = QPointF(position.value("x").toDouble(), position.value("y").toDouble());
            // Gone first: the monitors mirroring it get their workspaces back.
            m_hyprland->request("output remove " + output.toUtf8());
            unmirror(made, cursor);
        });
    });
}

void VirtualScreens::removeAll() {
    for (const QString &output : outputs())
        remove(output);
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
    mirror(output, monitors, [] {});
}
