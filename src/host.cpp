#include "host.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QHostAddress>
#include <QSocketNotifier>

#include <csignal>
#include <cstdio>

#include <sys/socket.h>
#include <unistd.h>

#include "desktop.h"
#include "hostserver.h"
#include "screencapture.h"
#include "videoencoder.h"

namespace {

int stopPipe[2] = {-1, -1};

void stopSignal(int) {
    const char byte = 1;
    [[maybe_unused]] const ssize_t put = write(stopPipe[1], &byte, 1);
}

void say(const QString &line) {
    std::fprintf(stderr, "%s\n", qPrintable(line));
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
                                              QStringLiteral("The GPU to encode on, like /dev/dri/renderD128."),
                                              QStringLiteral("path"));
    const QCommandLineOption localOption(QStringLiteral("allow-local"),
                                         QStringLiteral("Lets this computer's own loopback watch too, for tests."));
    parser.addOptions({portOption, addressOption, nameOption, renderNodeOption, localOption});
    parser.process(arguments);

    Desktop desktop;
    QString error;
    if (!desktop.open(&error)) {
        say(error);
        return 1;
    }
    const QString renderNode =
        parser.isSet(renderNodeOption) ? parser.value(renderNodeOption) : VideoEncoder::defaultRenderNode();
    if (renderNode.isEmpty()) {
        say(QStringLiteral("There is no GPU here to encode video on."));
        return 1;
    }
    const QStringList codecs = VideoEncoder::hardwareCodecs(renderNode);
    if (codecs.isEmpty()) {
        say(QStringLiteral("The GPU at %1 can't encode H.265 or H.264 (VA-API).").arg(renderNode));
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

    HostServer::Hooks hooks;
    hooks.displays = [&desktop] { return desktop.displays(); };
    hooks.codecs = codecs;
    hooks.source = [renderNode](const StreamRequest &request) -> std::unique_ptr<VideoSource> {
        return std::make_unique<ScreenSource>(request, renderNode);
    };
    hooks.input = [&desktop](const QString &display) { return desktop.createInput(display); };

    // Declared after the desktop, so every session's keyboard goes first.
    HostServer server(options, hooks);
    QObject::connect(&server, &HostServer::note, &say);
    if (!server.listen(&error)) {
        say(error);
        return 1;
    }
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
    say(QStringLiteral("Sharing %1 on port %2 as %3, in %4 from %5.")
            .arg(shown.isEmpty() ? QStringLiteral("no screen yet") : shown.join(QStringLiteral(", ")))
            .arg(server.port())
            .arg(server.name(), codecs.join(QStringLiteral(" and ")), renderNode));
    return QCoreApplication::exec();
}
