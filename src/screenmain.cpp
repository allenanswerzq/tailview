// tailview-screen: what works the GPU for a host: tries it, encodes a screen on
// it, and makes the buffers for that. The host starts this.

#include <QCoreApplication>

#include <cstring>

#include "buffermaker.h"
#include "gputrial.h"
#include "heap.h"
#include "screenworker.h"

int main(int argc, char *argv[]) {
    if (argc > 1 && std::strcmp(argv[1], "buffers") == 0)
        return buffermaker::run();
    heap::share();
    QCoreApplication app(argc, argv);
    app.setApplicationName("tailview");
    app.setApplicationVersion(TAILVIEW_VERSION);
    if (argc < 2 || std::strcmp(argv[1], "gpus") != 0)
        return runScreen();
    QStringList arguments = app.arguments();
    arguments.removeAt(1);
    return runGpus(arguments);
}
