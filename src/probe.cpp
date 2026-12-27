#include "probe.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaEnum>
#include <QNetworkAccessManager>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <vector>

#include "connection.h"
#include "hostapi.h"
#include "log.h"
#include "protocol.h"
#include "sound.h"
#include "videodecoder.h"

namespace {

void printLine(const QByteArray &line, FILE *to = stdout) {
    fputs(line.constData(), to);
    fputc('\n', to);
    fflush(to);
}

// The key presses that type text on a US layout, or nothing for a character
// that layout has no key for.
QList<QByteArray> keysFor(const QString &text) {
    struct Key {
        QByteArray code;
        bool shift;
    };
    const auto keyFor = [](QChar c) -> std::optional<Key> {
        const char16_t u = c.unicode();
        if (u >= 'a' && u <= 'z')
            return Key{"Key" + QByteArray(1, char(u - 32)), false};
        if (u >= 'A' && u <= 'Z')
            return Key{"Key" + QByteArray(1, char(u)), true};
        if (u >= '0' && u <= '9')
            return Key{"Digit" + QByteArray(1, char(u)), false};
        switch (u) {
        case ' ': return Key{"Space", false};
        case '\n': return Key{"Enter", false};
        case '\t': return Key{"Tab", false};
        case '!': return Key{"Digit1", true};
        case '@': return Key{"Digit2", true};
        case '-': return Key{"Minus", false};
        case '_': return Key{"Minus", true};
        case '.': return Key{"Period", false};
        case ',': return Key{"Comma", false};
        case '/': return Key{"Slash", false};
        case '?': return Key{"Slash", true};
        case ';': return Key{"Semicolon", false};
        case ':': return Key{"Semicolon", true};
        default: return std::nullopt;
        }
    };
    QList<QByteArray> messages;
    for (const QChar c : text) {
        const std::optional<Key> key = keyFor(c);
        if (!key)
            return {};
        const uint8_t modifiers = key->shift ? protocol::Shift : 0;
        if (key->shift)
            messages << protocol::key(true, "ShiftLeft", modifiers);
        messages << protocol::key(true, key->code, modifiers) << protocol::key(false, key->code, modifiers);
        if (key->shift)
            messages << protocol::key(false, "ShiftLeft", 0);
    }
    return messages;
}

// Takes the sound as a speaker would, into a WAV file.
class SoundFile : public SoundOutput {
public:
    SoundFile(const QString &path, Read read) : m_file(path), m_read(std::move(read)) {
        if (m_file.open(QIODevice::WriteOnly))
            writeHeader();
        m_timer.setTimerType(Qt::PreciseTimer);
        m_timer.setInterval(sound::kFrameUs / 1000);
        QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this] { take(); });
        setPlaying(true);
    }
    ~SoundFile() override { writeHeader(); }

    void setPlaying(bool playing) override {
        if (!playing) {
            m_timer.stop();
        } else if (!m_timer.isActive()) {
            m_clock.start();
            m_last = 0;
            m_taken = 0;
            m_timer.start();
        }
    }
    bool lost() const override { return false; }

