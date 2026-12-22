#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>
#include <QTcpServer>
#include <QTcpSocket>

#include <QImage>
#include <QNetworkAccessManager>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include "backend.h"
#include "connection.h"
#include "hostserver.h"
#include "hostsession.h"
#include "protocol.h"
#include "remoteinput.h"
#include "rtcsession.h"
#include "rtp.h"
#include "transportfeedback.h"
#include "videodecoder.h"
#include "videoencoder.h"
#include "videoreceiver.h"
#include "theme.h"
#include "translator.h"
#include "windowfit.h"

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

// A screen for the host to share in the tests: a picture that changes color
// thirty times a second, encoded by x264 or x265 as the GPU would.
class PatternSource : public VideoSource {
public:
    explicit PatternSource(const StreamRequest &request) : m_request(request) {}
    ~PatternSource() override { stop(); }

    bool start(Sink sink, QString *error) override {
        VideoEncoder::Settings settings;
        settings.codec = m_request.codec;
        settings.fps = 30;
        if (!m_encoder.openSoftware(settings, QSize(320, 240), error))
            return false;
        m_sink = std::move(sink);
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
                && !out.empty())
                m_sink.frame(out.data(), out.size(), keyframe);
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
        }
    }

    StreamRequest m_request;
    VideoEncoder m_encoder;
    Sink m_sink;
    std::thread m_thread;
    std::atomic<bool> m_stopping{false};
    std::atomic<bool> m_keyframe{false};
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

// QTest types into widgets only; a QML window gets the keys one at a time.
void type(QWindow *window, const char *text) {
    for (const char *c = text; *c; ++c)
        QTest::keyClick(window, *c);
}

} // namespace

class TailviewTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        qmlRegisterType<RemoteInput>("Tailview", 1, 0, "RemoteInput");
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

    void receiverReassemblesFragmentedFrames() {
        VideoReceiver receiver({VideoCodec::H264, 96, 97, 1});
        QList<EncodedFrame> frames;
        receiver.onFrame = [&](EncodedFrame &&frame) { frames << frame; };

        // An IDR slice in two FU-A fragments, then a one-packet P frame.
        receive(receiver, 96, 1, 1000, false, {0x7c, 0x85, 1, 2, 3});
        QVERIFY(frames.isEmpty());
        receive(receiver, 96, 2, 1000, true, {0x7c, 0x45, 4, 5, 6});
        receive(receiver, 96, 3, 4000, true, {0x41, 9});
        QCOMPARE(frames.size(), 2);
        QCOMPARE(bytes(frames[0].data), QByteArray::fromHex("00000001" "65" "010203040506"));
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

        receive(receiver, 96, 10, 1000, false, {0x7c, 0x85, 1});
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
        QCOMPARE(bytes(frames[0].data), QByteArray::fromHex("00000001" "65" "010203"));
        QCOMPARE(receiver.stats().nacked, 1u);
        QCOMPARE(receiver.stats().recovered, 1u);
    }

    void receiverWaitsForAKeyframeAfterLoss() {
        VideoReceiver receiver({VideoCodec::H264, 96, -1, 1});
        QList<EncodedFrame> frames;
        QList<QByteArray> rtcp;
        receiver.onFrame = [&](EncodedFrame &&frame) { frames << frame; };
        receiver.sendRtcp = [&](std::vector<uint8_t> &&packet) { rtcp << bytes(packet); };

        receive(receiver, 96, 20, 1000, true, {0x65, 1});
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
        receive(receiver, 96, 26, 13000, true, {0x65, 6}, 520000);
        QCOMPARE(frames.size(), 2);
        QVERIFY(frames[1].keyframe);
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

        // Saying goodbye ends the session on the host at once.
        connection.stop();
        QTRY_COMPARE(server.sessionCount(), 0);
        QVERIFY(received->releases >= 1);
    }

    void keysGoToTheHostButTheChordsStay() {
        RemoteInput input;
        QList<QByteArray> sent;
        connect(&input, &RemoteInput::sent, this, [&](const QByteArray &message, bool) { sent << message; });
        QSignalSpy disconnects(&input, &RemoteInput::disconnectRequested);
        const auto key = [&](QEvent::Type type, int qtKey, quint32 evdev, Qt::KeyboardModifiers modifiers = {}) {
            QKeyEvent event(type, qtKey, modifiers, evdev + 8, 0, 0);
            QCoreApplication::sendEvent(&input, &event);
        };

        key(QEvent::KeyPress, Qt::Key_A, 30);
        QVERIFY(sent.isEmpty());
        input.setActive(true);
        key(QEvent::KeyPress, Qt::Key_A, 30);
        key(QEvent::KeyRelease, Qt::Key_A, 30);
        QCOMPARE(sent, (QList<QByteArray>{protocol::key(true, "KeyA", 0), protocol::key(false, "KeyA", 0)}));

        sent.clear();
        const Qt::KeyboardModifiers chord = Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier;
        key(QEvent::KeyPress, Qt::Key_Control, 29);
        key(QEvent::KeyPress, Qt::Key_Alt, 56, Qt::ControlModifier);
        key(QEvent::KeyPress, Qt::Key_Shift, 42, Qt::ControlModifier | Qt::AltModifier);
        QCOMPARE(sent.size(), 3);
        QCOMPARE(sent[2], protocol::key(true, "ShiftLeft", protocol::Shift | protocol::Control | protocol::Alt));
        sent.clear();
        key(QEvent::KeyPress, Qt::Key_Q, 16, chord);
        QCOMPARE(disconnects.count(), 1);
        // The host sees the three let go of, and never sees Q.
        QCOMPARE(sent.size(), 3);
        for (const QByteArray &message : std::as_const(sent))
            QCOMPARE(message[0], char(0x06));
        sent.clear();
        key(QEvent::KeyRelease, Qt::Key_Q, 16, chord);
        key(QEvent::KeyRelease, Qt::Key_Shift, 42, chord);
        QVERIFY(sent.isEmpty());

        // Z hands the desktop its shortcuts back, and takes them again.
        QVERIFY(input.capturing());
        key(QEvent::KeyPress, Qt::Key_Z, 44, chord);
        QVERIFY(!input.capturing());
        key(QEvent::KeyPress, Qt::Key_Z, 44, chord);
        QVERIFY(input.capturing());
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

    void onlyAFloatingWindowChangesShape() {
        for (const bool floating : {true, false}) {
            QTemporaryDir hypr;
            const QString command = fakeHyprctl(hypr.path());
            QVERIFY(write(hypr.filePath("response.json"),
                          QString("[{\"pid\":1,\"floating\":true,\"fullscreen\":0},"
                                  "{\"pid\":%1,\"floating\":%2,\"fullscreen\":0}]")
                              .arg(QCoreApplication::applicationPid())
                              .arg(floating ? "true" : "false")
                              .toUtf8()));
            QWindow window;
            window.setMinimumSize({200, 150});
            window.resize(480, 400);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));

            WindowFit fit(nullptr, command);
            fit.fit(&window, {1920, 1080});
            QTRY_COMPARE(lines(hypr.filePath("calls")), 1);
            if (floating) {
                QTRY_COMPARE(window.size(), QSize(480, 270));
                // The limits are let go once the window has its shape.
                QTRY_COMPARE(window.minimumSize(), QSize(200, 150));
                QCOMPARE(window.size(), QSize(480, 270));
            } else {
                QTest::qWait(700);
                QCOMPARE(window.size(), QSize(480, 400));
                QCOMPARE(window.minimumSize(), QSize(200, 150));
            }
        }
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
        WindowFit windowFit;
        engine.rootContext()->setContextProperty("windowFit", &windowFit);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Nothing found, and no video until there is something to watch.
        auto *empty = item(window->contentItem(), "empty");
        QVERIFY(empty);
        QVERIFY(empty->isVisible());
        QCOMPARE(item(window->contentItem(), "videoLoader")->property("active").toBool(), false);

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
};


QTEST_MAIN(TailviewTests)
#include "tailview_tests.moc"
