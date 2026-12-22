#include "hostsession.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>

#include <chrono>

#include <rtc/rtc.hpp>

namespace {

// RTP payloads small enough for any path, WireGuard's included.
constexpr size_t kMaxFragment = 1100;
// Retransmissions the viewer can still ask for: about a second of video.
constexpr size_t kNackHistory = 2048;
constexpr int kGatherLimitMs = 2000;
constexpr int kConnectLimitMs = 20000;

struct VideoOffer {
    std::string mid;
    int payloadType = -1;
    std::string fmtp;
};

// The offer's video, and the payload type it gives the codec.
VideoOffer findVideo(const rtc::Description &offer, const QString &codec) {
    for (int i = 0; i < offer.mediaCount(); ++i) {
        const auto entry = offer.media(i);
        const auto *media = std::get_if<const rtc::Description::Media *>(&entry);
        if (!media || (*media)->type() != "video")
            continue;
        VideoOffer found;
        found.mid = (*media)->mid();
        for (const int pt : (*media)->payloadTypes()) {
            const rtc::Description::Media::RtpMap *map = (*media)->rtpMap(pt);
            if (!map || QString::fromStdString(map->format).compare(codec, Qt::CaseInsensitive) != 0)
                continue;
            std::string fmtp;
            for (const std::string &line : map->fmtps)
                fmtp += (fmtp.empty() ? "" : ";") + line;
            // H.264 wants the mode that splits a frame across packets.
            if (codec == "H264" && fmtp.find("packetization-mode=1") == std::string::npos && found.payloadType >= 0)
                continue;
            found.payloadType = pt;
            found.fmtp = fmtp;
            if (codec != "H264" || fmtp.find("packetization-mode=1") != std::string::npos)
                break;
        }
        return found;
    }
    return {};
}

// Runs call on the main thread, unless the session is gone by then. Safe
// from any thread: it touches nothing of the session's but alive.
void postIfAlive(const std::shared_ptr<std::atomic<bool>> &alive, std::function<void()> call) {
    if (!*alive)
        return;
    QMetaObject::invokeMethod(
        qApp, [alive, call = std::move(call)] {
            if (*alive)
                call();
        },
        Qt::QueuedConnection);
}

} // namespace

QStringList offeredCodecs(const QString &sdp) {
    QStringList codecs;
    try {
        const rtc::Description offer(sdp.toStdString(), rtc::Description::Type::Offer);
        for (const QString &codec : {QStringLiteral("H265"), QStringLiteral("H264")}) {
            if (findVideo(offer, codec).payloadType >= 0)
                codecs.append(codec);
        }
    } catch (const std::exception &) {
    }
    return codecs;
}

QString chooseCodec(const QStringList &offered, const QStringList &supported, const QString &codec,
                    const QString &preferred) {
    const auto usable = [&](const QString &name) { return offered.contains(name) && supported.contains(name); };
    if (!codec.isEmpty())
        return usable(codec.toUpper()) ? codec.toUpper() : QString();
    if (!preferred.isEmpty() && usable(preferred.toUpper()))
        return preferred.toUpper();
    for (const QString &name : {QStringLiteral("H265"), QStringLiteral("H264")}) {
        if (usable(name))
            return name;
    }
    return {};
}

HostSession::HostSession(const QString &id, const QString &clientId, const StreamRequest &request,
                         std::unique_ptr<VideoSource> source, std::unique_ptr<InputSink> input, QObject *parent)
    : QObject(parent), m_id(id), m_clientId(clientId), m_request(request), m_source(std::move(source)),
      m_input(std::move(input)), m_alive(std::make_shared<std::atomic<bool>>(true)) {
    m_gatherLimit.setSingleShot(true);
    m_connectLimit.setSingleShot(true);
    m_dropLimit.setSingleShot(true);
    connect(&m_gatherLimit, &QTimer::timeout, this, &HostSession::gathered);
    connect(&m_connectLimit, &QTimer::timeout, this, [this] { end(QStringLiteral("The viewer never connected.")); });
    connect(&m_dropLimit, &QTimer::timeout, this, [this] { end(QStringLiteral("The viewer went away.")); });
}

HostSession::~HostSession() {
    end();
}

