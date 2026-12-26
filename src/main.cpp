// tailview — another computer's screen over Tailscale, in a window of its
// own; and, as tailview host, the side that shares one.

#include <QGuiApplication>
#include <QIcon>
#include <QEventLoop>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>

#include <cstdio>
#include <cstring>

#include "backend.h"
#include "encodinggpu.h"
#include "heap.h"
#include "host.h"
#include "log.h"
#include "probe.h"
#include "remoteinput.h"
#include "remotepicture.h"
#include "screenprocess.h"
#include "theme.h"
#include "windowfit.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    heap::share();
    const char *command = argc > 1 ? argv[1] : "";
    // The host has no window: no GUI at all, so it runs as a service.
    if (!std::strcmp(command, "host")) {
        QCoreApplication app(argc, argv);
        app.setApplicationName("tailview");
        app.setApplicationVersion(TAILVIEW_VERSION);
        QStringList arguments = app.arguments();
        arguments.removeAt(1);
        return runHost(arguments);
    }
    if (!std::strcmp(command, "gpus")) {
        QCoreApplication app(argc, argv);
        app.setApplicationName("tailview");
        app.setApplicationVersion(TAILVIEW_VERSION);
        QStringList arguments = app.arguments();
        arguments.removeAt(1);
        return runGpus(arguments);
    }
    if (!std::strcmp(command, "screen")) {
        QCoreApplication app(argc, argv);
        return runScreen();
    }

    // A command in the terminal needs no display: start Qt without one.
    const bool probe = std::strcmp(command, "probe") == 0;
    if (probe || !std::strcmp(command, "--help") || !std::strcmp(command, "-h") || !std::strcmp(command, "--version"))
        qputenv("QT_QPA_PLATFORM", "offscreen");

    QGuiApplication app(argc, argv);
    app.setApplicationName("tailview");
    app.setApplicationVersion(TAILVIEW_VERSION);

    if (probe)
        return runProbe(app.arguments());
    if (!std::strcmp(command, "--version")) {
        std::printf("tailview %s\n", qPrintable(app.applicationVersion()));
        return 0;
    }
    if (!std::strcmp(command, "--help") || !std::strcmp(command, "-h")) {
        std::printf("usage: tailview            opens the viewer\n"
                    "       tailview host       shares this computer's screens with your other computers\n"
                    "                           (tailview host --help for its options)\n"
                    "       tailview gpus       tries which of this computer's GPUs encode, and prints what it found\n"
                    "       tailview probe URL  watches a host's display without a window and prints the numbers\n"
                    "                           (tailview probe --help for its options)\n");
        return 0;
    }

    // Matches the window to tailview.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The compiled-in copy covers
    // a run from build/, and needs qt6-svg's icon engine.
    app.setDesktopFileName("tailview");
    app.setWindowIcon(QIcon::fromTheme("tailview", QIcon(":/tailview.svg")));
    Log::open("viewer");
    Log::line(QStringLiteral("tailview %1 starting; this log is %2").arg(app.applicationVersion(), Log::path()));

    QQuickStyle::setStyle("Material");
    // The window is flat: with OpenGL, it needs no depth of each pixel, which
    // takes as much memory as the window itself.
    qputenv("QSG_NO_DEPTH_BUFFER", "1");
    RemotePicture::chooseDrawing();

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    Backend backend;
    WindowFit windowFit;
    qmlRegisterType<RemoteInput>("Tailview", 1, 0, "RemoteInput");
    qmlRegisterType<RemotePicture>("Tailview", 1, 0, "RemotePicture");

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.rootContext()->setContextProperty("windowFit", &windowFit);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    const int status = app.exec();
    // Closing the window mid-session: tell the host, so the display is
    // free for the next viewer at once rather than when it times out.
    if (backend.state() != "idle") {
        backend.stop();
        QEventLoop goodbye;
        QTimer::singleShot(500, &goodbye, &QEventLoop::quit);
        goodbye.exec();
    }
    return status;
}
