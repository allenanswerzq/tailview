#pragma once

// The remote screen's input: an item laid over the video that sends what
// the pointer, the wheel and the keyboard do to the host, in the video's
// own coordinates, and keeps a few shortcuts for itself (shortcuts.h).
//
// Most of those are Caps Lock and a key, and Caps Lock may well do something
// on the host as it goes down or up, so the host hears of it only once it is
// clear that it isn't for a shortcut here: with the next key that isn't one,
// a click or a scroll, or as a tap when it is let go of at once.

#include <QByteArray>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QRectF>
#include <QSet>
#include <QTimer>
#include <QVariantMap>

#include <memory>
#include <optional>

#include "protocol.h"
#include "shortcuts.h"

class Backend;
class KeyboardWatch;
class PointerWarp;
class ShortcutInhibitor;

class RemoteInput : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QObject *target READ target WRITE setTarget NOTIFY targetChanged)
    // Where the picture is inside this item.
    Q_PROPERTY(QRectF contentRect READ contentRect WRITE setContentRect NOTIFY contentRectChanged)
    // Whether input goes to the host at all.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    // Whether the desktop's shortcuts (Super and the like) go to the host too.
    Q_PROPERTY(bool capturing READ capturing WRITE setCapturing NOTIFY capturingChanged)
    Q_PROPERTY(QString cursorName READ cursorName WRITE setCursorName NOTIFY cursorChanged)
    Q_PROPERTY(bool cursorHidden READ cursorHidden WRITE setCursorHidden NOTIFY cursorChanged)
    // The host isn't answering: what is typed and clicked meanwhile is left
    // out, so it doesn't all land at once later, and only what lets go of a
    // key or button the host has down goes.
    Q_PROPERTY(bool stalled READ stalled WRITE setStalled NOTIFY stalledChanged)
    // What presses each shortcut, as people read it, or empty when none does:
    // shortcutsHere, fullScreen, disconnect, numbers and sound.
    Q_PROPERTY(QVariantMap shortcuts READ shortcutTexts NOTIFY shortcutsChanged)

public:
    explicit RemoteInput(QQuickItem *parent = nullptr);
    ~RemoteInput() override;

    QObject *target() const;
    void setTarget(QObject *target);
    QRectF contentRect() const { return m_contentRect; }
    void setContentRect(const QRectF &rect);
    bool active() const { return m_active; }
    void setActive(bool active);
    bool capturing() const { return m_capturing; }
    void setCapturing(bool capturing);
    QString cursorName() const { return m_cursorName; }
    void setCursorName(const QString &name);
    bool cursorHidden() const { return m_cursorHidden; }
    void setCursorHidden(bool hidden);
    bool stalled() const { return m_stalled; }
    void setStalled(bool stalled);
    QVariantMap shortcutTexts() const;

    // Reads the file that sets the shortcuts again, as every session does.
    Q_INVOKABLE void loadShortcuts();
    // Lets go of every key and button the host thinks is held.
    Q_INVOKABLE void releaseAll();

    // The compositor took the keys away from this window, to a switcher or a
    // launcher it opened over it, say, where the keys held here are let go of.
    void keyboardLeft();
    // The window has the keys again, with these evdev codes held down; the
    // host lets go of every other key it thinks is held.
    void keyboardEntered(const QSet<quint32> &held);
    // The host's desktop moved its pointer to this place on the picture, after
    // the viewer's move or click numbered after: the pointer here goes along.
    void pointerMoved(double x, double y, quint32 after);

signals:
    void targetChanged();
    void contentRectChanged();
    void activeChanged();
    void capturingChanged();
    void cursorChanged();
    void stalledChanged();
    void shortcutsChanged();
    // The stall is over; this many keys and clicks were left out.
    void droppedWhileStalled(int count);
    void disconnectRequested();
    void fullScreenRequested();
    void statsRequested();
    void soundRequested();
    // The shortcut that gives the desktop its shortcuts back did, or took them.
    void captureToggled();
    // Every message for the host, as it goes; hover moves may be dropped.
    void sent(const QByteArray &message, bool hover);

protected:
    bool event(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mouseUngrabEvent() override;
    void hoverMoveEvent(QHoverEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;

private:
    QRectF pictureArea() const;
    QPointF remote(const QPointF &local) const;
    uint8_t modifiers() const;
    void send(const QByteArray &message, bool hover = false);
    void move(const QPointF &local, bool hover, protocol::Time time = {});
    bool shortcut(const QKeyEvent *event);
    // Whether Caps Lock is down here, whatever the host heard of it.
    bool capsDown() const;
    // The host hears that Caps Lock is down, if it is and it didn't yet.
    void sendCaps(protocol::Time time);
    // Caps Lock went up before the host heard that it was down.
    void letGoOfCaps(const QKeyEvent *event);
    void updateCursor();
    void updateInhibitor();
    void releaseKeys();
    // Hands on what the compositor said about the keyboard, before an input
    // goes to the host.
    void pollKeyboard();

    QPointer<Backend> m_backend;
    QRectF m_contentRect;
    bool m_active = false;
    bool m_capturing = true;
    QString m_cursorName;
    bool m_cursorHidden = false;
    bool m_stalled = false;
    int m_dropped = 0;
    // The pointer moved while stalled: where it went goes once it is over.
    bool m_moveOwed = false;
    QPointF m_position{0.5, 0.5};
    // Where in the window the pointer rests, once the host heard of it.
    std::optional<QPointF> m_restsAt;
    uint32_t m_sequence = 0;
    QSet<QByteArray> m_heldKeys;
    QSet<int> m_heldButtons;
    // Shortcuts' keys the host never saw go down, so it mustn't see them go up.
    QSet<int> m_swallowed;
    shortcuts::Shortcuts m_shortcuts;
    // Caps Lock while the host hasn't heard that it is down: it may be the
    // start of a shortcut, or was in one.
    enum class Caps { NotHere, Waiting, Used };
    Caps m_caps = Caps::NotHere;
    quint64 m_capsSince = 0;
    // A hover move may be lost; the last one goes again on the reliable
    // channel once the pointer rests.
    QTimer m_settle;
    std::unique_ptr<ShortcutInhibitor> m_inhibitor;
    std::unique_ptr<KeyboardWatch> m_keyboardWatch;
    std::unique_ptr<PointerWarp> m_pointerWarp;
    QTimer m_keyboardPoll;
};