private:
    void take() {
        // As fast as it is asked to, like a speaker whose clock can be told.
        const qint64 now = m_clock.nsecsElapsed();
        m_taken += double(now - m_last) * sound::kRate / 1e9 * m_rate;
        m_last = now;
        const size_t frames = size_t(m_taken);
        m_taken -= double(frames);
        std::vector<float> samples(frames * sound::kChannels);
        m_rate = m_read(samples.data(), frames);
        std::vector<int16_t> out(samples.size());
        std::transform(samples.begin(), samples.end(), out.begin(), [](float sample) {
            return int16_t(std::lround(std::clamp(sample, -1.0f, 1.0f) * 32767));
        });
        m_file.write(reinterpret_cast<const char *>(out.data()), qint64(out.size() * sizeof(int16_t)));
    }

    void writeHeader() {
        const auto number = [](uint32_t value, int bytes) {
            QByteArray out;
            for (int i = 0; i < bytes; ++i)
                out += char(value >> (8 * i));
            return out;
        };
        constexpr uint32_t frame = sound::kChannels * sizeof(int16_t);
        const uint32_t size = uint32_t(std::max<qint64>(0, m_file.size() - 44));
        m_file.seek(0);
        m_file.write("RIFF" + number(36 + size, 4) + "WAVEfmt " + number(16, 4) + number(1, 2)
                     + number(sound::kChannels, 2) + number(sound::kRate, 4) + number(sound::kRate * frame, 4)
                     + number(frame, 2) + number(16, 2) + "data" + number(size, 4));
    }

    QFile m_file;
    Read m_read;
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_last = 0;
    double m_taken = 0;
    double m_rate = 1;
};

} // namespace

