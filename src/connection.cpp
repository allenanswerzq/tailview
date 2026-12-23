#include "connection.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaEnum>
#include <QNetworkAccessManager>
#include <QRandomGenerator>

#include "hostapi.h"
#include "log.h"
#include "videodecoder.h"

namespace {

// How often the link is judged, and how often the viewer pings.
constexpr int kLinkCheckMs = 250;
constexpr int kPingMs = 1000;
// A keyframe asked for because pictures went missing, at most this often.
constexpr int kKeyframeAskMs = 1000;

QString sizeText(const QSize &size) {
    return QStringLiteral("%1 × %2").arg(size.width()).arg(size.height());
}

} // namespace

Connection::Connection(QNetworkAccessManager *network, VideoDecoder *decoder, QObject *parent)
    : QObject(parent), m_network(network), m_decoder(decoder) {
    // Like a browser tab's id: the host keeps one session per viewer.
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int i = 0; i < 16; ++i)
        m_clientId += QChar(alphabet[QRandomGenerator::global()->bounded(36)]);

    m_clock.start();
    m_linkTimer.setInterval(kLinkCheckMs);
    connect(&m_linkTimer, &QTimer::timeout, this, &Connection::watchLink);
    m_pingTimer.setInterval(kPingMs);
    connect(&m_pingTimer, &QTimer::timeout, this, &Connection::ping);
    m_watchdog.setSingleShot(true);
    m_dropped.setSingleShot(true);
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, &Connection::open);
    connect(&m_dropped, &QTimer::timeout, this, [this] { retry(tr("The connection dropped.")); });
    connect(&m_watchdog, &QTimer::timeout, this, [this] {
        // No picture yet: ask for a keyframe once, then start over.
        if (!m_rtc || m_hasPicture)
            return;
        if (++m_watchdogStrikes == 1) {
            say(QStringLiteral("No picture yet: asking for a keyframe"));
            m_rtc->requestKeyframe();
            m_rtc->sendText("request-keyframe");
            m_watchdog.start(4000);
        } else {
            retry(tr("No picture arrived from the host."));
        }
    });
    connect(decoder, &VideoDecoder::picture, this, [this](const QSize &size) {
        if (!m_rtc)
            return;
        if (m_hasPicture && size != m_pictureSize) {
            say(m_screenAskedMs >= 0 ? QStringLiteral("Pictures now %1, %2 ms after the window asked for its screen")
                                           .arg(sizeText(size))
                                           .arg(m_clock.elapsed() - m_screenAskedMs)
                                     : QStringLiteral("Pictures now %1").arg(sizeText(size)));
            m_screenAskedMs = -1;
        }
        m_pictureSize = size;
        if (m_hasPicture)
            return;
        m_hasPicture = true;
        m_attempts = 0;
        m_watchdog.stop();
        say(QStringLiteral("First picture, %1, %2 ms after asking").arg(sizeText(size)).arg(m_clock.elapsed() - m_openedMs));
        m_rtc->sendText("video-ready");
        setState(State::Streaming);
        // The window may have changed while the session started.
        if (m_options.screen.isValid() && m_options.screen != m_screenAsked)
            sendScreen();
    });
    connect(decoder, &VideoDecoder::keyframeNeeded, this, [this] {
        if (m_rtc)
            askForKeyframe(QStringLiteral("the decoder couldn't use a frame"));
    });
}

Connection::~Connection() {
    stop();
}

void Connection::start(const QUrl &host, const Options &options) {
    stop();
    m_host = host;
    m_options = options;
    m_attempts = 0;
    say(m_options.screen.isValid() ? QStringLiteral("Watching a screen of its own, %1 at scale %2")
                                         .arg(sizeText(m_options.screen.pixels))
                                         .arg(m_options.screen.scale)
                                   : QStringLiteral("Watching %1").arg(m_options.display));
    setState(State::Starting);
    open();
}

