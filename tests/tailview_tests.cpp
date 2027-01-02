#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QQueue>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSettings>
#include <QTemporaryDir>
#include <QtTest>
#include <QTcpServer>
#include <QTcpSocket>

#include <QImage>
#include <QNetworkAccessManager>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <drm_fourcc.h>
#include <sys/mman.h>
#include <unistd.h>

#include "adb.h"
#include "backend.h"
#include "clipboardshare.h"
#include "connection.h"
#include "coveredwindows.h"
#include "gpubuffer.h"
#include "heap.h"
#include "hostserver.h"
#include "hostsession.h"
#include "hyprland.h"
#include "inputpacer.h"
#include "linkwatch.h"
#include "phoneclipboard.h"
#include "phonesession.h"
#include "pointerwatch.h"
#include "protocol.h"
#include "remoteinput.h"
#include "remotepicture.h"
#include "rtcsession.h"
#include "rtp.h"
#include "screenspec.h"
#include "shortcuts.h"
#include "scrcpy.h"
#include "sound.h"
#include "soundencoder.h"
#include "soundplayer.h"
#include "soundreceiver.h"
#include "transportfeedback.h"
#include "videodecoder.h"
#include "videoencoder.h"
#include "videoreceiver.h"
#include "theme.h"
#include "translator.h"
#include "virtualscreens.h"
#include "windowfit.h"

extern "C" {
#include <libavutil/frame.h>
}

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}


std::vector<uint8_t> rtpPacket(uint8_t type, uint16_t sequence, uint32_t timestamp, bool marker,
                               const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> packet{0x80, uint8_t((marker ? 0x80 : 0) | type)};
    rtp::appendU16(packet, sequence);
    rtp::appendU32(packet, timestamp);
    rtp::appendU32(packet, 0x1234);
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

void receive(VideoReceiver &receiver, uint8_t type, uint16_t sequence, uint32_t timestamp, bool marker,
             const std::vector<uint8_t> &payload, int64_t nowUs = 0) {
    const std::vector<uint8_t> data = rtpPacket(type, sequence, timestamp, marker, payload);
    const auto packet = rtp::parse(data.data(), data.size());
    QVERIFY(packet);
    receiver.receive(*packet, nowUs);
}

QByteArray bytes(const std::vector<uint8_t> &data) {
    return QByteArray(reinterpret_cast<const char *>(data.data()), qsizetype(data.size()));
}

// A host and the network to it, for the receiver: H.265 pictures at sixty a
// second, cut into packets as the host cuts them, over a link that loses and
// delays what it is told to. A keyframe when asked for one, a lost packet
// again when asked for it, as long as the host still has it: as it was, as
// this host sends them, or, on an odd seed, on a stream of its own (RFC 4588).
class LossyStream {
public:
    LossyStream(quint32 seed, uint16_t firstSequence)
        : m_random(seed), m_ownStream(seed % 2), m_sequence(firstSequence),
          m_receiver({VideoCodec::H265, 98, m_ownStream ? 99 : -1, 1}) {
        m_receiver.setRoundTrip(kDelayUs * 2);
        m_receiver.sendRtcp = [this](std::vector<uint8_t> &&packet) {
            if (!lost())
                m_toHost.insert(m_nowUs + kDelayUs, std::move(packet));
        };
        m_receiver.onFrame = [this](EncodedFrame &&frame) { take(frame); };
    }

    // Runs this long, losing this share of the packets each way.
    void run(int ms, double loss) {
        m_loss = loss;
        for (const qint64 until = m_nowUs + qint64(ms) * 1000; m_nowUs < until; m_nowUs += 1000) {
            if (m_nowUs >= m_nextPictureUs && (!m_still || m_keyframe)) {
                m_nextPictureUs = m_nowUs + 16000;
                sendPicture();
            }
            for (auto it = m_toHost.begin(); it != m_toHost.end() && it.key() <= m_nowUs; it = m_toHost.erase(it))
                hear(it.value());
            for (auto it = m_toViewer.begin(); it != m_toViewer.end() && it.key() <= m_nowUs; it = m_toViewer.erase(it)) {
                const auto packet = rtp::parse(it.value().data(), it.value().size());
                QVERIFY(packet);
                m_receiver.receive(*packet, m_nowUs);
            }
            if (m_nowUs % 5000 == 0)
                m_receiver.poll(m_nowUs);
        }
    }
    // Packets that went unseen, all of them.
    void skip(int packets) { m_sequence = uint16_t(m_sequence + packets); }
    // A screen that holds still sends nothing, but for a keyframe asked for.
    void holdStill(bool still) { m_still = still; }

    qint64 sinceShownMs() const { return (m_nowUs - m_shownUs) / 1000; }
    // Whether the last picture sent is the one that shows.
    bool upToDate() const { return m_shown > 0 && m_last + 1 == m_pictures; }
    QString wrong() const { return m_wrong; }

private:
    static constexpr qint64 kDelayUs = 15000;
    static constexpr int kHistory = 2048;

    bool lost() { return m_random.generateDouble() < m_loss; }

    void sendPicture() {
        const bool key = std::exchange(m_keyframe, false);
        const quint32 number = m_pictures++;
        std::vector<std::vector<uint8_t>> payloads;
        if (key)
            payloads = {{32 << 1, 1, 7}, {33 << 1, 1, 7}, {34 << 1, 1, 7}};
        // Two slices, the second no place to start from; every fragment says
        // which picture it is of, whether that is a keyframe, and which one it is.
        const int type = key ? 19 : 1;
        const int fragments = key ? 20 : 2;
        for (int slice = 0; slice < 2; ++slice) {
            for (int i = 0; i < fragments; ++i) {
                const uint8_t header = uint8_t((i == 0 ? 0x80 : 0) | (i == fragments - 1 ? 0x40 : 0) | type);
                std::vector<uint8_t> payload{49 << 1, 1, header, uint8_t(i == 0 && slice == 0 ? 0x80 : 0)};
                rtp::appendU32(payload, number);
                payload.push_back(uint8_t(key));
                payload.push_back(uint8_t(slice * fragments + i));
                payloads.push_back(std::move(payload));
            }
        }
        for (size_t i = 0; i < payloads.size(); ++i) {
            const uint16_t sequence = m_sequence++;
            const std::vector<uint8_t> packet =
                rtpPacket(98, sequence, 1000 + number * 1500, i + 1 == payloads.size(), payloads[i]);
            m_sent.insert(sequence, packet);
            m_order.enqueue(sequence);
            if (m_order.size() > kHistory)
                m_sent.remove(m_order.dequeue());
            if (!lost())
                m_toViewer.insert(m_nowUs + kDelayUs, packet);
        }
    }

    void hear(const std::vector<uint8_t> &packet) {
        if (packet[1] == 206)
            m_keyframe = true;
        if (packet[1] != 205)
            return;
        for (size_t at = 12; at + 4 <= packet.size(); at += 4) {
            const uint16_t first = rtp::readU16(packet.data() + at);
            const uint16_t mask = rtp::readU16(packet.data() + at + 2);
            for (int i = 0; i <= 16; ++i) {
                const uint16_t sequence = uint16_t(first + i);
                if ((i > 0 && !(mask >> (i - 1) & 1)) || !m_sent.contains(sequence) || lost())
                    continue;
                const std::vector<uint8_t> original = m_sent.value(sequence);
                // Now and then slower than the viewer waits for it.
                const qint64 late = m_random.bounded(20) == 0 ? 500000 : m_random.bounded(20000);
                const qint64 arrives = m_nowUs + kDelayUs + late;
                if (!m_ownStream) {
                    m_toViewer.insert(arrives, original);
                    continue;
                }
                std::vector<uint8_t> payload;
                rtp::appendU16(payload, sequence);
                payload.insert(payload.end(), original.begin() + 12, original.end());
                m_toViewer.insert(arrives, rtpPacket(99, m_rtxSequence++, rtp::readU32(original.data() + 4),
                                                     original[1] & 0x80, payload));
            }
        }
    }

    // A picture the receiver handed over: whole, and either a keyframe or the
    // one right after the last.
    void take(const EncodedFrame &frame) {
        const quint32 number = (frame.timestamp - 1000) / 1500;
        const QByteArray data = bytes(frame.data);
        const int fragments = frame.keyframe ? 40 : 4;
        const QByteArray start = QByteArray::fromHex("00000001");
        QByteArray expected;
        if (frame.keyframe) {
            for (const char *set : {"400107", "420107", "440107"})
                expected += start + QByteArray::fromHex(set);
        }
        for (int i = 0; i < fragments; ++i) {
            if (i % (fragments / 2) == 0)
                expected += start + char((frame.keyframe ? 19 : 1) << 1) + char(1);
            std::vector<uint8_t> part{uint8_t(i == 0 ? 0x80 : 0)};
            rtp::appendU32(part, number);
            part.push_back(uint8_t(frame.keyframe));
            part.push_back(uint8_t(i));
            expected += bytes(part);
        }
        // One that lost its parameter sets still has all of its slices.
        if (data != expected && !(frame.keyframe && data.size() >= expected.size() - 21 && expected.endsWith(data)))
            m_wrong = QStringLiteral("picture %1 came in pieces").arg(number);
        if (!frame.keyframe && number != m_last + 1)
            m_wrong = QStringLiteral("picture %1 came after %2").arg(number).arg(m_last);
        m_last = number;
        m_shownUs = m_nowUs;
        ++m_shown;
    }

    QRandomGenerator m_random;
    bool m_ownStream;
    uint16_t m_sequence;
    uint16_t m_rtxSequence = 0;
    VideoReceiver m_receiver;
    qint64 m_nowUs = 1000000;
    qint64 m_nextPictureUs = 0;
    qint64 m_shownUs = 0;
    double m_loss = 0;
    bool m_keyframe = true;
    bool m_still = false;
    quint32 m_pictures = 0;
    quint32 m_last = 0;
    int m_shown = 0;
    QString m_wrong;
    QMultiMap<qint64, std::vector<uint8_t>> m_toViewer;
    QMultiMap<qint64, std::vector<uint8_t>> m_toHost;
    QHash<uint16_t, std::vector<uint8_t>> m_sent;
    QQueue<uint16_t> m_order;
};

// A screen for the host to share in the tests: a picture that changes color
// thirty times a second, encoded by x264 or x265 as the GPU would.
class PatternSource : public VideoSource {
public:
    // fail, when given, is how a test makes the screen go away under the
    // session. After this many good pictures, those that follow show nothing.
    explicit PatternSource(const StreamRequest &request, std::function<void(const QString &)> *fail = nullptr,
                           int good = std::numeric_limits<int>::max())
        : m_request(request), m_fail(fail), m_good(good) {}
    ~PatternSource() override { stop(); }

    bool start(Sink sink, QString *error) override {
        VideoEncoder::Settings settings;
        settings.codec = m_request.codec;
        settings.fps = 30;
        if (!m_encoder.openSoftware(settings, QSize(320, 240), error))
            return false;
        m_sink = std::move(sink);
        if (m_fail)
            *m_fail = m_sink.failed;
        m_thread = std::thread([this] { run(); });
        return true;
    }
    void requestKeyframe() override { m_keyframe = true; }
    void stop() override {
        m_stopping = true;
        if (m_thread.joinable())
            m_thread.join();
    }

private:
    void run() {
        QImage image(320, 240, QImage::Format_RGB32);
        for (int n = 0; !m_stopping; ++n) {
            image.fill(QColor::fromHsv(n * 7 % 360, 200, 200));
            std::vector<uint8_t> out;
            bool keyframe = false;
            if (m_encoder.encode(image.constBits(), int(image.bytesPerLine()), m_keyframe.exchange(false) || n == 0,
                                 n * 33333, out, &keyframe)
                && !out.empty()) {
                // Filler, which H.264 decoders skip.
                if (n >= m_good)
                    out = {0, 0, 0, 1, 12, 0xff, 0xff, 0x80};
                m_sink.frame(out.data(), out.size(), keyframe);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
        }
    }

    StreamRequest m_request;
    std::function<void(const QString &)> *m_fail;
    int m_good;
    VideoEncoder m_encoder;
    Sink m_sink;
    std::thread m_thread;
    std::atomic<bool> m_stopping{false};
    std::atomic<bool> m_keyframe{false};
};

// 440 Hz at half the loudest, interleaved, from this sample on.
constexpr double kTone = 440;
std::vector<float> tone(int64_t from, size_t frames) {
    std::vector<float> samples;
    for (size_t i = 0; i < frames; ++i) {
        const float sample = float(0.5 * std::sin(2 * M_PI * kTone * double(from + int64_t(i)) / sound::kRate));
        samples.insert(samples.end(), {sample, sample});
    }
    return samples;
}

// What came out at the other end: how loud, how high, and how abrupt it was.
struct Heard {
    double level = 0;
    double pitch = 0;
    double step = 0;
};
Heard listen(const std::vector<float> &samples, size_t from = 0) {
    Heard heard;
    size_t first = 0, last = 0;
    int waves = 0;
    double sum = 0;
    const auto at = [&](size_t i) { return double(samples[i * sound::kChannels]); };
    const size_t frames = samples.size() / sound::kChannels;
    for (size_t i = from; i < frames; ++i) {
        sum += at(i) * at(i);
        if (i == from)
            continue;
        heard.step = std::max(heard.step, std::abs(at(i) - at(i - 1)));
        if (at(i - 1) < 0 && at(i) >= 0) {
            if (waves++ == 0)
                first = i;
            last = i;
        }
    }
    heard.level = frames > from ? std::sqrt(sum / double(frames - from)) : 0;
    heard.pitch = waves > 1 ? double(waves - 1) * sound::kRate / double(last - first) : 0;
    return heard;
}

// Sound from an encoder to a receiver over a network made up by the test, in
// a time of its own: what plays, sent 10 ms at a time, heard 10 ms at a time.
struct SoundLine {
    // Of the nth packet: how long it takes, or below zero, that it's lost.
    std::function<int64_t(int n)> takes = [](int) { return 1000; };
    // What the sender's clock says a second is, and whether it plays.
    double senderSecond = 1e6;
    std::function<bool(int64_t us)> plays = [](int64_t) { return true; };

    SoundReceiver receiver;
    std::vector<float> out;
    int sent = 0;
    double slowest = 1, fastest = 1, rates = 0;
    int reads = 0;

    void run(int64_t us) {
        const int64_t end = m_now + us;
        for (; m_now < end; m_now += 1000) {
            while (double(m_now) >= double(m_recorded) * senderSecond / sound::kRate) {
                const std::vector<float> samples =
                    plays(m_now) ? tone(m_recorded, sound::kFrame) : std::vector<float>(sound::kFrame * 2);
                m_encoder.play(samples.data(), sound::kFrame, 5000000 + m_now);
                m_recorded += sound::kFrame;
            }
            while (!m_underway.empty() && m_underway.begin()->first <= m_now) {
                const auto packet = m_underway.extract(m_underway.begin());
                rtp::Packet rtp;
                rtp.timestamp = packet.mapped().first;
                rtp.payload = packet.mapped().second.data();
                rtp.payloadSize = packet.mapped().second.size();
                receiver.receive(rtp, m_now);
            }
            if (m_now % 10000 != 0)
                continue;
            m_owed += sound::kFrame * m_rate;
            const size_t frames = size_t(m_owed);
            m_owed -= double(frames);
            std::vector<float> samples(frames * sound::kChannels);
            m_rate = receiver.read(samples.data(), frames, m_now);
            out.insert(out.end(), samples.begin(), samples.end());
            slowest = std::min(slowest, m_rate);
            fastest = std::max(fastest, m_rate);
            rates += m_rate;
            ++reads;
        }
    }

private:
    int64_t m_now = 0;
    int64_t m_recorded = 0;
    double m_owed = 0;
    double m_rate = 1;
    std::multimap<int64_t, std::pair<uint32_t, std::vector<uint8_t>>> m_underway;
    SoundEncoder m_encoder{[this](const std::vector<uint8_t> &payload, uint32_t timestamp) {
        const int64_t time = takes(sent++);
        if (time >= 0)
            m_underway.insert({m_now + time, {timestamp, payload}});
    }};
};

// A computer that plays the tone for as long as it is listened to.
struct Playing {
    std::atomic<int> starts{0};
    std::atomic<int> stops{0};
    std::function<void(const QString &)> fail;
};
class ToneSource : public SoundSource {
public:
    explicit ToneSource(std::shared_ptr<Playing> playing) : m_playing(std::move(playing)) {}
    ~ToneSource() override { stop(); }

    bool start(Sink sink, QString *) override {
        ++m_playing->starts;
        m_playing->fail = sink.failed;
        m_thread = std::thread([this, sink = std::move(sink)] {
            SoundEncoder encoder(sink.packet);
            const auto start = std::chrono::steady_clock::now();
            for (int64_t n = 0; !m_stopping; ++n) {
                std::this_thread::sleep_until(start + std::chrono::milliseconds(10 * n));
                const auto now = std::chrono::steady_clock::now().time_since_epoch();
                encoder.play(tone(n * sound::kFrame, sound::kFrame).data(), sound::kFrame,
                             std::chrono::duration_cast<std::chrono::microseconds>(now).count());
            }
        });
        return true;
    }
    void stop() override {
        if (!m_thread.joinable())
            return;
        m_stopping = true;
        m_thread.join();
        ++m_playing->stops;
    }

private:
    std::shared_ptr<Playing> m_playing;
    std::thread m_thread;
    std::atomic<bool> m_stopping{false};
};

// A viewer's speaker that keeps what it played.
struct Tape {
    std::vector<float> samples;
    bool playing = false;
    int made = 0;
};
class TapeOutput : public SoundOutput {
public:
    TapeOutput(std::shared_ptr<Tape> tape, Read read) : m_tape(std::move(tape)), m_read(std::move(read)) {
        ++m_tape->made;
        m_timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this] {
            const qint64 due = m_clock.nsecsElapsed() * sound::kRate / 1'000'000'000;
            std::vector<float> samples(size_t(due - m_taken) * sound::kChannels);
            m_taken = due;
            m_read(samples.data(), samples.size() / sound::kChannels);
            m_tape->samples.insert(m_tape->samples.end(), samples.begin(), samples.end());
        });
        setPlaying(true);
    }
    ~TapeOutput() override { m_tape->playing = false; }
    void setPlaying(bool playing) override {
        m_tape->playing = playing;
        m_clock.start();
        m_taken = 0;
        playing ? m_timer.start(10) : m_timer.stop();
    }
    bool lost() const override { return false; }

private:
    std::shared_ptr<Tape> m_tape;
    Read m_read;
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_taken = 0;
};

// Where the tests' host puts a viewer's keys and pointer: a list to look at.
struct Received {
    QList<protocol::InputEvent> events;
    int releases = 0;
};
class RecordingInput : public InputSink {
public:
    explicit RecordingInput(std::shared_ptr<Received> received) : m_received(std::move(received)) {}
    void handle(const protocol::InputEvent &event) override { m_received->events << event; }
    void releaseAll() override { ++m_received->releases; }

private:
    std::shared_ptr<Received> m_received;
};

// Where keys go past the pacing: each with the moment it was handed on.
struct Timed {
    QList<protocol::InputEvent> events;
    QList<int64_t> at;
    int releases = 0;
};
class TimedInput : public InputSink {
public:
    explicit TimedInput(std::shared_ptr<Timed> timed) : m_timed(std::move(timed)) {}
    void handle(const protocol::InputEvent &event) override {
        m_timed->events << event;
        m_timed->at << PacedInput::nowUs();
    }
    void releaseAll() override { ++m_timed->releases; }

private:
    std::shared_ptr<Timed> m_timed;
};

// A host on loopback with one 320 × 240 display, the pattern on it.
HostServer::Hooks testHooks(const std::shared_ptr<Received> &received) {
    HostServer::Hooks hooks;
    hooks.displays = [] {
        DisplayInfo second{"TEST-2", "Side", 640, 480, 30, false};
        DisplayInfo main{"TEST-1", "Pattern", 320, 240, 30, true};
        return QList<DisplayInfo>{second, main};
    };
    hooks.codecs = {"H265", "H264"};
    hooks.source = [](const StreamRequest &request) -> std::unique_ptr<VideoSource> {
        return std::make_unique<PatternSource>(request);
    };
    hooks.input = [received](const QString &) -> std::unique_ptr<InputSink> {
        return std::make_unique<RecordingInput>(received);
    };
    return hooks;
}

// What the tests' host did with the screens it made for viewers, which are
// all named TAILVIEW-1 here.
struct MadeScreens {
    QList<ScreenSpec> made;
    QList<ScreenSpec> resized;
    QStringList removed;
    // The display each session watched.
    QStringList watched;
    std::function<void(const QString &why)> fail;
};
HostServer::Hooks screenHooks(const std::shared_ptr<Received> &received, const std::shared_ptr<MadeScreens> &screens) {
    HostServer::Hooks hooks = testHooks(received);
    hooks.limits = {{"H264", QSize(4096, 4096)}, {"H265", QSize(8192, 8192)}};
    hooks.source = [screens](const StreamRequest &request) -> std::unique_ptr<VideoSource> {
        screens->watched << request.display;
        return std::make_unique<PatternSource>(request, &screens->fail);
    };
    hooks.makeScreen = [screens](const ScreenSpec &spec, HostServer::Hooks::ScreenMade done) {
        screens->made << spec;
        QTimer::singleShot(0, [done] { done("TAILVIEW-1", {}); });
    };
    hooks.resizeScreen = [screens](const QString &, const ScreenSpec &spec, HostServer::Hooks::ScreenResized done) {
        screens->resized << spec;
        QTimer::singleShot(0, [done] { done({}); });
    };
    hooks.removeScreen = [screens](const QString &display, std::function<void()> done) {
        screens->removed << display;
        if (done)
            QTimer::singleShot(0, done);
    };
    return hooks;
}

// A Hyprland in folder that answers each request on its socket as answer
// says ("ok" unless it says otherwise), notes them all, and tells what
// happens to whoever listens on its other socket.
class FakeHyprland : public QObject {
public:
    explicit FakeHyprland(const QString &folder) {
        m_requests.listen(folder + "/.socket.sock");
        m_events.listen(folder + "/.socket2.sock");
        connect(&m_requests, &QLocalServer::newConnection, this, [this] {
            while (QLocalSocket *socket = m_requests.nextPendingConnection()) {
                connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
                const auto read = [this, socket] {
                    const QByteArray request = socket->readAll();
                    if (request.isEmpty())
                        return;
                    requests << request;
                    socket->write(answer ? answer(request) : QByteArray("ok"));
                    socket->flush();
                    socket->disconnectFromServer();
                };
                connect(socket, &QLocalSocket::readyRead, socket, read);
                if (socket->bytesAvailable())
                    read();
            }
        });
        connect(&m_events, &QLocalServer::newConnection, this, [this] {
            while (QLocalSocket *socket = m_events.nextPendingConnection())
                m_listeners << socket;
        });
    }
    bool isListening() const { return m_requests.isListening() && m_events.isListening(); }
    int listeners() const { return int(m_listeners.size()); }
    void tell(const QByteArray &event) {
        for (QLocalSocket *socket : std::as_const(m_listeners)) {
            if (socket) {
                socket->write(event + '\n');
                socket->flush();
            }
        }
    }

    QList<QByteArray> requests;
    std::function<QByteArray(const QByteArray &request)> answer;

private:
    QLocalServer m_requests;
    QLocalServer m_events;
    QList<QPointer<QLocalSocket>> m_listeners;
};

