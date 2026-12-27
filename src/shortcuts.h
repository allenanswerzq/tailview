#pragma once

// The viewer's own shortcuts while it shows a remote screen, the only presses
// that stay here: what each does, the keys that press it, and the file that
// changes them. Caps Lock is a modifier in them, held like Ctrl: it is under
// the little finger, and no desktop has a use for it with Enter or a letter.

#include <QHash>
#include <QKeyEvent>
#include <QString>

#include <optional>

namespace shortcuts {

enum class Action {
    // Gives this computer's desktop its shortcuts back, or takes them again.
    ShortcutsHere,
    FullScreen,
    Disconnect,
    Numbers,
    // Has the sound play here, or on the host.
    Sound,
};

struct Shortcut {
    bool caps = false;
    Qt::KeyboardModifiers modifiers;
    // A Qt::Key; 0 for a shortcut turned off.
    int key = 0;

    bool operator==(const Shortcut &other) const {
        return caps == other.caps && modifiers == other.modifiers && key == other.key;
    }
    // As people read and write it: Caps+Enter. Empty when it is off.
    QString text() const;
};

// Reads one as text() writes it, or "none" for off; nothing for text that
// isn't a key, or that would keep a key meant for typing.
std::optional<Shortcut> read(const QString &text);

using Shortcuts = QHash<Action, Shortcut>;

// What the file (hosts.conf's neighbour, shortcuts.conf) says, a line each:
//   shortcuts-here=Caps+Enter
//   full-screen=Caps+F
//   disconnect=Caps+Q
//   numbers=Caps+S
//   sound=Caps+M
// Those are also what a shortcut without a line, or without a file, is. A
// line that can't be used goes in the log, and is as if it weren't there.
Shortcuts load(const QString &file = {});

// Whether any of them needs Caps Lock held.
bool useCaps(const Shortcuts &shortcuts);
// The one this press is, with Caps Lock down or not.
std::optional<Action> pressed(const Shortcuts &shortcuts, const QKeyEvent &event, bool caps);

} // namespace shortcuts
