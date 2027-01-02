#include "coveredwindows.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <iterator>
#include <utility>

#include "hyprland.h"

namespace {

// Several events come of one change; one look does for them all.
constexpr int kAfterEventMs = 5;
constexpr char kBatch[] = "[[BATCH]]";
constexpr char kBetweenReplies[] = "\n\n\n";

// What puts a window on a screen, or may have a config hide one there.
bool matters(const QByteArray &line) {
    static const QByteArray kinds[] = {"openwindow>>",      "movewindowv2>>",   "moveworkspacev2>>", "activewindowv2>>",
                                       "monitoraddedv2>>", "monitorremovedv2>>", "configreloaded>>"};
    return std::any_of(std::begin(kinds), std::end(kinds), [&](const QByteArray &kind) { return line.startsWith(kind); });
}

QList<QByteArray> replies(const QByteArray &batch) {
    QList<QByteArray> all;
    qsizetype from = 0;
    for (qsizetype to; (to = batch.indexOf(kBetweenReplies, from)) >= 0; from = to + qsizetype(sizeof(kBetweenReplies)) - 1)
        all.append(batch.mid(from, to - from));
    all.append(batch.mid(from));
    return all;
}

bool saysHidden(const QByteArray &reply) {
    return QJsonDocument::fromJson(reply).object().value("no_screen_share").toBool();
}

} // namespace

CoveredWindows::CoveredWindows(Hyprland *hyprland, QObject *parent) : QObject(parent), m_hyprland(hyprland) {
    m_afterEvent.setSingleShot(true);
    m_afterEvent.setInterval(kAfterEventMs);
    connect(&m_afterEvent, &QTimer::timeout, this, &CoveredWindows::look);
    connect(&m_events, &QLocalSocket::readyRead, this, &CoveredWindows::eventsArrived);
}

void CoveredWindows::start(bool lua) {
    if (!m_hyprland || m_hyprland->eventsSocket().isEmpty())
        return;
    m_lua = lua;
    if (QFile left(recordPath()); left.open(QIODevice::ReadOnly)) {
        const QJsonObject windows = QJsonDocument::fromJson(left.readAll()).object();
        for (auto it = windows.begin(); it != windows.end(); ++it)
            m_uncovered.insert(it.key(), it.value().toString() == QLatin1String("hand") ? Hidden::ByHand : Hidden::ByRule);
        cover(m_uncovered.keys());
    }
    m_events.connectToServer(m_hyprland->eventsSocket(), QIODevice::ReadOnly);
}

void CoveredWindows::show(const QStringList &screens) {
    if (!m_hyprland || screens == m_screens)
        return;
    m_screens = screens;
    m_all = true;
    look();
}

void CoveredWindows::eventsArrived() {
    m_buffer += m_events.readAll();
    static const QByteArray title = "windowtitlev2>>";
    for (qsizetype end; (end = m_buffer.indexOf('\n')) >= 0; m_buffer.remove(0, end + 1)) {
        if (m_screens.isEmpty())
            continue;
        if (m_buffer.startsWith(title)) {
            const qsizetype from = title.size();
            const QString window = "0x" + QString::fromLatin1(m_buffer.mid(from, m_buffer.indexOf(',', from) - from));
            // Programs that count in their titles change them all the time.
            if (m_here.contains(window))
                m_titled.insert(window);
        } else if (matters(m_buffer)) {
            m_all = true;
        }
    }
    if ((m_all || !m_titled.isEmpty()) && !m_looking)
        m_afterEvent.start();
}

void CoveredWindows::look() {
    // One look at a time; what comes up meanwhile gets the next.
    if (m_looking)
        return;
    m_looking = true;
    const bool all = std::exchange(m_all, false);
    const QStringList titled(m_titled.cbegin(), m_titled.cend());
    m_titled.clear();
    if (m_screens.isEmpty()) {
        m_here.clear();
        cover(m_uncovered.keys());
        looked();
        return;
    }
    if (!all) {
        uncover(titled, [this] { looked(); });
        return;
    }
    m_hyprland->request("j/monitors all", [this](bool ok, const QByteArray &reply) {
        // A screen that mirrors another shows that one's windows.
        QSet<int> ids;
        for (const QJsonValue &value : QJsonDocument::fromJson(reply).array()) {
            const QJsonObject monitor = value.toObject();
            if (!m_screens.contains(monitor.value("name").toString()))
                continue;
            bool mirrors = false;
            const int of = monitor.value("mirrorOf").toVariant().toString().toInt(&mirrors);
            ids.insert(mirrors ? of : monitor.value("id").toInt());
        }
        if (!ok) {
            looked();
            return;
        }
        m_hyprland->request("j/clients", [this, ids](bool ok, const QByteArray &reply) {
            const QJsonDocument clients = QJsonDocument::fromJson(reply);
            if (!ok || !clients.isArray()) {
                looked();
                return;
            }
            m_here.clear();
            QSet<QString> open;
            for (const QJsonValue &value : clients.array()) {
                const QJsonObject client = value.toObject();
                const QString window = client.value("address").toString();
                open.insert(window);
                if (ids.contains(client.value("monitor").toInt(-1)))
                    m_here.insert(window, client.value("class").toString());
            }
            QStringList left;
            for (auto it = m_uncovered.begin(); it != m_uncovered.end();) {
                if (!open.contains(it.key())) {
                    it = m_uncovered.erase(it);
                    continue;
                }
                if (!m_here.contains(it.key()))
                    left.append(it.key());
                ++it;
            }
            record();
            cover(left);
            uncover(m_here.keys(), [this] { looked(); });
        });
    });
}

