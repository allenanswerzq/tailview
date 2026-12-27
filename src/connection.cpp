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

// Pictures the host sent before this end could use them: asked for anew after
// this long, and as often.
constexpr int kAwaitPictureMs = 1000;

} // namespace

Connection::Connection(QNetworkAccessManager *network, VideoDecoder *decoder, QObject *parent)
    : Session(decoder, parent), m_network(network) {
    // Like a browser tab's id: the host keeps one session per viewer.
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int i = 0; i < 16; ++i)
        m_clientId += QChar(alphabet[QRandomGenerator::global()->bounded(36)]);

    m_dropped.setSingleShot(true);
    connect(&m_dropped, &QTimer::timeout, this, [this] { retry(tr("The connection dropped.")); });
}

Connection::~Connection() {
    stop();
}

void Connection::firstPicture() {
    m_rtc->sendText("video-ready");
}

void Connection::requestKeyframe() {
    m_rtc->requestKeyframe();
    m_rtc->sendText("request-keyframe");
}

void Connection::retire(bool tellHost) {
    m_dropped.stop();
    // Starting over, the host isn't told: the next offer takes the session's
    // place, and the screen made for it with its windows. The id stays, for
    // the goodbye should no session come of it.
    if (tellHost && !m_sessionId.isEmpty() && m_network)
        hostapi::request(m_network, m_host, "DELETE", "/api/sessions/" + m_sessionId, {}, 5000, m_network,
                         [](const hostapi::Reply &) {});
    if (tellHost)
        m_sessionId.clear();
    if (m_rtc) {
        // The session may be the one emitting right now; it goes once its
        // signal returns.
        m_rtc->close();
        m_rtc->disconnect(this);
        m_rtc.release()->deleteLater();
    }
}

void Connection::open() {
    const int generation = m_generation;
    m_pings.clear();
    m_firstBeatMs = -1;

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
                expectPicture(4000);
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
                     [this, generation, asked = now()](const hostapi::Reply &reply) {
                         if (generation != m_generation || !m_rtc)
                             return;
                         if (!reply.ok()) {
                             say(QStringLiteral("The offer failed after %1 ms (%2): %3")
                                     .arg(now() - asked)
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
                                 .arg(now() - asked)
                                 .arg(reply.body.value("codec").toString()));
                         QString error;
                         if (!m_rtc->acceptAnswer(reply.body.value("sdp").toString(), &error)) {
                             finish(error);
                             return;
                         }
                         expectPicture(8000);
                     });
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
        const qint64 now = this->now();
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
            awaitPicture(*beat);
    } else if (type == "pong") {
        const qint64 sent = m_pings.take(message.value("id").toInteger(-1));
        // One that waited out a stall says how long the stall was, which
        // the link said already, and nothing of how slow the link is.
        if (sent > 0 && sent >= m_stallEndedMs)
            m_watch.roundTrip(int(now() - sent), now());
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
                      .arg(m_screenAskedMs >= 0 ? now() - m_screenAskedMs : -1));
        if (m_options.screen.isValid() && m_options.screen != m_screenAsked)
            sendScreen();
    }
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
    m_screenAskedMs = now();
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

void Connection::sendKeysHere() {
    if (m_rtc)
        m_rtc->sendText(QStringLiteral("{\"type\":\"keys\"}"));
}

bool Connection::sendHover(const QByteArray &message) {
    return m_rtc && m_rtc->sendHover(message);
}

QString Connection::tag() const {
    return m_sessionId.isEmpty() ? m_host.host() : m_sessionId.left(8);
}

Session::Stats Connection::stats() const {
    if (!m_rtc)
        return {};
    const RtcSession::Stats stats = m_rtc->stats();
    return {stats.video, stats.roundTripMs};
}

void Connection::ping() {
    if (!m_rtc)
        return;
    const qint64 now = this->now();
    // Pings the host never answered (one from before them) don't pile up.
    m_pings.removeIf([now](const QHash<qint64, qint64>::iterator it) { return now - it.value() > 30000; });
    const qint64 id = ++m_pingId;
    m_pings.insert(id, now);
    m_rtc->sendText(QString::fromUtf8(
        QJsonDocument(QJsonObject{{"type", "ping"}, {"id", id}}).toJson(QJsonDocument::Compact)));
}

void Connection::awaitPicture(const LinkWatch::Beat &beat) {
    if (!m_rtc)
        return;
    const qint64 now = this->now();
    if (m_firstBeatMs < 0)
        m_firstBeatMs = now;
    if (beat.screenOn == 0 && state() != State::Streaming) {
        // No picture comes until the screen wakes, which moving the pointer
        // here does: the session opens without one, and the link says why.
        say(QStringLiteral("The screen there is asleep: watching without a picture until it wakes"));
        m_watchdog.stop();
        setState(State::Streaming);
        watchLink();
    } else if (beat.frames > 0 && now - m_firstBeatMs >= kAwaitPictureMs
               && (m_lastKeyframeAskMs < 0 || now - m_lastKeyframeAskMs >= kAwaitPictureMs)) {
        // The first pictures went before this end could use them.
        askForKeyframe(QStringLiteral("the host sent %1 pictures and none showed yet").arg(beat.frames));
    }
}
