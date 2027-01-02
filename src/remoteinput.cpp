#include "remoteinput.h"

#include <QCursor>
#include <QGuiApplication>
#include <QQuickWindow>

#include <algorithm>

#include "backend.h"
#include "keyboardwatch.h"
#include "log.h"
#include "pointerwarp.h"
#include "protocol.h"
#include "shortcutinhibitor.h"

namespace {

// A mouse wheel notch, in the pixels the host scrolls by.
constexpr float kPixelsPerNotch = 50.0f;
// Linux key codes come from Qt as XKB ones, eight higher.
constexpr quint32 kXkbOffset = 8;
// How often the compositor's word on the keyboard is read while nothing is
// typed, so a key held here is let go of on the host soon after the window
// loses the keys.
constexpr int kKeyboardPollMs = 100;

// Caps Lock let go of within this long was a tap. Held longer on its own, it
// was for a shortcut that never came.
constexpr quint64 kCapsTapMs = 300;
const QByteArray kCaps = QByteArrayLiteral("CapsLock");

// The compositor counts in 256ths of a pixel.
constexpr double kRestSlack = 0.02;

// When the desktop says the input happened, which the host measures how late
// input comes by; none for one made up here.
protocol::Time when(const QInputEvent *event) {
    return event->timestamp() ? protocol::Time(uint32_t(event->timestamp())) : std::nullopt;
}

} // namespace

RemoteInput::RemoteInput(QQuickItem *parent) : QQuickItem(parent) {
    setAcceptedMouseButtons(Qt::AllButtons);
    setAcceptHoverEvents(true);
    setFlag(ItemIsFocusScope, false);
    setActiveFocusOnTab(false);
    m_settle.setSingleShot(true);
    m_settle.setInterval(40);
    connect(&m_settle, &QTimer::timeout, this, [this] {
        if (m_active && m_heldButtons.isEmpty())
            send(protocol::pointerMove(m_position.x(), m_position.y(), modifiers(), ++m_sequence));
    });
    m_keyboardPoll.setInterval(kKeyboardPollMs);
    connect(&m_keyboardPoll, &QTimer::timeout, this, &RemoteInput::pollKeyboard);
    m_shortcuts = shortcuts::load();
}

RemoteInput::~RemoteInput() = default;

QObject *RemoteInput::target() const {
    return m_backend;
}

void RemoteInput::setTarget(QObject *target) {
    auto *typed = qobject_cast<Backend *>(target);
    if (typed == m_backend)
        return;
    if (m_backend)
        disconnect(m_backend, &Backend::pointerMoved, this, nullptr);
    m_backend = typed;
    if (m_backend)
        connect(m_backend, &Backend::pointerMoved, this, &RemoteInput::pointerMoved);
    loadShortcuts();
    emit targetChanged();
}

QVariantMap RemoteInput::shortcutTexts() const {
    using shortcuts::Action;
    return {{"shortcutsHere", m_shortcuts.value(Action::ShortcutsHere).text()},
            {"fullScreen", m_shortcuts.value(Action::FullScreen).text()},
            {"disconnect", m_shortcuts.value(Action::Disconnect).text()},
            {"numbers", m_shortcuts.value(Action::Numbers).text()},
            {"sound", m_shortcuts.value(Action::Sound).text()}};
}

void RemoteInput::loadShortcuts() {
    const shortcuts::Shortcuts loaded = shortcuts::load(m_backend ? m_backend->shortcutsFile() : QString());
    if (loaded == m_shortcuts)
        return;
    m_shortcuts = loaded;
    emit shortcutsChanged();
}

void RemoteInput::setContentRect(const QRectF &rect) {
    if (rect == m_contentRect)
        return;
    m_contentRect = rect;
    emit contentRectChanged();
}

void RemoteInput::setActive(bool active) {
    if (active == m_active)
        return;
    if (!active) {
        releaseAll();
        m_caps = Caps::NotHere;
        m_keyboardPoll.stop();
        m_keyboardWatch.reset();
        m_pointerWarp.reset();
    }
    m_active = active;
    if (active)
        loadShortcuts();
    // A host that hears from this viewer for the first time learns where the
    // pointer is, wherever it rests.
    m_restsAt.reset();
    if (active && window() && QGuiApplication::platformName().startsWith("wayland"))
        m_pointerWarp = std::make_unique<PointerWarp>(window());
    // Each session starts with the shortcuts going to the host.
    const bool capturingChanged = active && !m_capturing;
    if (active)
        m_capturing = true;
    updateCursor();
    updateInhibitor();
    if (active) {
        pollKeyboard();
        m_keyboardPoll.start();
    }
    emit activeChanged();
    if (capturingChanged)
        emit this->capturingChanged();
}

