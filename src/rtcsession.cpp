#include "rtcsession.h"

#include <QCoreApplication>
#include <QMap>
#include <QMetaObject>
#include <QPointer>
#include <QRandomGenerator>
#include <QStringList>

#include <rtc/rtc.hpp>

#include <chrono>

#include "rtcsettings.h"
#include "rtcwords.h"
#include "sound.h"

namespace {

int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const char *kTransportCcUri = "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01";

} // namespace

Negotiated readAnswer(const QString &sdp) {
    Negotiated result;
    QString section;
    QStringList videoTypes;
    QMap<int, QString> videoCodecs;
    QMap<int, int> rtxFor;
    for (QString line : sdp.split('\n')) {
        line = line.trimmed();
        if (line.startsWith("m=")) {
            const QStringList fields = line.mid(2).split(' ', Qt::SkipEmptyParts);
            section = fields.value(0);
            const bool active = fields.value(1) != "0";
            if (section == "video" && active)
                videoTypes = fields.mid(3);
            continue;
        }
        if (section != "video")
            continue;
        if (line.startsWith("a=rtpmap:")) {
            const QStringList parts = line.mid(9).split(' ');
            videoCodecs.insert(parts.value(0).toInt(), parts.value(1).section('/', 0, 0).toUpper());
        } else if (line.startsWith("a=fmtp:")) {
            const int type = line.mid(7).section(' ', 0, 0).toInt();
            for (const QString &parameter : line.section(' ', 1).split(';')) {
                if (parameter.trimmed().startsWith("apt="))
                    rtxFor.insert(type, parameter.trimmed().mid(4).toInt());
            }
        } else if (line.startsWith("a=extmap:") && line.contains(kTransportCcUri)) {
            result.transportCcId = line.mid(9).section(' ', 0, 0).section('/', 0, 0).toInt();
        }
    }
    for (const QString &type : videoTypes) {
        const QString codec = videoCodecs.value(type.toInt());
        if (codec == "H264" || codec == "H265") {
            result.videoPayloadType = type.toInt();
            result.codec = codec == "H265" ? VideoCodec::H265 : VideoCodec::H264;
            result.ok = true;
            break;
        }
    }
    for (auto it = rtxFor.begin(); it != rtxFor.end(); ++it) {
        if (it.value() == result.videoPayloadType && videoCodecs.value(it.key()) == "RTX")
            result.rtxPayloadType = it.key();
    }
    return result;
}

class RtcSession::Handler : public rtc::MediaHandler {
public:
    explicit Handler(RtcSession *session) : m_session(session) {}
    void incoming(rtc::message_vector &messages, const rtc::message_callback &) override {
        m_session->incoming(messages);
    }

private:
    RtcSession *m_session;
};

RtcSession::RtcSession(QObject *parent)
    : QObject(parent), m_alive(std::make_shared<std::atomic<bool>>(true)) {
    rtcsettings::apply();
    m_localSsrc = QRandomGenerator::global()->generate() | 1;
}

RtcSession::~RtcSession() {
    close();
}

void RtcSession::post(std::function<void()> call) {
    // The libdatachannel callbacks run on its threads; Qt signals go out on
    // the GUI thread, and never after close().
    QPointer<RtcSession> self(this);
    auto alive = m_alive;
    QMetaObject::invokeMethod(
        QCoreApplication::instance(),
        [self, alive, call = std::move(call)] {
            if (*alive && self)
                call();
        },
        Qt::QueuedConnection);
}