void HostSession::answer(const QString &offer, const QHostAddress &local, Answered done) {
    const auto fail = [&](const QString &why) {
        done({}, why);
        end(why);
    };
    const VideoCodec codec = m_request.codec;
    const QString codecName = codec == VideoCodec::H265 ? QStringLiteral("H265") : QStringLiteral("H264");
    try {
        rtc::Description description(offer.toStdString(), rtc::Description::Type::Offer);
        const VideoOffer video = findVideo(description, codecName);
        if (video.payloadType < 0)
            return fail(QStringLiteral("The offer has no %1 video.").arg(codecName));

        rtc::Configuration config;
        config.disableAutoNegotiation = true;
        if (!local.isNull())
            config.bindAddress = local.toString().toStdString();
        m_pc = std::make_shared<rtc::PeerConnection>(config);

        // Each callback runs on the network thread, and only posts: it must
        // not touch the session, which may be gone by then.
        const auto alive = m_alive;
        HostSession *self = this;
        const auto later = [alive](std::function<void()> call) { postIfAlive(alive, std::move(call)); };
        m_pc->onStateChange([later, self](rtc::PeerConnection::State state) {
            later([self, state] { self->connectionState(int(state)); });
        });
        m_pc->onGatheringStateChange([later, self](rtc::PeerConnection::GatheringState state) {
            if (state == rtc::PeerConnection::GatheringState::Complete)
                later([self] { self->gathered(); });
        });
        m_pc->onDataChannel([later, self](std::shared_ptr<rtc::DataChannel> channel) {
            std::weak_ptr<rtc::DataChannel> weak = channel;
            channel->onMessage([later, self, weak](rtc::message_variant data) {
                if (const auto *text = std::get_if<std::string>(&data)) {
                    const QString message = QString::fromStdString(*text);
                    later([self, message] { self->textArrived(message); });
                } else if (const auto *binary = std::get_if<rtc::binary>(&data)) {
                    const QByteArray bytes(reinterpret_cast<const char *>(binary->data()), qsizetype(binary->size()));
                    if (const auto event = protocol::parse(bytes)) {
                        later([self, event = *event] {
                            if (self->m_input && !self->m_ended)
                                self->m_input->handle(event);
                        });
                    }
                }
            });
            later([self, channel] { self->channelArrived(channel); });
        });

        m_pc->setRemoteDescription(description);

        const uint32_t ssrc = QRandomGenerator::global()->bounded(1u, 0x7fffffffu);
        rtc::Description::Video media(video.mid, rtc::Description::Direction::SendOnly);
        const std::optional<std::string> fmtp =
            video.fmtp.empty() ? std::nullopt : std::optional<std::string>(video.fmtp);
        if (codec == VideoCodec::H265)
            media.addH265Codec(video.payloadType, fmtp);
        else
            media.addH264Codec(video.payloadType, fmtp);
        media.addSSRC(ssrc, "tailview", "tailview", "video");
        m_video = m_pc->addTrack(media);

        auto rtpConfig = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "tailview", uint8_t(video.payloadType),
                                                                       rtc::H265RtpPacketizer::ClockRate);
        if (codec == VideoCodec::H265)
            m_video->setMediaHandler(std::make_shared<rtc::H265RtpPacketizer>(
                rtc::NalUnit::Separator::StartSequence, rtpConfig, kMaxFragment));
        else
            m_video->setMediaHandler(std::make_shared<rtc::H264RtpPacketizer>(
                rtc::NalUnit::Separator::StartSequence, rtpConfig, kMaxFragment));
        m_video->chainMediaHandler(std::make_shared<rtc::RtcpSrReporter>(rtpConfig));
        m_video->chainMediaHandler(std::make_shared<rtc::RtcpNackResponder>(kNackHistory));
        m_video->chainMediaHandler(std::make_shared<rtc::PliHandler>([later, self] {
            later([self] {
                if (self->m_source && self->m_started)
                    self->m_source->requestKeyframe();
            });
        }));
        m_video->onOpen([later, self] { later([self] { self->videoOpened(); }); });

        m_answered = std::move(done);
        m_pc->setLocalDescription(rtc::Description::Type::Answer);
        m_gatherLimit.start(kGatherLimitMs);
        m_connectLimit.start(kConnectLimitMs);
    } catch (const std::exception &e) {
        if (!m_answered)
            return fail(QStringLiteral("WebRTC couldn't answer: %1").arg(QString::fromUtf8(e.what())));
        Answered answered = std::move(m_answered);
        answered({}, QString::fromUtf8(e.what()));
        end(QString::fromUtf8(e.what()));
    }
}

