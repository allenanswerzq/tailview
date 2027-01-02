#include "host.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QEventLoop>
#include <QHostAddress>
#include <QSocketNotifier>
#include <QTimer>

#include <algorithm>
#include <memory>

#include <csignal>
#include <cstdio>

#include <sys/socket.h>
#include <unistd.h>

#include "clipboardshare.h"
#include "coveredwindows.h"
#include "desktop.h"
#include "desktopwatch.h"
#include "encodinggpu.h"
#include "heap.h"
#include "hostserver.h"
#include "hyprland.h"
#include "kernelkeyboard.h"
#include "log.h"
#include "pointerwatch.h"
#include "screenprocess.h"
#include "soundsink.h"
#include "virtualscreens.h"

namespace {

int stopPipe[2] = {-1, -1};

void stopSignal(int) {
    const char byte = 1;
    [[maybe_unused]] const ssize_t put = write(stopPipe[1], &byte, 1);
}

// Hyprland answers in milliseconds, and shows a new screen, or applies a
// monitor's rule, in a frame or two.
constexpr int kHyprlandLimitMs = 5000;
constexpr int kShowLimitMs = 5000;
// A viewer moved the pointer too lately to say who has it where: ask again.
constexpr int kPointerAgainMs = 120;

void say(const QString &line) {
    Log::line(line);
}

// Runs events until the work started says it has finished, for ms at most.
void waitFor(int ms, const std::function<void(std::function<void()> finished)> &work) {
    auto loop = std::make_shared<QEventLoop>();
    auto finished = std::make_shared<bool>(false);
    work([loop, finished] {
        *finished = true;
        loop->quit();
    });
    if (*finished)
        return;
    QTimer::singleShot(ms, loop.get(), &QEventLoop::quit);
    loop->exec();
}

// done once the desktop lists output at this size, or with why not once it
// has had long enough. A viewer's keyboard and pointer need it listed.
void whenShown(Desktop &desktop, const QString &output, QSize pixels, std::function<void(const QString &error)> done) {
    const auto shown = [&desktop, output, pixels] {
        const QList<DisplayInfo> displays = desktop.displays();
        return std::any_of(displays.begin(), displays.end(), [&](const DisplayInfo &display) {
            return display.id == output && QSize(display.pixelWidth, display.pixelHeight) == pixels;
        });
    };
    if (shown()) {
        done({});
        return;
    }
    auto *watch = new QObject(&desktop);
    auto once = std::make_shared<std::function<void(const QString &)>>([watch, done](const QString &error) {
        watch->deleteLater();
        done(error);
    });
    const auto finish = [once](const QString &error) {
        if (!*once)
            return;
        const auto call = std::move(*once);
        *once = nullptr;
        call(error);
    };
    QObject::connect(&desktop, &Desktop::displaysChanged, watch, [shown, finish] {
        if (shown())
            finish({});
    });
    QTimer::singleShot(kShowLimitMs, watch, [finish, output] {
        finish(QStringLiteral("The desktop never showed %1.").arg(output));
    });
}

} // namespace