QString RtcSession::createOffer(CodecChoice codec, QString *error) {
    try {
        rtc::Configuration config;
        config.disableAutoNegotiation = true;
        m_pc = std::make_shared<rtc::PeerConnection>(config);
        m_pc->setMediaHandler(std::make_shared<Handler>(this));

        m_pc->onStateChange([this](rtc::PeerConnection::State state) {
            post([this, state] {
                switch (state) {
                case rtc::PeerConnection::State::New: emit stateChanged(State::New); break;
                case rtc::PeerConnection::State::Connecting: emit stateChanged(State::Connecting); break;
                case rtc::PeerConnection::State::Connected: emit stateChanged(State::Connected); break;
                case rtc::PeerConnection::State::Disconnected: emit stateChanged(State::Disconnected); break;
                case rtc::PeerConnection::State::Failed: emit stateChanged(State::Failed); break;
                case rtc::PeerConnection::State::Closed: emit stateChanged(State::Closed); break;
                }
            });
        });
        m_pc->onIceStateChange([this](rtc::PeerConnection::IceState state) {
            post([this, state] { emit note(QStringLiteral("ICE %1").arg(rtcwords::ice(int(state)))); });
        });

        // The channels first, as the browser viewer makes them.
        m_input = m_pc->createDataChannel("input");
        rtc::DataChannelInit unordered;
        unordered.reliability.unordered = true;
        unordered.reliability.maxRetransmits = 0;
        m_mouse = m_pc->createDataChannel("mouse", unordered);
        m_clipboard = m_pc->createDataChannel("clipboard");
        // Hands on what comes on a channel.
        const auto hear = [this](rtc::DataChannel &channel, void (RtcSession::*came)(const QByteArray &, bool)) {
            channel.onMessage([this, came](rtc::message_variant data) {
                if (const auto *text = std::get_if<std::string>(&data)) {
                    QByteArray bytes(text->data(), qsizetype(text->size()));
                    post([this, came, bytes] { emit (this->*came)(bytes, true); });
                } else if (const auto *binary = std::get_if<rtc::binary>(&data)) {
                    QByteArray bytes(reinterpret_cast<const char *>(binary->data()), qsizetype(binary->size()));
                    post([this, came, bytes] { emit (this->*came)(bytes, false); });
                }
            });
        };
        m_input->onOpen([this] { post([this] { emit inputOpened(); }); });
        hear(*m_input, &RtcSession::hostMessage);
        m_clipboard->onOpen([this] { post([this] { emit clipboardOpened(); }); });
        hear(*m_clipboard, &RtcSession::clipboardMessage);

        rtc::Description::Video video("0", rtc::Description::Direction::RecvOnly);
        // Payload types as Chrome numbers them. Every codec gets NACK, PLI,
        // and transport-wide feedback; addVideoCodec adds the first two.
        if (codec != CodecChoice::H264) {
            video.addH265Codec(98, std::string("level-id=153;profile-id=1;tier-flag=0;tx-mode=SRST"));
            video.addRtxCodec(99, 98, 90000);
        }
        if (codec != CodecChoice::H265) {
            video.addH264Codec(96, std::string("level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640034"));
            video.addRtxCodec(97, 96, 90000);
        }
        for (int type : {96, 98}) {
            if (video.hasPayloadType(type)) {
                auto *map = video.rtpMap(type);
                map->removeFeedback("goog-remb");
                map->addFeedback("transport-cc");
            }
        }
        video.addExtMap(rtc::Description::Entry::ExtMap(3, kTransportCcUri));
        m_video = m_pc->addTrack(video);

        // A host from before there was sound takes this, and sends nothing.
        rtc::Description::Audio sound("sound", rtc::Description::Direction::RecvOnly);
        sound.addAudioCodec(sound::kRedundantType, "red",
                            std::to_string(sound::kOpusType) + "/" + std::to_string(sound::kOpusType));
        sound.addOpusCodec(sound::kOpusType);
        m_soundTrack = m_pc->addTrack(sound);

        m_pc->setLocalDescription(rtc::Description::Type::Offer);
        const auto local = m_pc->localDescription();
        if (!local) {
            if (error)
                *error = tr("WebRTC made no offer.");
            return {};
        }
        return QString::fromStdString(std::string(*local));
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return {};
    }
}

bool RtcSession::acceptAnswer(const QString &sdp, QString *error) {
    const Negotiated negotiated = readAnswer(sdp);
    if (!negotiated.ok) {
        if (error)
            *error = tr("The host answered without H.264 or H.265 video.");
        return false;
    }
    {
        std::lock_guard lock(m_mutex);
        m_negotiated = negotiated;
        VideoReceiver::Config config;
        config.codec = negotiated.codec;
        config.payloadType = negotiated.videoPayloadType;
        config.rtxPayloadType = negotiated.rtxPayloadType;
        config.localSsrc = m_localSsrc;
        m_receiver = std::make_unique<VideoReceiver>(config);
        m_receiver->onFrame = [this](EncodedFrame &&frame) {
            if (onFrame)
                onFrame(std::move(frame));
        };
        m_receiver->sendRtcp = [this](std::vector<uint8_t> &&packet) { sendRtcp(std::move(packet)); };
    }
    try {
        auto sound = std::make_shared<SoundReceiver>();
        {
            std::lock_guard lock(m_mutex);
            m_sound = std::move(sound);
        }
        m_pc->setRemoteDescription(rtc::Description(sdp.toStdString(), "answer"));
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return false;
    }
    m_timer = std::thread([this] { tick(); });
    return true;
}

void RtcSession::incoming(rtc::message_vector &messages) {
    const int64_t now = nowUs();
    std::lock_guard lock(m_mutex);
    for (const auto &message : messages) {
        const auto *data = reinterpret_cast<const uint8_t *>(message->data());
        const size_t size = message->size();
        if (message->type == rtc::Message::Control) {
            if (m_receiver) {
                for (const auto &report : rtp::senderReports(data, size))
                    m_receiver->senderReport(report, now);
            }
            continue;
        }
        const auto packet = rtp::parse(data, size, m_negotiated.transportCcId);
        if (!packet)
            continue;
        if (packet->transportSequence)
            m_feedback.received(*packet->transportSequence, now);
        if (m_receiver && (packet->payloadType == m_negotiated.videoPayloadType
                           || packet->payloadType == m_negotiated.rtxPayloadType)) {
            m_receiver->receive(*packet, now);
        } else if (m_sound && packet->payloadType == sound::kRedundantType) {
            if (m_sound->receive(*packet, now))
                post([this] { emit soundCame(); });
        }
    }
    // Everything was handled here; the tracks have nothing left to do.
    messages.clear();
}