void CoveredWindows::uncover(const QStringList &windows, std::function<void()> then) {
    if (windows.isEmpty()) {
        then();
        return;
    }
    QByteArrayList questions;
    for (const QString &window : windows)
        questions.append(ask(window));
    m_hyprland->request(kBatch + questions.join(';'), [this, windows, then](bool ok, const QByteArray &reply) {
        const QList<QByteArray> answers = replies(reply);
        QStringList hidden;
        for (qsizetype i = 0; ok && answers.size() == windows.size() && i < windows.size(); ++i) {
            if (saysHidden(answers[i]))
                hidden.append(windows[i]);
        }
        if (hidden.isEmpty()) {
            then();
            return;
        }
        // Without what was set on the window itself, does a rule hide it?
        QByteArrayList commands;
        QStringList classes;
        for (const QString &window : std::as_const(hidden)) {
            commands << set(window, "unset") << ask(window) << set(window, "0");
            m_uncovered.insert(window, Hidden::ByHand);
            classes.append(m_here.value(window));
        }
        // Written down first: a host that dies right after leaves word.
        record();
        m_hyprland->request(kBatch + commands.join(';'), [this, hidden, classes, then](bool ok, const QByteArray &reply) {
            const QList<QByteArray> answers = replies(reply);
            for (qsizetype i = 0; ok && answers.size() == hidden.size() * 3 && i < hidden.size(); ++i) {
                if (saysHidden(answers[i * 3 + 1]))
                    m_uncovered.insert(hidden[i], Hidden::ByRule);
            }
            record();
            emit note(QStringLiteral("Showing the viewer %1, which the desktop keeps out of screen captures")
                          .arg(classes.join(QStringLiteral(", "))));
            then();
        });
    });
}

void CoveredWindows::cover(const QStringList &windows) {
    if (windows.isEmpty())
        return;
    QByteArrayList commands;
    for (const QString &window : windows)
        commands.append(set(window, m_uncovered.take(window) == Hidden::ByRule ? "unset" : "1"));
    m_hyprland->request(kBatch + commands.join(';'), [this, count = windows.size()](bool ok, const QByteArray &) {
        if (!ok)
            return; // The record stays for the next host.
        record();
        emit note(QStringLiteral("Kept out of screen captures again: %1 window%2")
                      .arg(count)
                      .arg(count == 1 ? QString() : QStringLiteral("s")));
    });
}

void CoveredWindows::looked() {
    m_looking = false;
    // No one watches any more: right away, as the host may be stopping.
    if (m_screens.isEmpty() && m_all)
        look();
    else if (m_all || !m_titled.isEmpty())
        m_afterEvent.start();
}

QByteArray CoveredWindows::set(const QString &window, const char *value) const {
    if (m_lua)
        return "eval hl.dispatch(hl.dsp.window.set_prop({ window = " + Hyprland::lua("address:" + window)
               + ", prop = \"no_screen_share\", value = \"" + value + "\" }))";
    return "dispatch setprop address:" + window.toUtf8() + " no_screen_share " + value;
}

QByteArray CoveredWindows::ask(const QString &window) const {
    return "j/getprop address:" + window.toUtf8() + " no_screen_share";
}

QString CoveredWindows::recordPath() const {
    return m_hyprland->folder() + "/tailview-uncovered.json";
}

void CoveredWindows::record() const {
    QFile file(recordPath());
    if (m_uncovered.isEmpty()) {
        file.remove();
        return;
    }
    QJsonObject windows;
    for (auto it = m_uncovered.begin(); it != m_uncovered.end(); ++it)
        windows.insert(it.key(), it.value() == Hidden::ByHand ? "hand" : "rule");
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        file.write(QJsonDocument(windows).toJson(QJsonDocument::Compact));
}

#include "moc_coveredwindows.cpp"