void RemoteInput::setCapturing(bool capturing) {
    if (capturing == m_capturing)
        return;
    m_capturing = capturing;
    updateInhibitor();
    emit capturingChanged();
}

void RemoteInput::setCursorName(const QString &name) {
    if (name == m_cursorName)
        return;
    m_cursorName = name;
    updateCursor();
    emit cursorChanged();
}

void RemoteInput::setCursorHidden(bool hidden) {
    if (hidden == m_cursorHidden)
        return;
    m_cursorHidden = hidden;
    updateCursor();
    emit cursorChanged();
}

void RemoteInput::setStalled(bool stalled) {
    if (stalled == m_stalled)
        return;
    m_stalled = stalled;
    if (!stalled) {
        if (m_moveOwed && m_active)
            send(protocol::pointerMove(m_position.x(), m_position.y(), modifiers(), ++m_sequence));
        m_moveOwed = false;
        if (m_dropped > 0) {
            Log::line(QStringLiteral("Left out %1 keys and clicks while the host wasn't answering").arg(m_dropped));
            emit droppedWhileStalled(std::exchange(m_dropped, 0));
        }
    }
    emit stalledChanged();
}

void RemoteInput::updateCursor() {
    if (!m_active)
        unsetCursor();
    else if (m_cursorHidden)
        setCursor(Qt::BlankCursor);
    else
        setCursor(protocol::cursorShape(m_cursorName));
}

void RemoteInput::updateInhibitor() {
    const bool wanted = m_active && m_capturing && hasActiveFocus();
    if (wanted && !m_inhibitor && window() && QGuiApplication::platformName().startsWith("wayland"))
        m_inhibitor = std::make_unique<ShortcutInhibitor>(window());
    if (m_inhibitor)
        m_inhibitor->setActive(wanted);
}

void RemoteInput::itemChange(ItemChange change, const ItemChangeData &value) {
    if (change == ItemSceneChange) {
        m_inhibitor.reset();
        m_keyboardWatch.reset();
        m_pointerWarp.reset();
    }
    if (change == ItemActiveFocusHasChanged)
        updateInhibitor();
    QQuickItem::itemChange(change, value);
}

QRectF RemoteInput::pictureArea() const {
    return m_contentRect.isValid() && !m_contentRect.isEmpty() ? m_contentRect : boundingRect();
}

QPointF RemoteInput::remote(const QPointF &local) const {
    const QRectF area = pictureArea();
    if (area.isEmpty())
        return {0.5, 0.5};
    return {std::clamp((local.x() - area.x()) / area.width(), 0.0, 1.0),
            std::clamp((local.y() - area.y()) / area.height(), 0.0, 1.0)};
}

uint8_t RemoteInput::modifiers() const {
    uint8_t mask = 0;
    for (const QByteArray &code : m_heldKeys)
        mask |= protocol::modifierFor(code);
    return mask;
}

void RemoteInput::send(const QByteArray &message, bool hover) {
    if (m_backend) {
        if (hover)
            m_backend->sendHover(message);
        else
            m_backend->sendInput(message);
    }
    emit sent(message, hover);
}

void RemoteInput::move(const QPointF &local, bool hover, protocol::Time time) {
    m_position = remote(local);
    if (m_stalled) {
        m_settle.stop();
        m_moveOwed = true;
        return;
    }
    send(protocol::pointerMove(m_position.x(), m_position.y(), modifiers(), ++m_sequence, time), hover);
    if (hover)
        m_settle.start();
}

void RemoteInput::releaseAll() {
    m_settle.stop();
    const QSet<int> buttons = std::exchange(m_heldButtons, {});
    for (int button : buttons)
        send(protocol::pointerButton(false, button, m_position.x(), m_position.y(), modifiers(), ++m_sequence));
    releaseKeys();
}

void RemoteInput::releaseKeys() {
    const QSet<QByteArray> keys = m_heldKeys;
    for (const QByteArray &code : keys) {
        m_heldKeys.remove(code);
        send(protocol::key(false, code, modifiers()));
    }
}

void RemoteInput::keyboardLeft() {
    // A shortcut's keys let go of elsewhere would swallow their next press here.
    m_swallowed.clear();
    m_caps = Caps::NotHere;
    releaseKeys();
}