int runProbe(const QStringList &arguments) {
    QCommandLineParser parser;
    parser.setApplicationDescription(
        "Watches one display of a Tailview host without a window and prints what came through as JSON.");
    parser.addPositionalArgument("probe", "The command.");
    parser.addPositionalArgument("url", "The host, like http://name:7450.");
    const QCommandLineOption displayOption({"d", "display"}, "The display's id; the primary one when left out.", "id");
    const QCommandLineOption secondsOption({"s", "seconds"}, "How long to watch once a picture comes.", "n", "5");
    const QCommandLineOption codecOption("codec", "auto, h264 or h265.", "name", "auto");
    const QCommandLineOption pngOption("png", "Saves the last picture to this file.", "file");
    const QCommandLineOption maxOption("max", "The largest picture to ask for, like 1920x1080.", "WxH");
    const QCommandLineOption typeOption("type", "Types this text on the host, as a US keyboard would.", "text");
    const QCommandLineOption pointOption("point", "Moves the host's pointer here, fractions like 0.5,0.5.", "x,y");
    const QCommandLineOption screenOption("screen", "Watches a screen the host makes, this many pixels, like 2560x1600.",
                                          "WxH");
    const QCommandLineOption scaleOption("scale", "The made screen's scale.", "scale", "1");
    const QCommandLineOption rateOption("rate", "The made screen's refresh rate, in Hz.", "hz");
    const QCommandLineOption resizeOption("resize", "Halfway through, asks the made screen to take this size.", "WxH");
    const QCommandLineOption wakeOption(
        "wake", "Every this many seconds, nudges the host's pointer, as a person would to wake its screen.",
        "seconds");
    const QCommandLineOption soundOption("sound", "Takes the host's sound too, into this WAV file.", "file");
    parser.addOptions({soundOption, displayOption, secondsOption, codecOption, pngOption, maxOption, typeOption, pointOption,
                       screenOption, scaleOption, rateOption, resizeOption, wakeOption});
    parser.addHelpOption();
    parser.process(arguments);

    const QStringList positional = parser.positionalArguments();
    const QUrl host = QUrl::fromUserInput(positional.value(1));
    if (positional.size() != 2 || !host.isValid() || host.host().isEmpty()) {
        printLine("usage: tailview probe <url> [--display ID | --screen WxH [--scale S] [--rate HZ] [--resize WxH]] "
                  "[--seconds N] [--codec auto|h264|h265] [--png FILE] [--type TEXT] [--point X,Y] [--sound FILE]",
                  stderr);
        return 2;
    }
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
    const auto sizeOf = [&](const QCommandLineOption &option) {
        const QStringList parts = parser.value(option).split('x');
        return QSize(parts.value(0).toInt(), parts.value(1).toInt());
    };
    QSize maxSize;
    if (parser.isSet(maxOption))
        maxSize = sizeOf(maxOption);
    ScreenSpec screen;
    ScreenSpec resized;
    if (parser.isSet(screenOption)) {
        screen.pixels = sizeOf(screenOption);
        screen.scale = parser.value(scaleOption).toDouble();
        screen.refreshRate = parser.value(rateOption).toDouble();
        if (!screen.isValid()) {
            printLine("tailview: --screen is a size like 2560x1600, and --scale a number above 0", stderr);
            return 2;
        }
        if (parser.isSet(resizeOption)) {
            resized = screen;
            resized.pixels = sizeOf(resizeOption);
            if (!resized.isValid()) {
                printLine("tailview: --resize is a size like 1280x800", stderr);
                return 2;
            }
        }
    }

    QList<QByteArray> input;
    if (parser.isSet(pointOption)) {
        const QStringList parts = parser.value(pointOption).split(',');
        bool xOk = false;
        bool yOk = false;
        const double x = parts.value(0).toDouble(&xOk);
        const double y = parts.value(1).toDouble(&yOk);
        if (parts.size() != 2 || !xOk || !yOk || x < 0 || x > 1 || y < 0 || y > 1) {
            printLine("tailview: --point is two fractions, like 0.5,0.5", stderr);
            return 2;
        }
        input << protocol::pointerMove(x, y, 0, 1);
    }
    if (parser.isSet(typeOption)) {
        const QList<QByteArray> keys = keysFor(parser.value(typeOption));
        if (keys.isEmpty()) {
            printLine("tailview: --type takes letters, digits, spaces, new lines and !@-_.,/?;:", stderr);
            return 2;
        }
        input << keys;
    }

    QNetworkAccessManager network;
    VideoDecoder decoder;
    // What the viewer's log says, on stderr and in probe.log beside it.
    Log::open("probe");
    Connection connection(&network, &decoder);
    // Without a file the sound stays where it is.
    connection.setSoundHere(parser.isSet(soundOption));
    connection.setOutput([&](SoundOutput::Read read, std::string *) {
        return std::make_unique<SoundFile>(parser.value(soundOption), std::move(read));
    });
    QElapsedTimer clock;
    clock.start();
    QTimer giveUp;
    giveUp.setSingleShot(true);
    QTimer watch;
    watch.setSingleShot(true);
    // Sends the input one message at a time once the host is listening.
    QTimer typer;
    typer.setInterval(15);
    bool hostListens = false;
    int sent = 0;

    QJsonObject result{{"host", host.toString()}};
    // Each picture size in turn, as a made screen changes.
    QJsonArray sizes;
    // How the link went: each change, when it came.
    QJsonArray links;
    LinkWatch::Status link = LinkWatch::Status::Fine;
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
        typer.stop();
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
        result["rttMs"] = session.roundTripMs;
        if (parser.isSet(soundOption)) {
            result["hostHasSound"] = connection.hasSound();
            result["soundPackets"] = qint64(session.sound.packets);
            result["soundGaps"] = qint64(session.sound.gaps);
            result["soundWaitMs"] = session.sound.waitMs;
        }
        const LinkWatch &watch = connection.watch();
        if (watch.active()) {
            result["beats"] = watch.lastBeat().seq;
            result["pingMs"] = watch.roundTripMs();
            result["bestPingMs"] = watch.bestRoundTripMs();
            result["beatJitterMs"] = watch.jitterMs();
        }
        result["links"] = links;
        if (watched > 0.5) {
            result["fps"] = qRound((decoded.decoded - decodedAtStart.decoded) / watched * 10) / 10.0;
            result["mbps"] = qRound((session.video.bytes - receivedAtStart.bytes) * 8 / watched / 1e4) / 100.0;
        }
        if (!input.isEmpty())
            result["inputSent"] = QString("%1/%2").arg(sent).arg(input.size());
        result["sizes"] = sizes;
        if (!error.isEmpty())
            result["error"] = error;
        const QString png = parser.value(pngOption);
        if (!png.isEmpty()) {
            const PicturePointer picture = decoder.lastPicture();
            const QImage image = picture ? picture->toImage() : QImage();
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
        // A screen asleep opens the session before any picture: the watch
        // starts then.
        if (connection.state() == Connection::State::Streaming && giveUp.isActive()) {
            giveUp.stop();
            watch.start(seconds * 1000);
        }
        if (!done)
            links.append(QJsonObject{
                {"ms", clock.elapsed()},
                {"state", QLatin1String(QMetaEnum::fromType<Connection::State>().valueToKey(int(connection.state())))}});
    });
    QObject::connect(&connection, &Connection::linkChanged, qApp, [&] {
        if (connection.link() == link || done)
            return;
        link = connection.link();
        links.append(QJsonObject{{"ms", clock.elapsed()}, {"link", QLatin1String(LinkWatch::name(link))}});
    });
    const auto startTyping = [&] {
        if (hostListens && firstPictureMs >= 0 && sent < input.size() && !typer.isActive())
            typer.start();
    };
    QObject::connect(&typer, &QTimer::timeout, qApp, [&] {
        // A message the channel won't take yet goes again on the next tick.
        if (sent < input.size() && connection.sendInput(input.at(sent)))
            ++sent;
        if (sent >= input.size())
            typer.stop();
    });
    QObject::connect(&connection, &Connection::cursorEmbeddedChanged, qApp, [&](bool) {
        hostListens = true;
        startTyping();
    });
    QObject::connect(&decoder, &VideoDecoder::picture, qApp, [&](const QSize &size) {
        const QString shown = QString("%1x%2").arg(size.width()).arg(size.height());
        if (!done && (sizes.isEmpty() || sizes.last().toString() != shown))
            sizes.append(shown);
        if (firstPictureMs >= 0 || done)
            return;
        firstPictureMs = clock.elapsed();
        decodedAtStart = decoder.stats();
        if (connection.session())
            receivedAtStart = connection.session()->stats().video;
        if (giveUp.isActive()) {
            giveUp.stop();
            watch.start(seconds * 1000);
        }
        startTyping();
        if (resized.isValid())
            QTimer::singleShot(seconds * 500, qApp, [&] { connection.fitScreen(resized); });
    });

    const auto start = [&](const QJsonObject &status) {
        Connection::Options options;
        options.codec = codec;
        options.hostHasH265 = status.value("codecs").toArray().contains(QJsonValue("H265"));
        if (screen.isValid()) {
            if (!status.value("screens").toBool()) {
                finish("The host doesn't make screens for viewers.");
                return;
            }
            result["display"] = "made";
            options.screen = screen;
            if (screen.refreshRate >= 1)
                options.fps = qRound(screen.refreshRate);
            giveUp.start(25000);
            connection.start(host, options);
            return;
        }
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
        options.display = chosen.value("id").toString();
        options.maxSize = maxSize;
        giveUp.start(25000);
        connection.start(host, options);
    };

    QTimer::singleShot(0, qApp, [&] {
        hostapi::get(&network, host, "/api/status", 6000, qApp, [&](const hostapi::Reply &reply) {
            if (!reply.ok())
                finish(reply.error);
            else
                start(reply.body);
        });
    });
    QTimer nudge;
    uint32_t nudges = 0;
    nudge.setInterval(qMax(100, qRound(parser.value(wakeOption).toDouble() * 1000)));
    QObject::connect(&nudge, &QTimer::timeout, qApp, [&] {
        if (done || connection.state() != Connection::State::Streaming)
            return;
        Log::line(QStringLiteral("Nudging the host's pointer"));
        links.append(QJsonObject{{"ms", clock.elapsed()}, {"nudged", true}});
        const double x = ++nudges % 2 ? 0.52 : 0.5;
        connection.sendInput(protocol::pointerMove(x, 0.5, 0, 1000 + nudges));
    });
    if (parser.isSet(wakeOption))
        nudge.start();

    QCoreApplication::exec();
    return exitCode;
}
