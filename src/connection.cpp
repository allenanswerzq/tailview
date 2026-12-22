#include "connection.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QRandomGenerator>

#include "hostapi.h"
#include "videodecoder.h"

Connection::Connection(QNetworkAccessManager *network, VideoDecoder *decoder, QObject *parent)
    : QObject(parent), m_network(network), m_decoder(decoder) {
    // Like a browser tab's id: the host keeps one session per viewer.
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int i = 0; i < 16; ++i)
        m_clientId += QChar(alphabet[QRandomGenerator::global()->bounded(36)]);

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
            m_rtc->requestKeyframe();
            m_rtc->sendText("request-keyframe");
            m_watchdog.start(4000);
        } else {
            retry(tr("No picture arrived from the host."));
        }
    });
    connect(decoder, &VideoDecoder::picture, this, [this] {
        if (!m_rtc || m_hasPicture)
            return;
        m_hasPicture = true;
        m_attempts = 0;
        m_watchdog.stop();
        m_rtc->sendText("video-ready");
        setState(State::Streaming);
    });
    connect(decoder, &VideoDecoder::keyframeNeeded, this, [this] {
        if (m_rtc) {
            m_rtc->requestKeyframe();
            m_rtc->sendText("request-keyframe");
        }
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
    setState(State::Starting);
    open();
}

void Connection::stop() {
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
    m_state = state;
    emit stateChanged();
}

void Connection::retire(bool tellHost) {
    if (tellHost && !m_sessionId.isEmpty() && m_network)
        hostapi::request(m_network, m_host, "DELETE", "/api/sessions/" + m_sessionId, {}, 5000, m_network,
                         [](const hostapi::Reply &) {});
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
    const int generation = ++m_generation;
    retire(true);
    m_hasPicture = false;
    m_watchdogStrikes = 0;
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
    connect(rtc, &RtcSession::stateChanged, this, [this](RtcSession::State state) {
        switch (state) {
        case RtcSession::State::Connected:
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
    const QString offer = rtc->createOffer(m_options.codec, m_options.audio, &error);
    if (offer.isEmpty()) {
        finish(tr("WebRTC couldn't start: %1").arg(error));
        return;
    }
    QJsonObject body{
        {"sdp", offer},
        {"displayID", m_options.display},
        {"fps", m_options.fps},
        {"audio", m_options.audio},
        {"showCursor", false},
        {"clientId", m_clientId},
    };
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
                     [this, generation](const hostapi::Reply &reply) {
                         if (generation != m_generation || !m_rtc)
                             return;
                         if (!reply.ok()) {
                             // The host said no (a 4xx): asking again won't change its mind.
                             if (reply.status >= 400 && reply.status < 500)
                                 finish(reply.error);
                             else
                                 retry(reply.error);
                             return;
                         }
                         m_sessionId = reply.body.value("sessionID").toString();
                         QString error;
                         if (!m_rtc->acceptAnswer(reply.body.value("sdp").toString(), &error)) {
                             finish(error);
                             return;
                         }
                         m_watchdog.start(8000);
                     });
}

void Connection::retry(const QString &why, bool counts) {
    if (counts && ++m_attempts > 3) {
        finish(why);
        return;
    }
    ++m_generation;
    m_watchdog.stop();
    m_dropped.stop();
    retire(true);
    setState(State::Reconnecting);
    m_retry.start(counts ? 400 * m_attempts : 0);
}

void Connection::finish(const QString &reason) {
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
    if (data == "direction-switched") {
        finish(tr("The host is now viewing this computer instead."));
        return;
    }
    const QJsonObject message = QJsonDocument::fromJson(data).object();
    const QString type = message.value("type").toString();
    if (type == "cursor-shape")
        emit cursorShapeChanged(message.value("cursor").toString());
    else if (type == "cursor-embedded")
        emit cursorEmbeddedChanged(message.value("embedded").toBool());
    else if (type == "direction-switched")
        finish(tr("The host is now viewing this computer instead."));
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