void Connection::stop() {
    if (m_state != State::Idle)
        say(QStringLiteral("Stopped"));
    ++m_generation;
    m_watchdog.stop();
    m_dropped.stop();
    m_retry.stop();
    retire(true);
    setState(State::Idle);
}

void Connection::setState(State state) {
    if (m_state == state)
        return;
    say(QStringLiteral("Now %1").arg(QLatin1String(QMetaEnum::fromType<State>().valueToKey(int(state)))));
    m_state = state;
    if (state == State::Streaming) {
        m_linkSinceMs = m_clock.elapsed();
        m_linkTimer.start();
        m_pingTimer.start();
        ping();
    } else {
        m_linkTimer.stop();
        m_pingTimer.stop();
    }
    if (m_link != LinkWatch::Status::Fine && state != State::Streaming) {
        m_link = LinkWatch::Status::Fine;
        emit linkChanged();
    }
    emit stateChanged();
}

void Connection::retire(bool tellHost) {
    // Starting over, the host isn't told: the next offer takes the session's
    // place, and the screen made for it with its windows. The id stays, for
    // the goodbye should no session come of it.
    if (tellHost && !m_sessionId.isEmpty() && m_network)
        hostapi::request(m_network, m_host, "DELETE", "/api/sessions/" + m_sessionId, {}, 5000, m_network,
                         [](const hostapi::Reply &) {});
    if (tellHost)
        m_sessionId.clear();
    m_screenPending = false;
    if (m_rtc) {
        // The session may be the one emitting right now; it goes once its
        // signal returns.
        m_rtc->close();
        m_rtc->disconnect(this);
        m_rtc.release()->deleteLater();
    }
}

void Connection::open() {
    const int generation = ++m_generation;
    retire(false);
    m_hasPicture = false;
    m_watchdogStrikes = 0;
    m_watch.reset();
    m_pings.clear();
    m_stallEndedMs = -1;
    m_pictureSize = {};
    m_screenAskedMs = -1;
    m_openedMs = m_clock.elapsed();
    m_firstBeatMs = -1;
    if (m_decoder)
        m_decoder->reset();

    m_rtc = std::make_unique<RtcSession>();
    RtcSession *rtc = m_rtc.get();
    QPointer<VideoDecoder> decoder = m_decoder;
    VideoDecoder *sink = decoder.data();
    rtc->onFrame = [sink](EncodedFrame &&frame) {
        if (sink)
            sink->push(std::move(frame));
    };
    connect(rtc, &RtcSession::hostMessage, this, &Connection::hostMessage);
    connect(rtc, &RtcSession::note, this, &Connection::say);
    connect(rtc, &RtcSession::stateChanged, this, [this](RtcSession::State state) {
        say(QStringLiteral("Connection %1").arg(QString::fromLatin1(QMetaEnum::fromType<RtcSession::State>().valueToKey(int(state))).toLower()));
        switch (state) {
        case RtcSession::State::Connected:
            if (m_rtc)
                if (const QString path = m_rtc->path(); !path.isEmpty())
                    say(QStringLiteral("Connected from %1").arg(path));
            m_dropped.stop();
            if (!m_hasPicture)
                m_watchdog.start(4000);
            break;
        case RtcSession::State::Disconnected:
            // Wi-Fi blinks; give it a moment before starting over.
            m_dropped.start(2500);
            break;
        case RtcSession::State::Failed:
            retry(tr("The connection failed."));
            break;
        default:
            break;
        }
    });

    QString error;
    const QString offer = rtc->createOffer(m_options.codec, &error);
    if (offer.isEmpty()) {
        finish(tr("WebRTC couldn't start: %1").arg(error));
        return;
    }
    QJsonObject body{
        {"sdp", offer},
        {"fps", m_options.fps},
        {"clientId", m_clientId},
    };
    if (m_options.screen.isValid()) {
        body["screen"] = m_options.screen.toJson();
        m_screenAsked = m_options.screen;
    } else {
        body["displayID"] = m_options.display;
    }
    switch (m_options.codec) {
    case CodecChoice::H264: body["codec"] = "H264"; break;
    case CodecChoice::H265: body["codec"] = "H265"; break;
    case CodecChoice::Auto: body["preferredCodec"] = m_options.hostHasH265 ? "H265" : "H264"; break;
    }
    if (m_options.maxSize.width() >= 320 && m_options.maxSize.height() >= 320) {
        body["maxWidth"] = m_options.maxSize.width();
        body["maxHeight"] = m_options.maxSize.height();
    }
    hostapi::request(m_network, m_host, "POST", "/api/offer", body, 15000, this,
                     [this, generation, asked = m_clock.elapsed()](const hostapi::Reply &reply) {
                         if (generation != m_generation || !m_rtc)
                             return;
                         if (!reply.ok()) {
                             say(QStringLiteral("The offer failed after %1 ms (%2): %3")
                                     .arg(m_clock.elapsed() - asked)
                                     .arg(reply.status)
                                     .arg(reply.error));
                             // The host said no (a 4xx): asking again won't change its mind.
                             if (reply.status >= 400 && reply.status < 500)
                                 finish(reply.error);
                             else
                                 retry(reply.error);
                             return;
                         }
                         m_sessionId = reply.body.value("sessionID").toString();
                         say(QStringLiteral("The host answered in %1 ms with %2")
                                 .arg(m_clock.elapsed() - asked)
                                 .arg(reply.body.value("codec").toString()));
                         QString error;
                         if (!m_rtc->acceptAnswer(reply.body.value("sdp").toString(), &error)) {
                             finish(error);
                             return;
                         }
                         m_watchdog.start(8000);
                     });
}

