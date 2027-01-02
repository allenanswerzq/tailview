#include "hyprland.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QLocalSocket>

#include <unistd.h>

namespace {

// Hyprland answers in milliseconds; one that takes this long is stuck.
constexpr int kAnswerLimitMs = 5000;

// Whether the instance in folder runs, on the Wayland display named display.
bool serves(const QString &folder, const QString &display) {
    QFile lock(folder + "/hyprland.lock");
    if (!lock.open(QIODevice::ReadOnly))
        return false;
    const QList<QByteArray> lines = lock.readAll().split('\n');
    if (lines.size() < 2)
        return false;
    const QByteArray pid = lines[0].trimmed();
    return !pid.isEmpty() && QFileInfo::exists("/proc/" + QString::fromLatin1(pid))
           && (display.isEmpty() || QString::fromUtf8(lines[1].trimmed()) == display);
}

} // namespace

Hyprland::Hyprland(const QString &folder, QObject *parent) : QObject(parent), m_folder(folder) {
    m_limit.setSingleShot(true);
    m_limit.setInterval(kAnswerLimitMs);
    connect(&m_limit, &QTimer::timeout, this, [this] { finish(false); });
}

Hyprland::~Hyprland() {
    if (m_socket)
        m_socket->disconnect(this);
}

QString Hyprland::instanceFolder() {
    QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtime.isEmpty())
        runtime = QStringLiteral("/run/user/%1").arg(getuid());
    const QString hypr = runtime + "/hypr";
    // WAYLAND_DISPLAY may be a path; the lock names the socket alone.
    const QString display = QFileInfo(qEnvironmentVariable("WAYLAND_DISPLAY")).fileName();
    const QString signature = qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE");
    if (!signature.isEmpty() && serves(hypr + "/" + signature, display))
        return hypr + "/" + signature;
    // A service started before this Hyprland may carry an old signature, or
    // none: the instance is the one on this Wayland display, newest first.
    if (display.isEmpty())
        return {};
    for (const QFileInfo &folder : QDir(hypr).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time)) {
        if (serves(folder.filePath(), display))
            return folder.filePath();
    }
    return {};
}

QByteArray Hyprland::lua(const QString &text) {
    QByteArray quoted = "\"";
    for (const char c : text.toUtf8()) {
        if (c == '\\' || c == '"')
            quoted += '\\';
        if (c == '\n')
            quoted += "\\n";
        else
            quoted += c;
    }
    return quoted + '"';
}

QByteArray Hyprland::focusMonitor(bool lua, const QString &monitor) {
    return lua ? "eval hl.dispatch(hl.dsp.focus({ monitor = " + Hyprland::lua(monitor) + " }))"
               : "dispatch focusmonitor " + monitor.toUtf8();
}

bool Hyprland::isAvailable() const {
    return !m_folder.isEmpty() && QFileInfo::exists(m_folder + "/.socket.sock");
}

QString Hyprland::eventsSocket() const {
    return m_folder.isEmpty() ? QString() : m_folder + "/.socket2.sock";
}

void Hyprland::request(const QByteArray &command, Done done) {
    m_queue.append({command, std::move(done)});
    if (!m_socket && !m_answering)
        next();
}

bool Hyprland::waitForIdle(int ms) {
    if (isIdle())
        return true;
    QEventLoop loop;
    connect(this, &Hyprland::idle, &loop, &QEventLoop::quit);
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
    return isIdle();
}

void Hyprland::next() {
    if (m_queue.isEmpty()) {
        emit idle();
        return;
    }
    m_reply.clear();
    m_socket = new QLocalSocket(this);
    QLocalSocket *socket = m_socket;
    connect(socket, &QLocalSocket::connected, this, [this, socket] {
        socket->write(m_queue.first().command);
        socket->flush();
    });
    connect(socket, &QLocalSocket::readyRead, this, [this, socket] { m_reply += socket->readAll(); });
    // Hyprland hangs up once it has answered.
    connect(socket, &QLocalSocket::disconnected, this, [this] { finish(true); });
    connect(socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError error) {
        if (error != QLocalSocket::PeerClosedError)
            finish(false);
    });
    m_limit.start();
    if (m_folder.isEmpty())
        QTimer::singleShot(0, this, [this] { finish(false); });
    else
        socket->connectToServer(m_folder + "/.socket.sock");
}

void Hyprland::finish(bool ok) {
    if (!m_socket)
        return;
    QLocalSocket *socket = m_socket;
    m_socket = nullptr;
    m_limit.stop();
    socket->disconnect(this);
    if (ok)
        m_reply += socket->readAll();
    socket->abort();
    socket->deleteLater();
    const Pending done = m_queue.takeFirst();
    const QByteArray reply = ok ? m_reply : QByteArray();
    m_reply.clear();
    // What the answer asks next goes after the requests already waiting,
    // and starts once this one is through.
    m_answering = true;
    if (done.done)
        done.done(ok, reply);
    m_answering = false;
    next();
}

#include "moc_hyprland.cpp"