void RemoteInput::keyboardEntered(const QSet<quint32> &held) {
    for (auto it = m_swallowed.begin(); it != m_swallowed.end();) {
        const quint32 code = quint32(*it);
        if (code > kXkbOffset && held.contains(code - kXkbOffset))
            ++it;
        else
            it = m_swallowed.erase(it);
    }
    // Caps Lock held since before is no tap, but may still start a shortcut.
    if (!held.contains(protocol::evdevCode(kCaps)))
        m_caps = Caps::NotHere;
    else if (shortcuts::useCaps(m_shortcuts) && !capsDown())
        m_caps = Caps::Used;
    if (m_backend)
        m_backend->sendKeysHere();
    const QSet<QByteArray> keys = m_heldKeys;
    for (const QByteArray &code : keys) {
        if (held.contains(protocol::evdevCode(code)))
            continue;
        m_heldKeys.remove(code);
        send(protocol::key(false, code, modifiers()));
    }
}

void RemoteInput::pollKeyboard() {
    if (!m_active)
        return;
    if (!m_keyboardWatch && window() && QGuiApplication::platformName().startsWith("wayland")) {
        m_keyboardWatch = std::make_unique<KeyboardWatch>(
            window(), KeyboardWatch::Handlers{[this] { keyboardLeft(); },
                                              [this](const QSet<quint32> &held) { keyboardEntered(held); }});
    }
    if (m_keyboardWatch)
        m_keyboardWatch->poll();
}

bool RemoteInput::event(QEvent *event) {
    // While the host has the keyboard, no key is the window's shortcut.
    if (event->type() == QEvent::ShortcutOverride && m_active) {
        event->accept();
        return true;
    }
    return QQuickItem::event(event);
}

bool RemoteInput::capsDown() const {
    return m_caps != Caps::NotHere || m_heldKeys.contains(kCaps);
}

void RemoteInput::sendCaps(protocol::Time time) {
    if (m_caps == Caps::NotHere)
        return;
    m_caps = Caps::NotHere;
    m_heldKeys.insert(kCaps);
    send(protocol::key(true, kCaps, modifiers(), false, time));
}

void RemoteInput::letGoOfCaps(const QKeyEvent *event) {
    const bool tap = m_caps == Caps::Waiting && event->timestamp() - m_capsSince <= kCapsTapMs;
    if (tap && m_stalled)
        ++m_dropped;
    if (tap && !m_stalled) {
        sendCaps(when(event));
        m_heldKeys.remove(kCaps);
        send(protocol::key(false, kCaps, modifiers(), false, when(event)));
    }
    m_caps = Caps::NotHere;
}

bool RemoteInput::shortcut(const QKeyEvent *event) {
    const std::optional<shortcuts::Action> action = shortcuts::pressed(m_shortcuts, *event, capsDown());
    if (!action)
        return false;
    // The host may have seen modifiers go down; it sees them go up before
    // anything changes here.
    if (capsDown())
        m_caps = Caps::Used;
    releaseAll();
    m_swallowed.insert(event->nativeScanCode() ? int(event->nativeScanCode()) : event->key());
    switch (*action) {
    case shortcuts::Action::Disconnect: emit disconnectRequested(); break;
    case shortcuts::Action::ShortcutsHere:
        setCapturing(!m_capturing);
        emit captureToggled();
        break;
    case shortcuts::Action::FullScreen: emit fullScreenRequested(); break;
    case shortcuts::Action::Numbers: emit statsRequested(); break;
    case shortcuts::Action::Sound: emit soundRequested(); break;
    }
    return true;
}

void RemoteInput::keyPressEvent(QKeyEvent *event) {
    if (!m_active) {
        event->ignore();
        return;
    }
    event->accept();
    if (event->isAutoRepeat())
        return; // The host's desktop repeats a held key itself.
    pollKeyboard();
    if (shortcut(event))
        return;
    const quint32 scanCode = event->nativeScanCode();
    const QByteArray code = scanCode > kXkbOffset ? protocol::domCode(scanCode - kXkbOffset) : QByteArray();
    if (code.isEmpty() || m_heldKeys.contains(code))
        return;
    if (code == kCaps && shortcuts::useCaps(m_shortcuts)) {
        m_caps = Caps::Waiting;
        m_capsSince = event->timestamp();
        return;
    }
    if (m_stalled) {
        ++m_dropped;
        return;
    }
    sendCaps(when(event));
    m_heldKeys.insert(code);
    send(protocol::key(true, code, modifiers(), false, when(event)));
}

void RemoteInput::keyReleaseEvent(QKeyEvent *event) {
    if (!m_active) {
        event->ignore();
        return;
    }
    event->accept();
    if (event->isAutoRepeat())
        return;
    const quint32 scanCode = event->nativeScanCode();
    if (m_swallowed.remove(scanCode ? int(scanCode) : event->key()))
        return;
    const QByteArray code = scanCode > kXkbOffset ? protocol::domCode(scanCode - kXkbOffset) : QByteArray();
    if (code == kCaps && m_caps != Caps::NotHere) {
        letGoOfCaps(event);
        return;
    }
    if (!m_heldKeys.remove(code))
        return;
    send(protocol::key(false, code, modifiers(), false, when(event)));
}