void Connection::retry(const QString &why, bool counts) {
    say(QStringLiteral("Starting over%1: %2")
            .arg(counts ? QStringLiteral(" (attempt %1)").arg(m_attempts + 1) : QString(),
                 why.isEmpty() ? QStringLiteral("the host's displays changed") : why));
    if (counts && ++m_attempts > 3) {
        finish(why);
        return;
    }
    ++m_generation;
    m_watchdog.stop();
    m_dropped.stop();
    retire(false);
    setState(State::Reconnecting);
    m_retry.start(counts ? 400 * m_attempts : 0);
}

void Connection::finish(const QString &reason) {
    say(QStringLiteral("Ended: %1").arg(reason));
    stop();
    emit ended(reason);
}

void Connection::hostMessage(const QByteArray &data, bool text) {
    if (!text)
        return;
    if (data == "display-configuration-changed") {
        retry({}, false);
        return;
    }
    const QJsonObject message = QJsonDocument::fromJson(data).object();
    const QString type = message.value("type").toString();
    if (const auto beat = LinkWatch::readBeat(message)) {
        const qint64 now = m_clock.elapsed();
        const bool wasStalled = m_link == LinkWatch::Status::Stalled;
        const LinkWatch::Beat before = m_watch.lastBeat();
        const qint64 gap = m_watch.beat(*beat, now, m_decoder ? m_decoder->stats().decoded : 0);
        // Late, but not so late it was a stall, which says so itself.
        if (gap > 2 * beat->everyMs && !wasStalled)
            say(QStringLiteral("Beat %1 came %2 ms after the one before (every %3 ms)")
                    .arg(beat->seq)
                    .arg(gap)
                    .arg(beat->everyMs));
        if (before.seq >= 0 && beat->seq > before.seq + 1)
            say(QStringLiteral("Beats %1 to %2 never came").arg(before.seq + 1).arg(beat->seq - 1));
        watchLink();
        if (!m_hasPicture)
            awaitPicture(*beat, now);
    } else if (type == "pong") {
        const qint64 sent = m_pings.take(message.value("id").toInteger(-1));
        // One that waited out a stall says how long the stall was, which
        // the link said already, and nothing of how slow the link is.
        if (sent > 0 && sent >= m_stallEndedMs)
            m_watch.roundTrip(int(m_clock.elapsed() - sent), m_clock.elapsed());
    } else if (type == "cursor-shape")
        emit cursorShapeChanged(message.value("cursor").toString());
    else if (type == "cursor-embedded")
        emit cursorEmbeddedChanged(message.value("embedded").toBool());
    else if (type == "pointer")
        emit pointerMoved(message.value("x").toDouble(), message.value("y").toDouble(),
                          quint32(message.value("after").toInteger()));
    else if (type == "ended")
        finish(message.value("reason").toString());
    else if (type == "screen") {
        // The host has done the last change; the window may have changed since.
        m_screenPending = false;
        say(message.contains("error")
                ? QStringLiteral("The host couldn't resize the screen: %1").arg(message.value("error").toString())
                : QStringLiteral("The host made the screen %1 × %2, %3 ms after the window asked")
                      .arg(message.value("width").toInt())
                      .arg(message.value("height").toInt())
                      .arg(m_screenAskedMs >= 0 ? m_clock.elapsed() - m_screenAskedMs : -1));
        if (m_options.screen.isValid() && m_options.screen != m_screenAsked)
            sendScreen();
    }
}

