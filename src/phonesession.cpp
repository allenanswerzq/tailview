#include "phonesession.h"

#include <QFile>
#include <QRandomGenerator>
#include <QSettings>

#include <algorithm>
#include <chrono>

#include "errands.h"
#include "log.h"
#include "phoneclipboard.h"
#include "videodecoder.h"

namespace {

// The device is asked this often whether its screen is on. Its pictures don't
// tell: a still screen sends none, and one going off sends a few more.
constexpr int kScreenAskMs = 2000;
// The server's file over a slow link.
constexpr int kPushMs = 60000;
// The server listens a moment after it starts.
constexpr int kSocketAgainMs = 100;
constexpr int kFirstPictureMs = 10000;
// adb on the device restarts to listen on another port.
constexpr int kFixedPortTries = 12;
constexpr int kFixedPortAgainMs = 500;

// Says each line it is given back; with a second word, how awake the device
// is as well.
constexpr char kEcho[] =
    "exec:while read -r n s; do w=; [ -n \"$s\" ] && w=$(dumpsys power 2>/dev/null | grep -m1 mWakefulness=); "
    "echo $n $w; done";

int64_t steadyUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

QString portKey(const QString &address) {
    return "phones/" + address + "/port";
}

} // namespace

PhoneSession::PhoneSession(const QString &settingsFile, VideoDecoder *decoder, QObject *parent)
    : Session(decoder, parent), m_settingsFile(settingsFile) {
    connect(&m_finder, &PhoneFinder::note, this, &PhoneSession::say);
    connect(&m_finder, &PhoneFinder::found, this, &PhoneSession::found);
    connect(&m_finder, &PhoneFinder::failed, this, &PhoneSession::noWayIn);
}

PhoneSession::~PhoneSession() {
    stop();
}

void PhoneSession::introduce(const QString &code, bool keepOpen) {
    m_code = code;
    m_keepOpen = keepOpen;
}

void PhoneSession::retire(bool tellHost) {
    m_finder.cancel();
    if (m_clipboard) {
        m_share->remove(m_clipboard);
        m_clipboard->deleteLater();
        m_clipboard = nullptr;
    }
    errands::letGo(m_errands);
    m_video = nullptr;
    m_control = nullptr;
    m_echo = nullptr;
    // Its server ends with the connections to it.
    if (tellHost && m_ours && !m_serial.isEmpty())
        adb::disconnectSoon(m_serial);
    if (tellHost) {
        m_ours = false;
        m_serial.clear();
    }
}

void PhoneSession::open() {
    m_errands = new QObject(this);
    m_reader = {};
    m_input = {};
    m_videoSize = {};
    m_serverLine.clear();
    m_serverError.clear();
    m_echoLine.clear();
    m_pings.clear();
    m_screenPingMs = -1;
    m_screenOn = -1;
    m_framesSeen = 0;
    if (m_attempts > 0 && m_ours) {
        // What adb still holds may be a connection that died; a new one
        // takes a moment.
        adb::ask(m_errands, "host:disconnect:" + m_serial.toUtf8(), kPushMs, [this](const adb::Answer &) { find(); });
        return;
    }
    find();
}

void PhoneSession::find() {
    const QString address = m_host.host();
    const int last = QSettings(m_settingsFile, QSettings::IniFormat).value(portKey(address), -1).toInt();
    // A code is good for one try.
    m_finder.find(address, m_host.port(-1), last, std::exchange(m_code, {}));
}

void PhoneSession::noWayIn(PhoneFinder::Trouble trouble) {
    if (trouble == PhoneFinder::Trouble::NoAnswer) {
        retry(tr("The device doesn't answer."));
    } else if (state() == State::Starting) {
        stop();
        emit setupNeeded(trouble);
    } else {
        // It worked a moment ago, and may be back in one.
        retry(tr("Wireless debugging was turned off on the device."));
    }
}

void PhoneSession::found(const QString &serial, int port, bool ours) {
    say(QStringLiteral("Connected to %1 after %2 ms").arg(serial).arg(now() - m_openedMs));
    m_serial = serial;
    m_port = port;
    m_ours |= ours;
    if (m_host.port(-1) < 0) {
        QSettings settings(m_settingsFile, QSettings::IniFormat);
        if (settings.value(portKey(m_host.host()), -1).toInt() != port)
            settings.setValue(portKey(m_host.host()), port);
    }
    if (std::exchange(m_keepOpen, false) && port != PhoneFinder::kFixedPort)
        openFixedPort();
    else
        pushServer();
}

void PhoneSession::openFixedPort() {
    adb::run(m_errands, m_serial, "exec:settings put global adb_enabled 1", {}, kPushMs, [this](const adb::Answer &) {
        adb::run(m_errands, m_serial, "tcpip:" + QByteArray::number(PhoneFinder::kFixedPort), {}, kPushMs,
                 [this](const adb::Answer &answer) {
                     say(QStringLiteral("Asked it to listen on port %1. %2")
                             .arg(PhoneFinder::kFixedPort)
                             .arg(answer.ok() ? QString::fromUtf8(answer.text).trimmed() : answer.error));
                     adb::ask(m_errands, "host:disconnect:" + m_serial.toUtf8(), kPushMs,
                              [this](const adb::Answer &) { findFixedPort(kFixedPortTries); });
                 });
    });
}