void RtcSession::sendRtcp(std::vector<uint8_t> &&packet) {
    // Called with m_mutex held. By the track: what libdatachannel gives a
    // connection's media handler to send with puts the packet among the data
    // channels', where the host drops it, and no lost packet ever comes again.
    try {
        if (m_video && m_video->isOpen())
            m_video->send(reinterpret_cast<const std::byte *>(packet.data()), packet.size());
    } catch (const std::exception &) {
        // The connection is going; the next one starts over.
    }
}

void RtcSession::tick() {
    int64_t lastFeedback = 0, lastRoundTrip = 0;
    std::unique_lock lock(m_mutex);
    while (!m_stopping) {
        m_wake.wait_for(lock, std::chrono::milliseconds(5));
        if (m_stopping)
            break;
        const int64_t now = nowUs();
        if (now - lastRoundTrip > 1000000 && m_pc) {
            lastRoundTrip = now;
            lock.unlock();
            const auto rtt = m_pc->rtt();
            lock.lock();
            if (rtt) {
                m_roundTripMs = int(rtt->count());
                if (m_receiver)
                    m_receiver->setRoundTrip(int64_t(rtt->count()) * 1000);
            }
        }
        if (m_receiver)
            m_receiver->poll(now);
        if (now - lastFeedback >= 50000 && m_receiver) {
            lastFeedback = now;
            for (auto &packet : m_feedback.build(m_localSsrc, m_receiver->mediaSsrc()))
                sendRtcp(std::move(packet));
        }
    }
}

void RtcSession::close() {
    *m_alive = false;
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
    }
    m_wake.notify_all();
    if (m_timer.joinable())
        m_timer.join();
    for (const auto &channel : {m_input, m_clipboard})
        if (channel)
            channel->resetCallbacks();
    if (m_pc) {
        m_pc->resetCallbacks();
        try {
            m_pc->close();
        } catch (const std::exception &) {
        }
    }
    {
        std::lock_guard lock(m_mutex);
        m_receiver.reset();
    }
    m_input.reset();
    m_mouse.reset();
    m_clipboard.reset();
    m_video.reset();
    m_soundTrack.reset();
    m_pc.reset();
}

bool RtcSession::sendInput(const QByteArray &message) {
    if (!m_input || !m_input->isOpen())
        return false;
    try {
        return m_input->send(reinterpret_cast<const std::byte *>(message.constData()), size_t(message.size()));
    } catch (const std::exception &) {
        return false;
    }
}

bool RtcSession::sendHover(const QByteArray &message) {
    try {
        if (m_mouse && m_mouse->isOpen() && m_mouse->bufferedAmount() == 0)
            return m_mouse->send(reinterpret_cast<const std::byte *>(message.constData()), size_t(message.size()));
    } catch (const std::exception &) {
    }
    return sendInput(message);
}

bool RtcSession::sendText(const QString &text) {
    if (!m_input || !m_input->isOpen())
        return false;
    try {
        return m_input->send(text.toStdString());
    } catch (const std::exception &) {
        return false;
    }
}

void RtcSession::sendClipboard(const QByteArray &data, bool text) {
    try {
        if (!m_clipboard || !m_clipboard->isOpen())
            return;
        if (text)
            m_clipboard->send(data.toStdString());
        else
            m_clipboard->send(reinterpret_cast<const std::byte *>(data.constData()), size_t(data.size()));
    } catch (const std::exception &) {
        // The connection is going; the next one starts over.
    }
}

void RtcSession::requestKeyframe() {
    std::lock_guard lock(m_mutex);
    if (m_receiver)
        m_receiver->requestKeyframe(nowUs());
}

Negotiated RtcSession::negotiated() const {
    std::lock_guard lock(m_mutex);
    return m_negotiated;
}

RtcSession::Stats RtcSession::stats() const {
    std::lock_guard lock(m_mutex);
    Stats stats;
    if (m_receiver)
        stats.video = m_receiver->stats();
    if (m_sound)
        stats.sound = m_sound->stats();
    stats.roundTripMs = m_roundTripMs;
    return stats;
}

std::shared_ptr<SoundReceiver> RtcSession::sound() const {
    std::lock_guard lock(m_mutex);
    return m_sound;
}

QString RtcSession::path() const {
    return m_pc ? rtcwords::path(*m_pc) : QString();
}

#include "moc_rtcsession.cpp"
