#pragma once

// This desktop, as a host offers it: its screens, and a keyboard and a
// pointer of its own for each viewer. Keys go through the desktop's own
// keymap, so a key on the viewer's keyboard is the same key here, whatever
// the layout. It speaks Wayland on the main thread; the screen copies run on
// connections of their own (ScreenSource).

#include <QList>
#include <QObject>

#include <memory>

#include "hostparts.h"

class Desktop : public QObject {
    Q_OBJECT

public:
    explicit Desktop(QObject *parent = nullptr);
    ~Desktop() override;

    // Connects to the compositor in WAYLAND_DISPLAY; false, and why, when it
    // isn't there or can't let another program type and point.
    bool open(QString *error);
    QList<DisplayInfo> displays() const;
    // A keyboard and pointer on the display (its connector, or the primary
    // one when empty). Each must go before the Desktop does.
    std::unique_ptr<InputSink> createInput(const QString &display);

    struct Private;

signals:
    void displaysChanged();
    // The compositor went away.
    void lost();

private:
    std::unique_ptr<Private> d;
};