void PhoneSession::findFixedPort(int triesLeft) {
    // adb there is on its way down and up again: until it is, nothing takes
    // a connection.
    errands::later(m_errands, kFixedPortAgainMs, [this, triesLeft] {
        auto *finder = new PhoneFinder(m_errands);
        connect(finder, &PhoneFinder::note, this, &PhoneSession::say);
        connect(finder, &PhoneFinder::found, this, &PhoneSession::found);
        connect(finder, &PhoneFinder::failed, m_errands, [this, finder, triesLeft](PhoneFinder::Trouble trouble) {
            finder->deleteLater();
            if (trouble == PhoneFinder::Trouble::Asking)
                noWayIn(trouble);
            else if (triesLeft <= 1)
                find();
            else
                findFixedPort(triesLeft - 1);
        });
        finder->find(m_host.host(), PhoneFinder::kFixedPort, -1);
    });
}

void PhoneSession::pushServer() {
    QFile file(":/scrcpy-server");
    if (!file.open(QIODevice::ReadOnly)) {
        finish(tr("Tailview was built without what it runs on Android."));
        return;
    }
    const QByteArray server = file.readAll();
    m_serverId = QRandomGenerator::global()->bounded(1u << 31);
    const qint64 started = now();
    adb::run(m_errands, m_serial,
             "exec:head -c " + QByteArray::number(server.size()) + " > " + scrcpy::serverPath(m_serverId)
                 + " && echo done",
             server, kPushMs, [this, started](const adb::Answer &answer) {
                 if (answer.text.trimmed() != "done") {
                     say(QStringLiteral("The server didn't get there: %1 %2")
                             .arg(answer.error, QString::fromUtf8(answer.text)));
                     retry(tr("The connection dropped."));
                     return;
                 }
                 say(QStringLiteral("Sent the server in %1 ms").arg(now() - started));
                 startServer();
             });
}

void PhoneSession::startServer() {
    scrcpy::ServerOptions options;
    options.id = m_serverId;
    options.fps = m_options.fps;
    options.maxSize = std::max(m_options.maxSize.width(), m_options.maxSize.height());
    options.screen = m_options.screen;
    options.clipboard = m_share != nullptr;
    m_screenAsked = m_options.screen;
    auto *server = new adb::Stream(m_serial, "shell:" + scrcpy::serverCommand(options), m_errands);
    connect(server, &adb::Stream::opened, m_errands, [this] { openVideo(); });
    connect(server, &adb::Stream::arrived, m_errands, [this, server] { serverSaid(server->readAll()); });
    connect(server, &adb::Stream::closed, m_errands, [this, server](const QString &error) {
        serverSaid(server->readAll() + '\n');
        if (!error.isEmpty())
            say(QStringLiteral("The server's connection ended: %1").arg(error));
        // It said why it can't: asking again won't change that.
        if (!m_hasPicture && !m_serverError.isEmpty())
            finish(tr("The device can't show its screen: %1").arg(m_serverError));
        else
            retry(tr("The connection dropped."));
    });
    expectPicture(kFirstPictureMs);
}

void PhoneSession::serverSaid(const QByteArray &data) {
    m_serverLine += data;
    for (qsizetype end; (end = m_serverLine.indexOf('\n')) >= 0;) {
        const QString line = QString::fromUtf8(m_serverLine.left(end)).trimmed();
        m_serverLine.remove(0, end + 1);
        if (line.isEmpty())
            continue;
        say(QStringLiteral("Device: %1").arg(line));
        const QString mark = QStringLiteral("ERROR: ");
        if (const qsizetype at = line.indexOf(mark); at >= 0)
            m_serverError = line.mid(at + mark.size());
    }
}

void PhoneSession::openVideo() {
    auto *video = new adb::Stream(m_serial, "localabstract:" + scrcpy::socketName(m_serverId), m_errands);
    m_reader.onSize = [this](const QSize &size) {
        say(QStringLiteral("Its pictures are %1").arg(sizeText(size)));
        m_videoSize = size;
    };
    QPointer<VideoDecoder> decoder = m_decoder;
    m_reader.onFrame = [decoder](EncodedFrame &&frame) {
        if (decoder)
            decoder->push(std::move(frame));
    };
    connect(video, &adb::Stream::opened, m_errands, [this, video] {
        m_video = video;
        openControl();
    });
    connect(video, &adb::Stream::arrived, m_errands, [this, video] {
        m_reader.read(video->readAll(), steadyUs());
        if (m_reader.failed()) {
            say(QStringLiteral("Its pictures make no sense"));
            retry(tr("No picture arrived from the host."));
        }
    });
    connect(video, &adb::Stream::closed, m_errands, [this, video](const QString &) {
        if (video == m_video) {
            // The server says why in a moment, when it was the one to end.
            errands::later(m_errands, kSocketAgainMs * 5, [this] { retry(tr("The connection dropped.")); });
            return;
        }
        // The server isn't listening yet.
        video->deleteLater();
        errands::later(m_errands, kSocketAgainMs, [this] { openVideo(); });
    });
}