void RemoteInput::mousePressEvent(QMouseEvent *event) {
    if (!m_active) {
        event->ignore();
        return;
    }
    forceActiveFocus(Qt::MouseFocusReason);
    const int button = protocol::domButton(event->button());
    event->accept();
    if (button < 0 || m_heldButtons.contains(button))
        return;
    pollKeyboard();
    m_settle.stop();
    m_position = remote(event->position());
    if (m_stalled) {
        ++m_dropped;
        m_moveOwed = true;
        return;
    }
    sendCaps(when(event));
    m_heldButtons.insert(button);
    send(protocol::pointerMove(m_position.x(), m_position.y(), modifiers(), ++m_sequence, when(event)));
    send(protocol::pointerButton(true, button, m_position.x(), m_position.y(), modifiers(), ++m_sequence,
                                 when(event)));
}

void RemoteInput::mouseMoveEvent(QMouseEvent *event) {
    if (!m_active) {
        event->ignore();
        return;
    }
    event->accept();
    // A drag goes on the reliable channel: losing a step of it would move
    // what's dragged to the wrong place.
    move(event->position(), m_heldButtons.isEmpty(), when(event));
}

void RemoteInput::mouseReleaseEvent(QMouseEvent *event) {
    if (!m_active) {
        event->ignore();
        return;
    }
    event->accept();
    const int button = protocol::domButton(event->button());
    if (!m_heldButtons.remove(button))
        return;
    m_position = remote(event->position());
    send(protocol::pointerButton(false, button, m_position.x(), m_position.y(), modifiers(), ++m_sequence,
                                 when(event)));
}

void RemoteInput::mouseDoubleClickEvent(QMouseEvent *event) {
    // The host's desktop makes its own double click of the two presses.
    event->setAccepted(m_active);
}

void RemoteInput::mouseUngrabEvent() {
    const QSet<int> buttons = std::exchange(m_heldButtons, {});
    for (int button : buttons)
        send(protocol::pointerButton(false, button, m_position.x(), m_position.y(), modifiers(), ++m_sequence));
}

void RemoteInput::hoverMoveEvent(QHoverEvent *event) {
    if (!m_active || !m_heldButtons.isEmpty()) {
        event->ignore();
        return;
    }
    // Qt says this again with every picture that comes, though the pointer
    // rests, and the host's desktop may have moved its own meanwhile.
    const QPointF at = event->scenePosition();
    if (m_restsAt && (at - *m_restsAt).manhattanLength() < kRestSlack)
        return;
    m_restsAt = at;
    move(event->position(), true, when(event));
}

void RemoteInput::pointerMoved(double x, double y, quint32 after) {
    // Moved or clicked since: the host follows this pointer then.
    if (!m_active || m_stalled || !m_heldButtons.isEmpty() || after != m_sequence)
        return;
    const QRectF area = pictureArea();
    if (area.isEmpty())
        return;
    const QPointF at = mapToScene(area.topLeft() + QPointF(x * area.width(), y * area.height()));
    // The compositor tells of the jump like of any move; the host knows it.
    if (m_pointerWarp && m_pointerWarp->warp(at)) {
        m_position = {x, y};
        m_restsAt = at;
    }
}

void RemoteInput::wheelEvent(QWheelEvent *event) {
    if (!m_active) {
        event->ignore();
        return;
    }
    event->accept();
    pollKeyboard();
    // The host takes the DOM's direction: positive scrolls down and right.
    // A touchpad gives pixels; a mouse wheel gives notches, which the host
    // turns back into notches so the apps there scroll a notch's worth.
    QPointF delta = -QPointF(event->pixelDelta());
    const bool notches = delta.isNull();
    if (notches)
        delta = -QPointF(event->angleDelta()) / 120.0 * kPixelsPerNotch;
    if (delta.isNull())
        return;
    if (m_stalled)
        return;
    sendCaps(when(event));
    const QPointF at = remote(event->position());
    send(protocol::wheel(at.x(), at.y(), float(delta.x()), float(delta.y()), modifiers(), notches, when(event)));
}

void RemoteInput::focusOutEvent(QFocusEvent *event) {
    // Keys let go of elsewhere would stay down on the host.
    releaseAll();
    QQuickItem::focusOutEvent(event);
}

#include "moc_remoteinput.cpp"
