#include "windowfit.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScreen>
#include <QStandardPaths>

#include <cmath>

namespace {

// Hyprland's answer comes in well under this, and its resize in one frame.
constexpr int kQueryTimeoutMs = 2000;
constexpr int kReleaseMs = 500;
// A floating window this close to filling the screen was maximized there.
constexpr int kMaximizedSlack = 48;

} // namespace

WindowFit::WindowFit(QObject *parent, const QString &hyprctl) : QObject(parent) {
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl
                : !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE")
                    ? QStandardPaths::findExecutable(QStringLiteral("hyprctl"))
                    : QString();
    m_queryTimeout.setSingleShot(true);
    m_queryTimeout.setInterval(kQueryTimeoutMs);
    connect(&m_queryTimeout, &QTimer::timeout, &m_query, &QProcess::kill);
    connect(&m_query, &QProcess::finished, this, &WindowFit::answered);
    m_release.setSingleShot(true);
    m_release.setInterval(kReleaseMs);
    connect(&m_release, &QTimer::timeout, this, &WindowFit::release);
}

WindowFit::~WindowFit() {
    m_query.disconnect();
    if (m_query.state() != QProcess::NotRunning) {
        m_query.kill();
        m_query.waitForFinished(1000);
    }
    release();
}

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

void WindowFit::fit(QWindow *window, QSize picture) {
    if (m_hyprctl.isEmpty() || !window || picture.isEmpty() || window->visibility() != QWindow::Windowed)
        return;
    m_window = window;
    m_picture = picture;
    // A query already out answers for the latest picture.
    if (m_query.state() != QProcess::NotRunning)
        return;
    m_query.start(m_hyprctl, {QStringLiteral("-j"), QStringLiteral("clients")});
    m_queryTimeout.start();
}

void WindowFit::answered() {
    m_queryTimeout.stop();
    QWindow *window = m_window;
    if (!window || window->visibility() != QWindow::Windowed || !window->screen())
        return;
    const qint64 pid = QCoreApplication::applicationPid();
    bool floating = false;
    const QJsonArray clients = QJsonDocument::fromJson(m_query.readAllStandardOutput()).array();
    for (const QJsonValue &value : clients) {
        const QJsonObject client = value.toObject();
        if (client.value(QStringLiteral("pid")).toInteger() != pid)
            continue;
        const QJsonValue fullscreen = client.value(QStringLiteral("fullscreen"));
        floating = client.value(QStringLiteral("floating")).toBool() && !fullscreen.toBool() && fullscreen.toInt() == 0;
        break;
    }
    if (!floating)
        return;

    const QSize screen = window->screen()->availableGeometry().size();
    const QSize current = window->size();
    if (current.width() >= screen.width() - kMaximizedSlack && current.height() >= screen.height() - kMaximizedSlack)
        return;
    // Room to spare around the window, as a floating window has.
    const QSize room(screen.width() * 9 / 10, screen.height() * 9 / 10);
    const QSize target = fitted(current, m_picture, room);
    if (std::abs(target.width() - current.width()) <= 1 && std::abs(target.height() - current.height()) <= 1)
        return;
    if (!m_pinned) {
        m_minimum = window->minimumSize();
        m_maximum = window->maximumSize();
        m_pinned = true;
    }
    window->setMinimumSize(target);
    window->setMaximumSize(target);
    m_release.start();
}

void WindowFit::release() {
    m_release.stop();
    if (!m_pinned)
        return;
    m_pinned = false;
    if (QWindow *window = m_window) {
        window->setMaximumSize(m_maximum);
        window->setMinimumSize(m_minimum);
    }
}