void PhoneSession::openControl() {
    m_control = new adb::Stream(m_serial, "localabstract:" + scrcpy::socketName(m_serverId), m_errands);
    connect(m_control, &adb::Stream::opened, m_errands, [this] {
        m_control->write(m_input.start());
        openEcho();
        if (!m_share || m_clipboard)
            return;
        m_clipboard = new PhoneClipboard(
            m_host.host(),
            [this](const QByteArray &message) {
                if (m_control)
                    m_control->write(message);
            },
            this);
        m_clipboard->setInUse(m_typing);
        m_share->add(m_clipboard);
    });
    // The server tells of the clipboard and the keyboard's lights.
    connect(m_control, &adb::Stream::arrived, m_errands, [this] {
        const QByteArray said = m_control->readAll();
        if (m_clipboard)
            m_clipboard->arrived(said);
    });
}

void PhoneSession::openEcho() {
    m_echo = new adb::Stream(m_serial, kEcho, m_errands);
    connect(m_echo, &adb::Stream::arrived, m_errands, [this] {
        m_echoLine += m_echo->readAll();
        for (qsizetype end; m_echo && (end = m_echoLine.indexOf('\n')) >= 0;) {
            const QByteArray line = m_echoLine.left(end);
            m_echoLine.remove(0, end + 1);
            echoed(line);
        }
    });
}

void PhoneSession::ping() {
    if (!m_echo || !m_echo->isOpen())
        return;
    const qint64 now = this->now();
    const uint64_t frames = m_reader.stats().frames;
    const bool moved = frames != std::exchange(m_framesSeen, frames);
    const bool due = m_screenPingMs < 0 || now - m_screenPingMs >= kScreenAskMs;
    // A display of its own shows on whatever the device's screen does. One
    // that was off and sends pictures may be on again.
    const bool screen = !m_options.screen.isValid() && (due || (moved && m_screenOn == 0));
    if (screen)
        m_screenPingMs = now;
    const qint64 id = ++m_pingId;
    m_pings.insert(id, {now, screen});
    m_echo->write(QByteArray::number(id) + (screen ? " screen\n" : "\n"));
}

void PhoneSession::echoed(const QByteArray &line) {
    const Ping ping = m_pings.take(line.split(' ').constFirst().toLongLong());
    if (ping.sentMs <= 0)
        return;
    const qint64 now = this->now();
    // It answers over the connection the pictures come on, so its answers
    // tell how that is doing, as a host's beats do.
    if (ping.screen && line.contains('='))
        m_screenOn = line.contains("=Awake") || line.contains("=Dreaming") ? 1 : 0;
    LinkWatch::Beat beat;
    beat.seq = m_pingId;
    beat.everyMs = kPingMs;
    beat.screenOn = m_screenOn;
    m_watch.beat(beat, now, m_decoder ? m_decoder->stats().decoded : 0);
    // One that waited out a stall says nothing of how slow the link is.
    if (!ping.screen && ping.sentMs >= m_stallEndedMs)
        m_watch.roundTrip(int(now - ping.sentMs), now);
    watchLink();
}

Session::Stats PhoneSession::stats() const {
    return {m_reader.stats(), {}, m_watch.roundTripMs()};
}

bool PhoneSession::sendInput(const QByteArray &message) {
    if (!m_control || !m_control->isOpen())
        return false;
    const std::optional<protocol::InputEvent> event = protocol::parse(message);
    if (!event)
        return true;
    if (link() == LinkWatch::Status::Asleep) {
        using Type = protocol::InputEvent::Type;
        // The first press wakes it, and does nothing else, as on the device.
        if (event->type == Type::ButtonDown || (event->type == Type::KeyDown && !event->repeat)) {
            say(QStringLiteral("Waking its screen"));
            m_control->write(scrcpy::wake());
            m_screenPingMs = -1;
        }
        return true;
    }
    if (const QByteArray out = m_input.translate(*event, m_videoSize); !out.isEmpty())
        m_control->write(out);
    return true;
}

void PhoneSession::setTyping(bool typing) {
    Session::setTyping(typing);
    m_typing = typing;
    if (m_clipboard)
        m_clipboard->setInUse(typing);
}

void PhoneSession::requestKeyframe() {
    if (m_control)
        m_control->write(scrcpy::resetVideo());
}

void PhoneSession::sendScreen() {
    // How big things are on a display is settled when it is made.
    if (m_options.screen.scale != m_screenAsked.scale) {
        retry({}, false);
        return;
    }
    if (!m_control)
        return;
    m_control->write(scrcpy::resizeDisplay(m_options.screen.pixels));
    m_screenAsked = m_options.screen;
    m_screenAskedMs = now();
}

#include "moc_phonesession.cpp"
