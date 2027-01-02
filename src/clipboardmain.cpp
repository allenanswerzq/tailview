// tailview-clipboard: keeps what was copied on the clipboard once the viewer it
// came to is closed, until something else is copied. The viewer starts this.

#include <QCoreApplication>
#include <QFile>

#include <cstdio>

#include "clipboard.h"
#include "heap.h"

int main(int argc, char *argv[]) {
    heap::share();
    QCoreApplication app(argc, argv);
    QFile input;
    if (!input.open(stdin, QIODevice::ReadOnly))
        return 1;
    const Clip clip = Clip::unpacked(input.readAll());
    const auto clipboard = clip.parts.isEmpty() ? nullptr : Clipboard::ofDesktop(nullptr);
    if (!clipboard)
        return 1;
    QObject::connect(clipboard.get(), &Clipboard::replaced, &app, &QCoreApplication::quit);
    clipboard->put(clip);
    heap::giveBackSoon(&app);
    return app.exec();
}
