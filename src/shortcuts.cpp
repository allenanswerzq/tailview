#include "shortcuts.h"

#include <QFileInfo>
#include <QKeySequence>
#include <QSettings>

#include <algorithm>

#include "log.h"
#include "protocol.h"

namespace shortcuts {

namespace {

constexpr Qt::KeyboardModifiers kModifiers = Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier | Qt::MetaModifier;
// Linux key codes come from Qt as XKB ones, eight higher.
constexpr quint32 kXkbOffset = 8;

struct Known {
    Action action;
    const char *name;
    Shortcut byDefault;
};

const QList<Known> &known() {
    static const QList<Known> all{
        {Action::ShortcutsHere, "shortcuts-here", {true, {}, Qt::Key_Return}},
        {Action::FullScreen, "full-screen", {true, {}, Qt::Key_F}},
        {Action::Disconnect, "disconnect", {true, {}, Qt::Key_Q}},
        {Action::Numbers, "numbers", {true, {}, Qt::Key_S}},
        {Action::Sound, "sound", {true, {}, Qt::Key_M}},
    };
    return all;
}

struct Modifier {
    const char *name;
    Qt::KeyboardModifier modifier; // None for Caps Lock, which Qt has none for.
};

constexpr Modifier kNames[] = {{"Caps", Qt::NoModifier},
                               {"Ctrl", Qt::ControlModifier},
                               {"Alt", Qt::AltModifier},
                               {"Shift", Qt::ShiftModifier},
                               {"Super", Qt::MetaModifier}};

bool isModifier(int key) {
    return (key >= Qt::Key_Shift && key <= Qt::Key_ScrollLock) || (key >= Qt::Key_Super_L && key <= Qt::Key_Hyper_R)
        || key == Qt::Key_AltGr;
}

// Both Enters are one key.
int plain(int key) {
    return key == Qt::Key_Enter ? int(Qt::Key_Return) : key;
}

// The key by what is printed on it; a layout without Latin letters, or with
// its digits under Shift, by where a letter or digit is on most keyboards.
int keyOf(const QKeyEvent &event) {
    const int key = plain(event.key());
    const bool letter = key >= Qt::Key_A && key <= Qt::Key_Z;
    const bool digit = key >= Qt::Key_0 && key <= Qt::Key_9;
    if (letter || digit || key >= Qt::Key_Escape || event.nativeScanCode() <= kXkbOffset)
        return key;
    const QByteArray code = protocol::domCode(event.nativeScanCode() - kXkbOffset);
    if (code.startsWith("Digit") && code.size() == 6)
        return Qt::Key_0 + (code[5] - '0');
    if (key > 0x7f && code.startsWith("Key") && code.size() == 4)
        return Qt::Key_A + (code[3] - 'A');
    return key;
}

} // namespace

QString Shortcut::text() const {
    if (!key)
        return {};
    QString text;
    for (const Modifier &name : kNames) {
        if (name.modifier == Qt::NoModifier ? caps : modifiers.testFlag(name.modifier))
            text += QLatin1String(name.name) + QLatin1Char('+');
    }
    return text + (key == Qt::Key_Return ? QStringLiteral("Enter") : QKeySequence(key).toString(QKeySequence::PortableText));
}

std::optional<Shortcut> read(const QString &text) {
    QString rest = text.trimmed();
    if (rest.compare(QLatin1String("none"), Qt::CaseInsensitive) == 0)
        return Shortcut();
    Shortcut shortcut;
    // A plus that comes first is the key itself.
    for (qsizetype plus = rest.indexOf('+'); plus > 0 && plus + 1 < rest.size(); plus = rest.indexOf('+')) {
        const QString name = rest.left(plus).trimmed();
        const auto *found = std::find_if(std::begin(kNames), std::end(kNames), [&](const Modifier &modifier) {
            return name.compare(QLatin1String(modifier.name), Qt::CaseInsensitive) == 0;
        });
        if (found == std::end(kNames))
            return std::nullopt;
        if (found->modifier == Qt::NoModifier)
            shortcut.caps = true;
        else
            shortcut.modifiers |= found->modifier;
        rest = rest.mid(plus + 1).trimmed();
    }
    const QKeySequence keys = QKeySequence::fromString(rest, QKeySequence::PortableText);
    if (keys.count() != 1 || keys[0].keyboardModifiers() || keys[0].key() == Qt::Key_unknown)
        return std::nullopt;
    shortcut.key = plain(keys[0].key());
    // A key for typing, or a modifier, would never reach the host again.
    const bool typing = shortcut.key < Qt::Key_F1 || shortcut.key > Qt::Key_F35;
    const bool held = shortcut.caps || (shortcut.modifiers & ~Qt::KeyboardModifiers(Qt::ShiftModifier));
    if (isModifier(shortcut.key) || (typing && !held))
        return std::nullopt;
    return shortcut;
}

Shortcuts load(const QString &file) {
    Shortcuts loaded;
    // What someone wrote down comes before a default with the same keys.
    const auto take = [&](const Known &known, const Shortcut &shortcut) {
        const bool taken = shortcut.key && std::any_of(loaded.cbegin(), loaded.cend(), [&](const Shortcut &other) {
            return other == shortcut;
        });
        if (taken)
            Log::line(QStringLiteral("%1 is another shortcut already, so %2 has none").arg(shortcut.text(), known.name));
        loaded.insert(known.action, taken ? Shortcut() : shortcut);
    };
    if (!file.isEmpty() && QFileInfo::exists(file)) {
        const QSettings settings(file, QSettings::IniFormat);
        QStringList unknown = settings.allKeys();
        for (const Known &one : known()) {
            const QString name = QLatin1String(one.name);
            if (!unknown.removeOne(name))
                continue;
            // A comma makes it a list.
            const QString text = settings.value(name).toStringList().join(',');
            if (const auto shortcut = read(text))
                take(one, *shortcut);
            else
                Log::line(QStringLiteral("%1: \"%2\" can't be %3").arg(file, text, name));
        }
        for (const QString &name : std::as_const(unknown))
            Log::line(QStringLiteral("%1: there is no shortcut called %2").arg(file, name));
    }
    for (const Known &one : known())
        if (!loaded.contains(one.action))
            take(one, one.byDefault);
    return loaded;
}

bool useCaps(const Shortcuts &shortcuts) {
    return std::any_of(shortcuts.cbegin(), shortcuts.cend(),
                       [](const Shortcut &shortcut) { return shortcut.key && shortcut.caps; });
}

std::optional<Action> pressed(const Shortcuts &shortcuts, const QKeyEvent &event, bool caps) {
    const Shortcut press{caps, event.modifiers() & kModifiers, keyOf(event)};
    for (auto it = shortcuts.cbegin(); it != shortcuts.cend(); ++it)
        if (it->key && *it == press)
            return it.key();
    return std::nullopt;
}

} // namespace shortcuts
