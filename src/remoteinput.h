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

class Backend;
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

    // Lets go of every key and button the host thinks is held.
    Q_INVOKABLE void releaseAll();

signals:
    void targetChanged();
    void contentRectChanged();
    void activeChanged();
    void capturingChanged();
    void cursorChanged();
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
    QPointF remote(const QPointF &local) const;
    uint8_t modifiers() const;
    void send(const QByteArray &message, bool hover = false);
    void move(const QPointF &local, bool hover);
    bool chord(QKeyEvent *event);
    void updateCursor();
    void updateInhibitor();

    QPointer<Backend> m_backend;
    QRectF m_contentRect;
    bool m_active = false;
    bool m_capturing = true;
    QString m_cursorName;
    bool m_cursorHidden = false;
    QPointF m_position{0.5, 0.5};
    uint32_t m_sequence = 0;
    QSet<QByteArray> m_heldKeys;
    QSet<int> m_heldButtons;
    // Chord keys the host never saw go down, so it mustn't see them go up.
    QSet<int> m_swallowed;
    // A hover move may be lost; the last one goes again on the reliable
    // channel once the pointer rests.
    QTimer m_settle;
    std::unique_ptr<ShortcutInhibitor> m_inhibitor;
};
