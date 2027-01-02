// tailview-host: shares this computer's screens. tailview host becomes this.

#include <QCoreApplication>

#include "heap.h"
#include "host.h"

int main(int argc, char *argv[]) {
    heap::share();
    QCoreApplication app(argc, argv);
    app.setApplicationName("tailview");
    app.setApplicationVersion(TAILVIEW_VERSION);
    QStringList arguments = app.arguments();
    if (arguments.value(1) == QLatin1String("host"))
        arguments.removeAt(1);
    return runHost(arguments);
}