int runHost(const QStringList &arguments) {
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral(
        "Shares this computer's screens with tailview viewers signed in to the same Tailscale account."));
    parser.addHelpOption();
    const QCommandLineOption portOption(QStringLiteral("port"), QStringLiteral("The port to listen on (7450)."),
                                        QStringLiteral("port"), QStringLiteral("7450"));
    const QCommandLineOption addressOption(QStringLiteral("address"),
                                           QStringLiteral("The address to listen on (every one)."),
                                           QStringLiteral("address"));
    const QCommandLineOption nameOption(QStringLiteral("name"),
                                        QStringLiteral("What viewers call this computer (its host name)."),
                                        QStringLiteral("name"));
    const QCommandLineOption renderNodeOption(QStringLiteral("render-node"),
                                              QStringLiteral("The GPU to encode on, like /dev/dri/renderD128 (the first that can: a card before the one in the processor)."),
                                              QStringLiteral("path"));
    const QCommandLineOption noSoundOption(QStringLiteral("no-sound"),
                                           QStringLiteral("Keeps the sound on this computer: viewers get the picture only."));
    const QCommandLineOption noClipboardOption(QStringLiteral("no-clipboard"),
                                               QStringLiteral("Keeps what is copied on this computer here, and takes nothing from viewers."));
    const QCommandLineOption localOption(QStringLiteral("allow-local"),
                                         QStringLiteral("Lets this computer's own loopback watch too, for tests."));
    parser.addOptions({portOption, addressOption, nameOption, renderNodeOption, noSoundOption, noClipboardOption, localOption});
    parser.process(arguments);
    Log::open(QStringLiteral("host"));
    say(QStringLiteral("tailview %1 host starting; this log is %2").arg(QCoreApplication::applicationVersion(), Log::path()));

    Desktop desktop;
    QString error;
    if (!desktop.open(&error)) {
        say(error);
        return 1;
    }
    HostServer::Options options;
    bool portOk = false;
    options.port = quint16(parser.value(portOption).toUInt(&portOk));
    if (!portOk || options.port == 0) {
        say(QStringLiteral("The port must be a number from 1 to 65535."));
        return 1;
    }
    if (parser.isSet(addressOption))
        options.address = QHostAddress(parser.value(addressOption));
    options.name = parser.value(nameOption);
    options.allowLocal = parser.isSet(localOption);

    // Screens of the viewers' own, where Hyprland can make them.
    Hyprland hyprland;
    VirtualScreens screens(&hyprland);
    bool makesScreens = false;
    if (hyprland.isAvailable()) {
        QString why = QStringLiteral("Hyprland didn't answer.");
        waitFor(kHyprlandLimitMs, [&](std::function<void()> finished) {
            screens.start([&makesScreens, &why, finished](const QString &error) {
                makesScreens = error.isEmpty();
                why = error;
                finished();
            });
        });
        if (!makesScreens)
            say(QStringLiteral("Can't make screens for viewers: %1").arg(why));
    }

    HostServer::Hooks hooks;
    // A screen made for one viewer is that viewer's alone.
    hooks.displays = [&desktop] {
        QList<DisplayInfo> displays = desktop.displays();
        displays.removeIf([](const DisplayInfo &display) { return VirtualScreens::isMade(display.id); });
        return displays;
    };
    if (makesScreens) {
        hooks.makeScreen = [&desktop, &screens](const ScreenSpec &spec, HostServer::Hooks::ScreenMade done) {
            screens.create(spec, [&desktop, spec, done](const QString &output, const QString &error) {
                if (!error.isEmpty())
                    return done({}, error);
                whenShown(desktop, output, spec.pixels, [output, done](const QString &error) { done(output, error); });
            });
        };
        hooks.resizeScreen = [&desktop, &screens](const QString &display, const ScreenSpec &spec,
                                                  HostServer::Hooks::ScreenResized done) {
            screens.resize(display, spec, [&desktop, display, spec, done](const QString &error) {
                if (!error.isEmpty())
                    return done(error);
                whenShown(desktop, display, spec.pixels, done);
            });
        };
        hooks.removeScreen = [&screens](const QString &display, std::function<void()> done) {
            screens.remove(display, std::move(done));
        };
    }
    // The first encodes; the others stand by, for when it won't.
    auto encoders = std::make_shared<QList<EncodingGpu>>();
    hooks.source = [encoders](const StreamRequest &request) -> std::unique_ptr<VideoSource> {
        return std::make_unique<ScreenProcess>(request, *encoders);
    };
    hooks.input = [&desktop](const QString &display) { return desktop.createInput(display); };
    if (!parser.isSet(noSoundOption))
        hooks.sound = [] { return std::make_unique<SoundSink>(); };
    std::unique_ptr<ClipboardShare> clipboard;
    if (!parser.isSet(noClipboardOption))
        clipboard = ClipboardShare::ofDesktop();
    hooks.clipboard = clipboard.get();
    // Its own connection to Hyprland, so its questions never wait behind a
    // screen being made.
    Hyprland watchedHyprland;
    DesktopWatch desktopWatch(watchedHyprland.isAvailable() ? &watchedHyprland : nullptr);
    if (clipboard)
        QObject::connect(&desktopWatch, &DesktopWatch::lockedChanged, clipboard.get(), &ClipboardShare::setLocked);
    desktopWatch.start();
    hooks.desktopState = [&desktopWatch](const QString &display) { return desktopWatch.state(display); };
    if (watchedHyprland.isAvailable()) {
        hooks.focusDisplay = [&watchedHyprland, &screens](const QString &display, std::function<void()> done) {
            watchedHyprland.request(Hyprland::focusMonitor(screens.takesLua(), display),
                                    [done](bool, const QByteArray &) { done(); });
        };
    }

    // Made after the desktop and the screens, so every session's keyboard
    // goes first, and the screens are taken away once no one watches them.
    auto server = std::make_unique<HostServer>(options, hooks);
    QObject::connect(server.get(), &HostServer::note, &say);
    if (!server->listen(&error)) {
        say(error);
        return 1;
    }
    PointerWatch pointerWatch(watchedHyprland.isAvailable() ? &watchedHyprland : nullptr);
    QObject::connect(server.get(), &HostServer::keyPressed, &pointerWatch, &PointerWatch::keyPressed);
    QObject::connect(&pointerWatch, &PointerWatch::seen, server.get(),
                     [&server, &pointerWatch](const QPointF &pointer, const QHash<QString, QRectF> &screens,
                                              const QString &focused) {
                         if (!server->pointerSeen(pointer, screens, focused))
                             pointerWatch.lookAgain(kPointerAgainMs);
                     });
    pointerWatch.start();
    CoveredWindows covered(watchedHyprland.isAvailable() ? &watchedHyprland : nullptr);
    QObject::connect(&covered, &CoveredWindows::note, &say);
    QObject::connect(server.get(), &HostServer::sessionsChanged, &covered,
                     [&server, &covered] { covered.show(server->watched()); });
    covered.start(screens.takesLua());
    if (options.tailscale.isEmpty() && TailnetGuard::findTailscale().isEmpty())
        say(QStringLiteral("No tailscale command here: every viewer will be turned away."));
    QObject::connect(&desktop, &Desktop::lost, qApp, [] {
        say(QStringLiteral("The desktop went away."));
        QCoreApplication::exit(1);
    });

    // systemd stops it with SIGTERM: end the sessions properly, so nothing
    // stays held down on the desktop.
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, stopPipe) == 0) {
        auto *notifier = new QSocketNotifier(stopPipe[0], QSocketNotifier::Read, qApp);
        QObject::connect(notifier, &QSocketNotifier::activated, qApp, [] { QCoreApplication::quit(); });
        std::signal(SIGTERM, stopSignal);
        std::signal(SIGINT, stopSignal);
    }

    QStringList shown;
    for (const DisplayInfo &display : desktop.displays())
        shown.append(QStringLiteral("%1 %2×%3").arg(display.id).arg(display.pixelWidth).arg(display.pixelHeight));
    say(QStringLiteral("Sharing %1%2 on port %3 as %4.")
            .arg(shown.isEmpty() ? QStringLiteral("no screen yet") : shown.join(QStringLiteral(", ")))
            .arg(makesScreens ? QStringLiteral(" and screens made for each viewer") : QString())
            .arg(server->port())
            .arg(server->name()));
    // Trying the GPUs takes a while, and a viewer who comes back, after the
    // host was updated say, shouldn't find no one here: it waits its turn.
    EncodingGpu::find(parser.isSet(renderNodeOption) ? QStringList(parser.value(renderNodeOption)) : QStringList(),
                      server.get(), [encoders, &server](const QList<EncodingGpu> &found) {
                          if (found.isEmpty()) {
                              say(QStringLiteral("No GPU here encodes H.265 or H.264, through VA-API or Vulkan."));
                              QCoreApplication::exit(1);
                              return;
                          }
                          *encoders = found;
                          const QStringList codecs = found.first().codecs;
                          say(QStringLiteral("Encoding %1 on %2.")
                                  .arg(codecs.join(QStringLiteral(" and ")), found.first().describe()));
                          server->setCodecs(codecs, found.first().limits);
                          heap::giveBackSoon(server.get());
                      });
    QString noKeyboard;
    if (!KernelKeyboard::available(&noKeyboard))
        say(QStringLiteral("Viewers' keys go to the desktop past any key remapper here (%1).").arg(noKeyboard));
    const int status = QCoreApplication::exec();
    server.reset();
    covered.show({});
    watchedHyprland.waitForIdle(kHyprlandLimitMs);
    waitFor(kHyprlandLimitMs, [&screens](std::function<void()> finished) { screens.removeAll(finished); });
    return status;
}