void HostSession::gathered() {
    m_gatherLimit.stop();
    if (!m_answered || !m_pc)
        return;
    Answered done = std::move(m_answered);
    m_answered = nullptr;
    const auto local = m_pc->localDescription();
    if (!local) {
        done({}, QStringLiteral("WebRTC made no answer."));
        end(QStringLiteral("WebRTC made no answer."));
        return;
    }
    done(QString::fromStdString(std::string(*local)), {});
}

void HostSession::connectionState(int state) {
    using State = rtc::PeerConnection::State;
    switch (State(state)) {
    case State::Connected:
        m_connectLimit.stop();
        m_dropLimit.stop();
        break;
    case State::Disconnected:
        if (!m_dropLimit.isActive())
            m_dropLimit.start(kDropLimitMs);
        break;
    case State::Failed:
        end(QStringLiteral("The connection failed."));
        break;
    case State::Closed:
        end(QStringLiteral("The viewer closed the connection."));
        break;
    default:
        break;
    }
}

void HostSession::channelArrived(const std::shared_ptr<rtc::DataChannel> &channel) {
    if (m_ended) {
        channel->close();
        return;
    }
    m_channels.push_back(channel);
    if (channel->label() != "input")
        return;
    m_inputChannel = channel;
    // The pointer is drawn into the picture, so the viewer hides its own.
    sendText(QString::fromUtf8(QJsonDocument(QJsonObject{{"type", "cursor-embedded"}, {"embedded", true}})
                                   .toJson(QJsonDocument::Compact)));
}

void HostSession::textArrived(const QString &text) {
    if (text == QLatin1String("request-keyframe") && m_source && m_started) {
        m_source->requestKeyframe();
        return;
    }
    const QJsonObject message = QJsonDocument::fromJson(text.toUtf8()).object();
    if (message.value("type").toString() == QLatin1String("screen") && !m_screen.isEmpty() && !m_ended)
        emit screenWanted(ScreenSpec::fromJson(message));
}

void HostSession::screenApplied(const ScreenSpec &spec, const QString &error) {
    QJsonObject message = spec.toJson();
    message["type"] = "screen";
    if (!error.isEmpty())
        message["error"] = error;
    sendText(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
}

void HostSession::sendText(const QString &text) {
    try {
        if (m_inputChannel && m_inputChannel->isOpen())
            m_inputChannel->send(text.toStdString());
    } catch (const std::exception &) {
    }
}

void HostSession::videoOpened() {
    if (m_started || m_ended || !m_source)
        return;
    m_started = true;
    // Frames carry the time they were made, on RTP's 90 kHz clock.
    const auto video = m_video;
    const auto start = std::chrono::steady_clock::now();
    VideoSource::Sink sink;
    sink.frame = [video, start](const uint8_t *data, size_t size, bool keyframe) {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        rtc::FrameInfo info(uint32_t(elapsed * 9 / 100));
        info.isKeyFrame = keyframe;
        try {
            if (video->isOpen())
                video->sendFrame(reinterpret_cast<const rtc::byte *>(data), size, info);
        } catch (const std::exception &) {
        }
    };
    const auto alive = m_alive;
    HostSession *self = this;
    sink.failed = [alive, self](const QString &why) { postIfAlive(alive, [self, why] { self->sourceFailed(why); }); };
    QString error;
    if (!m_source->start(std::move(sink), &error))
        sourceFailed(error);
}

void HostSession::sourceFailed(const QString &why) {
    // A screen that went away: the viewer picks another one and asks again.
    if (why == QLatin1String("display-configuration-changed"))
        sendText(why);
    else
        sendText(QString::fromUtf8(
            QJsonDocument(QJsonObject{{"type", "ended"}, {"reason", why}}).toJson(QJsonDocument::Compact)));
    end(why);
}

void HostSession::end(const QString &why) {
    if (m_ended)
        return;
    m_ended = true;
    *m_alive = false;
    m_gatherLimit.stop();
    m_connectLimit.stop();
    m_dropLimit.stop();
    if (m_source)
        m_source->stop();
    if (m_input)
        m_input->releaseAll();
    if (m_answered) {
        Answered done = std::move(m_answered);
        m_answered = nullptr;
        done({}, why.isEmpty() ? QStringLiteral("The session ended.") : why);
    }
    try {
        for (const auto &channel : m_channels)
            channel->close();
        if (m_pc)
            m_pc->close();
    } catch (const std::exception &) {
    }
    emit ended(why);
}
