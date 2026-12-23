#pragma once

// The remote screen's input: an item laid over the video that sends what
// the pointer, the wheel and the keyboard do to the host, in the video's
// own coordinates, and keeps a few chords for itself, as Moonlight does:
// Ctrl+Alt+Shift with Q to disconnect, Z to give the desktop its shortcuts
// back, F for full screen, S for the numbers.

#include <QByteArray>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QRectF>
#include <QSet>
#include <QTimer>

#include <memory>
#include <optional>

#include "protocol.h"

class Backend;
class KeyboardWatch;
class PointerWarp;
class ShortcutInhibitor;

class RemoteInput : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QObject *target READ target WRITE setTarget NOTIFY targetChanged)
    // Where the picture is inside this item, as VideoOutput.contentRect says.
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
    // The stall is over; this many keys and clicks were left out.
    void droppedWhileStalled(int count);
    void disconnectRequested();
    void fullScreenRequested();
    void statsRequested();
    // Ctrl+Alt+Shift+Z gave the desktop its shortcuts back, or took them.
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
    bool chord(QKeyEvent *event);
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
    // Chord keys the host never saw go down, so it mustn't see them go up.
    QSet<int> m_swallowed;
    // A hover move may be lost; the last one goes again on the reliable
    // channel once the pointer rests.
    QTimer m_settle;
    std::unique_ptr<ShortcutInhibitor> m_inhibitor;
    std::unique_ptr<KeyboardWatch> m_keyboardWatch;
    std::unique_ptr<PointerWarp> m_pointerWarp;
    QTimer m_keyboardPoll;
};
