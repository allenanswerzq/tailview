#include "probe.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QTimer>

#include <cstdio>
#include <functional>

#include "connection.h"
#include "hostapi.h"
#include "videodecoder.h"

namespace {

void printLine(const QByteArray &line, FILE *to = stdout) {
    fputs(line.constData(), to);
    fputc('\n', to);
    fflush(to);
}

} // namespace

int runProbe(const QStringList &arguments) {
    QCommandLineParser parser;
    parser.setApplicationDescription(
        "Watches one display of a TailRemote host without a window and prints what came through as JSON.");
    parser.addPositionalArgument("probe", "The command.");
    parser.addPositionalArgument("url", "The host, like https://name.tailnet.ts.net:7443.");
    const QCommandLineOption displayOption({"d", "display"}, "The display's id; the primary one when left out.", "id");
    const QCommandLineOption secondsOption({"s", "seconds"}, "How long to watch once a picture comes.", "n", "5");
    const QCommandLineOption codecOption("codec", "auto, h264 or h265.", "name", "auto");
    const QCommandLineOption tokenOption("token", "The token of a host in Direct mode (or TAILVIEW_TOKEN).", "token");
    const QCommandLineOption pngOption("png", "Saves the last picture to this file.", "file");
    const QCommandLineOption audioOption("audio", "Asks for the sound too.");
    const QCommandLineOption maxOption("max", "The largest picture to ask for, like 1920x1080.", "WxH");
    parser.addOptions({displayOption, secondsOption, codecOption, tokenOption, pngOption, audioOption, maxOption});
    parser.addHelpOption();
    parser.process(arguments);

    const QStringList positional = parser.positionalArguments();
    const QUrl host = QUrl::fromUserInput(positional.value(1));
    if (positional.size() != 2 || !host.isValid() || host.host().isEmpty()) {
        printLine("usage: tailview probe <url> [--display ID] [--seconds N] [--codec auto|h264|h265] [--png FILE]",
                  stderr);
        return 2;
    }
    QString token = parser.value(tokenOption);
    if (token.isEmpty())
        token = qEnvironmentVariable("TAILVIEW_TOKEN");
    const int seconds = qBound(1, parser.value(secondsOption).toInt(), 600);
    const QString codecName = parser.value(codecOption).toLower();
    CodecChoice codec = CodecChoice::Auto;
    if (codecName == "h264")
        codec = CodecChoice::H264;
    else if (codecName == "h265" || codecName == "hevc")
        codec = CodecChoice::H265;
    else if (codecName != "auto") {
        printLine("tailview: --codec is auto, h264 or h265", stderr);
        return 2;
    }
    QSize maxSize;
    if (parser.isSet(maxOption)) {
        const QStringList parts = parser.value(maxOption).split('x');
        maxSize = QSize(parts.value(0).toInt(), parts.value(1).toInt());
    }

    QNetworkAccessManager network;
    VideoDecoder decoder;
    Connection connection(&network, &decoder);
    QElapsedTimer clock;
    clock.start();
    QTimer giveUp;
    giveUp.setSingleShot(true);
    QTimer watch;
    watch.setSingleShot(true);

    QJsonObject result{{"host", host.toString()}};
    qint64 firstPictureMs = -1;
    VideoDecoder::Stats decodedAtStart;
    VideoReceiver::Stats receivedAtStart;
    bool done = false;
    int exitCode = 1;

    const auto finish = [&](const QString &error) {
        if (done)
            return;
        done = true;
        giveUp.stop();
        watch.stop();
        const VideoDecoder::Stats decoded = decoder.stats();
        RtcSession::Stats session;
        if (connection.session())
            session = connection.session()->stats();
        const double watched = firstPictureMs >= 0 ? (clock.elapsed() - firstPictureMs) / 1000.0 : 0;
        result["codec"] = connection.codecName();
        result["firstPictureMs"] = firstPictureMs;
        result["size"] = QString("%1x%2").arg(decoded.size.width()).arg(decoded.size.height());
        result["hardware"] = decoded.hardware;
        result["decoded"] = qint64(decoded.decoded);
        result["decodeFailed"] = qint64(decoded.failed);
        result["decodeDropped"] = qint64(decoded.dropped);
        result["decodeMs"] = qRound(decoded.decodeMs * 100) / 100.0;
        result["frames"] = qint64(session.video.frames);
        result["keyframes"] = qint64(session.video.keyframes);
        result["packets"] = qint64(session.video.packets);
        result["nacked"] = qint64(session.video.nacked);
        result["recovered"] = qint64(session.video.recovered);
        result["lost"] = qint64(session.video.lost);
        result["keyframeRequests"] = qint64(session.video.keyframeRequests);
        result["audioPackets"] = qint64(session.audioPackets);
        result["rttMs"] = session.roundTripMs;
        if (watched > 0.5) {
            result["fps"] = qRound((decoded.decoded - decodedAtStart.decoded) / watched * 10) / 10.0;
            result["mbps"] = qRound((session.video.bytes - receivedAtStart.bytes) * 8 / watched / 1e4) / 100.0;
        }
        if (!error.isEmpty())
            result["error"] = error;
        const QString png = parser.value(pngOption);
        if (!png.isEmpty()) {
            const QImage image = decoder.lastFrame().toImage();
            result["png"] = !image.isNull() && image.save(png);
        }
        printLine(QJsonDocument(result).toJson(QJsonDocument::Indented).trimmed());
        exitCode = error.isEmpty() && decoded.decoded > 0 ? 0 : 1;
        connection.stop();
        // Time for the host to hear the session is over.
        QTimer::singleShot(800, qApp, [] { QCoreApplication::exit(); });
    };

    QObject::connect(&giveUp, &QTimer::timeout, qApp, [&] { finish("No picture within 25 seconds."); });
    QObject::connect(&watch, &QTimer::timeout, qApp, [&] { finish({}); });
    QObject::connect(&connection, &Connection::ended, qApp, [&](const QString &reason) { finish(reason); });
    QObject::connect(&connection, &Connection::stateChanged, qApp, [&] {
        if (connection.state() == Connection::State::Reconnecting)
            result["reconnects"] = result.value("reconnects").toInt() + 1;
    });
    QObject::connect(&decoder, &VideoDecoder::picture, qApp, [&](const QSize &) {
        if (firstPictureMs >= 0 || done)
            return;
        firstPictureMs = clock.elapsed();
        decodedAtStart = decoder.stats();
        if (connection.session())
            receivedAtStart = connection.session()->stats().video;
        giveUp.stop();
        watch.start(seconds * 1000);
    });

    const auto start = [&](const QJsonObject &status) {
        const QJsonArray displays = status.value("displays").toArray();
        QJsonObject chosen;
        for (const QJsonValue &value : displays) {
            const QJsonObject display = value.toObject();
            const QString id = display.value("id").toString();
            if (parser.isSet(displayOption) ? id == parser.value(displayOption)
                                            : (display.value("primary").toBool() || chosen.isEmpty()))
                chosen = display;
        }
        if (chosen.isEmpty()) {
            finish(QString("The host has no display %1.").arg(parser.value(displayOption)));
            return;
        }
        result["display"] = chosen.value("id").toString();
        Connection::Options options;
        options.display = chosen.value("id").toString();
        options.codec = codec;
        options.hostHasH265 = status.value("codecs").toArray().contains(QJsonValue("H265"));
        options.audio = parser.isSet(audioOption);
        options.maxSize = maxSize;
        giveUp.start(25000);
        connection.start(host, options);
    };

    std::function<void(bool)> fetchStatus = [&](bool mayAuthenticate) {
        hostapi::get(&network, host, "/api/status", 6000, qApp, [&, mayAuthenticate](const hostapi::Reply &reply) {
            if (reply.status == 401 && mayAuthenticate && !token.isEmpty()) {
                hostapi::request(&network, host, "POST", "/api/auth", {{"token", token}}, 6000, qApp,
                                 [&](const hostapi::Reply &auth) {
                                     if (!auth.ok())
                                         finish("The host refused the token: " + auth.error);
                                     else
                                         fetchStatus(false);
                                 });
                return;
            }
            if (!reply.ok()) {
                finish(reply.error);
                return;
            }
            start(reply.body);
        });
    };
    QTimer::singleShot(0, qApp, [&] { fetchStatus(true); });

    QCoreApplication::exec();
    return exitCode;
}