void Connection::fitScreen(const ScreenSpec &screen) {
    if (!m_options.screen.isValid() || !screen.isValid() || screen == m_options.screen)
        return;
    // Kept for the next offer too, should the session start over.
    m_options.screen = screen;
    say(QStringLiteral("The window is now %1 at scale %2").arg(sizeText(screen.pixels)).arg(screen.scale));
    if (m_state == State::Streaming && !m_screenPending)
        sendScreen();
}

void Connection::sendScreen() {
    if (!m_rtc)
        return;
    QJsonObject message = m_options.screen.toJson();
    message["type"] = "screen";
    // False can mean queued as well as closed; a closed channel ends the
    // session, and the next one starts with nothing pending.
    m_rtc->sendText(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
    m_screenAsked = m_options.screen;
    m_screenPending = true;
    m_screenAskedMs = m_clock.elapsed();
}

QString Connection::codecName() const {
    if (!m_rtc)
        return {};
    const Negotiated negotiated = m_rtc->negotiated();
    if (!negotiated.ok)
        return {};
    return negotiated.codec == VideoCodec::H265 ? QStringLiteral("H.265") : QStringLiteral("H.264");
}

bool Connection::sendInput(const QByteArray &message) {
    return m_rtc && m_rtc->sendInput(message);
}

bool Connection::sendHover(const QByteArray &message) {
    return m_rtc && m_rtc->sendHover(message);
}

QString Connection::tag() const {
    return m_sessionId.isEmpty() ? m_host.host() : m_sessionId.left(8);
}

void Connection::say(const QString &line) const {
    Log::line(QStringLiteral("[%1] %2").arg(tag(), line));
}

LinkWatch::Status Connection::link() const {
    return m_state == State::Streaming ? m_link : LinkWatch::Status::Fine;
}

int Connection::stalledSeconds() const {
    return m_link == LinkWatch::Status::Stalled ? m_stalledSeconds : 0;
}

void Connection::ping() {
    if (!m_rtc)
        return;
    const qint64 now = m_clock.elapsed();
    // Pings the host never answered (one from before them) don't pile up.
    m_pings.removeIf([now](const QHash<qint64, qint64>::iterator it) { return now - it.value() > 30000; });
    const qint64 id = ++m_pingId;
    m_pings.insert(id, now);
    m_rtc->sendText(QString::fromUtf8(
        QJsonDocument(QJsonObject{{"type", "ping"}, {"id", id}}).toJson(QJsonDocument::Compact)));
}

void Connection::askForKeyframe(const QString &why) {
    const qint64 now = m_clock.elapsed();
    ++m_keyframeAsks;
    if (m_lastKeyframeAskMs < 0 || now - m_lastKeyframeAskMs >= kKeyframeAskMs)
        say(QStringLiteral("Asking for a keyframe: %1").arg(why));
    m_lastKeyframeAskMs = now;
    m_rtc->requestKeyframe();
    m_rtc->sendText("request-keyframe");
}

void Connection::awaitPicture(const LinkWatch::Beat &beat, qint64 now) {
    if (!m_rtc)
        return;
    if (m_firstBeatMs < 0)
        m_firstBeatMs = now;
    if (beat.screenOn == 0 && m_state != State::Streaming) {
        // No picture comes until the screen wakes, which moving the pointer
        // here does: the session opens without one, and the link says why.
        say(QStringLiteral("The screen there is asleep: watching without a picture until it wakes"));
        m_watchdog.stop();
        setState(State::Streaming);
        watchLink();
    } else if (beat.frames > 0 && now - m_firstBeatMs >= kKeyframeAskMs
               && (m_lastKeyframeAskMs < 0 || now - m_lastKeyframeAskMs >= kKeyframeAskMs)) {
        // The first pictures went before this end could use them.
        askForKeyframe(QStringLiteral("the host sent %1 pictures and none showed yet").arg(beat.frames));
    }
}

void Connection::watchLink() {
    if (!m_rtc || m_state != State::Streaming)
        return;
    const qint64 now = m_clock.elapsed();
    const RtcSession::Stats stats = m_rtc->stats();
    m_watch.video(m_decoder ? m_decoder->stats().decoded : 0, stats.video.packets, stats.video.lost, now);
    const LinkWatch::Status status = m_watch.status(now);
    if (status != m_link) {
        const LinkWatch::Beat &beat = m_watch.lastBeat();
        QString why;
        switch (status) {
        case LinkWatch::Status::Stalled:
            why = QStringLiteral("no beat for %1 ms, more than the %2 ms they take at worst (every %3 ms, jitter %4 ms)")
                      .arg(m_watch.silenceMs(now))
                      .arg(m_watch.stallAfterMs())
                      .arg(beat.everyMs)
                      .arg(m_watch.jitterMs());
            break;
        case LinkWatch::Status::Slow:
            why = QStringLiteral("round trip %1 ms, best %2 ms; %3% of packets lost lately, %4% usually")
                      .arg(m_watch.roundTripMs())
                      .arg(m_watch.bestRoundTripMs())
                      .arg(m_watch.recentLoss() * 100, 0, 'f', 1)
                      .arg(m_watch.usualLoss() * 100, 0, 'f', 1);
            break;
        case LinkWatch::Status::PictureLost:
            why = QStringLiteral("the host sent %1 pictures in all, the last %2 ms ago, and none showed here")
                      .arg(beat.frames)
                      .arg(beat.sinceFrameMs);
            break;
        default:
            why = QStringLiteral("as the host's beat %1 says").arg(beat.seq);
            break;
        }
        say(QStringLiteral("Link %1 (it was %2 for %3 ms): %4")
                .arg(QLatin1String(LinkWatch::name(status)), QLatin1String(LinkWatch::name(m_link)))
                .arg(now - m_linkSinceMs)
                .arg(why));
        if (m_link == LinkWatch::Status::Stalled)
            m_stallEndedMs = now;
        m_link = status;
        m_linkSinceMs = now;
        m_stalledSeconds = 0;
        emit linkChanged();
    }
    if (status == LinkWatch::Status::Stalled) {
        const int seconds = int(m_watch.silenceMs(now) / 1000);
        if (seconds != m_stalledSeconds) {
            m_stalledSeconds = seconds;
            emit linkChanged();
        }
        if (m_watch.givesUp(now)) {
            say(QStringLiteral("%1 beats missed: starting over").arg(m_watch.silenceMs(now) / std::max(1, m_watch.lastBeat().everyMs)));
            retry(tr("The connection stalled."));
        }
    } else if (status == LinkWatch::Status::PictureLost
               && (m_lastKeyframeAskMs < 0 || now - m_lastKeyframeAskMs >= kKeyframeAskMs)) {
        askForKeyframe(QStringLiteral("pictures the host sent never showed"));
    }
}