// Monitors as Hyprland lists them, by name, the first in use, each with the
// one it mirrors in mirrors, and where at says when not in its own place: a
// fake's state. A laptop's panel, 1600 × 1000 in the layout; a screen made,
// 1280 × 800 right of it.
QByteArray monitorsJson(const QStringList &names, const QHash<QString, QString> &mirrors = {},
                        const QHash<QString, QPoint> &at = {}) {
    QJsonArray monitors;
    for (const QString &name : names) {
        const bool made = VirtualScreens::isMade(name);
        const qsizetype mirrored = names.indexOf(mirrors.value(name));
        const QPoint place = at.value(name, QPoint(made ? 1600 : 0, 0));
        monitors.append(QJsonObject{{"id", names.indexOf(name)}, {"name", name}, {"focused", name == names.first()},
                                    {"disabled", false},
                                    {"mirrorOf", mirrored < 0 ? QString("none") : QString::number(mirrored)},
                                    {"width", made ? 1600 : 2560}, {"height", made ? 1000 : 1600},
                                    {"refreshRate", 60.0}, {"x", place.x()}, {"y", place.y()},
                                    {"scale", made ? 1.25 : 1.6}, {"transform", 0},
                                    {"activeWorkspace", QJsonObject{{"id", 7}, {"name", "7"}}}});
    }
    return QJsonDocument(monitors).toJson(QJsonDocument::Compact);
}

// Windows as Hyprland lists them, a fake's state: on the monitor with that
// id, 0xa and 0xb on the workspace given, 0xb in use after 0xa, 0xd never; and
// 0xc on another, in use since.
QByteArray clientsJson(qsizetype monitor, const QJsonObject &workspace) {
    const auto window = [&](const char *address, const QJsonObject &on, int order) {
        return QJsonObject{{"address", address}, {"mapped", true}, {"workspace", on},
                           {"monitor", monitor}, {"focusHistoryID", order}};
    };
    const QJsonArray clients{window("0xc", QJsonObject{{"id", 3}, {"name", "3"}}, 0), window("0xd", workspace, -1),
                             window("0xa", workspace, 2), window("0xb", workspace, 1)};
    return QJsonDocument(clients).toJson(QJsonDocument::Compact);
}

// Windows a desktop may keep out of screen captures, as Hyprland keeps them:
// what a rule says of each, and what was set on it, which goes before the rule.
struct Coverable {
    int monitor = 0;
    bool rule = false;
    std::optional<bool> set;
    bool hidden() const { return set.value_or(rule); }
};

// Answers what CoveredWindows asks of windows, and does what it sets.
QByteArray answerFor(QMap<QByteArray, Coverable> &windows, const QByteArray &monitors, const QByteArray &request) {
    if (request.startsWith("[[BATCH]]")) {
        QByteArrayList answers;
        for (const QByteArray &one : request.mid(9).split(';'))
            answers << answerFor(windows, monitors, one);
        return answers.join("\n\n\n");
    }
    if (request == "j/monitors all")
        return monitors;
    if (request == "j/clients") {
        QJsonArray clients;
        for (auto it = windows.cbegin(); it != windows.cend(); ++it)
            clients.append(QJsonObject{{"address", QString(it.key())}, {"class", "app-" + QString(it.key())},
                                       {"monitor", it->monitor}});
        return QJsonDocument(clients).toJson(QJsonDocument::Compact);
    }
    static const QRegularExpression address("address:(0x[0-9a-f]+)");
    const auto window = windows.find(address.match(request).captured(1).toLatin1());
    if (window == windows.end())
        return "window not found";
    if (request.startsWith("j/getprop"))
        return window->hidden() ? "{\"no_screen_share\": true}" : "{\"no_screen_share\": false}";
    static const QRegularExpression value("(?:value = \"|no_screen_share )(unset|0|1)");
    const QString to = value.match(request).captured(1);
    if (to == "unset")
        window->set.reset();
    else
        window->set = to == "1";
    return "ok";
}

HostServer::Options loopback(bool allowLocal) {
    HostServer::Options options;
    options.port = 0;
    options.address = QHostAddress::LocalHost;
    options.name = "Den";
    options.tailscale = "/nonexistent/tailscale";
    options.allowLocal = allowLocal;
    return options;
}

// A tailscale that knows two devices: one of this account (ID ...836) and
// one of another account whose ID differs only in its last digit, past what
// a double holds exactly. It notes each call in calls beside it.
QString fakeTailscale(const QString &directory) {
    const QString command = directory + "/tailscale";
    write(command, "#!/bin/sh\n"
                   "echo \"$@\" >> '" + directory.toUtf8() + "/calls'\n"
                   "case \"$1 $3\" in\n"
                   "  'status '*) echo '{\"Self\":{\"UserID\":46514609191666836}}' ;;\n"
                   "  'whois 100.64.0.1') echo '{\"UserProfile\":{\"ID\":46514609191666836}}' ;;\n"
                   "  'whois 100.64.0.2') echo '{\"UserProfile\":{\"ID\":46514609191666837}}' ;;\n"
                   "  *) exit 1 ;;\n"
                   "esac\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QByteArray bigEndian(quint64 value, int size) {
    QByteArray out(size, '\0');
    for (int i = 0; i < size; ++i)
        out[size - 1 - i] = char(value >> (8 * i));
    return out;
}

// What the server on a phone sends on connecting, and one of its packets.
QByteArray phoneHello(QSize size) {
    return QByteArray(1, '\0') + QByteArray("A phone").leftJustified(64, '\0') + "h264" + bigEndian(1ull << 63, 4 + 4).left(4)
           + bigEndian(quint64(size.width()), 4) + bigEndian(quint64(size.height()), 4);
}
QByteArray phonePacket(const QByteArray &data, quint64 ptsUs, bool keyframe, bool config = false) {
    const quint64 head = config ? 1ull << 62 : ptsUs | (keyframe ? 1ull << 61 : 0);
    return bigEndian(head, 8) + bigEndian(quint64(data.size()), 4) + data;
}

// The adb server with one phone behind it, which shows a picture once a
// viewer has put scrcpy's server on it. The phone listens on port, and takes
// the code 123456 on pairingPort. The adb command only writes down what it is
// asked to do.
class FakeAdb : public QObject {
public:
    explicit FakeAdb(const QString &directory) : commands(directory + "/commands") {
        server.listen(QHostAddress::LocalHost);
        phone.listen(QHostAddress::LocalHost);
        pairing.listen(QHostAddress::LocalHost);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, this, [this, socket] { read(socket); });
            connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                if (video == socket)
                    video = nullptr;
                socket->deleteLater();
            });
        });
        QDir().mkpath(directory + "/bin");
        write(directory + "/bin/adb", "#!/bin/sh\necho \"$@\" >> '" + commands.toUtf8() + "'\n");
        QFile::setPermissions(directory + "/bin/adb", QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv("PATH", directory.toUtf8() + "/bin:" + path);
        qputenv("ANDROID_ADB_SERVER_PORT", QByteArray::number(server.serverPort()));
    }
    ~FakeAdb() override {
        qputenv("PATH", path);
        qunsetenv("ANDROID_ADB_SERVER_PORT");
    }

    QByteArray serial() const { return "127.0.0.1:" + QByteArray::number(phone.serverPort()); }

    const QByteArray path = qgetenv("PATH");
    const QString commands;
    QTcpServer server, phone, pairing;
    bool paired = true;
    QByteArray picture;
    // What was sent to the phone, and which services it was asked for.
    QByteArray pushed, control;
    QList<QByteArray> services;
    QPointer<QTcpSocket> video;
    // Where its server says what is copied there.
    QPointer<QTcpSocket> controls;

private:
    static QByteArray framed(const QByteArray &text) {
        return QByteArray::number(text.size(), 16).rightJustified(4, '0') + text;
    }
    void answer(QTcpSocket *socket, const char *status, const QByteArray &text) {
        socket->write(status + framed(text));
        socket->disconnectFromHost();
    }

    void read(QTcpSocket *socket) {
        while (socket->bytesAvailable() > 0) {
            const QByteArray service = socket->property("service").toByteArray();
            if (!service.isEmpty()) {
                serve(socket, service, socket->readAll());
                return;
            }
            const int length = socket->peek(4).toInt(nullptr, 16);
            if (socket->bytesAvailable() < 4 + length)
                return;
            socket->skip(4);
            ask(socket, socket->read(length));
        }
    }

    void ask(QTcpSocket *socket, const QByteArray &request) {
        if (request.startsWith("host:connect:")) {
            const QByteArray whom = request.mid(13);
            answer(socket, "OKAY", whom != serial() ? "failed to connect to '" + whom + "': Connection refused"
                                   : paired         ? "connected to " + whom
                                                    : "failed to connect to " + whom);
        } else if (request.startsWith("host:pair:")) {
            paired = request == "host:pair:123456:127.0.0.1:" + QByteArray::number(pairing.serverPort()) || paired;
            if (paired)
                answer(socket, "OKAY", "Successfully paired to a phone");
            else
                answer(socket, "FAIL", "Failed: Wrong password or connection was dropped.");
        } else if (request.startsWith("host:transport:")) {
            socket->write("OKAY");
        } else if (request.startsWith("host:")) {
            answer(socket, "OKAY", "done");
        } else {
            services << request;
            // The server there takes a moment to listen.
            if (request.startsWith("localabstract:") && !std::exchange(m_listening, true)) {
                answer(socket, "FAIL", "closed");
                return;
            }
            socket->write("OKAY");
            socket->setProperty("service", request);
            if (request.startsWith("localabstract:") && !video) {
                video = socket;
                socket->write(phoneHello(QSize(320, 240)) + phonePacket(picture, 1000, true));
            } else if (request.startsWith("localabstract:")) {
                controls = socket;
            } else if (request.startsWith("exec:head")) {
                pushed.clear();
            }
        }
    }

    void serve(QTcpSocket *socket, const QByteArray &service, const QByteArray &data) {
        if (service.startsWith("exec:head")) {
            pushed += data;
            if (pushed.size() == service.split(' ').value(2).toInt()) {
                socket->write("done\n");
                socket->disconnectFromHost();
            }
        } else if (service.startsWith("localabstract:")) {
            control += data;
        } else if (service.startsWith("exec:while")) {
            for (const QByteArray &line : data.split('\n'))
                if (!line.isEmpty())
                    socket->write(line.split(' ').first() + (line.contains(' ') ? " mWakefulness=Awake\n" : "\n"));
        }
    }

    bool m_listening = false;
};

// QTest types into widgets only; a QML window gets the keys one at a time.
void type(QWindow *window, const char *text) {
    for (const char *c = text; *c; ++c)
        QTest::keyClick(window, *c);
}

// A desktop's clipboard, without the desktop.
class FakeClipboard : public Clipboard {
public:
    bool isEmpty() const override { return clip.parts.isEmpty(); }
    QByteArray id() const override { return clip.id; }
    qint64 copiedAt() const override { return clip.copiedAt; }
    void read(std::function<void(const Clip &clip)> done) override {
        ++reads;
        QTimer::singleShot(0, this, [this, done = std::move(done), id = clip.id] {
            if (id == clip.id)
                done(clip);
        });
    }
    void put(const Clip &other) override {
        clip = other;
        puts << other;
    }
    void drop(const QByteArray &id) override {
        if (own().id == id)
            clear();
    }
    Clip own() const override { return !puts.isEmpty() && puts.last().id == clip.id ? clip : Clip(); }

    // A program copies something, this long ago.
    void copy(const QList<Clip::Part> &parts, bool secret = false, qint64 agoMs = 0) {
        clip = {Clip::newId(), parts, secret, QDateTime::currentMSecsSinceEpoch() - agoMs};
        emit changed();
    }
    void copy(const QByteArray &text, bool secret = false, qint64 agoMs = 0) {
        copy(QList<Clip::Part>{{Clip::kText, text}}, secret, agoMs);
    }
    void clear() {
        clip = {};
        emit changed();
    }

    Clip clip;
    // What came from elsewhere.
    QList<Clip> puts;
    int reads = 0;
};

// A computer's clipboard and what shares it.
struct Copies {
    FakeClipboard *board = new FakeClipboard;
    ClipboardShare share{std::unique_ptr<Clipboard>(board)};
};

// A window between two computers, as far as the clipboard goes.
class Wire {
public:
    Wire(Copies &one, const QString &oneName, Copies &other, const QString &otherName)
        : m_one(one), m_other(other),
          m_here(otherName, [this](const QByteArray &data, bool text) { pass(m_there, data, text); }),
          m_there(oneName, [this](const QByteArray &data, bool text) { pass(m_here, data, text); }) {
        m_one.share.add(&m_here);
        m_other.share.add(&m_there);
    }
    ~Wire() {
        m_one.share.remove(&m_here);
        m_other.share.remove(&m_there);
    }

    // The most of a clip that was under way at once.
    qsizetype most = 0;

private:
    void pass(ClipboardChannel &to, const QByteArray &data, bool text) {
        m_under += text ? 0 : data.size();
        most = std::max(most, m_under);
        QTimer::singleShot(0, &to, [this, &to, data, text] {
            m_under -= text ? 0 : data.size();
            to.arrived(data, text);
        });
    }

    Copies &m_one;
    Copies &m_other;
    qsizetype m_under = 0;
    ClipboardChannel m_here;
    ClipboardChannel m_there;
};

// Long enough for anything under way to come.
void settle() {
    QTest::qWait(30);
}

QByteArray noise(qsizetype size) {
    QByteArray data(size, '\0');
    QRandomGenerator::global()->fillRange(reinterpret_cast<quint32 *>(data.data()), size / 4);
    return data;
}

} // namespace

class TailviewTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        qmlRegisterType<RemoteInput>("Tailview", 1, 0, "RemoteInput");
        qmlRegisterType<RemotePicture>("Tailview", 1, 0, "RemotePicture");
    }

    void inputIsEncodedAsTheBrowserViewerSendsIt() {
        // web/input-sender.js: little-endian, positions scaled to 0..65535.
        QCOMPARE(protocol::pointerMove(0.5, 0.25, protocol::Shift, 7),
                 QByteArray::fromHex("01" "01" "0080" "0040" "07000000"));
        QCOMPARE(protocol::pointerButton(true, 2, 1.0, 0.0, 0, 9), QByteArray::fromHex("02" "00" "02" "ffff" "0000" "09000000"));
        QCOMPARE(protocol::key(true, "KeyA", protocol::Control), QByteArray::fromHex("05" "02" "00" "04") + "KeyA");
        QCOMPARE(protocol::wheel(0.5, 0.5, 0, 50, 0).size(), 15);
        // Linux key codes to DOM codes, the host's table run backwards.
        QCOMPARE(protocol::domCode(30), QByteArray("KeyA"));
        QCOMPARE(protocol::domCode(1), QByteArray("Escape"));
        QCOMPARE(protocol::domCode(125), QByteArray("MetaLeft"));
        QCOMPARE(protocol::domCode(100), QByteArray("AltRight"));
        QCOMPARE(protocol::modifierFor("ShiftRight"), uint8_t(protocol::Shift));
        QCOMPARE(protocol::modifierFor("KeyA"), uint8_t(0));
    }

    void inputCarriesWhenItHappened() {
        using Type = protocol::InputEvent::Type;
        const auto key = protocol::parse(protocol::key(true, "KeyA", 0, false, 123456u));
        QVERIFY(key && key->type == Type::KeyDown && key->code == "KeyA");
        QVERIFY(key->time == protocol::Time(123456u));
        const auto move = protocol::parse(protocol::pointerMove(0.5, 0.25, 0, 1, 0xfffffff0u));
        QVERIFY(move && move->type == Type::Move && qAbs(move->y - 0.25) < 0.001);
        QVERIFY(move->time == protocol::Time(0xfffffff0u));
        const auto button = protocol::parse(protocol::pointerButton(true, 2, 0.5, 0.5, 0, 2, 7u));
        QVERIFY(button && button->type == Type::ButtonDown && button->button == 2);
        QVERIFY(button->time == protocol::Time(7u));
        const auto wheel = protocol::parse(protocol::wheel(0.5, 0.5, 0, 50, 0, true, 9u));
        QVERIFY(wheel && wheel->type == Type::Wheel && wheel->notches && wheel->dy == 50);
        QVERIFY(wheel->time == protocol::Time(9u));
        // A viewer from before says nothing of when.
        const auto untimed = protocol::parse(protocol::key(false, "KeyA", 0));
        QVERIFY(untimed && untimed->type == Type::KeyUp && !untimed->time);
        QVERIFY(!protocol::parse(protocol::pointerMove(0.5, 0.5, 0, 1))->time);
        QVERIFY(!protocol::parse(protocol::wheel(0.5, 0.5, 0, 50, 0))->time);
    }

    void keysGoAsTheyComeAMillisecondApart() {
        using Type = protocol::InputEvent::Type;
        const auto event = [](Type type, protocol::Time time = {}) {
            protocol::InputEvent made;
            made.type = type;
            made.code = "KeyA";
            made.time = time;
            return made;
        };
        const int64_t at = 1000000000;
        {
            // Typed 50, 12 and 70 ms apart, they all came at once after a
            // stall: as they were typed, and 20 ms apart at most.
            InputPacing pacing;
            QCOMPARE(pacing.schedule(event(Type::KeyDown, 1000u), at), at);
            QCOMPARE(pacing.schedule(event(Type::KeyUp, 1050u), at), at + 20000);
            QCOMPARE(pacing.schedule(event(Type::KeyDown, 1062u), at), at + 32000);
            QCOMPARE(pacing.schedule(event(Type::KeyUp, 1132u), at), at + 52000);
            // One that comes later goes as it comes.
            QCOMPARE(pacing.schedule(event(Type::KeyUp, 1130u), at + 500000), at + 500000);
        }
        {
            // Without times the same; moves add nothing, and keep their place.
            InputPacing pacing;
            QCOMPARE(pacing.schedule(event(Type::Move), at), at);
            QCOMPARE(pacing.schedule(event(Type::ButtonDown), at), at);
            QCOMPARE(pacing.schedule(event(Type::Move), at), at);
            QCOMPARE(pacing.schedule(event(Type::KeyDown), at), at + 1000);
        }
        {
            // The pointer waits for the key before it to get through a
            // remapper, and a key behind the pointer for nothing more.
            for (const Type type : {Type::Move, Type::ButtonDown, Type::ButtonUp, Type::Wheel}) {
                InputPacing pacing;
                QCOMPARE(pacing.schedule(event(Type::KeyDown), at), at);
                QCOMPARE(pacing.schedule(event(type), at), at + 5000);
                QCOMPARE(pacing.schedule(event(Type::Move), at), at + 5000);
                QVERIFY(pacing.schedule(event(Type::KeyUp), at) <= at + 6000);
                QCOMPARE(pacing.schedule(event(type), at + 20000), at + 20000);
            }
        }
        {
            // A key moved a millisecond on moves nothing that comes after it
            // in time, whatever the viewer says of when it happened.
            InputPacing pacing;
            QCOMPARE(pacing.schedule(event(Type::KeyDown, 100u), at), at);
            QCOMPARE(pacing.schedule(event(Type::KeyDown, 100u), at), at + 1000);
            QCOMPARE(pacing.schedule(event(Type::Move), at + 40000), at + 40000);
            QCOMPARE(pacing.schedule(event(Type::Move, 400u), at + 300000), at + 300000);
            QCOMPARE(pacing.schedule(event(Type::KeyUp, 400u), at + 300000), at + 300000);
            QCOMPARE(pacing.schedule(event(Type::KeyUp, 0xfffffff0u), at + 300000), at + 301000);
        }

        // Twenty keys at once: the first goes now, the rest in order, a
        // millisecond apart at least as the desktop gets them.
        auto timed = std::make_shared<Timed>();
        PacedInput paced(std::make_unique<TimedInput>(timed));
        const int64_t now = PacedInput::nowUs();
        const auto code = [](int i) { return QByteArray("Key") + char('A' + i / 2); };
        for (int i = 0; i < 20; ++i) {
            protocol::InputEvent key = event(i % 2 ? Type::KeyUp : Type::KeyDown);
            key.code = code(i);
            paced.handle(key, now);
        }
        QCOMPARE(timed->events.size(), 1);
        QTRY_COMPARE(timed->events.size(), 20);
        // The sink reads the clock a moment after it is handed a key.
        const int64_t slack = 20;
        for (int i = 1; i < 20; ++i) {
            QCOMPARE(timed->events[i].code, code(i));
            QVERIFY2(timed->at[i] - timed->at[i - 1] >= 1000 - slack,
                     qPrintable(QString::number(timed->at[i] - timed->at[i - 1])));
        }
        const PacedInput::Numbers numbers = paced.takeNumbers();
        QCOMPARE(numbers.events, 20);
        QCOMPARE(numbers.paced, 19);
        QVERIFY(numbers.deepest >= 1);
        QCOMPARE(paced.takeNumbers().events, 0);

        // Letting go of everything drops what still waits.
        QTest::qWait(20);
        for (int i = 0; i < 5; ++i)
            paced.handle(event(i % 2 ? Type::KeyUp : Type::KeyDown), PacedInput::nowUs());
        QCOMPARE(timed->events.size(), 21);
        paced.releaseAll();
        QCOMPARE(timed->releases, 1);
        QTest::qWait(30);
        QCOMPARE(timed->events.size(), 21);

        // Alt+drag all at once: the button goes down a while after Alt did,
        // and Alt comes up after the button.
        const QList<Type> drag = {Type::KeyDown, Type::ButtonDown, Type::Move, Type::ButtonUp, Type::KeyUp};
        const int64_t together = PacedInput::nowUs();
        for (int i = 0; i < drag.size(); ++i) {
            protocol::InputEvent made = event(drag[i]);
            made.x = 0.1 * i;
            paced.handle(made, together);
        }
        QTRY_COMPARE(timed->events.size(), 21 + drag.size());
        for (int i = 0; i < drag.size(); ++i)
            QVERIFY(timed->events[21 + i].type == drag[i]);
        QVERIFY(timed->at[22] - timed->at[21] >= 5000 - slack);
    }

    void aLateKeyIsCaughtUpWith() {
        // Someone types a key every 60 ms, held for 35, and never stops. The
        // network stalls for 300 ms once: what was typed meanwhile comes at
        // the end of it, no key later than the stall made it, and a second
        // on every key goes as it comes again.
        using Type = protocol::InputEvent::Type;
        InputPacing pacing;
        const int64_t base = 1000000000;
        const int64_t stallFrom = base + 2000000, stallTo = stallFrom + 300000;
        int64_t before = 0;
        for (uint32_t ms = 0; ms < 10000; ms += 60) {
            for (const Type type : {Type::KeyDown, Type::KeyUp}) {
                protocol::InputEvent key;
                key.type = type;
                key.code = "KeyA";
                key.time = ms + (type == Type::KeyUp ? 35 : 0);
                const int64_t pressed = base + int64_t(*key.time) * 1000;
                const int64_t arrival = pressed >= stallFrom && pressed < stallTo ? stallTo : pressed;
                const int64_t at = pacing.schedule(key, arrival);
                QVERIFY2(at - pressed <= 300000, qPrintable(QString::number(at - pressed)));
                if (arrival == stallTo && before >= stallTo)
                    QVERIFY(at - before >= 20000);
                if (pressed > stallTo + 1000000)
                    QCOMPARE(at, arrival);
                before = at;
            }
        }
    }

    void inputThatComesOnTimeGoesOnTime() {
        // A minute of use as the viewer sends it: the pointer moving every
        // 8 ms and stopping, the move without a time the viewer adds 40 ms
        // after it stops, and shortcuts of three keys, held and let go. All
        // of it comes as quickly as the network carries it, give or take
        // 3 ms, so none of it should wait for anything but the millisecond
        // between keys.
        using Type = protocol::InputEvent::Type;
        const auto event = [](Type type, protocol::Time time, const QByteArray &code = {}) {
            protocol::InputEvent made;
            made.type = type;
            made.code = code;
            made.time = time;
            return made;
        };
        InputPacing pacing;
        const int64_t base = 1000000000;
        uint32_t ms = 5000;
        uint32_t seed = 1;
        const auto jitterUs = [&seed] {
            seed = seed * 1103515245u + 12345u;
            return int64_t((seed >> 8) % 3000);
        };
        int64_t worstUs = 0;
        int sent = 0;
        const auto send = [&](const protocol::InputEvent &made, uint32_t madeMs) {
            const int64_t arrival = base + int64_t(madeMs) * 1000 + 2000 + jitterUs();
            worstUs = std::max(worstUs, pacing.schedule(made, arrival) - arrival);
            ++sent;
        };
        while (ms < 65000) {
            for (int i = 0; i < 25; ++i, ms += 8)
                send(event(Type::Move, ms), ms);
            send(event(Type::Move, {}), ms + 40);
            ms += 300;
            const QList<QByteArray> chord = {"MetaLeft", "ShiftLeft", "Digit3"};
            for (const QByteArray &code : chord)
                send(event(Type::KeyDown, ms, code), ms);
            ms += 90;
            for (auto code = chord.rbegin(); code != chord.rend(); ++code)
                send(event(Type::KeyUp, ms, *code), ms);
            ms += 250;
        }
        QVERIFY(sent > 2000);
        QVERIFY2(worstUs <= 6000, qPrintable(QStringLiteral("held %1 ms").arg(worstUs / 1000.0)));
    }

    void aPointerAtRestLeavesTheDesktopsAlone() {
        // The desktop took its pointer to another window with the keys. A
        // viewer that says again where its own rests must not fetch it back.
        using Type = protocol::InputEvent::Type;
        const auto at = [](Type type, double x, double y, uint32_t sequence = 0) {
            protocol::InputEvent made;
            made.type = type;
            made.x = x;
            made.y = y;
            made.sequence = sequence;
            return made;
        };
        auto timed = std::make_shared<Timed>();
        PacedInput paced(std::make_unique<TimedInput>(timed));
        const auto send = [&](const protocol::InputEvent &event) {
            timed->events.clear();
            // The keys and buttons before are a while ago.
            QTest::qWait(3);
            paced.handle(event, PacedInput::nowUs());
        };
        QVERIFY(!paced.pointer());
        send(at(Type::Move, 0.25, 0.5, 1));
        QCOMPARE(timed->events.size(), 1);
        send(at(Type::Move, 0.25, 0.5, 2));
        QCOMPARE(timed->events.size(), 0);
        QVERIFY(paced.pointer() && paced.pointer()->sequence == 2);

        // A click or a scroll there goes to where the desktop's pointer is.
        for (const Type type : {Type::ButtonDown, Type::ButtonUp, Type::Wheel}) {
            send(at(type, 0.25, 0.5, 3));
            QCOMPARE(timed->events.size(), 1);
            QVERIFY(timed->events[0].type == type && !timed->events[0].hasPosition);
        }
        QCOMPARE(paced.pointer()->sequence, 3u);
        // One somewhere else goes there, and the next move from there counts.
        send(at(Type::ButtonDown, 0.75, 0.5, 4));
        QVERIFY(timed->events.size() == 1 && timed->events[0].hasPosition);
        send(at(Type::Move, 0.25, 0.5, 5));
        QCOMPARE(timed->events.size(), 1);

        // Another viewer moved it since. This one's still rests, which says
        // nothing, but a click means the place it is at.
        PacedInput other(std::make_unique<TimedInput>(std::make_shared<Timed>()));
        other.handle(at(Type::Move, 0.5, 0.5, 1), PacedInput::nowUs());
        QVERIFY(!paced.pointer());
        send(at(Type::Move, 0.25, 0.5, 6));
        QCOMPARE(timed->events.size(), 0);
        send(at(Type::ButtonDown, 0.25, 0.5, 7));
        QVERIFY(timed->events.size() == 1 && timed->events[0].hasPosition);
        QVERIFY(paced.pointer() && !other.pointer());
        send(at(Type::ButtonUp, 0.25, 0.5, 8));
        QVERIFY(timed->events.size() == 1 && !timed->events[0].hasPosition);
        // The same once the desktop took it off this viewer's screen.
        paced.pointerWentAway();
        QVERIFY(!paced.pointer());
        send(at(Type::Move, 0.25, 0.5, 9));
        QCOMPARE(timed->events.size(), 0);
        send(at(Type::Wheel, 0.25, 0.5));
        QVERIFY(timed->events.size() == 1 && timed->events[0].hasPosition);

        // The screen moved from under it: it goes back on the same spot.
        timed->events.clear();
        paced.placePointer();
        QVERIFY(timed->events.size() == 1 && timed->events[0].type == Type::Move && timed->events[0].x == 0.25);
    }

    void thePointersPlaceIsAskedForWhenItMayHaveMoved() {
        QTemporaryDir dir;
        FakeHyprland fake(dir.path());
        QVERIFY(fake.isListening());
        fake.answer = [](const QByteArray &request) -> QByteArray {
            return request.contains("cursorpos") ? QByteArray("{\"x\": 1700, \"y\": 40}")
                                                 : monitorsJson({"eDP-1", "TAILVIEW-1"});
        };
        Hyprland hyprland(dir.path());
        PointerWatch watch(&hyprland);
        QPointF pointer;
        QHash<QString, QRectF> screens;
        int looks = 0;
        QString focused;
        connect(&watch, &PointerWatch::seen, this,
                [&](const QPointF &at, const QHash<QString, QRectF> &all, const QString &keys) {
            pointer = at;
            screens = all;
            focused = keys;
            ++looks;
        });
        watch.start();
        QTRY_COMPARE(fake.listeners(), 1);
        QCOMPARE(looks, 0);

        // The keys went to another window; what doesn't matter asks nothing.
        fake.tell("windowtitle>>1");
        fake.tell("activewindowv2>>55d0");
        QTRY_COMPARE(looks, 1);
        QCOMPARE(pointer, QPointF(1700, 40));
        QCOMPARE(screens.value("eDP-1"), QRectF(0, 0, 1600, 1000));
        QCOMPARE(screens.value("TAILVIEW-1"), QRectF(1600, 0, 1280, 800));
        QCOMPARE(focused, QString("eDP-1"));
        fake.tell("windowtitle>>2");
        QTest::qWait(100);
        QCOMPARE(looks, 1);

        // A key may have moved it without a word.
        watch.keyPressed();
        QTRY_COMPARE(looks, 2);
    }

    void hiddenWindowsShowOnlyWhereSomeoneWatches_data() {
        QTest::addColumn<bool>("lua");
        QTest::newRow("Lua") << true;
        QTest::newRow("before Lua") << false;
    }

    void hiddenWindowsShowOnlyWhereSomeoneWatches() {
        QFETCH(bool, lua);
        QTemporaryDir dir;
        FakeHyprland fake(dir.path());
        QVERIFY(fake.isListening());
        // On the screen watched: one hidden by a rule, one by hand, one in the
        // open. On the other: one hidden by a rule.
        QMap<QByteArray, Coverable> windows{{"0xa1", {1, true, {}}}, {"0xa2", {1, false, true}},
                                            {"0xa3", {1, false, {}}}, {"0xb1", {0, true, {}}}};
        const QByteArray monitors = monitorsJson({"eDP-1", "TAILVIEW-1"});
        fake.answer = [&](const QByteArray &request) { return answerFor(windows, monitors, request); };
        Hyprland hyprland(dir.path());
        CoveredWindows covered(&hyprland);
        QStringList notes;
        connect(&covered, &CoveredWindows::note, this, [&](const QString &line) { notes << line; });
        const QString record = dir.path() + "/tailview-uncovered.json";
        covered.start(lua);
        QTRY_COMPARE(fake.listeners(), 1);
        // No one watches: nothing is asked, whatever happens.
        fake.tell("openwindow>>a1,1,app,Title");
        QTest::qWait(50);
        QVERIFY(fake.requests.isEmpty());

        covered.show({"TAILVIEW-1"});
        QTRY_VERIFY(!windows["0xa1"].hidden() && !windows["0xa2"].hidden());
        QTRY_COMPARE(notes.size(), 1);
        QVERIFY(notes[0].contains("app-0xa1") && notes[0].contains("app-0xa2") && !notes[0].contains("app-0xa3"));
        QVERIFY(windows["0xb1"].hidden());
        QVERIFY(!windows["0xa3"].set);
        QVERIFY(QFile::exists(record));

        // The config hides one again when its title changes.
        windows["0xa1"].set = true;
        fake.tell("windowtitlev2>>a1,Another title");
        QTRY_VERIFY(!windows["0xa1"].hidden());
        // A title elsewhere asks nothing.
        QVERIFY(hyprland.waitForIdle(1000));
        QTest::qWait(50);
        const qsizetype asked = fake.requests.size();
        fake.tell("windowtitlev2>>b1,Another title");
        QTest::qWait(50);
        QCOMPARE(fake.requests.size(), asked);

        // One comes to the screen, one leaves it, one opens on it.
        windows["0xb1"].monitor = 1;
        windows["0xa2"].monitor = 0;
        windows["0xc1"] = {1, true, {}};
        fake.tell("openwindow>>c1,7,app,Title");
        QTRY_VERIFY(!windows["0xb1"].hidden() && !windows["0xc1"].hidden());
        QVERIFY(windows["0xa2"].hidden());

        // The viewer leaves: each is hidden the way it was before.
        covered.show({});
        QVERIFY(hyprland.waitForIdle(1000));
        for (const char *window : {"0xa1", "0xb1", "0xc1"}) {
            QVERIFY2(windows[window].hidden(), window);
            QVERIFY2(!windows[window].set, window);
        }
        QCOMPARE(windows["0xa2"].set, std::optional<bool>(true));
        QVERIFY(!windows["0xa3"].hidden());
        QVERIFY(!QFile::exists(record));
    }

    void aHostThatDiedHasItsWindowsHiddenByTheNext() {
        QTemporaryDir dir;
        FakeHyprland fake(dir.path());
        QVERIFY(fake.isListening());
        QMap<QByteArray, Coverable> windows{{"0xa1", {0, true, {}}}, {"0xa2", {0, false, true}}};
        const QByteArray monitors = monitorsJson({"eDP-1", "HDMI-A-1"}, {{"HDMI-A-1", "eDP-1"}});
        fake.answer = [&](const QByteArray &request) { return answerFor(windows, monitors, request); };
        Hyprland hyprland(dir.path());
        {
            // Watching the one that mirrors shows what is on the one mirrored.
            CoveredWindows died(&hyprland);
            QSignalSpy noted(&died, &CoveredWindows::note);
            died.start(true);
            died.show({"HDMI-A-1"});
            QTRY_COMPARE(noted.size(), 1);
            QVERIFY(!windows["0xa1"].hidden() && !windows["0xa2"].hidden());
        }
        CoveredWindows covered(&hyprland);
        covered.start(true);
        QVERIFY(hyprland.waitForIdle(1000));
        QVERIFY(windows["0xa1"].hidden() && !windows["0xa1"].set);
        QCOMPARE(windows["0xa2"].set, std::optional<bool>(true));
        QVERIFY(!QFile::exists(dir.path() + "/tailview-uncovered.json"));
    }

    void aViewerLeavingInTheMiddleOfALookHidesThemAll() {
        QTemporaryDir dir;
        FakeHyprland fake(dir.path());
        QMap<QByteArray, Coverable> windows{{"0xa1", {0, true, {}}}};
        fake.answer = [&](const QByteArray &request) { return answerFor(windows, monitorsJson({"eDP-1"}), request); };
        Hyprland hyprland(dir.path());
        // Whichever answer the look is waiting for.
        for (int answers = 0; answers < 5; ++answers) {
            CoveredWindows covered(&hyprland);
            covered.start(true);
            const qsizetype before = fake.requests.size();
            covered.show({"eDP-1"});
            QTRY_VERIFY(fake.requests.size() >= before + std::min(answers, 4));
            covered.show({});
            QVERIFY(hyprland.waitForIdle(1000));
            QVERIFY2(windows["0xa1"].hidden() && !windows["0xa1"].set, qPrintable(QString::number(answers)));
        }
    }

    void theLinkSaysWhatIsWrong() {
        using Status = LinkWatch::Status;
        const auto beat = [](qint64 seq, qint64 frames = -1) {
            LinkWatch::Beat made;
            made.seq = seq;
            made.everyMs = 500;
            made.frames = frames;
            return made;
        };
        {
            // A host that never beats is never judged.
            LinkWatch watch;
            QVERIFY(!watch.active());
            QCOMPARE(watch.status(100000), Status::Fine);
            QVERIFY(!watch.givesUp(100000));
            // Beats on time: no word for two of them is a stall, for twelve
            // the viewer starts over.
            QCOMPARE(watch.beat(beat(1), 0, 0), qint64(-1));
            QCOMPARE(watch.beat(beat(2), 500, 0), qint64(500));
            QCOMPARE(watch.stallAfterMs(), 1000);
            QCOMPARE(watch.status(1400), Status::Fine);
            QCOMPARE(watch.status(1600), Status::Stalled);
            QVERIFY(!watch.givesUp(6400));
            QVERIFY(watch.givesUp(6500));
        }
        {
            // Beats that wander give them longer.
            LinkWatch watch;
            qint64 now = 0;
            for (int i = 0; i < 40; ++i)
                watch.beat(beat(i), now += i % 2 ? 200 : 800, 0);
            QVERIFY2(watch.jitterMs() > 200, qPrintable(QString::number(watch.jitterMs())));
            QVERIFY(watch.stallAfterMs() > 1800);
            QCOMPARE(watch.status(now + 1100), Status::Fine);
        }
        {
            // What the host says it is doing, the most telling first.
            LinkWatch watch;
            LinkWatch::Beat said = beat(1);
            said.locked = 1;
            said.screenOn = 0;
            watch.beat(said, 0, 0);
            QCOMPARE(watch.status(100), Status::Asleep);
            said.screenOn = 1;
            watch.beat(said, 500, 0);
            QCOMPARE(watch.status(600), Status::Locked);
            said.resizing = 1;
            watch.beat(said, 1000, 0);
            QCOMPARE(watch.status(1100), Status::Resizing);
            // Nothing heard for long outweighs what the last beat said.
            QCOMPARE(watch.status(3000), Status::Stalled);
            said.resizing = 0;
            said.locked = 0;
            said.keys = 0;
            // Not for a moment without the keys, as when they are on their way.
            watch.beat(said, 2500, 0);
            QCOMPARE(watch.status(2600), Status::Fine);
            watch.beat(said, 3000, 0);
            QCOMPARE(watch.status(3100), Status::KeysElsewhere);
            // Nor for a window no one types in, or did just now.
            watch.setTyping(false);
            QCOMPARE(watch.status(3100), Status::Fine);
            watch.beat(said, 3500, 0);
            watch.beat(said, 4000, 0);
            QCOMPARE(watch.status(4100), Status::Fine);
            watch.setTyping(true);
            QCOMPARE(watch.status(4100), Status::Fine);
            watch.beat(said, 4500, 0);
            QCOMPARE(watch.status(4600), Status::Fine);
            watch.beat(said, 5000, 0);
            QCOMPARE(watch.status(5100), Status::KeysElsewhere);
            said.keys = 1;
            watch.beat(said, 5500, 0);
            QCOMPARE(watch.status(5600), Status::Fine);
        }
        {
            // The host sends ten pictures a beat, and none show.
            LinkWatch watch;
            watch.beat(beat(1, 0), 0, 5);
            watch.beat(beat(2, 10), 500, 5);
            watch.beat(beat(3, 20), 1000, 5);
            QCOMPARE(watch.status(1100), Status::Fine);
            watch.beat(beat(4, 30), 1500, 5);
            QCOMPARE(watch.status(1600), Status::PictureLost);
            watch.video(6, 0, 0, 1700);
            QCOMPARE(watch.status(1700), Status::Fine);
        }
        {
            // A screen that holds still sends nothing, and loses nothing.
            LinkWatch watch;
            for (int i = 0; i < 10; ++i)
                watch.beat(beat(i, 3), i * 500, 1);
            QCOMPARE(watch.status(4600), Status::Fine);
        }
        {
            // One slow round trip is a blip; the middle of the last three is slowness.
            LinkWatch watch;
            watch.beat(beat(1), 0, 0);
            watch.roundTrip(20, 100);
            watch.roundTrip(22, 200);
            watch.roundTrip(21, 300);
            watch.roundTrip(400, 400);
            QCOMPARE(watch.bestRoundTripMs(), 20);
            QCOMPARE(watch.roundTripMs(), 22);
            QCOMPARE(watch.status(400), Status::Fine);
            watch.roundTrip(300, 450);
            QCOMPARE(watch.roundTripMs(), 300);
            QCOMPARE(watch.status(460), Status::Slow);
            // It stays up a while, so it doesn't blink.
            for (qint64 t = 500; t <= 3000; t += 500)
                watch.beat(beat(t / 500 + 1), t, 0);
            QCOMPARE(watch.status(3400), Status::Slow);
            watch.beat(beat(8), 3500, 0);
            QCOMPARE(watch.status(3500), Status::Fine);
        }
        {
            // Packets lost well past what this connection loses.
            LinkWatch watch;
            watch.beat(beat(1), 0, 0);
            watch.video(0, 0, 0, 0);
            watch.video(0, 100, 0, 250);
            QCOMPARE(watch.status(250), Status::Fine);
            watch.video(0, 200, 10, 500);
            QCOMPARE(watch.status(500), Status::Slow);
        }

        const auto read = LinkWatch::readBeat(QJsonObject{
            {"type", "beat"}, {"seq", 7}, {"every", 500}, {"frames", 30}, {"locked", true}, {"screenOn", false}});
        QVERIFY(read);
        QCOMPARE(read->seq, qint64(7));
        QCOMPARE(read->everyMs, 500);
        QCOMPARE(read->frames, qint64(30));
        QCOMPARE(read->sinceFrameMs, qint64(-1));
        QCOMPARE(read->locked, 1);
        QCOMPARE(read->screenOn, 0);
        QCOMPARE(read->resizing, -1);
        QCOMPARE(read->keys, -1);
        QVERIFY(!LinkWatch::readBeat(QJsonObject{{"type", "beat"}}));
        QVERIFY(!LinkWatch::readBeat(QJsonObject{{"type", "pong"}, {"every", 500}}));
    }

    void receiverReassemblesFragmentedFrames() {
        VideoReceiver receiver({VideoCodec::H264, 96, 97, 1});
        QList<EncodedFrame> frames;
        receiver.onFrame = [&](EncodedFrame &&frame) { frames << frame; };

        // An IDR slice in two FU-A fragments, then a one-packet P frame.
        receive(receiver, 96, 1, 1000, false, {0x7c, 0x85, 0x81, 2, 3});
        QVERIFY(frames.isEmpty());
        receive(receiver, 96, 2, 1000, true, {0x7c, 0x45, 4, 5, 6});
        receive(receiver, 96, 3, 4000, true, {0x41, 9});
        QCOMPARE(frames.size(), 2);
        QCOMPARE(bytes(frames[0].data), QByteArray::fromHex("00000001" "65" "810203040506"));
        QVERIFY(frames[0].keyframe);
        QCOMPARE(bytes(frames[1].data), QByteArray::fromHex("00000001" "4109"));
        QVERIFY(!frames[1].keyframe);
    }

    void receiverAsksAgainForALostPacket() {
        VideoReceiver receiver({VideoCodec::H264, 96, 97, 1});
        QList<EncodedFrame> frames;
        QList<QByteArray> rtcp;
        receiver.onFrame = [&](EncodedFrame &&frame) { frames << frame; };
        receiver.sendRtcp = [&](std::vector<uint8_t> &&packet) { rtcp << bytes(packet); };

        receive(receiver, 96, 10, 1000, false, {0x7c, 0x85, 0x81});
        receive(receiver, 96, 12, 1000, true, {0x7c, 0x45, 3}, 1000);
        receiver.poll(2000);
        // A generic NACK (RTPFB, FMT 1) for packet 11.
        const auto nack = std::find_if(rtcp.cbegin(), rtcp.cend(), [](const QByteArray &p) {
            return uint8_t(p[0]) == 0x81 && uint8_t(p[1]) == 205;
        });
        QVERIFY(nack != rtcp.cend());
        QCOMPARE(rtp::readU16(reinterpret_cast<const uint8_t *>(nack->constData()) + 12), uint16_t(11));
        QVERIFY(frames.isEmpty());

        // The retransmission: its own sequence, then the original's, then the payload.
        receive(receiver, 97, 500, 1000, false, {0x00, 0x0b, 0x7c, 0x05, 2}, 3000);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(bytes(frames[0].data), QByteArray::fromHex("00000001" "65" "810203"));
        QCOMPARE(receiver.stats().nacked, 1u);
        QCOMPARE(receiver.stats().recovered, 1u);
    }

    void receiverWaitsForAKeyframeAfterLoss() {
        VideoReceiver receiver({VideoCodec::H264, 96, -1, 1});
        QList<EncodedFrame> frames;
        QList<QByteArray> rtcp;
        receiver.onFrame = [&](EncodedFrame &&frame) { frames << frame; };
        receiver.sendRtcp = [&](std::vector<uint8_t> &&packet) { rtcp << bytes(packet); };

        receive(receiver, 96, 20, 1000, true, {0x65, 0x81});
        receive(receiver, 96, 21, 4000, false, {0x7c, 0x81, 1});
        receive(receiver, 96, 23, 4000, true, {0x7c, 0x41, 3});
        receive(receiver, 96, 24, 7000, true, {0x41, 4});
        QCOMPARE(frames.size(), 1);
        // Packet 22 never comes: the frames that need it are dropped, and a
        // picture loss indication (PSFB, FMT 1) asks for a keyframe.
        receiver.poll(500000);
        QVERIFY(std::any_of(rtcp.cbegin(), rtcp.cend(), [](const QByteArray &p) {
            return uint8_t(p[0]) == 0x81 && uint8_t(p[1]) == 206;
        }));
        QCOMPARE(receiver.stats().lost, 1u);
        QCOMPARE(frames.size(), 1);
        receive(receiver, 96, 25, 10000, true, {0x41, 5}, 510000);
        QCOMPARE(frames.size(), 1);
        receive(receiver, 96, 26, 13000, true, {0x65, 0x86}, 520000);
        QCOMPARE(frames.size(), 2);
        QVERIFY(frames[1].keyframe);
    }

    void receiverGetsPastABrokenKeyframe() {
        VideoReceiver receiver({VideoCodec::H264, 96, -1, 1});
        QList<EncodedFrame> frames;
        receiver.onFrame = [&](EncodedFrame &&frame) { frames << frame; };

        // The middle of a keyframe never comes, and the receiver gives up on it.
        receive(receiver, 96, 30, 1000, false, {0x7c, 0x85, 0x81});
        receive(receiver, 96, 32, 1000, true, {0x7c, 0x45, 3});
        receive(receiver, 96, 33, 4000, true, {0x41, 4});
        receiver.poll(500000);
        QCOMPARE(receiver.stats().lost, 1u);
        QVERIFY(frames.isEmpty());
        // The keyframe after it shows, and what follows that.
        receive(receiver, 96, 34, 7000, true, {0x65, 0x85}, 510000);
        receive(receiver, 96, 35, 10000, true, {0x41, 6}, 520000);
        QCOMPARE(frames.size(), 2);
        QVERIFY(frames[0].keyframe);
        QCOMPARE(bytes(frames[0].data), QByteArray::fromHex("00000001" "6585"));
    }

    void receiverOutlivesALongSilence() {
        // The network goes away for as long as this many packets take, before
        // and after the sequence numbers have started over from zero.
        for (int gone : {300, 3000, 5000, 20000, 40000, 60000}) {
            for (int beforeMs : {1000, 300000}) {
                LossyStream stream(1, 60000);
                stream.run(beforeMs, 0);
                QVERIFY(stream.sinceShownMs() < 50);
                stream.skip(gone);
                stream.run(1500, 0);
                QVERIFY2(stream.sinceShownMs() < 50,
                         qPrintable(QStringLiteral("%1 packets gone after %2 ms: nothing for %3 ms")
                                        .arg(gone).arg(beforeMs).arg(stream.sinceShownMs())));
                QVERIFY2(stream.wrong().isEmpty(), qPrintable(stream.wrong()));
            }
        }
    }

    void receiverAlwaysComesBack() {
        // Whatever a bad link does, the picture is back soon after it is good
        // again, and what shows is whole all along.
        for (quint32 seed = 1; seed <= 400; ++seed) {
            QRandomGenerator random(seed);
            LossyStream stream(seed, uint16_t(random.bounded(65536)));
            stream.run(500, 0);
            for (int burst = 0; burst < 6; ++burst) {
                const double loss = random.bounded(3) == 0 ? 1.0 : random.generateDouble() * 0.8;
                const int ms = random.bounded(20, 700);
                stream.run(ms, loss);
                stream.run(1500, 0);
                QVERIFY2(stream.sinceShownMs() < 100,
                         qPrintable(QStringLiteral("seed %1, burst %2 (%3 ms, %4% lost): nothing for %5 ms after it")
                                        .arg(seed).arg(burst).arg(ms).arg(loss * 100, 0, 'f', 0)
                                        .arg(stream.sinceShownMs())));
                QVERIFY2(stream.wrong().isEmpty(),
                         qPrintable(QStringLiteral("seed %1: %2").arg(seed).arg(stream.wrong())));
            }
        }
    }

    void receiverCatchesUpOnAStillScreen() {
        // The screen stops changing while the link is bad: the last picture
        // shows all the same once it is good, though none comes after it.
        for (quint32 seed = 1; seed <= 400; ++seed) {
            QRandomGenerator random(seed);
            LossyStream stream(seed, uint16_t(random.bounded(65536)));
            stream.run(500, 0);
            const double loss = random.generateDouble();
            stream.run(random.bounded(10, 300), loss);
            stream.holdStill(true);
            stream.run(random.bounded(0, 100), loss);
            stream.run(2000, 0);
            QVERIFY2(stream.upToDate(),
                     qPrintable(QStringLiteral("seed %1 (%2% lost): out of date for %3 ms")
                                    .arg(seed).arg(loss * 100, 0, 'f', 0).arg(stream.sinceShownMs())));
            QVERIFY2(stream.wrong().isEmpty(), qPrintable(stream.wrong()));
        }
    }

    void transportFeedbackReportsArrivals() {
        TransportFeedback feedback;
        feedback.received(10, 1000000);
        feedback.received(11, 1001000);
        feedback.received(13, 1003000);
        const auto packets = feedback.build(1, 2);
        QCOMPARE(packets.size(), size_t(1));
        const std::vector<uint8_t> &p = packets[0];
        // Version 2, FMT 15, transport feedback; padded to a whole word,
        // the last byte counting the padding.
        QCOMPARE(p[0] >> 6, 2);
        QCOMPARE(p[0] & 0x1f, 15);
        QCOMPARE(p[1], uint8_t(205));
        QCOMPARE((rtp::readU16(p.data() + 2) + 1) * 4, int(p.size()));
        if (p[0] & 0x20)
            QVERIFY(p.back() >= 1 && p.back() <= 3);
        QCOMPARE(rtp::readU16(p.data() + 12), uint16_t(10));
        QCOMPARE(rtp::readU16(p.data() + 14), uint16_t(4));
        QVERIFY(feedback.build(1, 2).empty());
    }

    void answerIsRead() {
        const Negotiated negotiated = readAnswer("v=0\r\n"
                                                 "m=video 9 UDP/TLS/RTP/SAVPF 98 99\r\n"
                                                 "a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
                                                 "a=rtpmap:98 H265/90000\r\n"
                                                 "a=rtpmap:99 rtx/90000\r\n"
                                                 "a=fmtp:99 apt=98\r\n"
                                                 "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n");
        QVERIFY(negotiated.ok);
        QVERIFY(negotiated.codec == VideoCodec::H265);
        QCOMPARE(negotiated.videoPayloadType, 98);
        QCOMPARE(negotiated.rtxPayloadType, 99);
        QCOMPARE(negotiated.transportCcId, 3);
    }

    void hostReadsWhatTheViewerSends() {
        using Type = protocol::InputEvent::Type;
        const auto move = protocol::parse(protocol::pointerMove(0.5, 0.25, 0, 7));
        QVERIFY(move && move->type == Type::Move);
        QVERIFY(qAbs(move->x - 0.5) < 0.001 && qAbs(move->y - 0.25) < 0.001);
        const auto press = protocol::parse(protocol::pointerButton(true, 2, 1.0, 0.0, 0, 9));
        QVERIFY(press && press->type == Type::ButtonDown && press->button == 2 && press->x == 1.0);
        const auto release = protocol::parse(protocol::pointerButton(false, 0, 0.1, 0.9, 0, 10));
        QVERIFY(release && release->type == Type::ButtonUp && release->button == 0);
        const auto notch = protocol::parse(protocol::wheel(0.5, 0.5, 0, 50, 0, true));
        QVERIFY(notch && notch->type == Type::Wheel && notch->notches && notch->hasPosition);
        QCOMPARE(notch->dy, 50.0f);
        const auto swipe = protocol::parse(protocol::wheel(0.5, 0.5, -3.5f, 0, 0));
        QVERIFY(swipe && !swipe->notches);
        QCOMPARE(swipe->dx, -3.5f);
        const auto key = protocol::parse(protocol::key(true, "KeyA", protocol::Control, true));
        QVERIFY(key && key->type == Type::KeyDown && key->repeat && key->code == "KeyA");
        const auto up = protocol::parse(protocol::key(false, "ShiftLeft", 0));
        QVERIFY(up && up->type == Type::KeyUp && !up->repeat);
        // Cut short, or of a kind no viewer sends: nothing.
        QVERIFY(!protocol::parse(QByteArray::fromHex("01" "00" "0080")));
        QVERIFY(!protocol::parse(QByteArray::fromHex("05" "00" "00" "09") + "Key"));
        QVERIFY(!protocol::parse(QByteArray::fromHex("7f")));
        QVERIFY(!protocol::parse({}));
        // Every key the viewer can name comes back as the same Linux key.
        int named = 0;
        for (quint32 code = 0; code < 0x300; ++code) {
            const QByteArray dom = protocol::domCode(code);
            if (dom.isEmpty())
                continue;
            ++named;
            QCOMPARE(protocol::evdevCode(dom), code);
        }
        QVERIFY(named > 100);
        QCOMPARE(protocol::evdevCode("NoSuchKey"), 0u);
    }

    void addressesGetTheHostsPort() {
        QCOMPARE(Backend::hostUrl("box"), QUrl("http://box:7450"));
        QCOMPARE(Backend::hostUrl(" 100.80.159.12 "), QUrl("http://100.80.159.12:7450"));
        QCOMPARE(Backend::hostUrl("http://box.tail.ts.net:9000/some/page"), QUrl("http://box.tail.ts.net:9000"));
        QVERIFY(!Backend::hostUrl("").isValid());
        QVERIFY(!Backend::hostUrl("two words").isValid());
        QVERIFY(!Backend::hostUrl("https://box").isValid());
        // An Android device's port is looked for.
        QCOMPARE(Backend::hostUrl("adb://phone"), QUrl("adb://phone"));
        QCOMPARE(Backend::hostUrl("adb://100.64.0.9:41859"), QUrl("adb://100.64.0.9:41859"));
    }

    void onlyThisAccountsDevicesGetIn() {
        QTemporaryDir dir;
        TailnetGuard guard(fakeTailscale(dir.path()), false);
        const auto ask = [&](const QString &address) {
            std::optional<bool> answer;
            guard.check(QHostAddress(address), [&](bool allowed) { answer = allowed; });
            [[maybe_unused]] const bool settled = QTest::qWaitFor([&] { return answer.has_value(); }, 5000);
            return answer;
        };
        QVERIFY(ask("100.64.0.1") == true);
        QVERIFY(ask("100.64.0.2") == false);
        QVERIFY(ask("100.64.0.9") == false);
        // Over IPv6 it is the same device, and tailscaled isn't asked again.
        QVERIFY(ask("::ffff:100.64.0.1") == true);
        QVERIFY(ask("127.0.0.1") == false);
        QCOMPARE(lines(dir.filePath("calls")), 4);

        TailnetGuard local("/nonexistent/tailscale", true);
        std::optional<bool> answer;
        local.check(QHostAddress::LocalHost, [&](bool allowed) { answer = allowed; });
        QVERIFY(answer.value_or(false));
        // Without tailscale, no one else.
        answer.reset();
        local.check(QHostAddress("100.64.0.1"), [&](bool allowed) { answer = allowed; });
        QTRY_VERIFY(answer.has_value());
        QVERIFY(!*answer);
    }

    void theCodecIsOneBothHave() {
        RtcSession session;
        QString error;
        const QString offer = session.createOffer(CodecChoice::Auto, &error);
        QVERIFY2(!offer.isEmpty(), qPrintable(error));
        QCOMPARE(offeredCodecs(offer), QStringList({"H265", "H264"}));
        const QStringList both{"H265", "H264"};
        QCOMPARE(chooseCodec(both, both, {}, {}), QString("H265"));
        QCOMPARE(chooseCodec(both, both, {}, "H264"), QString("H264"));
        QCOMPARE(chooseCodec(both, {"H264"}, {}, "H265"), QString("H264"));
        QCOMPARE(chooseCodec(both, {"H264"}, "H265", {}), QString());
        QCOMPARE(chooseCodec({"H264"}, both, "h264", {}), QString("H264"));
        QCOMPARE(chooseCodec({}, both, {}, {}), QString());
    }

    void aHostAddedByHandIsListedAndKept() {
        auto received = std::make_shared<Received>();
        HostServer server(loopback(true), testHooks(received));
        QVERIFY(server.listen(nullptr));
        QTemporaryDir dir;
        const QString settings = dir.filePath("tailview/hosts.conf");
        {
            Backend backend(settings, {});
            QVERIFY(backend.addHost("127.0.0.1:" + QString::number(server.port())));
            QTRY_COMPARE(backend.hosts()->count(), 2);
            QTRY_VERIFY(!backend.searching());
            // The main display comes first.
            HostModel *model = backend.hosts();
            QCOMPARE(model->data(model->index(0), HostModel::DisplayIdRole).toString(), QString("TEST-1"));
            QCOMPARE(model->data(model->index(0), HostModel::HostNameRole).toString(), QString("Den"));
            QCOMPARE(model->data(model->index(1), HostModel::DisplayIdRole).toString(), QString("TEST-2"));
        }
        Backend again(settings, {});
        QTRY_COMPARE(again.hosts()->count(), 2);
        again.removeHost(0);
        QCOMPARE(again.hosts()->count(), 0);
        Backend after(settings, {});
        QCOMPARE(after.hosts()->count(), 0);
    }

    void aHostThatTurnsYouAwaySaysWhy() {
        auto received = std::make_shared<Received>();
        HostServer server(loopback(false), testHooks(received));
        QVERIFY(server.listen(nullptr));
        QTemporaryDir dir;
        Backend backend(dir.filePath("hosts.conf"), {});
        QVERIFY(backend.addHost("127.0.0.1:" + QString::number(server.port())));
        QTRY_VERIFY(!backend.searching());
        HostModel *model = backend.hosts();
        QCOMPARE(model->count(), 1);
        QVERIFY(!model->data(model->index(0), HostModel::ReachableRole).toBool());
        QCOMPARE(model->data(model->index(0), HostModel::ErrorRole).toString(),
                 QString("This computer only shares its screen with its own Tailscale account."));
    }

    void aViewerWatchesAndWorksTheHost_data() {
        QTest::addColumn<int>("codec");
        QTest::newRow("H.264") << int(CodecChoice::H264);
        QTest::newRow("H.265") << int(CodecChoice::H265);
    }

    void aViewerWatchesAndWorksTheHost() {
        QFETCH(int, codec);
        auto received = std::make_shared<Received>();
        HostServer server(loopback(true), testHooks(received));
        QVERIFY(server.listen(nullptr));

        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        QSignalSpy ended(&connection, &Connection::ended);
        // The host says its pointer is in the picture once the input channel is open.
        QSignalSpy embedded(&connection, &Connection::cursorEmbeddedChanged);
        Connection::Options options;
        options.display = "TEST-1";
        options.codec = CodecChoice(codec);
        connection.start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        QVERIFY2(ended.isEmpty(), qPrintable(ended.value(0).value(0).toString()));
        QCOMPARE(connection.codecName(), codec == int(CodecChoice::H265) ? QString("H.265") : QString("H.264"));
        QCOMPARE(decoder.stats().size, QSize(320, 240));
        QCOMPARE(server.sessionCount(), 1);

        // Keys go in order on one channel, and a move with no button held on
        // the other. A send that is queued returns false, so the results
        // say nothing here.
        QTRY_COMPARE(embedded.count(), 1);
        QCOMPARE(embedded.value(0).value(0).toBool(), true);
        connection.sendInput(protocol::key(true, "KeyA", 0));
        connection.sendInput(protocol::key(false, "KeyA", 0));
        QTRY_COMPARE(received->events.size(), 2);
        connection.sendHover(protocol::pointerMove(0.25, 0.75, 0, 1));
        QTRY_COMPARE(received->events.size(), 3);
        using Type = protocol::InputEvent::Type;
        QVERIFY(received->events[0].type == Type::KeyDown && received->events[0].code == "KeyA");
        QVERIFY(received->events[1].type == Type::KeyUp);
        QVERIFY(received->events[2].type == Type::Move && qAbs(received->events[2].x - 0.25) < 0.001);

        // The desktop moves its pointer to the middle of the screen, which is
        // left of the layout's own middle: the viewer hears of it once, but
        // not so soon after a move of its own that it may still be on its way.
        QSignalSpy moved(&connection, &Connection::pointerMoved);
        const QHash<QString, QRectF> screens{{"TEST-1", QRectF(-320, 0, 320, 240)}};
        QTRY_VERIFY(server.pointerSeen({-240, 180}, screens));
        QTRY_VERIFY(server.pointerSeen({-160, 120}, screens));
        QVERIFY(server.pointerSeen({-160, 120}, screens));
        QTRY_COMPARE(moved.count(), 1);
        QCOMPARE(moved.value(0).value(0).toDouble(), 0.5);
        QCOMPARE(moved.value(0).value(1).toDouble(), 0.5);
        QCOMPARE(moved.value(0).value(2).toUInt(), 1u);
        connection.sendHover(protocol::pointerMove(0.75, 0.75, 0, 2));
        QTRY_COMPARE(received->events.size(), 4);
        QVERIFY(!server.pointerSeen({-160, 120}, screens));

        // Saying goodbye ends the session on the host at once.
        connection.stop();
        QTRY_COMPARE(server.sessionCount(), 0);
        QVERIFY(received->releases >= 1);
    }

    void whatIsCopiedHasOneTextHtmlAndPicture() {
        using Types = QList<QByteArray>;
        QCOMPARE(typesToTake({"TEXT", "STRING", "text/plain", "text/plain;charset=UTF-8", "text/html", "text/_moz_htmlinfo"}),
                 (Types{"text/plain;charset=UTF-8", "text/html"}));
        QCOMPARE(typesToTake({"image/bmp", "image/png", "image/jpeg"}), Types{"image/png"});
        QCOMPARE(typesToTake({"image/jpeg", "SAVE_TARGETS"}), Types{"image/jpeg"});
        QCOMPARE(typesToTake({"text/uri-list", "application/x-color"}), Types());

        Clip clip{Clip::newId(), {{Clip::kText, "héllo"}, {"image/png", QByteArray("\0\1\2", 3)}}, true, 1234567890123};
        QVERIFY(Clip::isId(clip.id));
        QVERIFY(!Clip::isId("../" + clip.id));
        const Clip same = Clip::unpacked(clip.packed());
        QCOMPARE(same.id, clip.id);
        QCOMPARE(same.parts.size(), 2);
        QCOMPARE(same.text(), QByteArray("héllo"));
        QCOMPARE(same.parts[1].data, clip.parts[1].data);
        QVERIFY(same.secret);
        QCOMPARE(same.copiedAt, clip.copiedAt);
        QVERIFY(Clip::unpacked(clip.packed().chopped(1)).parts.isEmpty());
        QVERIFY(Clip::unpacked({}).parts.isEmpty());
    }

    void theNewestCopyWinsEverywhere() {
        Copies desk, den, attic;
        desk.board->copy("old", false, 5000);
        den.board->copy("newer", false, 1000);
        Wire first(desk, "desk", den, "den");
        QTRY_COMPARE(desk.board->clip.text(), QByteArray("newer"));
        settle();
        QVERIFY(den.board->puts.isEmpty());

        // On to a third one, and from there all the way back, each time once.
        Wire second(den, "den", attic, "attic");
        QTRY_COMPARE(attic.board->clip.text(), QByteArray("newer"));
        settle();
        attic.board->copy("from the attic");
        QTRY_COMPARE(desk.board->clip.text(), QByteArray("from the attic"));
        settle();
        QCOMPARE(desk.board->puts.size(), 2);
        QCOMPARE(den.board->puts.size(), 1);
        QCOMPARE(attic.board->puts.size(), 1);

        // All three watching one another: what comes back around is known.
        Wire third(attic, "attic", desk, "desk");
        desk.board->copy("round");
        QTRY_COMPARE(attic.board->clip.text(), QByteArray("round"));
        QTRY_COMPARE(den.board->clip.text(), QByteArray("round"));
        settle();
        QCOMPARE(desk.board->puts.size(), 2);
        QCOMPARE(den.board->puts.size(), 2);
        QCOMPARE(attic.board->puts.size(), 2);

        // Many at once end with the last one everywhere.
        for (int i = 0; i < 50; ++i) {
            desk.board->copy("desk " + QByteArray::number(i));
            if (i % 7 == 0)
                QTest::qWait(1);
        }
        QTRY_COMPARE(attic.board->clip.text(), QByteArray("desk 49"));
        QTRY_COMPARE(den.board->clip.text(), QByteArray("desk 49"));
        settle();
        QCOMPARE(desk.board->puts.size(), 2);

        // A program that closes takes its copy along; the others keep theirs,
        // and don't push it back here.
        desk.board->clear();
        settle();
        QCOMPARE(attic.board->clip.text(), QByteArray("desk 49"));
        QVERIFY(desk.board->isEmpty());
    }

    void ofTwoCopiesAtOnceOneWinsOnBoth() {
        for (int round = 0; round < 20; ++round) {
            Copies desk, den;
            desk.board->copy("desk");
            den.board->copy("den");
            Wire wire(desk, "desk", den, "den");
            settle();
            QCOMPARE(desk.board->clip.text(), den.board->clip.text());
            desk.board->copy("desk again");
            den.board->copy("den again");
            settle();
            QCOMPARE(desk.board->clip.text(), den.board->clip.text());
            QVERIFY(desk.board->clip.text().endsWith("again"));
            // One copied while the other's is on its way is newer.
            den.board->copy({{"image/png", noise(1024 * 1024)}});
            QTest::qWait(3);
            desk.board->copy("last");
            QTRY_COMPARE(den.board->clip.text(), QByteArray("last"));
            settle();
            QCOMPARE(desk.board->clip.text(), QByteArray("last"));
        }
    }

    void twoWindowsOnOneComputerCopyOnce() {
        // Each window there is a program of its own.
        Copies desk, firstWindow, secondWindow;
        auto first = std::make_unique<Wire>(desk, "desk", firstWindow, "den");
        Wire second(desk, "desk", secondWindow, "den");
        desk.board->copy("once");
        QTRY_COMPARE(firstWindow.board->clip.text(), QByteArray("once"));
        settle();
        QCOMPARE(desk.board->reads, 1);
        QVERIFY(secondWindow.board->puts.isEmpty());
        // With the first one gone the other takes over.
        first.reset();
        QTRY_COMPARE(secondWindow.board->clip.text(), QByteArray("once"));
        desk.board->copy("twice");
        QTRY_COMPARE(secondWindow.board->clip.text(), QByteArray("twice"));
    }

    void aPasswordGoesWhenItIsTakenOff() {
        Copies desk, den, attic;
        auto first = std::make_unique<Wire>(desk, "desk", den, "den");
        Wire second(den, "den", attic, "attic");
        desk.board->copy("hunter2", true);
        QTRY_COMPARE(attic.board->clip.text(), QByteArray("hunter2"));
        QVERIFY(attic.board->clip.secret);
        QVERIFY(attic.share.toLeaveBehind().parts.isEmpty());
        desk.board->clear();
        QTRY_VERIFY(den.board->isEmpty());
        QTRY_VERIFY(attic.board->isEmpty());

        // Something copied meanwhile stays.
        desk.board->copy("hunter3", true);
        QTRY_COMPARE(den.board->clip.text(), QByteArray("hunter3"));
        settle();
        den.board->copy("mine");
        desk.board->clear();
        QTRY_COMPARE(desk.board->clip.text(), QByteArray("mine"));
        settle();
        QCOMPARE(den.board->clip.text(), QByteArray("mine"));
        QCOMPARE(desk.share.toLeaveBehind().text(), QByteArray("mine"));

        // Nobody could take it back once the connection is gone.
        desk.board->copy("hunter4", true);
        QTRY_COMPARE(attic.board->clip.text(), QByteArray("hunter4"));
        first.reset();
        QVERIFY(den.board->isEmpty());
        QTRY_VERIFY(attic.board->isEmpty());
        QCOMPARE(desk.board->clip.text(), QByteArray("hunter4"));
        // It comes again with the connection, as it is still there.
        first = std::make_unique<Wire>(desk, "desk", den, "den");
        QTRY_COMPARE(den.board->clip.text(), QByteArray("hunter4"));
    }

    void aLockedDesktopKeepsItsClipboard() {
        Copies desk, den;
        den.share.setLocked(true);
        den.board->copy("private");
        Wire wire(desk, "desk", den, "den");
        den.board->copy("private too");
        settle();
        QVERIFY(desk.board->isEmpty());
        QCOMPARE(den.board->reads, 0);
        den.share.setLocked(false);
        QTRY_COMPARE(desk.board->clip.text(), QByteArray("private too"));
    }

    void aBigPictureLeavesRoomForTheKeys() {
        Copies desk, den;
        Wire wire(desk, "desk", den, "den");
        const QByteArray picture = noise(5 * 1024 * 1024 + 17);
        desk.board->copy({{"text/html", "<img>"}, {"image/png", picture}});
        QTRY_COMPARE(den.board->puts.size(), 1);
        QVERIFY(den.board->clip.parts.value(1).data == picture);
        QVERIFY(wire.most <= ClipboardChannel::kAtMost + ClipboardChannel::kPiece);
        // One copied while another is on its way takes its place.
        desk.board->copy({{"image/png", picture}});
        QTest::qWait(1);
        desk.board->copy("text after all");
        QTRY_COMPARE(den.board->clip.text(), QByteArray("text after all"));
        settle();
        QCOMPARE(den.board->clip.text(), QByteArray("text after all"));
    }

    void aSlowLinkIsNotFilledWithAPicture() {
        // One that takes a megabyte a second, and 30 ms there and back.
        QElapsedTimer clock;
        clock.start();
        double freeAtMs = 0, longestMs = 0;
        qsizetype arrived = 0;
        ClipboardChannel *sender = nullptr;
        ClipboardChannel channel("den", [&](const QByteArray &data, bool text) {
            if (text)
                return;
            freeAtMs = std::max(freeAtMs, double(clock.elapsed())) + data.size() / 1000.0;
            longestMs = std::max(longestMs, freeAtMs - clock.elapsed());
            QTimer::singleShot(std::chrono::milliseconds(qint64(freeAtMs) - clock.elapsed() + 30), sender, [&, size = data.size()] {
                arrived += size;
                sender->arrived("{\"type\":\"got\"}", true);
            });
        });
        sender = &channel;
        const QByteArray picture = noise(1000 * 1000);
        channel.give({Clip::newId(), {{"image/png", picture}}});
        QTRY_COMPARE_WITH_TIMEOUT(arrived, picture.size(), 15000);
        // A key never waited behind more than a few pieces of it, and it still
        // went about as fast as it could.
        QVERIFY2(longestMs < 120, qPrintable(QString::number(longestMs)));
        QVERIFY2(clock.elapsed() < 4000, qPrintable(QString::number(clock.elapsed())));
        qInfo("waited %.0f ms at most, took %lld ms", longestMs, clock.elapsed());
    }

    void nonsenseOnTheClipboardChannelIsNoClip() {
        ClipboardChannel channel("den", [](const QByteArray &, bool) {});
        QSignalSpy given(&channel, &ClipboardLink::given);
        QSignalSpy told(&channel, &ClipboardLink::told);
        const QByteArray id = Clip::newId();
        const auto clip = [&](const QByteArray &type, const QByteArray &size) {
            channel.arrived("{\"type\":\"clip\",\"id\":\"" + id + "\",\"parts\":[{\"type\":\"" + type + "\",\"size\":" + size + "}]}", true);
        };
        clip("text/plain", "99999999999");
        channel.arrived("x", false);
        clip("text/plain", "-1");
        channel.arrived("x", false);
        clip("text/pl\\nain", "1");
        channel.arrived("x", false);
        clip("text/plain", "2");
        channel.arrived("too much", false);
        channel.arrived("xx", false);
        channel.arrived("not json", true);
        channel.arrived("{\"type\":\"have\",\"id\":\"no id\"}", true);
        QVERIFY(given.isEmpty() && told.isEmpty());
        clip("text/plain", "2");
        channel.arrived("o", false);
        channel.arrived("k", false);
        QCOMPARE(given.count(), 1);
    }

    void aViewerAndItsHostShareTheClipboard() {
        Copies here, there;
        there.board->copy("copied before");
        auto received = std::make_shared<Received>();
        HostServer::Hooks hooks = testHooks(received);
        hooks.clipboard = &there.share;
        HostServer server(loopback(true), hooks);
        QVERIFY(server.listen(nullptr));
        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        connection.shareClipboard(&here.share);
        Connection::Options options;
        options.display = "TEST-1";
        const QUrl url("http://127.0.0.1:" + QString::number(server.port()));
        connection.start(url, options);
        QTRY_COMPARE_WITH_TIMEOUT(here.board->clip.text(), QByteArray("copied before"), 15000);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);

        here.board->copy("grüße 你好 🎉");
        QTRY_COMPARE(there.board->clip.text(), QByteArray("grüße 你好 🎉"));
        const QByteArray picture = noise(8 * 1024 * 1024 + 3);
        there.board->copy({{"image/png", picture}});
        connection.sendInput(protocol::key(true, "KeyA", 0));
        QTRY_COMPARE(received->events.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(here.board->puts.size(), 2, 15000);
        QVERIFY(here.board->clip.parts.value(0).data == picture);
        QCOMPARE(there.board->puts.size(), 1);
        // None of that is taken for input.
        QCOMPARE(received->events.size(), 1);

        // What was copied while they were apart counts as well.
        connection.stop();
        QTRY_COMPARE(server.sessionCount(), 0);
        there.board->copy("apart");
        QTest::qWait(1000);
        here.board->copy("later");
        connection.start(url, options);
        QTRY_COMPARE_WITH_TIMEOUT(there.board->clip.text(), QByteArray("later"), 15000);
        QCOMPARE(here.board->clip.text(), QByteArray("later"));
    }

    void aHostWithoutAClipboardHearsNothingOfOne() {
        Copies here;
        auto received = std::make_shared<Received>();
        HostServer server(loopback(true), testHooks(received));
        QVERIFY(server.listen(nullptr));
        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        connection.shareClipboard(&here.share);
        here.board->copy("mine");
        Connection::Options options;
        options.display = "TEST-1";
        connection.start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        here.board->copy("still mine");
        settle();
        QCOMPARE(here.board->reads, 0);
        QVERIFY(received->events.isEmpty());
    }

    void aPacketOfSoundCarriesTheOneBefore() {
        const std::vector<uint8_t> before{1, 2, 3}, now{4, 5};
        std::vector<uint8_t> payload = rtp::redundant(111, now, before, 480);
        rtp::Packet packet;
        const auto read = [&] {
            packet.payload = payload.data();
            packet.payloadSize = payload.size();
            return rtp::blocks(packet);
        };
        QCOMPARE(int(payload[0]), 0x80 | 111);
        std::vector<rtp::Block> blocks = read();
        QCOMPARE(blocks.size(), size_t(2));
        QCOMPARE(int(blocks[0].payloadType), 111);
        QCOMPARE(blocks[0].ago, 480u);
        QCOMPARE(std::vector<uint8_t>(blocks[0].data, blocks[0].data + blocks[0].size), before);
        QCOMPARE(blocks[1].ago, 0u);
        QCOMPARE(std::vector<uint8_t>(blocks[1].data, blocks[1].data + blocks[1].size), now);
        // Cut short anywhere in what it carries, it is read as nothing.
        payload.resize(7);
        QVERIFY(read().empty());
        payload.resize(3);
        QVERIFY(read().empty());
        // The first one has none before it, nor one too long to say so.
        for (const std::vector<uint8_t> &none : {std::vector<uint8_t>(), std::vector<uint8_t>(1024)}) {
            payload = rtp::redundant(111, now, none, 480);
            blocks = read();
            QCOMPARE(blocks.size(), size_t(1));
            QCOMPARE(blocks[0].size, now.size());
        }
    }

    void soundIsWholeThoughPacketsAreLostAndLate() {
        SoundLine line;
        // Every fifth is lost, and the others take 1 to 21 ms.
        line.takes = [](int n) { return n % 5 == 4 ? int64_t(-1) : 1000 + int64_t(n) * 7919 % 20000; };
        line.run(10000000);
        QVERIFY2(line.sent > 990 && line.sent <= 1000, qPrintable(QString::number(line.sent)));
        QCOMPARE(line.receiver.stats().gaps, uint64_t(0));
        QVERIFY(line.receiver.stats().waitMs <= 40);
        // Past the wait before the first: the tone as it was, and nowhere a click.
        const Heard heard = listen(line.out, 4800);
        QVERIFY2(std::abs(heard.level - 0.3535) < 0.01, qPrintable(QString::number(heard.level)));
        QVERIFY2(std::abs(heard.pitch - kTone) < 3, qPrintable(QString::number(heard.pitch)));
        QVERIFY2(heard.step < 0.035, qPrintable(QString::number(heard.step)));
    }

    void soundWaitsLongerOnceANetworkStalls() {
        SoundLine line;
        // Every two seconds the network holds everything for 90 ms.
        line.takes = [](int n) { return 1000 + std::max(0, 90 - n % 200 * 10) * int64_t(1000); };
        line.run(3000000);
        const uint64_t first = line.receiver.stats().gaps;
        QVERIFY(first > 0);
        QVERIFY(line.receiver.stats().waitMs >= 90);
        line.run(20000000);
        QCOMPARE(line.receiver.stats().gaps, first);
        // Once it doesn't any more, the sound is back to being prompt.
        line.takes = [](int) { return 1000; };
        line.run(40000000);
        QCOMPARE(line.receiver.stats().waitMs, 10);
        QCOMPARE(line.receiver.stats().gaps, first);
    }

    void nothingGoesWhileNothingPlays() {
        SoundLine line;
        line.plays = [](int64_t us) { return us < 1000000 || (us >= 7000000 && us < 8000000); };
        line.run(1000000);
        const int playing = line.sent;
        line.run(6000000);
        // The end of the sound, a moment of silence, and no more.
        QCOMPARE(line.sent - playing, 20);
        QVERIFY(line.receiver.quiet(7000000));
        line.run(2000000);
        QCOMPARE(line.sent, 2 * playing + 40);
        QCOMPARE(line.receiver.stats().gaps, uint64_t(0));
        // Both sounds are there in whole, and as far apart as they were.
        std::vector<size_t> loud;
        for (size_t i = 0; i < line.out.size() / 2; ++i)
            if (std::abs(line.out[i * 2]) > 0.1f)
                loud.push_back(i);
        QVERIFY(!loud.empty());
        size_t gap = 0, resumed = 0;
        for (size_t i = 1; i < loud.size(); ++i)
            if (loud[i] - loud[i - 1] > gap) {
                gap = loud[i] - loud[i - 1];
                resumed = loud[i];
            }
        QVERIFY2(std::abs(double(gap) - 6 * 48000) < 1000, qPrintable(QString::number(gap)));
        QVERIFY(std::abs(double(loud.back() - resumed) - 48000) < 1000);
    }

    void soundKeepsUpWithAnotherClock_data() {
        QTest::addColumn<double>("second");
        QTest::newRow("faster") << 1e6 - 300;
        QTest::newRow("slower") << 1e6 + 300;
    }

    void soundKeepsUpWithAnotherClock() {
        QFETCH(double, second);
        SoundLine line;
        line.senderSecond = second;
        line.takes = [](int n) { return 1000 + int64_t(n) * 7919 % 5000; };
        line.run(60000000);
        QCOMPARE(line.receiver.stats().gaps, uint64_t(0));
        line.rates = line.reads = 0;
        line.run(60000000);
        QCOMPARE(line.receiver.stats().gaps, uint64_t(0));
        const double rate = line.rates / line.reads;
        QVERIFY2(std::abs(rate - 1e6 / second) < 0.0001, qPrintable(QString::number(rate, 'f', 6)));
        const Heard heard = listen(line.out, line.out.size() / 4);
        QVERIFY2(heard.step < 0.035, qPrintable(QString::number(heard.step)));
    }

    void aViewerHearsTheHost() {
        auto received = std::make_shared<Received>();
        auto playing = std::make_shared<Playing>();
        HostServer::Hooks hooks = testHooks(received);
        hooks.sound = [playing] { return std::make_unique<ToneSource>(playing); };
        HostServer server(loopback(true), hooks);
        QVERIFY(server.listen(nullptr));

        QNetworkAccessManager network;
        Connection::Options options;
        options.display = "TEST-1";
        const QUrl url("http://127.0.0.1:" + QString::number(server.port()));
        const auto recordOn = [](Connection &connection, const std::shared_ptr<Tape> &tape) {
            connection.setOutput([tape](SoundOutput::Read read, std::string *) {
                return std::make_unique<TapeOutput>(tape, std::move(read));
            });
        };
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        auto tape = std::make_shared<Tape>();
        recordOn(connection, tape);
        connection.start(url, options);
        QTRY_VERIFY_WITH_TIMEOUT(tape->samples.size() > 2 * 2 * 48000, 15000);
        QCOMPARE(connection.hasSound(), true);
        QCOMPARE(playing->starts.load(), 1);
        const Heard heard = listen(tape->samples, 24000);
        QVERIFY2(std::abs(heard.pitch - kTone) < 5, qPrintable(QString::number(heard.pitch)));
        QVERIFY2(std::abs(heard.level - 0.35) < 0.03, qPrintable(QString::number(heard.level)));

        // A second window on this computer shows the picture, and the sound
        // comes once; it takes over as the first one goes.
        VideoDecoder otherDecoder;
        Connection other(&network, &otherDecoder);
        auto otherTape = std::make_shared<Tape>();
        recordOn(other, otherTape);
        other.start(url, options);
        QTRY_COMPARE_WITH_TIMEOUT(other.state(), Connection::State::Streaming, 15000);
        QTest::qWait(300);
        QCOMPARE(other.stats().sound.packets, uint64_t(0));
        QCOMPARE(otherTape->made, 0);
        connection.stop();
        QCOMPARE(tape->playing, false);
        QTRY_VERIFY(otherTape->playing && other.stats().sound.packets > 50);
        QCOMPARE(playing->starts.load(), 1);

        // Turned off here, the computer has it back, and gives it again.
        QSignalSpy changed(&other, &Connection::soundChanged);
        other.setSoundHere(false);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(otherTape->playing, false);
        QTRY_COMPARE(playing->stops.load(), 1);
        other.setSoundHere(true);
        QTRY_COMPARE(playing->starts.load(), 2);
        QTRY_VERIFY(otherTape->playing);
        // One that breaks is started anew.
        playing->fail("the test says so");
        QTRY_COMPARE(playing->stops.load(), 2);
        QTRY_COMPARE_WITH_TIMEOUT(playing->starts.load(), 3, 8000);
        other.stop();
        QTRY_COMPARE(server.sessionCount(), 0);
        QTRY_COMPARE(playing->stops.load(), 3);
    }

    void soundThatCantPlayHereStaysThere() {
        auto playing = std::make_shared<Playing>();
        HostServer::Hooks hooks = testHooks(std::make_shared<Received>());
        hooks.sound = [playing] { return std::make_unique<ToneSource>(playing); };
        HostServer server(loopback(true), hooks);
        QVERIFY(server.listen(nullptr));
        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        int tries = 0;
        connection.setOutput([&tries](SoundOutput::Read, std::string *error) {
            ++tries;
            *error = "no speaker";
            return std::unique_ptr<SoundOutput>();
        });
        Connection::Options options;
        options.display = "TEST-1";
        connection.start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.soundHere(), false, 20000);
        QCOMPARE(tries, 5);
        QTRY_COMPARE(playing->stops.load(), 1);
    }

    void theKeysStayWithTheScreenThatStays() {
        // Two windows of one computer, each with a screen of its own there.
        auto received = std::make_shared<Received>();
        auto screens = std::make_shared<MadeScreens>();
        HostServer::Hooks hooks = screenHooks(received, screens);
        hooks.makeScreen = [screens](const ScreenSpec &spec, HostServer::Hooks::ScreenMade done) {
            screens->made << spec;
            const QString name = "TAILVIEW-" + QString::number(screens->made.size());
            QTimer::singleShot(0, [done, name] { done(name, {}); });
        };
        std::function<void()> gone;
        hooks.removeScreen = [&, screens](const QString &display, std::function<void()> done) {
            screens->removed << display;
            gone = done;
        };
        QStringList focused;
        hooks.focusDisplay = [&](const QString &display, std::function<void()> done) {
            focused << display;
            done();
        };
        HostServer server(loopback(true), hooks);
        QVERIFY(server.listen(nullptr));
        QNetworkAccessManager network;
        VideoDecoder decoders[3];
        std::vector<std::unique_ptr<Connection>> viewers;
        QSignalSpy sessions(&server, &HostServer::sessionsChanged);
        for (VideoDecoder &decoder : decoders) {
            viewers.push_back(std::make_unique<Connection>(&network, &decoder));
            Connection::Options options;
            options.screen = {QSize(640, 480), 1, 60};
            viewers.back()->start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
            QTRY_COMPARE_WITH_TIMEOUT(viewers.back()->state(), Connection::State::Streaming, 15000);
        }
        const QHash<QString, QRectF> places{{"DP-1", QRectF(0, 0, 640, 480)},
                                            {"TAILVIEW-1", QRectF(640, 0, 640, 480)},
                                            {"TAILVIEW-2", QRectF(1280, 0, 640, 480)},
                                            {"TAILVIEW-3", QRectF(1920, 0, 640, 480)}};
        const auto keysOn = [&](const char *display) { server.pointerSeen({10, 10}, places, display); };

        // The second has the keys as the first one's screen goes, and the
        // desktop puts its monitor in use for it.
        keysOn("TAILVIEW-2");
        viewers[0]->stop();
        QTRY_COMPARE(screens->removed, QStringList{"TAILVIEW-1"});
        keysOn("DP-1");
        QVERIFY(focused.isEmpty());
        gone();
        QCOMPARE(focused, QStringList{"TAILVIEW-2"});
        keysOn("TAILVIEW-2");

        // The window of the second closes, and the third gets the keys while
        // the screen still goes.
        viewers[1]->stop();
        QTRY_COMPARE(screens->removed.size(), 2);
        QTRY_COMPARE(server.sessionCount(), 1);
        viewers[2]->sendKeysHere();
        QTRY_COMPARE(focused.size(), 2);
        keysOn("DP-1");
        gone();
        QCOMPARE(focused.mid(1), (QStringList{"TAILVIEW-3", "TAILVIEW-3"}));

        // Whoever sits at the computer uses its monitor: it stays in use.
        keysOn("DP-1");
        viewers[2]->stop();
        QTRY_COMPARE(screens->removed.size(), 3);
        gone();
        QCOMPARE(focused.size(), 3);
    }

    void whatIsTypedGoesToTheScreenItsWindowShows() {
        // Two windows watch a screen each of the same computer, whose keys
        // are on one of them.
        auto received = std::make_shared<Received>();
        HostServer::Hooks hooks = testHooks(received);
        QStringList focused;
        std::function<void()> given;
        hooks.focusDisplay = [&](const QString &display, std::function<void()> done) {
            focused << display;
            given = done;
        };
        HostServer server(loopback(true), hooks);
        QVERIFY(server.listen(nullptr));
        QNetworkAccessManager network;
        VideoDecoder decoders[2];
        Connection first(&network, &decoders[0]);
        Connection second(&network, &decoders[1]);
        QSignalSpy open(&first, &Connection::cursorEmbeddedChanged);
        QSignalSpy alsoOpen(&second, &Connection::cursorEmbeddedChanged);
        Connection::Options options;
        const QUrl url("http://127.0.0.1:" + QString::number(server.port()));
        options.display = "TEST-1";
        first.start(url, options);
        options.display = "TEST-2";
        second.start(url, options);
        QTRY_COMPARE_WITH_TIMEOUT(first.state(), Connection::State::Streaming, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(second.state(), Connection::State::Streaming, 15000);
        QTRY_VERIFY(open.count() == 1 && alsoOpen.count() == 1);
        const QHash<QString, QRectF> screens{{"TEST-1", QRectF(0, 0, 320, 240)}, {"TEST-2", QRectF(320, 0, 640, 480)}};
        const auto keysOn = [&](const char *display) { server.pointerSeen({10, 10}, screens, display); };
        const auto type = [](Connection &viewer, const char *code) {
            viewer.sendInput(protocol::key(true, code, 0));
            viewer.sendInput(protocol::key(false, code, 0));
        };

        // The first types while the keys are on the other's screen: they go
        // to its own before its key does.
        keysOn("TEST-2");
        type(first, "KeyA");
        QTRY_COMPARE(focused, QStringList{"TEST-1"});
        QVERIFY(received->events.isEmpty());
        keysOn("TEST-1");
        given();
        QTRY_COMPARE(received->events.size(), 2);
        // Its next keys go straight on, and so do they after a shortcut that
        // took the keys to the other screen, of which it hears.
        type(first, "KeyB");
        QTRY_COMPARE(received->events.size(), 4);
        keysOn("TEST-2");
        type(first, "KeyC");
        QTRY_COMPARE(received->events.size(), 6);
        QCOMPARE(focused.size(), 1);
        QTRY_COMPARE(first.link(), LinkWatch::Status::KeysElsewhere);
        QCOMPARE(second.link(), LinkWatch::Status::Fine);
        // Its window gets the keys on its own desktop again: so does its screen.
        first.sendKeysHere();
        QTRY_COMPARE(focused, (QStringList{"TEST-1", "TEST-1"}));
        keysOn("TEST-1");
        given();
        QTRY_COMPARE(first.link(), LinkWatch::Status::Fine);

        // The pointer of the second went to its screen, and the keys along.
        second.sendInput(protocol::pointerMove(0.5, 0.5, 0, 1));
        QTRY_COMPARE(received->events.size(), 7);
        keysOn("TEST-2");
        type(second, "KeyD");
        QTRY_COMPARE(received->events.size(), 9);
        QCOMPARE(focused.size(), 2);
        // Now the first types, and the desktop never says it is done.
        type(first, "KeyE");
        QTRY_COMPARE(focused.size(), 3);
        QCOMPARE(received->events.size(), 9);
        QTRY_COMPARE(received->events.size(), 11);
        QCOMPARE(received->events[9].code, QByteArray("KeyE"));

        // A screen that mirrors another has nowhere to put them.
        server.pointerSeen({10, 10}, {{"TEST-1", QRectF(0, 0, 320, 240)}}, "TEST-1");
        type(second, "KeyF");
        QTRY_COMPARE(received->events.size(), 13);
        QCOMPARE(focused.size(), 3);
        QTRY_COMPARE(second.link(), LinkWatch::Status::Fine);
        first.stop();
        second.stop();
        QTRY_COMPARE(server.sessionCount(), 0);
    }

    void whatTheVideoAsksForReachesTheHost() {
        // The requests for lost packets and for a fresh picture go back beside
        // the video: when they get lost on the way, so does every picture
        // after the first lost packet.
        HostServer server(loopback(true), testHooks(std::make_shared<Received>()));
        QVERIFY(server.listen(nullptr));
        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        Connection::Options options;
        options.display = "TEST-1";
        connection.start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        // The host's encoder makes no keyframe but the first unasked.
        QTest::qWait(300);
        QCOMPARE(connection.session()->stats().video.keyframes, 1u);
        connection.session()->requestKeyframe();
        QTRY_COMPARE(connection.session()->stats().video.keyframes, 2u);
        connection.stop();
    }

    void aSessionWhosePicturesStayLostStartsOver() {
        // The host says it sends pictures, and none show, whatever is asked
        // for: the viewer starts over by itself, and the picture is back.
        auto sources = std::make_shared<int>(0);
        HostServer::Hooks hooks = testHooks(std::make_shared<Received>());
        hooks.source = [sources](const StreamRequest &request) -> std::unique_ptr<VideoSource> {
            return ++*sources == 1 ? std::make_unique<PatternSource>(request, nullptr, 30)
                                   : std::make_unique<PatternSource>(request);
        };
        HostServer server(loopback(true), hooks);
        QVERIFY(server.listen(nullptr));
        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        QSignalSpy ended(&connection, &Connection::ended);
        Connection::Options options;
        options.display = "TEST-1";
        options.codec = CodecChoice::H264;
        connection.start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(connection.link(), LinkWatch::Status::PictureLost, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Reconnecting, 7000);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        QCOMPARE(*sources, 2);
        const quint64 shown = decoder.stats().decoded;
        QTRY_VERIFY(decoder.stats().decoded > shown + 10);
        QCOMPARE(connection.link(), LinkWatch::Status::Fine);
        QVERIFY2(ended.isEmpty(), qPrintable(ended.value(0).value(0).toString()));
        connection.stop();
    }

    void aSessionOutlastsItsHostRestarting() {
        // Longer than a viewer who never got in would keep asking.
        const HostServer::Hooks hooks = testHooks(std::make_shared<Received>());
        auto server = std::make_unique<HostServer>(loopback(true), hooks);
        QVERIFY(server->listen(nullptr));
        HostServer::Options again = loopback(true);
        again.port = server->port();
        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        QSignalSpy ended(&connection, &Connection::ended);
        Connection::Options options;
        options.display = "TEST-1";
        options.codec = CodecChoice::H264;
        connection.start(QUrl("http://127.0.0.1:" + QString::number(again.port)), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        server.reset();
        QTest::qWait(8000);
        QCOMPARE(connection.state(), Connection::State::Reconnecting);
        // Back up, but still finding out what it encodes: the viewer waits.
        HostServer::Hooks early = hooks;
        early.codecs.clear();
        server = std::make_unique<HostServer>(again, early);
        QVERIFY(server->listen(nullptr));
        QTest::qWait(2500);
        QCOMPARE(connection.state(), Connection::State::Reconnecting);
        server->setCodecs(hooks.codecs, {});
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 10000);
        QVERIFY2(ended.isEmpty(), qPrintable(ended.value(0).value(0).toString()));
        connection.stop();
    }

    void theHostsBeatsReachTheViewer() {
        auto received = std::make_shared<Received>();
        auto locked = std::make_shared<std::atomic<int>>(0);
        HostServer::Hooks hooks = testHooks(received);
        hooks.desktopState = [locked](const QString &) { return DesktopState{locked->load(), 1}; };
        HostServer server(loopback(true), hooks);
        QVERIFY(server.listen(nullptr));

        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        Connection::Options options;
        options.display = "TEST-1";
        connection.start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);

        // The host beats as often as it says, and answers pings.
        QTRY_VERIFY(connection.watch().active());
        QCOMPARE(connection.watch().lastBeat().everyMs, HostSession::kBeatMs);
        QTRY_VERIFY(connection.watch().roundTripMs() >= 0);
        QCOMPARE(connection.link(), LinkWatch::Status::Fine);
        // The host's desktop locks, and unlocks: the viewer hears of both.
        locked->store(1);
        QTRY_COMPARE(connection.link(), LinkWatch::Status::Locked);
        locked->store(0);
        QTRY_COMPARE(connection.link(), LinkWatch::Status::Fine);

        // When a key was typed goes all the way to the desktop.
        connection.sendInput(protocol::key(true, "KeyA", 0, false, 4242u));
        QTRY_COMPARE(received->events.size(), 1);
        QVERIFY(received->events[0].time == protocol::Time(4242u));

        connection.stop();
        QTRY_COMPARE(server.sessionCount(), 0);
    }

    void aPictureShowsInItsOwnColors() {
        // Drawn however this platform draws windows: with OpenGL on a real
        // display (QT_QPA_PLATFORM=wayland), and without it offscreen.
        QQuickWindow window;
        window.resize(200, 100);
        RemotePicture screen(window.contentItem());
        screen.setSize({200, 100});
        QSignalSpy sized(&screen, &RemotePicture::sourceSizeChanged);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        // Red on the left and gray on the right, as BT.709 and BT.601 have
        // them, with three planes and with two.
        const auto picture = [](AVPixelFormat format, AVColorSpace space, int redY, int redU, int redV) {
            AVFrame *frame = av_frame_alloc();
            frame->format = format;
            frame->width = 100;
            frame->height = 50;
            frame->colorspace = space;
            frame->color_range = AVCOL_RANGE_MPEG;
            av_frame_get_buffer(frame, 0);
            for (int y = 0; y < 50; ++y)
                for (int x = 0; x < 100; ++x)
                    frame->data[0][y * frame->linesize[0] + x] = uint8_t(x < 50 ? redY : 126);
            for (int y = 0; y < 25; ++y) {
                for (int x = 0; x < 50; ++x) {
                    const auto u = uint8_t(x < 25 ? redU : 128), v = uint8_t(x < 25 ? redV : 128);
                    if (format == AV_PIX_FMT_NV12) {
                        frame->data[1][y * frame->linesize[1] + 2 * x] = u;
                        frame->data[1][y * frame->linesize[1] + 2 * x + 1] = v;
                    } else {
                        frame->data[1][y * frame->linesize[1] + x] = u;
                        frame->data[2][y * frame->linesize[2] + x] = v;
                    }
                }
            }
            auto made = std::make_shared<const Picture>(frame);
            av_frame_free(&frame);
            return made;
        };
        const auto near = [](QColor color, int red, int green, int blue) {
            return qAbs(color.red() - red) <= 3 && qAbs(color.green() - green) <= 3 && qAbs(color.blue() - blue) <= 3;
        };
        for (const PicturePointer &shown : {picture(AV_PIX_FMT_YUV420P, AVCOL_SPC_BT709, 63, 102, 240),
                                            picture(AV_PIX_FMT_NV12, AVCOL_SPC_BT709, 63, 102, 240),
                                            picture(AV_PIX_FMT_NV12, AVCOL_SPC_SMPTE170M, 81, 90, 240)}) {
            screen.show(shown);
            const QImage image = window.grabWindow();
            // A desktop may make the window another size, not the picture.
            const double ratio = double(image.width()) / window.width();
            QVERIFY(near(image.pixelColor(int(50 * ratio), int(50 * ratio)), 255, 0, 0));
            QVERIFY(near(image.pixelColor(int(150 * ratio), int(50 * ratio)), 128, 128, 128));
        }
        QCOMPARE(screen.sourceSize(), QSize(100, 50));
        QCOMPARE(sized.count(), 1);

        // Nothing is left of it once there is no picture.
        screen.show(nullptr);
        QCOMPARE(sized.count(), 2);
        QVERIFY(near(window.grabWindow().pixelColor(50, 50), 255, 255, 255));
    }

    void aScreenIsMadeAsNearTheWindowAsItCanBe() {
        const auto fitted = [](QSize pixels, double scale, QSize limit = {}) {
            return ScreenSpec::fitted({pixels, scale, 60}, limit);
        };
        // Whole logical pixels at its scale, and even pixels, and never more
        // than the window has.
        QCOMPARE(fitted({2021, 1250}, 1.6).pixels, QSize(2016, 1248));
        QCOMPARE(fitted({2021, 1250}, 1.6).logicalSize(), QSize(1260, 780));
        QCOMPARE(fitted({1367, 769}, 1).pixels, QSize(1366, 768));
        QCOMPARE(fitted({1920, 1080}, 1.25).pixels, QSize(1920, 1080));
        QCOMPARE(fitted({1601, 1001}, 1.25).pixels, QSize(1600, 1000));
        // A scale between Wayland's 120ths is taken to the nearest.
        QCOMPARE(fitted({1920, 1080}, 1.2501).scale, 1.25);
        // Too big for the encoder: the scale gives, so the layout stays.
        const ScreenSpec big = fitted({5120, 2880}, 2, {4096, 4096});
        QCOMPARE(big.pixels, QSize(4096, 2304));
        QCOMPARE(big.scale, 1.6);
        QCOMPARE(big.logicalSize(), QSize(2560, 1440));
        QCOMPARE(big.refreshRate, 60.0);
        QVERIFY(!fitted({0, 1080}, 1).isValid());
        QVERIFY(!fitted({4, 4}, 1.25).isValid());
        // Both sides speak of it in JSON.
        QCOMPARE(ScreenSpec::fromJson(big.toJson()), big);
        QVERIFY(!ScreenSpec::fromJson({{"width", 800}}).isValid());
        QVERIFY(!ScreenSpec::fromJson({{"width", 800}, {"height", 600}, {"scale", -1}}).isValid());
    }

    void screensWantedAtOnceAreMadeInTurn() {
        // Two viewers come back in the same moment, as after the host starts
        // again: each gets a screen of its own, at its own size.
        QTemporaryDir hypr, drm;
        FakeHyprland fake(hypr.path());
        QVERIFY(fake.isListening());
        QStringList outputs{"FALLBACK"};
        QHash<QString, QByteArray> rules;
        QHash<QString, QByteArray> madeWith;
        fake.answer = [&](const QByteArray &request) -> QByteArray {
            if (request.startsWith("j/monitors"))
                return monitorsJson(outputs);
            if (request == "j/clients")
                return "[]";
            if (request.startsWith("eval hl.monitor({ output = \"TAILVIEW-"))
                rules.insert(QString::fromUtf8(request.mid(qstrlen("eval hl.monitor({ output = \""), 10)), request);
            if (request.startsWith("output create headless ")) {
                const QString name = QString::fromUtf8(request.mid(qstrlen("output create headless ")));
                if (outputs.contains(name))
                    return "Name already taken";
                outputs << name;
                madeWith.insert(name, rules.value(name));
            }
            if (request.startsWith("output remove "))
                outputs.removeAll(QString::fromUtf8(request.mid(qstrlen("output remove "))));
            return "ok";
        };
        Hyprland hyprland(hypr.path());
        VirtualScreens screens(&hyprland, drm.path());
        bool started = false;
        screens.start([&](const QString &) { started = true; });
        QTRY_VERIFY(started);

        QStringList made, errors;
        const auto note = [&](const QString &output, const QString &error) {
            made << output;
            errors << error;
        };
        screens.create({QSize(1600, 1000), 1.25, 60}, note);
        screens.create({QSize(1280, 800), 1, 60}, note);
        QTRY_COMPARE(made, (QStringList{"TAILVIEW-1", "TAILVIEW-2"}));
        QCOMPARE(errors, (QStringList{QString(), QString()}));
        QVERIFY(madeWith.value("TAILVIEW-1").contains("1600x1000"));
        QVERIFY(madeWith.value("TAILVIEW-2").contains("1280x800"));

        // One wanted while another goes waits for it, and takes its name.
        screens.remove("TAILVIEW-1");
        screens.create({QSize(1440, 900), 1, 60}, note);
        QTRY_COMPARE(made.size(), 3);
        QCOMPARE(made.last(), QString("TAILVIEW-1"));
        QVERIFY(madeWith.value("TAILVIEW-1").contains("1440x900"));
    }

    void aScreenMadeForAViewerIsMirroredHere() {
        QTemporaryDir hypr;
        QTemporaryDir drm;
        // eDP-1 is a connector of this computer's; FALLBACK isn't; and a host
        // before this one left TAILVIEW-1 behind, with eDP-1 mirroring it.
        QVERIFY(write(drm.filePath("card1-eDP-1"), {}));
        QStringList outputs{"eDP-1", "FALLBACK", "TAILVIEW-1"};
        QHash<QString, QString> mirrors{{"eDP-1", "TAILVIEW-1"}};
        QHash<QString, QPoint> at{{"eDP-1", QPoint(1600, 0)}};
        QString windowsOn = "TAILVIEW-1";
        // Hyprland applies a monitor's rule on its next frame: here, by the
        // second time it is asked for its monitors after.
        int mirrorIn = 0;
        int restoreIn = 0;
        // Hyprland has no monitor in use once one goes that every other
        // mirrors, and goes down if a workspace comes to front then.
        bool lostTrack = false;
        FakeHyprland fake(hypr.path());
        QVERIFY(fake.isListening());
        fake.answer = [&](const QByteArray &request) -> QByteArray {
            if (request == "j/monitors all" && mirrorIn > 0 && --mirrorIn == 0) {
                // A monitor that mirrors goes where the screen is, and its
                // workspaces go to the screen.
                mirrors.insert("eDP-1", "TAILVIEW-1");
                at.insert("eDP-1", QPoint(1600, 0));
                windowsOn = "TAILVIEW-1";
            }
            if (request == "j/monitors all" && restoreIn > 0 && --restoreIn == 0) {
                mirrors.clear();
                at.clear();
            }
            if (request == "j/monitors all" || request == "j/monitors")
                return monitorsJson(outputs, mirrors, at);
            if (request == "j/clients")
                return clientsJson(outputs.indexOf(windowsOn), QJsonObject{{"id", 7}, {"name", "7"}});
            // A quarter of the way across the screen made, and down it.
            if (request == "j/cursorpos")
                return R"({"x":1920,"y":200})";
            if (request.startsWith("eval __tailview = __tailview or {}"))
                mirrorIn = 2;
            if (request.startsWith("eval if __tailview then"))
                restoreIn = 2;
            if (request.startsWith("output create headless "))
                outputs << QString::fromUtf8(request.mid(qstrlen("output create headless ")));
            // A screen's workspaces go to the monitor in use when it goes.
            if (request.startsWith("output remove ")) {
                const QString gone = QString::fromUtf8(request.mid(qstrlen("output remove ")));
                lostTrack = lostTrack || mirrors.values().contains(gone);
                outputs.removeAll(gone);
                if (windowsOn == gone)
                    windowsOn = "eDP-1";
            }
            return "ok";
        };
        Hyprland hyprland(hypr.path());
        VirtualScreens screens(&hyprland, drm.path());
        QString error = "not yet";
        screens.start([&](const QString &why) { error = why; });
        QTRY_COMPARE(error, QString());
        QCOMPARE(outputs, (QStringList{"eDP-1", "FALLBACK"}));
        // What a host before had mirrored gets its own settings back, and
        // then the screen goes.
        QCOMPARE(fake.requests.size(), 5);
        QCOMPARE(fake.requests[0], QByteArray("eval __tailview = __tailview"));
        QVERIFY(fake.requests[1].startsWith("eval if __tailview then"));
        QCOMPARE(fake.requests.mid(2),
                 (QList<QByteArray>{"j/monitors all", "j/monitors all", "output remove TAILVIEW-1"}));
        QVERIFY(!lostTrack);
        QCOMPARE(windowsOn, QString("eDP-1"));

        // The first screen is made at its size, and this computer's own
        // monitor mirrors it.
        fake.requests.clear();
        QString made;
        screens.create({QSize(1600, 1000), 1.25, 60}, [&](const QString &output, const QString &why) {
            made = output;
            error = why;
        });
        QTRY_COMPARE(made, QString("TAILVIEW-1"));
        QCOMPARE(error, QString());
        QCOMPARE(fake.requests.size(), 10);
        QCOMPARE(fake.requests.mid(0, 2), (QList<QByteArray>{"j/monitors all", "j/clients"}));
        QCOMPARE(fake.requests[2], QByteArray("eval hl.monitor({ output = \"TAILVIEW-1\", mode = \"1600x1000@60.000\", "
                                              "position = \"auto\", scale = 1.25 })"));
        QCOMPARE(fake.requests[3], QByteArray("output create headless TAILVIEW-1"));
        QVERIFY(fake.requests[4].contains("\"eDP-1\""));
        QVERIFY(fake.requests[4].contains("mirror = \"TAILVIEW-1\""));
        QVERIFY(!fake.requests[4].contains("FALLBACK"));
        // Once the monitor mirrors it, it is in use, and shows what the
        // monitor did: the window last in use there in front.
        QCOMPARE(fake.requests.mid(5), (QList<QByteArray>{"j/monitors all", "j/monitors all",
                                                          "eval hl.dispatch(hl.dsp.focus({ monitor = \"TAILVIEW-1\" }))",
                                                          "j/clients",
                                                          "eval hl.dispatch(hl.dsp.focus({ window = \"address:0xb\" }))"}));

        // A second viewer's screen is its own, and nothing mirrors it.
        fake.requests.clear();
        screens.create({QSize(1280, 800), 1, 0}, [&](const QString &output, const QString &why) {
            made = output;
            error = why;
        });
        QTRY_COMPARE(made, QString("TAILVIEW-2"));
        QCOMPARE(fake.requests,
                 (QList<QByteArray>{"j/monitors all",
                                    "eval hl.monitor({ output = \"TAILVIEW-2\", mode = \"1280x800\", position = \"auto\", "
                                    "scale = 1 })",
                                    "output create headless TAILVIEW-2"}));
        QCOMPARE(screens.outputs(), (QStringList{"TAILVIEW-1", "TAILVIEW-2"}));

        fake.requests.clear();
        error = "not yet";
        screens.resize("TAILVIEW-2", {QSize(1024, 768), 1, 0}, [&](const QString &why) { error = why; });
        QTRY_COMPARE(error, QString());
        QCOMPARE(fake.requests, (QList<QByteArray>{"eval hl.monitor({ output = \"TAILVIEW-2\", mode = \"1024x768\", "
                                                   "position = \"auto\", scale = 1 })"}));

        // A config reload forgets what was set while Hyprland ran, and the
        // monitor stops mirroring: set again, and the screen shows what it did.
        fake.requests.clear();
        QTRY_COMPARE(fake.listeners(), 1);
        mirrors.clear();
        fake.tell("configreloaded>>");
        QTRY_COMPARE(fake.requests.size(), 10);
        QVERIFY(fake.requests[0].contains("TAILVIEW-1") && fake.requests[0].contains("1600x1000@60.000"));
        QVERIFY(fake.requests[1].contains("TAILVIEW-2") && fake.requests[1].contains("1024x768"));
        QCOMPARE(fake.requests.mid(2, 2), (QList<QByteArray>{"j/monitors", "j/clients"}));
        QVERIFY(fake.requests[4].contains("mirror = \"TAILVIEW-1\""));
        QCOMPARE(fake.requests.mid(5), (QList<QByteArray>{"j/monitors all", "j/monitors all",
                                                          "eval hl.dispatch(hl.dsp.focus({ monitor = \"TAILVIEW-1\" }))",
                                                          "j/clients",
                                                          "eval hl.dispatch(hl.dsp.focus({ window = \"address:0xb\" }))"}));

        // The monitor gets its settings back, and then the screen it mirrors
        // goes. Here the host stops: the screen is going as it waits for all.
        fake.requests.clear();
        screens.remove("TAILVIEW-2");
        QVERIFY(hyprland.waitForIdle(2000));
        QCOMPARE(fake.requests, QList<QByteArray>{"output remove TAILVIEW-2"});
        screens.remove("TAILVIEW-1");
        bool gone = false;
        screens.removeAll([&] { gone = true; });
        QVERIFY(!gone);
        QTRY_VERIFY(gone);
        QCOMPARE(fake.requests.size(), 12);
        QCOMPARE(fake.requests.mid(1, 3), (QList<QByteArray>{"j/monitors", "j/clients", "j/cursorpos"}));
        QVERIFY(fake.requests[4].startsWith("eval if __tailview then"));
        // Hyprland keeps a mirror a rule doesn't name.
        QVERIFY(fake.requests[4].contains("rule.mirror = \"\""));
        // Once the monitor is back in its place, the screen goes; then the
        // pointer stays where it was on the screen, now on the monitor, and
        // the window in use on the screen is in front again.
        QCOMPARE(fake.requests.mid(5), (QList<QByteArray>{"j/monitors all", "j/monitors all",
                                                          "output remove TAILVIEW-1", "j/monitors all",
                                                          "eval hl.dispatch(hl.dsp.cursor.move({ x = 400, y = 250 }))",
                                                          "j/clients",
                                                          "eval hl.dispatch(hl.dsp.focus({ window = \"address:0xb\" }))"}));
        QVERIFY(!lostTrack);
        QCOMPARE(outputs, (QStringList{"eDP-1", "FALLBACK"}));
        QVERIFY(screens.outputs().isEmpty());
    }

    // A computer with no monitor of its own: Hyprland stands in with an
    // output of its own while there is no other, and lets it go for the first
    // screen, which shows what it did when its workspaces come along. Unless
    // the output in use stays.
    void aScreenTakesThePlaceOfAnOutputThatGoes_data() {
        QTest::addColumn<QString>("inUse");
        QTest::addColumn<bool>("goes");
        QTest::addColumn<bool>("follow");
        QTest::newRow("the stand-in goes") << QString("FALLBACK") << true << true;
        QTest::newRow("its windows go elsewhere") << QString("FALLBACK") << true << false;
        QTest::newRow("another output stays") << QString("HEADLESS-2") << false << false;
    }

    void aScreenTakesThePlaceOfAnOutputThatGoes() {
        QFETCH(QString, inUse);
        QFETCH(bool, goes);
        QFETCH(bool, follow);
        QTemporaryDir hypr;
        QTemporaryDir drm;
        QStringList outputs{inUse};
        QString windowsOn = inUse;
        FakeHyprland fake(hypr.path());
        fake.answer = [&](const QByteArray &request) -> QByteArray {
            if (request == "j/monitors all")
                return monitorsJson(outputs);
            if (request == "j/clients")
                return clientsJson(outputs.indexOf(windowsOn), QJsonObject{{"id", 7}, {"name", "7"}});
            if (request.startsWith("output create headless ")) {
                const QString made = QString::fromUtf8(request.mid(qstrlen("output create headless ")));
                if (goes)
                    outputs.removeAll(inUse);
                outputs.prepend(made);
                if (follow)
                    windowsOn = made;
            }
            return "ok";
        };
        Hyprland hyprland(hypr.path());
        VirtualScreens screens(&hyprland, drm.path());
        QString error = "not yet";
        screens.start([&](const QString &why) { error = why; });
        QTRY_COMPARE(error, QString());
        fake.requests.clear();
        QString made;
        screens.create({QSize(1600, 1000), 1.25, 60}, [&](const QString &output, const QString &) { made = output; });
        QTRY_COMPARE(made, QString("TAILVIEW-1"));
        // Nothing mirrors it: there is no monitor here to.
        QCOMPARE(fake.requests.mid(3, 2), (QList<QByteArray>{"output create headless TAILVIEW-1", "j/monitors all"}));
        QList<QByteArray> after;
        if (goes)
            after << "eval hl.dispatch(hl.dsp.focus({ monitor = \"TAILVIEW-1\" }))" << "j/clients";
        if (follow)
            after << "eval hl.dispatch(hl.dsp.focus({ window = \"address:0xb\" }))";
        QCOMPARE(fake.requests.mid(5), after);

        // A second viewer's screen takes the place of none: the screen in
        // use is one made.
        fake.requests.clear();
        screens.create({QSize(1280, 800), 1, 0}, [&](const QString &output, const QString &) { made = output; });
        QTRY_COMPARE(made, QString("TAILVIEW-2"));
        QCOMPARE(fake.requests.size(), 3);
        QCOMPARE(fake.requests.last(), QByteArray("output create headless TAILVIEW-2"));
    }

    void aHyprlandBeforeLuaTakesKeywords() {
        QTemporaryDir hypr;
        QTemporaryDir drm;
        QVERIFY(write(drm.filePath("card0-eDP-1"), {}));
        QStringList outputs{"eDP-1"};
        QHash<QString, QString> mirrors;
        QString windowsOn = "eDP-1";
        QJsonObject shown{{"id", 7}, {"name", "7"}};
        bool lostTrack = false;
        FakeHyprland fake(hypr.path());
        fake.answer = [&](const QByteArray &request) -> QByteArray {
            if (request.startsWith("eval"))
                return "unknown request";
            if (request == "j/monitors all")
                return monitorsJson(outputs, mirrors);
            if (request == "j/clients")
                return clientsJson(outputs.indexOf(windowsOn), shown);
            // The screen made shows a named workspace, the pointer in its middle.
            if (request == "j/monitors")
                return R"([{"name":"TAILVIEW-1","x":2560,"y":0,"width":1000,"height":1000,"scale":1,"transform":0,)"
                       R"("activeWorkspace":{"id":-1337,"name":"notes"}}])";
            if (request == "j/cursorpos")
                return R"({"x":3060,"y":500})";
            if (request.startsWith("keyword monitor eDP-1,")) {
                if (const qsizetype at = request.indexOf(",mirror,"); at >= 0) {
                    mirrors.insert("eDP-1", QString::fromUtf8(request.mid(at + qstrlen(",mirror,"))));
                    windowsOn = mirrors.value("eDP-1");
                } else {
                    mirrors.clear();
                }
            }
            if (request.startsWith("output create headless "))
                outputs << QString::fromUtf8(request.mid(qstrlen("output create headless ")));
            if (request.startsWith("output remove ")) {
                const QString gone = QString::fromUtf8(request.mid(qstrlen("output remove ")));
                lostTrack = lostTrack || mirrors.values().contains(gone);
                outputs.removeAll(gone);
                if (windowsOn == gone)
                    windowsOn = "eDP-1";
            }
            return "ok";
        };
        Hyprland hyprland(hypr.path());
        VirtualScreens screens(&hyprland, drm.path());
        QString error = "not yet";
        screens.start([&](const QString &why) { error = why; });
        QTRY_COMPARE(error, QString());
        fake.requests.clear();
        QString made;
        screens.create({QSize(1600, 1000), 1.25, 60}, [&](const QString &output, const QString &) { made = output; });
        QTRY_COMPARE(made, QString("TAILVIEW-1"));
        QCOMPARE(fake.requests, (QList<QByteArray>{"j/monitors all", "j/clients",
                                                   "keyword monitor TAILVIEW-1,1600x1000@60.000,auto,1.25",
                                                   "output create headless TAILVIEW-1",
                                                   "keyword monitor eDP-1,2560x1600@60.000,0x0,1.6,transform,0,mirror,TAILVIEW-1",
                                                   "j/monitors all", "dispatch focusmonitor TAILVIEW-1",
                                                   "j/clients", "dispatch focuswindow address:0xb"}));
        // The viewer went to a named workspace.
        shown = QJsonObject{{"id", -1337}, {"name", "notes"}};
        fake.requests.clear();
        screens.remove("TAILVIEW-1");
        QTRY_COMPARE(fake.requests.size(), 10);
        QCOMPARE(fake.requests, (QList<QByteArray>{"j/monitors", "j/clients", "j/cursorpos",
                                                   "keyword monitor eDP-1,2560x1600@60.000,0x0,1.6,transform,0",
                                                   "j/monitors all", "output remove TAILVIEW-1", "j/monitors all",
                                                   "dispatch movecursor 800 500", "j/clients",
                                                   "dispatch focuswindow address:0xb"}));
        QVERIFY(!lostTrack);
    }

    void aHostThatMakesScreensListsOneFirst() {
        auto received = std::make_shared<Received>();
        auto screens = std::make_shared<MadeScreens>();
        HostServer server(loopback(true), screenHooks(received, screens));
        QVERIFY(server.listen(nullptr));
        QTemporaryDir dir;
        Backend backend(dir.filePath("hosts.conf"), {});
        QVERIFY(backend.addHost("127.0.0.1:" + QString::number(server.port())));
        QTRY_COMPARE(backend.hosts()->count(), 3);
        HostModel *model = backend.hosts();
        QVERIFY(model->data(model->index(0), HostModel::MadeScreenRole).toBool());
        QVERIFY(model->data(model->index(0), HostModel::ReachableRole).toBool());
        QCOMPARE(model->data(model->index(0), HostModel::DisplayNameRole).toString(), QString("A screen of its own"));
        QVERIFY(!model->data(model->index(1), HostModel::MadeScreenRole).toBool());
        QCOMPARE(model->data(model->index(1), HostModel::DisplayIdRole).toString(), QString("TEST-1"));
    }

    void aViewerGetsAScreenOfItsOwn() {
        auto received = std::make_shared<Received>();
        auto screens = std::make_shared<MadeScreens>();
        HostServer server(loopback(true), screenHooks(received, screens));
        QVERIFY(server.listen(nullptr));
        QVERIFY(server.canMakeScreens());

        QNetworkAccessManager network;
        VideoDecoder decoder;
        Connection connection(&network, &decoder);
        QSignalSpy ended(&connection, &Connection::ended);
        Connection::Options options;
        options.screen = {QSize(1601, 1001), 1.25, 60};
        options.codec = CodecChoice::H264;
        connection.start(QUrl("http://127.0.0.1:" + QString::number(server.port())), options);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        QVERIFY2(ended.isEmpty(), qPrintable(ended.value(0).value(0).toString()));
        // As near the window as the host can make it.
        QCOMPARE(screens->made, (QList<ScreenSpec>{{QSize(1600, 1000), 1.25, 60}}));
        QCOMPARE(screens->watched, QStringList{"TAILVIEW-1"});

        // The window changes, and the screen follows: one change at a time,
        // and the latest once the host has done the one before.
        connection.fitScreen({QSize(1281, 801), 1.25, 60});
        connection.fitScreen({QSize(1100, 900), 1.25, 60});
        connection.fitScreen({QSize(1024, 768), 1.25, 60});
        QTRY_COMPARE(screens->resized.size(), 2);
        QCOMPARE(screens->resized[0].pixels, QSize(1280, 800));
        QCOMPARE(screens->resized[1].pixels, QSize(1020, 760));
        QTest::qWait(200);
        QCOMPARE(screens->resized.size(), 2);

        // The screen goes away under the session: the viewer starts over,
        // and finds its screen, at the window's size, still there.
        screens->fail("display-configuration-changed");
        QTRY_COMPARE_WITH_TIMEOUT(screens->watched.size(), 2, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(connection.state(), Connection::State::Streaming, 15000);
        QCOMPARE(screens->made.size(), 1);
        QCOMPARE(screens->resized.size(), 3);
        QCOMPARE(screens->resized[2].pixels, QSize(1020, 760));
        QCOMPARE(screens->watched[1], QString("TAILVIEW-1"));
        QVERIFY(screens->removed.isEmpty());
        QCOMPARE(server.sessionCount(), 1);

        // A goodbye takes it away at once.
        connection.stop();
        QTRY_COMPARE(server.sessionCount(), 0);
        QCOMPARE(screens->removed, QStringList{"TAILVIEW-1"});
    }

    void shortcutsAreReadFromTheirFile() {
        using shortcuts::Action;
        const auto text = [](const QString &written) {
            const auto shortcut = shortcuts::read(written);
            return shortcut ? shortcut->text() : QString("refused");
        };
        QCOMPARE(text("caps + ENTER"), QString("Caps+Enter"));
        QCOMPARE(text("Super+shift+ctrl+f5"), QString("Ctrl+Shift+Super+F5"));
        QCOMPARE(text("F12"), QString("F12"));
        QCOMPARE(text("Alt++"), QString("Alt++"));
        QCOMPARE(text("None"), QString());
        // What would keep a key for typing, or is no key.
        for (const char *bad : {"", "Q", "Shift+Q", "Enter", "Caps", "Caps+", "Caps+Ctrl", "Hyper+Q", "Caps+Quux", "Caps+Q,Q"})
            QCOMPARE(text(bad), QString("refused"));

        const auto texts = [](const shortcuts::Shortcuts &all) {
            return QStringList{all[Action::ShortcutsHere].text(), all[Action::FullScreen].text(),
                               all[Action::Disconnect].text(), all[Action::Numbers].text(),
                               all[Action::Sound].text()};
        };
        const QStringList standard{"Caps+Enter", "Caps+F", "Caps+Q", "Caps+S", "Caps+M"};
        QTemporaryDir dir;
        const QString file = dir.filePath("shortcuts.conf");
        QCOMPARE(texts(shortcuts::load(file)), standard);
        // Lines that can't be used leave what they'd change as it is.
        QVERIFY(write(file, "disconnect=Q\nnumbers=\nquit=Caps+W\n"));
        QCOMPARE(texts(shortcuts::load(file)), standard);
        // A key taken from another shortcut is the one's that asked for it.
        QVERIFY(write(file, "# Mine\ndisconnect = Ctrl+Alt+Q\nnumbers=Caps+Enter\nfull-screen=none\n"));
        QCOMPARE(texts(shortcuts::load(file)), (QStringList{"", "", "Ctrl+Alt+Q", "Caps+Enter", "Caps+M"}));
        QVERIFY(shortcuts::useCaps(shortcuts::load(file)));
    }

    void aSessionTakesTheShortcutsAsTheyAreSetNow() {
        QTemporaryDir dir;
        Backend backend(dir.filePath("hosts.conf"), {});
        RemoteInput input;
        input.setTarget(&backend);
        QSignalSpy changed(&input, &RemoteInput::shortcutsChanged);
        QCOMPARE(input.shortcutTexts().value("disconnect").toString(), QString("Caps+Q"));
        QVERIFY(write(dir.filePath("shortcuts.conf"), "disconnect=Ctrl+Alt+Q\n"));
        input.setActive(true);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(input.shortcutTexts().value("disconnect").toString(), QString("Ctrl+Alt+Q"));
        QCOMPARE(input.shortcutTexts().value("numbers").toString(), QString("Caps+S"));
    }

    void keysGoToTheHostButTheShortcutsStay() {
        RemoteInput input;
        input.setSize({400, 100});
        QList<QByteArray> sent;
        connect(&input, &RemoteInput::sent, this, [&](const QByteArray &message, bool) { sent << message; });
        QSignalSpy disconnects(&input, &RemoteInput::disconnectRequested);
        QSignalSpy screens(&input, &RemoteInput::fullScreenRequested);
        QSignalSpy numbers(&input, &RemoteInput::statsRequested);
        quint64 now = 1000;
        const auto key = [&](QEvent::Type type, int qtKey, quint32 evdev, Qt::KeyboardModifiers modifiers = {}) {
            QKeyEvent event(type, qtKey, modifiers, evdev + 8, 0, 0);
            event.setTimestamp(now);
            QCoreApplication::sendEvent(&input, &event);
        };
        const auto press = [&](int qtKey, quint32 evdev, Qt::KeyboardModifiers modifiers = {}) {
            key(QEvent::KeyPress, qtKey, evdev, modifiers);
        };
        const auto release = [&](int qtKey, quint32 evdev, Qt::KeyboardModifiers modifiers = {}) {
            key(QEvent::KeyRelease, qtKey, evdev, modifiers);
        };
        const auto down = [&](const char *code, uint8_t modifiers = 0) { return protocol::key(true, code, modifiers, false, uint32_t(now)); };
        const auto up = [&](const char *code, uint8_t modifiers = 0) { return protocol::key(false, code, modifiers, false, uint32_t(now)); };
        // Where Caps Lock does nothing on this desktop, it has no name.
        const int caps = Qt::Key_unknown;

        press(Qt::Key_A, 30);
        QVERIFY(sent.isEmpty());
        input.setActive(true);
        press(Qt::Key_A, 30);
        release(Qt::Key_A, 30);
        QCOMPARE(sent, (QList<QByteArray>{down("KeyA"), up("KeyA")}));
        sent.clear();

        // Each shortcut works here, and the host hears nothing of it.
        press(caps, 58);
        press(Qt::Key_F, 33);
        release(Qt::Key_F, 33);
        press(Qt::Key_S, 31);
        release(Qt::Key_S, 31);
        QCOMPARE(screens.count(), 1);
        QCOMPARE(numbers.count(), 1);
        press(Qt::Key_Return, 28);
        QVERIFY(!input.capturing());
        release(Qt::Key_Return, 28);
        press(Qt::Key_Enter, 96, Qt::KeypadModifier);
        QVERIFY(input.capturing());
        release(Qt::Key_Enter, 96, Qt::KeypadModifier);
        release(caps, 58);
        QVERIFY(sent.isEmpty());
        // Let go of in the other order as well.
        press(caps, 58);
        press(Qt::Key_F, 33);
        release(caps, 58);
        release(Qt::Key_F, 33);
        QCOMPARE(screens.count(), 2);
        QVERIFY(sent.isEmpty());
        // The keys alone, or with another modifier, are the host's.
        press(Qt::Key_F, 33);
        release(Qt::Key_F, 33);
        QCOMPARE(sent, (QList<QByteArray>{down("KeyF"), up("KeyF")}));
        press(Qt::Key_Control, 29);
        press(caps, 58);
        sent.clear();
        press(Qt::Key_F, 33, Qt::ControlModifier);
        QCOMPARE(sent, (QList<QByteArray>{down("CapsLock", protocol::Control), down("KeyF", protocol::Control)}));
        release(Qt::Key_F, 33, Qt::ControlModifier);
        release(caps, 58);
        release(Qt::Key_Control, 29, Qt::ControlModifier);
        QCOMPARE(screens.count(), 2);
        sent.clear();

        // A tap of Caps Lock is the host's, as it lets go; so is Caps Lock with
        // a key that is no shortcut, a click or a scroll.
        press(caps, 58);
        QVERIFY(sent.isEmpty());
        now += 120;
        release(caps, 58);
        QCOMPARE(sent, (QList<QByteArray>{down("CapsLock"), up("CapsLock")}));
        sent.clear();
        press(caps, 58);
        now += 500;
        press(Qt::Key_H, 35);
        release(Qt::Key_H, 35);
        press(Qt::Key_J, 36);
        release(caps, 58);
        release(Qt::Key_J, 36);
        QCOMPARE(sent, (QList<QByteArray>{down("CapsLock"), down("KeyH"), up("KeyH"), down("KeyJ"), up("CapsLock"), up("KeyJ")}));
        sent.clear();
        press(caps, 58);
        QMouseEvent click(QEvent::MouseButtonPress, QPointF(100, 50), QPointF(100, 50), Qt::LeftButton, Qt::LeftButton, {});
        click.setTimestamp(now);
        QCoreApplication::sendEvent(&input, &click);
        QCOMPARE(sent.first(), down("CapsLock"));
        QCOMPARE(sent.size(), 3);
        // The host lets go of all of it when a shortcut comes after all.
        press(Qt::Key_S, 31);
        QCOMPARE(numbers.count(), 2);
        QCOMPARE(sent.size(), 5);
        QCOMPARE(sent.last(), protocol::key(false, "CapsLock", 0));
        release(Qt::Key_S, 31);
        release(caps, 58);
        QCOMPARE(sent.size(), 5);
        sent.clear();
        // Held for a shortcut that never came, Caps Lock was no tap.
        press(caps, 58);
        now += 800;
        release(caps, 58);
        QVERIFY(sent.isEmpty());
        // After a shortcut it goes on with a key for the host.
        press(caps, 58);
        press(Qt::Key_S, 31);
        release(Qt::Key_S, 31);
        press(Qt::Key_H, 35);
        QCOMPARE(sent, (QList<QByteArray>{down("CapsLock"), down("KeyH")}));
        release(Qt::Key_H, 35);
        release(caps, 58);
        sent.clear();

        // While the host doesn't answer they work, and a tap is left out.
        QSignalSpy dropped(&input, &RemoteInput::droppedWhileStalled);
        input.setStalled(true);
        press(caps, 58);
        press(Qt::Key_H, 35);
        release(Qt::Key_H, 35);
        press(Qt::Key_S, 31);
        release(Qt::Key_S, 31);
        release(caps, 58);
        press(caps, 58);
        release(caps, 58);
        QCOMPARE(numbers.count(), 4);
        QVERIFY(sent.isEmpty());
        input.setStalled(false);
        QCOMPARE(dropped.value(0).value(0).toInt(), 2);

        // On a layout without Latin letters, the key where Q is on most.
        sent.clear();
        press(caps, 58);
        press(Qt::Key(0x0439), 16);
        QCOMPARE(disconnects.count(), 1);
        QVERIFY(sent.isEmpty());
    }

    void shortcutsWithoutCapsLockLeaveItToTheHost() {
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("shortcuts.conf"),
                      "shortcuts-here=Ctrl+Alt+Z\nfull-screen=F11\ndisconnect=Ctrl+Alt+Q\nnumbers=none\nsound=none\n"));
        Backend backend(dir.filePath("hosts.conf"), {});
        RemoteInput input;
        input.setTarget(&backend);
        QList<QByteArray> sent;
        connect(&input, &RemoteInput::sent, this, [&](const QByteArray &message, bool) { sent << message; });
        QSignalSpy disconnects(&input, &RemoteInput::disconnectRequested);
        QSignalSpy screens(&input, &RemoteInput::fullScreenRequested);
        const auto key = [&](QEvent::Type type, int qtKey, quint32 evdev, Qt::KeyboardModifiers modifiers = {}) {
            QKeyEvent event(type, qtKey, modifiers, evdev + 8, 0, 0);
            QCoreApplication::sendEvent(&input, &event);
        };
        input.setActive(true);
        key(QEvent::KeyPress, Qt::Key_CapsLock, 58);
        QCOMPARE(sent, (QList<QByteArray>{protocol::key(true, "CapsLock", 0)}));
        key(QEvent::KeyRelease, Qt::Key_CapsLock, 58);
        QCOMPARE(sent.size(), 2);
        key(QEvent::KeyPress, Qt::Key_F11, 87);
        key(QEvent::KeyRelease, Qt::Key_F11, 87);
        QCOMPARE(screens.count(), 1);
        QCOMPARE(sent.size(), 2);

        const Qt::KeyboardModifiers both = Qt::ControlModifier | Qt::AltModifier;
        key(QEvent::KeyPress, Qt::Key_Control, 29);
        key(QEvent::KeyPress, Qt::Key_Alt, 56, Qt::ControlModifier);
        QCOMPARE(sent.size(), 4);
        QCOMPARE(sent[3], protocol::key(true, "AltLeft", protocol::Control | protocol::Alt));
        sent.clear();
        key(QEvent::KeyPress, Qt::Key_Q, 16, both);
        QCOMPARE(disconnects.count(), 1);
        // The host sees the two let go of, and never sees Q.
        QCOMPARE(sent.size(), 2);
        for (const QByteArray &message : std::as_const(sent))
            QCOMPARE(message[0], char(0x06));
        sent.clear();
        key(QEvent::KeyRelease, Qt::Key_Q, 16, both);
        key(QEvent::KeyRelease, Qt::Key_Alt, 56, both);
        QVERIFY(sent.isEmpty());
    }

    void keysLetGoOfWhileTheWindowLostTheKeysAreLetGoOfOnTheHost() {
        RemoteInput input;
        QList<QByteArray> sent;
        connect(&input, &RemoteInput::sent, this, [&](const QByteArray &message, bool) { sent << message; });
        const auto key = [&](QEvent::Type type, int qtKey, quint32 evdev, Qt::KeyboardModifiers modifiers = {}) {
            QKeyEvent event(type, qtKey, modifiers, evdev + 8, 0, 0);
            QCoreApplication::sendEvent(&input, &event);
        };
        input.setActive(true);

        // Super+Tab opened the desktop's switcher, which took the keys and saw
        // Super let go of; Shift is still down as the window gets them back.
        key(QEvent::KeyPress, Qt::Key_Shift, 42);
        key(QEvent::KeyPress, Qt::Key_Meta, 125, Qt::ShiftModifier);
        sent.clear();
        input.keyboardEntered({42});
        QCOMPARE(sent, (QList<QByteArray>{protocol::key(false, "MetaLeft", protocol::Shift)}));
        sent.clear();
        input.keyboardLeft();
        QCOMPARE(sent, (QList<QByteArray>{protocol::key(false, "ShiftLeft", 0)}));

        // A shortcut's key let go of elsewhere doesn't swallow its next release
        // here, which would leave it held on the host, and Caps Lock let go of
        // elsewhere isn't held here any more.
        key(QEvent::KeyPress, Qt::Key_unknown, 58);
        key(QEvent::KeyPress, Qt::Key_S, 31);
        input.keyboardLeft();
        input.keyboardEntered({});
        sent.clear();
        key(QEvent::KeyPress, Qt::Key_S, 31);
        key(QEvent::KeyRelease, Qt::Key_S, 31);
        QCOMPARE(sent, (QList<QByteArray>{protocol::key(true, "KeyS", 0), protocol::key(false, "KeyS", 0)}));

        // Held as the window gets the keys, it starts a shortcut but is no tap.
        sent.clear();
        input.keyboardLeft();
        input.keyboardEntered({58});
        key(QEvent::KeyPress, Qt::Key_Return, 28);
        QVERIFY(!input.capturing());
        key(QEvent::KeyRelease, Qt::Key_Return, 28);
        key(QEvent::KeyRelease, Qt::Key_unknown, 58);
        input.keyboardLeft();
        input.keyboardEntered({58});
        key(QEvent::KeyRelease, Qt::Key_unknown, 58);
        QVERIFY(sent.isEmpty());
    }

    void inputMadeWhileTheHostIsQuietIsLeftOut() {
        RemoteInput input;
        input.setSize({400, 100});
        input.setActive(true);
        QList<QByteArray> sent;
        connect(&input, &RemoteInput::sent, this, [&](const QByteArray &message, bool) { sent << message; });
        QSignalSpy dropped(&input, &RemoteInput::droppedWhileStalled);
        const auto key = [&](QEvent::Type type, int qtKey, quint32 evdev, quint64 time) {
            QKeyEvent event(type, qtKey, {}, evdev + 8, 0, 0);
            event.setTimestamp(time);
            QCoreApplication::sendEvent(&input, &event);
        };

        // The desktop's time of each key goes with it.
        key(QEvent::KeyPress, Qt::Key_A, 30, 4242);
        QCOMPARE(sent, (QList<QByteArray>{protocol::key(true, "KeyA", 0, false, 4242u)}));
        sent.clear();

        // The host stops answering. B is left out; letting go of A goes,
        // since the host has it down; letting go of B doesn't.
        input.setStalled(true);
        key(QEvent::KeyPress, Qt::Key_B, 48, 4300);
        key(QEvent::KeyRelease, Qt::Key_A, 30, 4310);
        key(QEvent::KeyRelease, Qt::Key_B, 48, 4320);
        QCOMPARE(sent, (QList<QByteArray>{protocol::key(false, "KeyA", 0, false, 4310u)}));
        QHoverEvent hover(QEvent::HoverMove, QPointF(100, 50), QPointF(100, 50), QPointF(90, 50));
        QCoreApplication::sendEvent(&input, &hover);
        QCOMPARE(sent.size(), 1);
        QVERIFY(dropped.isEmpty());

        // It answers again: the viewer hears how much was left out, and the
        // host where the pointer went meanwhile.
        input.setStalled(false);
        QCOMPARE(dropped.count(), 1);
        QCOMPARE(dropped.value(0).value(0).toInt(), 1);
        QCOMPARE(sent.size(), 2);
        const auto move = protocol::parse(sent[1]);
        QVERIFY(move && move->type == protocol::InputEvent::Type::Move);
        QVERIFY(qAbs(move->x - 0.25) < 0.001 && qAbs(move->y - 0.5) < 0.001);
    }

    void aPointerAtRestSaysNothing() {
        // Qt tells of the pointer again with every picture drawn under it.
        RemoteInput input;
        input.setSize({400, 100});
        input.setActive(true);
        int sent = 0;
        connect(&input, &RemoteInput::sent, this, [&] { ++sent; });
        const auto hover = [&](QPointF at, QPointF from) {
            QHoverEvent event(QEvent::HoverMove, at, at, from);
            QCoreApplication::sendEvent(&input, &event);
        };
        hover({100, 50}, {90, 50});
        const int first = sent;
        QVERIFY(first >= 1);
        for (int i = 0; i < 5; ++i)
            hover({100, 50}, {100, 50});
        QCOMPARE(sent, first);
        hover({101, 50}, {100, 50});
        QVERIFY(sent > first);
        // A new session hears of it wherever it is.
        input.setActive(false);
        input.setActive(true);
        sent = 0;
        hover({101, 50}, {101, 50});
        QVERIFY(sent >= 1);
    }

    void thePointerLandsWhereThePictureIs() {
        QQuickWindow window;
        window.resize(400, 100);
        RemoteInput input(window.contentItem());
        input.setSize({400, 100});
        // A 2:1 picture letterboxed in the middle.
        input.setContentRect({100, 0, 200, 100});
        input.setActive(true);
        // What goes on the reliable channel, without the sequence numbers.
        QList<QByteArray> sent;
        connect(&input, &RemoteInput::sent, this, [&](const QByteArray &message, bool hover) {
            if (!hover)
                sent << message.left(message[0] == 0x01 ? 6 : 7);
        });
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        QTest::mousePress(&window, Qt::LeftButton, {}, QPoint(200, 50));
        QCOMPARE(sent.size(), 2);
        QCOMPARE(sent[0], protocol::pointerMove(0.5, 0.5, 0, 0).left(6));
        QCOMPARE(sent[1], protocol::pointerButton(true, 0, 0.5, 0.5, 0, 0).left(7));
        // Past the picture's edge, the pointer stays on it.
        QTest::mouseRelease(&window, Qt::LeftButton, {}, QPoint(50, 25));
        QCOMPARE(sent.last(), protocol::pointerButton(false, 0, 0.0, 0.25, 0, 0).left(7));
    }


    void adbsAnswersAreRead() {
        QCOMPARE(adb::readAnswer("000cconnected to").text, QByteArray("connected to"));
        QVERIFY(adb::readAnswer("0000").ok());
        const adb::Answer no = adb::readAnswer("FAIL0010device not found");
        QCOMPARE(no.error, QString("device not found"));
        QVERIFY(no.text.isEmpty());
    }

    void aPhonesStreamBecomesFrames() {
        const QByteArray stream = phoneHello(QSize(1080, 2400)) + phonePacket("setup", 0, false, true)
                                  + phonePacket("first", 100000, true) + phonePacket("second", 200000, false)
                                  // It turned on its side.
                                  + bigEndian(1ull << 63, 8).left(4) + bigEndian(2400, 4) + bigEndian(1080, 4)
                                  + phonePacket("setup2", 0, false, true) + phonePacket("third", 300000, true);
        // However the network cuts it up.
        for (const qsizetype piece : {qsizetype(1), qsizetype(7), stream.size()}) {
            scrcpy::VideoReader reader;
            QList<QSize> sizes;
            QList<EncodedFrame> frames;
            reader.onSize = [&](const QSize &size) { sizes << size; };
            reader.onFrame = [&](EncodedFrame &&frame) { frames << std::move(frame); };
            for (qsizetype at = 0; at < stream.size(); at += piece)
                reader.read(stream.mid(at, piece), 5);
            QVERIFY(!reader.failed());
            QCOMPARE(sizes, (QList<QSize>{QSize(1080, 2400), QSize(2400, 1080)}));
            QCOMPARE(frames.size(), 3);
            QCOMPARE(bytes(frames[0].data), QByteArray("setupfirst"));
            QVERIFY(frames[0].keyframe);
            QCOMPARE(frames[0].timestamp, 9000u);
            QCOMPARE(bytes(frames[1].data), QByteArray("second"));
            QVERIFY(!frames[1].keyframe);
            QCOMPARE(bytes(frames[2].data), QByteArray("setup2third"));
        }
        // An encoder that gave up says so where the codec goes.
        scrcpy::VideoReader reader;
        reader.read(QByteArray(1 + 64 + 3, '\0') + '\1', 0);
        QVERIFY(reader.failed());
    }

    void aPhoneSaysWhatIsCopiedThere() {
        QCOMPARE(scrcpy::setClipboard("hé"), QByteArray("\x09\0\0\0\0\0\0\0\0\0\0\0\0\x03h\xc3\xa9", 17));
        scrcpy::ServerOptions options;
        QVERIFY(scrcpy::serverCommand(options).contains("clipboard_autosync=false"));
        options.clipboard = true;
        QVERIFY(scrcpy::serverCommand(options).contains("clipboard_autosync=true"));

        // Between what it says of other things, however the network cuts it up.
        const QByteArray said = QByteArray("\0\0\0\0\3one", 8) + QByteArray("\1\0\0\0\0\0\0\0\0", 9)
                                + QByteArray("\2\0\1\0\1\7", 6) + QByteArray("\0\0\0\0\0", 5) + QByteArray("\0\0\0\0\3two", 8);
        for (const qsizetype piece : {qsizetype(1), qsizetype(6), said.size()}) {
            scrcpy::DeviceReader reader;
            QList<QByteArray> copied;
            reader.onCopied = [&](const QByteArray &text) { copied << text; };
            for (qsizetype at = 0; at < said.size(); at += piece)
                reader.read(said.mid(at, piece));
            QCOMPARE(copied, (QList<QByteArray>{"one", "two"}));
            // What it doesn't know it can't read past.
            reader.read(QByteArray("\x7f", 1) + said);
            reader.read(said);
            QCOMPARE(copied.size(), 2);
        }
    }

    void aPhoneTakesTheClipboardWhileItIsInUse() {
        Copies desk;
        desk.board->copy("before");
        QList<QByteArray> written;
        PhoneClipboard phone("phone", [&](const QByteArray &message) { written << message; });
        const auto copied = [&](const QByteArray &text) {
            phone.arrived(QByteArray("\0\0\0\0", 4) + char(text.size()) + text);
        };
        desk.share.add(&phone);
        desk.board->copy("now");
        settle();
        QVERIFY(written.isEmpty());
        phone.setInUse(true);
        QTRY_COMPARE(written, QList<QByteArray>{scrcpy::setClipboard("now")});
        // It may say so itself, which is no news.
        copied("now");
        settle();
        QVERIFY(desk.board->puts.isEmpty());

        copied("from the phone");
        QCOMPARE(desk.board->clip.text(), QByteArray("from the phone"));
        settle();
        QCOMPARE(written.size(), 1);
        // It takes no picture, and no more text than it has room for.
        desk.board->copy(QList<Clip::Part>{{"image/png", "png"}});
        settle();
        desk.board->copy(QByteArray(scrcpy::kLongestText + 1, 'x'));
        settle();
        QCOMPARE(written.size(), 1);
        desk.board->copy("hunter2", true);
        QTRY_COMPARE(written.size(), 2);
        desk.board->clear();
        QCOMPARE(written.value(2), scrcpy::setClipboard({}));
        desk.share.remove(&phone);
    }

    void aPhoneIsToldWhatTheViewerDoes() {
        const QSize video(1000, 2000);
        scrcpy::Input input;
        const auto says = [&](const QByteArray &message) { return input.translate(*protocol::parse(message), video).toHex(' '); };
        const QByteArray middle = "00 00 01 f4 00 00 03 e8 03 e8 07 d0";
        const QByteArray finger = "ff ff ff ff ff ff ff fe ";
        const QByteArray noButtons = " 00 00 00 00 00 00 00 00";
        // A pointer that isn't pressed is no finger.
        QCOMPARE(says(protocol::pointerMove(0.50001, 0.50001, 0, 1)), QByteArray());
        QCOMPARE(says(protocol::pointerButton(true, 0, 0.50001, 0.50001, 0, 2)), "02 00 " + finger + middle + " ff ff" + noButtons);
        QCOMPARE(says(protocol::pointerMove(0.50001, 0.50001, 0, 3)), "02 02 " + finger + middle + " ff ff" + noButtons);
        QCOMPARE(says(protocol::pointerButton(false, 0, 0.50001, 0.50001, 0, 4)), "02 01 " + finger + middle + " 00 00" + noButtons);
        // Back, and home.
        QCOMPARE(says(protocol::pointerButton(true, 2, 0.5, 0.5, 0, 5)), QByteArray("04 00"));
        QCOMPARE(says(protocol::pointerButton(false, 1, 0.5, 0.5, 0, 6)), QByteArray("00 01 00 00 00 03 00 00 00 00 00 00 00 00"));
        // A notch down is one down there, a sixteenth of what fits.
        QCOMPARE(says(protocol::wheel(0.50001, 0.50001, 0, 50, 0, true)), "03 " + middle + " 00 00 f8 00 00 00 00 00");
        // Shift and A as a keyboard says them, a key held only once.
        QCOMPARE(says(protocol::key(true, "ShiftLeft", 1)), QByteArray("0d 00 01 00 08 02 00 00 00 00 00 00 00"));
        QCOMPARE(says(protocol::key(true, "KeyA", 1)), QByteArray("0d 00 01 00 08 02 00 04 00 00 00 00 00"));
        QCOMPARE(says(protocol::key(true, "KeyA", 1, true)), QByteArray());
        QCOMPARE(says(protocol::key(false, "ShiftLeft", 0)), QByteArray("0d 00 01 00 08 00 00 04 00 00 00 00 00"));
        QCOMPARE(says(protocol::key(false, "KeyA", 0)), QByteArray("0d 00 01 00 08 00 00 00 00 00 00 00 00"));
        // With Control a second finger mirrors the first.
        says(protocol::key(true, "ControlLeft", 2));
        const QByteArray two = says(protocol::pointerButton(true, 0, 0.25, 0.25, 2, 7));
        QCOMPARE(two.count("02 00 ff ff ff ff ff ff ff fe"), 1);
        QCOMPARE(two.count("02 00 ff ff ff ff ff ff ff fd"), 1);

        // Every key a viewer sends is on that keyboard, in a place of its own.
        QSet<uint8_t> places;
        for (const quint32 key : protocol::evdevCodes()) {
            const uint8_t place = scrcpy::keyUsage(protocol::domCode(key));
            QVERIFY2(place, protocol::domCode(key).constData());
            QVERIFY2(!places.contains(place), protocol::domCode(key).constData());
            places << place;
        }
    }

    void phonesOnTheTailnetAreListed() {
        QTemporaryDir dir;
        FakeAdb adb(dir.path());
        const QString tailscale = dir.filePath("tailscale");
        QVERIFY(write(tailscale, R"(#!/bin/sh
echo '{"Peer": {"a": {"DNSName": "phone.tail.ts.net.", "OS": "android", "Online": true, "TailscaleIPs": ["100.64.0.9"]},
                "b": {"DNSName": "old-phone.tail.ts.net.", "OS": "android", "Online": false, "TailscaleIPs": ["100.64.0.8"]}}}'
)"));
        QFile::setPermissions(tailscale, QFile::ReadOwner | QFile::ExeOwner);
        Backend backend(dir.filePath("hosts.conf"), tailscale);
        HostModel *model = backend.hosts();
        QTRY_COMPARE(model->count(), 2);
        QTRY_VERIFY(!backend.searching());
        QCOMPARE(model->data(model->index(0), HostModel::HostNameRole).toString(), QString("phone"));
        QCOMPARE(model->data(model->index(0), HostModel::HostUrlRole).toString(), QString("adb://100.64.0.9"));
        QVERIFY(model->data(model->index(0), HostModel::AndroidRole).toBool());
        // Its own screen comes first, then one made for the viewer.
        QVERIFY(!model->data(model->index(0), HostModel::MadeScreenRole).toBool());
        QVERIFY(model->data(model->index(1), HostModel::MadeScreenRole).toBool());

        // Without adb it says what is missing.
        qputenv("PATH", "/nowhere");
        backend.refresh();
        QTRY_COMPARE(model->count(), 1);
        QVERIFY(!model->data(model->index(0), HostModel::ReachableRole).toBool());
        QVERIFY(!model->data(model->index(0), HostModel::ErrorRole).toString().isEmpty());
    }

    void aPhoneIsPairedWatchedAndWorked() {
        QTemporaryDir dir;
        FakeAdb adb(dir.path());
        adb.paired = false;
        VideoEncoder encoder;
        VideoEncoder::Settings settings;
        settings.codec = VideoCodec::H264;
        QString error;
        QVERIFY2(encoder.openSoftware(settings, QSize(320, 240), &error), qPrintable(error));
        const QByteArray pixels(320 * 240 * 4, char(0x80));
        std::vector<uint8_t> encoded;
        QVERIFY(encoder.encode(reinterpret_cast<const uint8_t *>(pixels.constData()), 320 * 4, true, 0, encoded));
        adb.picture = bytes(encoded);

        VideoDecoder decoder;
        const QString kept = dir.filePath("hosts.conf");
        PhoneSession session(kept, &decoder);
        QSignalSpy needed(&session, &PhoneSession::setupNeeded);
        QSignalSpy ended(&session, &Session::ended);
        Copies here;
        session.shareClipboard(&here.share);
        session.setTyping(true);
        Session::Options options;
        options.display = "screen";
        options.fps = 60;
        options.maxSize = QSize(1000, 800);
        const QUrl url("adb://127.0.0.1");

        // It doesn't know this computer, so its owner is asked for the code.
        session.start(url, options);
        QTRY_COMPARE_WITH_TIMEOUT(needed.count(), 1, 20000);
        QCOMPARE(needed.takeFirst().value(0).value<PhoneFinder::Trouble>(), PhoneFinder::Trouble::Unpaired);
        QCOMPARE(session.state(), Session::State::Idle);
        session.introduce("654321", false);
        session.start(url, options);
        QTRY_COMPARE_WITH_TIMEOUT(needed.count(), 1, 20000);
        QCOMPARE(needed.takeFirst().value(0).value<PhoneFinder::Trouble>(), PhoneFinder::Trouble::WrongCode);

        session.introduce("123456", false);
        session.start(url, options);
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::State::Streaming, 20000);
        QVERIFY(needed.isEmpty() && ended.isEmpty());
        QCOMPARE(decoder.stats().size, QSize(320, 240));
        // What it runs there is scrcpy's server, asked for no more than fits.
        QFile server(":/scrcpy-server");
        QVERIFY(server.open(QIODevice::ReadOnly));
        QCOMPARE(adb.pushed, server.readAll());
        const auto run = std::find_if(adb.services.cbegin(), adb.services.cend(),
                                      [](const QByteArray &service) { return service.startsWith("shell:"); });
        QVERIFY(run != adb.services.cend());
        QVERIFY(run->contains(" max_size=1000 ") || run->endsWith(" max_size=1000"));
        QVERIFY(!run->contains("new_display"));

        // The keyboard is plugged in, and a tap gets there.
        QTRY_VERIFY(adb.control.contains("Tailview"));
        adb.control.clear();
        QVERIFY(session.sendInput(protocol::pointerButton(true, 0, 0.5, 0.5, 0, 1)));
        QTRY_VERIFY(adb.control.startsWith(QByteArray("\2\0", 2)));
        // So does what is copied here, and what is copied there comes here.
        here.board->copy("copied here");
        QTRY_VERIFY(adb.control.endsWith(scrcpy::setClipboard("copied here")));
        QVERIFY(adb.controls);
        adb.controls->write(QByteArray("\0\0\0\0\5there", 10));
        QTRY_COMPARE(here.board->clip.text(), QByteArray("there"));
        // It answers, so the link is watched.
        QTRY_VERIFY(session.watch().active());

        // The connection drops, and the session comes back by itself, straight
        // to the port that worked.
        QTest::qWait(50);
        QVERIFY(adb.video);
        adb.video->abort();
        QTRY_COMPARE(session.state(), Session::State::Reconnecting);
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::State::Streaming, 10000);
        QCOMPARE(QSettings(kept, QSettings::IniFormat).value("phones/127.0.0.1/port").toInt(), int(adb.phone.serverPort()));

        // adb wasn't connected to it before, so it isn't after.
        session.stop();
        QCOMPARE(session.state(), Session::State::Idle);
        const auto commands = [&adb] {
            QFile file(adb.commands);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QTRY_COMPARE(commands(), "disconnect " + adb.serial() + "\n");
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void aWindowTakesThePicturesShape() {
        // Its width kept and its height fitted, unless that's too tall.
        QCOMPARE(WindowFit::fitted({960, 640}, {1920, 1080}, {2000, 1400}), QSize(960, 540));
        QCOMPARE(WindowFit::fitted({960, 640}, {1440, 1080}, {2000, 1400}), QSize(960, 720));
        QCOMPARE(WindowFit::fitted({1200, 800}, {1080, 1920}, {1600, 900}), QSize(506, 900));
        QCOMPARE(WindowFit::fitted({960, 640}, {}, {2000, 1400}), QSize(960, 640));
    }

    void aWindowStaysWhereItWasAndOnItsMonitor() {
        const QRect room(1920, 26, 1600, 974);
        // Centered where it was.
        QCOMPARE(WindowFit::placed({2020, 120, 480, 400}, {480, 270}, room), QPoint(2020, 185));
        // Kept inside the free part of its monitor.
        QCOMPARE(WindowFit::placed({3300, 900, 480, 400}, {480, 270}, room), QPoint(3040, 730));
        QCOMPARE(WindowFit::placed({1900, 0, 480, 100}, {480, 270}, room), QPoint(1920, 26));
    }

    void onlyAFloatingWindowChangesShape_data() {
        QTest::addColumn<bool>("floating");
        QTest::addColumn<int>("fullscreen");
        QTest::addColumn<bool>("lua");
        QTest::addColumn<QList<QByteArray>>("asked");
        const QList<QByteArray> lua{
            "j/clients", "j/monitors",
            "eval hl.dispatch(hl.dsp.window.resize({ x = 480, y = 270, relative = false, window = \"address:0xabc\" })) "
            "hl.dispatch(hl.dsp.window.move({ x = 2020, y = 185, relative = false, window = \"address:0xabc\" }))"};
        QTest::newRow("floating") << true << 0 << true << lua;
        QTest::newRow("tiled") << false << 0 << true << QList<QByteArray>{"j/clients"};
        QTest::newRow("maximized") << true << 1 << true << QList<QByteArray>{"j/clients"};
        QTest::newRow("before Lua") << true << 0 << false
                                    << (lua + QList<QByteArray>{"[[BATCH]]dispatch resizewindowpixel exact 480 270,address:0xabc;"
                                                                "dispatch movewindowpixel exact 2020 185,address:0xabc"});
    }

    void onlyAFloatingWindowChangesShape() {
        QFETCH(bool, floating);
        QFETCH(int, fullscreen);
        QFETCH(bool, lua);
        QFETCH(QList<QByteArray>, asked);
        QTemporaryDir hypr;
        FakeHyprland fake(hypr.path());
        QVERIFY(fake.isListening());
        // The window is on the second of two monitors, whose top bar keeps 26.
        fake.answer = [&](const QByteArray &request) -> QByteArray {
            if (request == "j/clients")
                return QString("[{\"pid\":1,\"floating\":true,\"fullscreen\":0},"
                               "{\"address\":\"0xabc\",\"pid\":%1,\"floating\":%2,\"fullscreen\":%3,"
                               "\"at\":[2020,120],\"size\":[480,400],\"monitor\":1}]")
                    .arg(QCoreApplication::applicationPid())
                    .arg(floating ? "true" : "false")
                    .arg(fullscreen)
                    .toUtf8();
            if (request == "j/monitors")
                return "[{\"id\":0,\"x\":0,\"y\":0,\"width\":1920,\"height\":1080,\"scale\":1,\"transform\":0,"
                       "\"reserved\":[0,0,0,0]},"
                       "{\"id\":1,\"x\":1920,\"y\":0,\"width\":2560,\"height\":1600,\"scale\":1.6,\"transform\":0,"
                       "\"reserved\":[0,26,0,0]}]";
            return request.startsWith("eval") && !lua ? "unknown request" : "ok";
        };
        QWindow window;
        window.resize(480, 400);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        Hyprland hyprland(hypr.path());
        WindowFit fit(nullptr, &hyprland);
        fit.fit(&window, {1920, 1080});
        QTRY_COMPARE(fake.requests.size(), asked.size());
        QVERIFY(hyprland.waitForIdle(1000));
        QCOMPARE(fake.requests, asked);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        // A temp language and theme, so the test never depends on the desktop's.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        Backend backend(dir.filePath("hosts.conf"), {});

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        Hyprland nowhere(QString{});
        WindowFit windowFit(nullptr, &nowhere);
        engine.rootContext()->setContextProperty("windowFit", &windowFit);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Nothing found, and no picture until there is something to watch.
        auto *empty = item(window->contentItem(), "empty");
        QVERIFY(empty);
        QVERIFY(empty->isVisible());
        QVERIFY(item(window->contentItem(), "picture")->property("sourceSize").toSize().isEmpty());

        auto *help = window->findChild<QObject *>("help");
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        // A Material popup animates out: opened drops at once, visible after.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // A adds a host; what isn't an address keeps the dialog open.
        auto *adding = window->findChild<QObject *>("addHost");
        QTest::keyClick(window, Qt::Key_A);
        QTRY_VERIFY(adding->property("opened").toBool());
        type(window, "two words");
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(adding->property("invalid").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!adding->property("visible").toBool());

        QTest::keyClick(window, Qt::Key_A);
        QTRY_VERIFY(adding->property("opened").toBool());
        // Nothing listens on port 9, so the host is listed as not reachable.
        type(window, "127.0.0.1:9");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!adding->property("visible").toBool());
        QCOMPARE(backend.hosts()->count(), 1);
        QTRY_VERIFY(!backend.searching());
        QVERIFY(!empty->isVisible());

        // Delete takes it off the list again.
        QTest::keyClick(window, Qt::Key_Delete);
        QCOMPARE(backend.hosts()->count(), 0);

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    // What a driver writes into its tables has to outlive it.
    void zerosGoBackToTheSystemAndNothingElseDoes() {
        constexpr size_t kSize = 24 << 20;
        const auto make = [] {
            auto *made = static_cast<char *>(
                mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            std::memset(made, 0, kSize);
            return made;
        };
        const auto resident = [](char *block) {
            std::vector<unsigned char> pages(kSize / size_t(sysconf(_SC_PAGESIZE)));
            mincore(block, kSize, pages.data());
            return size_t(std::count_if(pages.begin(), pages.end(), [](unsigned char page) { return page & 1; }));
        };
        char *old = make();
        const size_t all = resident(old);
        const heap::Blocks before = heap::blocks();
        // The system may join the two into one block.
        char *table = make();
        const std::vector<size_t> written = {1, 5000000, 5000001, 20000000, kSize - 1};
        for (const size_t at : written)
            table[at] = 7;
        heap::giveBackZeros(before);
        QVERIFY2(resident(table) < all / 10, qPrintable(QString::number(resident(table))));
        QCOMPARE(resident(old), all);
        for (size_t at = 0; at < kSize; ++at)
            if (table[at] != (std::find(written.begin(), written.end(), at) == written.end() ? 0 : 7))
                QFAIL(qPrintable(QStringLiteral("byte %1 changed").arg(at)));
        munmap(old, kSize);
        munmap(table, kSize);
    }

    // Some drivers write to their own code. What they wrote has to outlast the
    // program giving its code back.
    void givenBackCodeKeepsWhatWasWrittenToIt() {
        alignas(4096) static const volatile char code[4096] = {1};
        void *page = const_cast<char *>(code);
        QCOMPARE(mprotect(page, sizeof code, PROT_READ | PROT_WRITE), 0);
        *static_cast<volatile char *>(page) = 2;
        QCOMPARE(mprotect(page, sizeof code, PROT_READ), 0);
        heap::giveBack();
        QCOMPARE(int(code[0]), 2);
    }

    void aBufferTakesSmallerPictures() {
        ScreenBuffer made;
        made.fd = memfd_create("picture", MFD_CLOEXEC);
        made.format = DRM_FORMAT_XRGB8888;
        made.modifier = DRM_FORMAT_MOD_LINEAR;
        made.stride = 2560 * 4;
        made.size = QSize(2560, 1600);
        QCOMPARE(ftruncate(made.fd, off_t(made.stride) * 1600), 0);
        GpuBuffer buffer(made);
        QVERIFY(buffer.refit(DRM_FORMAT_XRGB8888, QSize(1920, 1200)));
        QCOMPARE(buffer.screen().size, QSize(1920, 1200));
        QCOMPARE(buffer.screen().stride, 2560U * 4);
        QVERIFY(buffer.refit(DRM_FORMAT_XRGB8888, QSize(2560, 1600)));
        // Too wide, too tall, mostly unused, and in other colors.
        QVERIFY(!buffer.refit(DRM_FORMAT_XRGB8888, QSize(2562, 1200)));
        QVERIFY(!buffer.refit(DRM_FORMAT_XRGB8888, QSize(1920, 1602)));
        QVERIFY(!buffer.refit(DRM_FORMAT_XRGB8888, QSize(1280, 800)));
        QVERIFY(!buffer.refit(DRM_FORMAT_XBGR8888, QSize(2560, 1600)));
        QCOMPARE(buffer.screen().size, QSize(2560, 1600));
    }
};


QTEST_MAIN(TailviewTests)
#include "tailview_tests.moc"
