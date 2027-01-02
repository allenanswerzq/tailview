#include "hostsession.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>

#include <algorithm>
#include <chrono>
#include <cmath>

#include <rtc/rtc.hpp>

#include "clipboardshare.h"
#include "log.h"
#include "rtcsettings.h"
#include "rtcwords.h"
#include "sound.h"

namespace {

// RTP payloads small enough for any path, WireGuard's included.
constexpr size_t kMaxFragment = 1100;
// Retransmissions the viewer can still ask for: about a second of video.
constexpr size_t kNackHistory = 2048;
constexpr int kGatherLimitMs = 2000;
constexpr int kConnectLimitMs = 20000;
// A beat this much past due means the host's own loop was held up.
constexpr int kLateBeatMs = 250;
// The viewer pings every second; a gap this long is worth a line.
constexpr int kPingGapMs = 2500;
// The desktop's pointer is where the viewer put it until this long after the
// viewer's last move, which takes a moment to get there.
constexpr int64_t kPointerRestUs = 100000;
// Giving a screen the keys takes the desktop a few milliseconds; a desktop that
// doesn't answer holds a viewer's input this long at most.
constexpr int kWaitForKeysMs = 200;
// The viewer's channel for the clipboard; every other one is for its input.
constexpr char kClipboardChannel[] = "clipboard";
// Two places on the screen this close are one, in pixels of its layout.
constexpr double kPointerSlack = 2;

QString compact(const QJsonObject &object) {
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

int64_t steadyUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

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

// Where the offer takes sound as SoundEncoder makes it, or empty.
std::string findSound(const rtc::Description &offer) {
    const auto is = [](const rtc::Description::Media &media, int type, const QString &format) {
        const auto *map = media.hasPayloadType(type) ? media.rtpMap(type) : nullptr;
        return map && QString::fromStdString(map->format).compare(format, Qt::CaseInsensitive) == 0;
    };
    for (int i = 0; i < offer.mediaCount(); ++i) {
        const auto entry = offer.media(i);
        const auto *media = std::get_if<const rtc::Description::Media *>(&entry);
        if (media && (*media)->type() == "audio" && is(**media, sound::kRedundantType, QStringLiteral("red"))
            && is(**media, sound::kOpusType, QStringLiteral("opus")))
            return (*media)->mid();
    }
    return {};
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
      m_input(input ? std::make_unique<PacedInput>(std::move(input)) : nullptr), m_sent(std::make_shared<Sent>()),
      m_alive(std::make_shared<std::atomic<bool>>(true)) {
    m_clock.start();
    m_gatherLimit.setSingleShot(true);
    m_connectLimit.setSingleShot(true);
    m_dropLimit.setSingleShot(true);
    connect(&m_gatherLimit, &QTimer::timeout, this, &HostSession::gathered);
    connect(&m_connectLimit, &QTimer::timeout, this, [this] { end(QStringLiteral("The viewer never connected.")); });
    connect(&m_dropLimit, &QTimer::timeout, this, [this] { end(QStringLiteral("The viewer went away.")); });
    m_waitLimit.setSingleShot(true);
    connect(&m_waitLimit, &QTimer::timeout, this, &HostSession::goOn);
    m_beat.setTimerType(Qt::PreciseTimer);
    connect(&m_beat, &QTimer::timeout, this, &HostSession::beat);
    connect(&m_summary, &QTimer::timeout, this, &HostSession::summarize);
}

HostSession::~HostSession() {
    end();
}

void HostSession::say(const QString &line) const {
    Log::line(QStringLiteral("[%1] %2").arg(tag(), line));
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
        rtcsettings::apply();
        m_pc = std::make_shared<rtc::PeerConnection>(config);

        // Each callback runs on the network thread, and only posts: it must
        // not touch the session, which may be gone by then.
        const auto alive = m_alive;
        HostSession *self = this;
        const auto later = [alive](std::function<void()> call) { postIfAlive(alive, std::move(call)); };
        m_pc->onStateChange([later, self](rtc::PeerConnection::State state) {
            later([self, state] { self->connectionState(int(state)); });
        });
        const QString tag = this->tag();
        m_pc->onIceStateChange([tag](rtc::PeerConnection::IceState state) {
            Log::line(QStringLiteral("[%1] ICE %2").arg(tag, rtcwords::ice(int(state))));
        });
        m_pc->onGatheringStateChange([later, self](rtc::PeerConnection::GatheringState state) {
            if (state == rtc::PeerConnection::GatheringState::Complete)
                later([self] { self->gathered(); });
        });
        m_pc->onDataChannel([later, self](std::shared_ptr<rtc::DataChannel> channel) {
            if (channel->label() == kClipboardChannel) {
                later([self, channel] { self->channelArrived(channel); });
                channel->onMessage([later, self](rtc::message_variant data) {
                    QByteArray bytes;
                    const bool text = std::holds_alternative<std::string>(data);
                    std::visit([&bytes](const auto &message) {
                        bytes = QByteArray(reinterpret_cast<const char *>(message.data()), qsizetype(message.size()));
                    }, data);
                    later([self, bytes, text] {
                        if (self->m_clipboard)
                            self->m_clipboard->arrived(bytes, text);
                    });
                });
                return;
            }
            channel->onMessage([later, self](rtc::message_variant data) {
                if (const auto *text = std::get_if<std::string>(&data)) {
                    const QString message = QString::fromStdString(*text);
                    later([self, message] { self->textArrived(message); });
                } else if (const auto *binary = std::get_if<rtc::binary>(&data)) {
                    const QByteArray bytes(reinterpret_cast<const char *>(binary->data()), qsizetype(binary->size()));
                    if (const auto event = protocol::parse(bytes)) {
                        // When it came, before the main loop gets to it.
                        const int64_t arrived = PacedInput::nowUs();
                        later([self, event = *event, arrived] { self->inputArrived(event, arrived); });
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
                ++self->m_keyframeAsks;
                if (self->m_source && self->m_started)
                    self->m_source->requestKeyframe();
            });
        }));
        m_video->onOpen([later, self] { later([self] { self->videoOpened(); }); });

        if (const std::string mid = findSound(description); m_hasSound && !mid.empty()) {
            const uint32_t soundSsrc = ssrc + 1;
            rtc::Description::Audio sound(mid, rtc::Description::Direction::SendOnly);
            sound.addAudioCodec(sound::kRedundantType, "red",
                                std::to_string(sound::kOpusType) + "/" + std::to_string(sound::kOpusType));
            sound.addOpusCodec(sound::kOpusType);
            sound.addSSRC(soundSsrc, "tailview", "tailview", "sound");
            m_sound = m_pc->addTrack(sound);
            m_sound->setMediaHandler(std::make_shared<rtc::OpusRtpPacketizer>(std::make_shared<rtc::RtpPacketizationConfig>(
                soundSsrc, "tailview", uint8_t(sound::kRedundantType), uint32_t(sound::kRate))));
            m_sound->onOpen([later, self] { later([self] { emit self->soundChanged(); }); });
        }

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
    say(QStringLiteral("Connection %1").arg(rtcwords::state(state)));
    switch (State(state)) {
    case State::Connected:
        m_connectLimit.stop();
        m_dropLimit.stop();
        if (m_pc)
            if (const QString path = rtcwords::path(*m_pc); !path.isEmpty())
                say(QStringLiteral("Connected from %1").arg(path));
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
    if (channel->label() == kClipboardChannel)
        openClipboard(channel);
    if (channel->label() != "input")
        return;
    m_inputChannel = channel;
    // The pointer is drawn into the picture, so the viewer hides its own.
    sendText(QString::fromUtf8(QJsonDocument(QJsonObject{{"type", "cursor-embedded"}, {"embedded", true}})
                                   .toJson(QJsonDocument::Compact)));
    m_lastSummaryMs = m_clock.elapsed();
    m_beat.start(kBeatMs);
    m_summary.start(kSummaryMs);
    beat();
}

void HostSession::openClipboard(const std::shared_ptr<rtc::DataChannel> &channel) {
    if (!m_share || m_clipboard)
        return;
    m_clipboard = new ClipboardChannel(
        m_peer,
        [channel](const QByteArray &data, bool text) {
            try {
                if (!channel->isOpen())
                    return;
                if (text)
                    channel->send(data.toStdString());
                else
                    channel->send(reinterpret_cast<const std::byte *>(data.constData()), size_t(data.size()));
            } catch (const std::exception &) {
            }
        },
        this);
    m_share->add(m_clipboard);
}

void HostSession::inputArrived(const protocol::InputEvent &event, int64_t arrivedUs) {
    if (!m_input || m_ended)
        return;
    if (!m_waitLimit.isActive())
        emit inputComes(event.type == protocol::InputEvent::Type::KeyDown);
    if (m_waitLimit.isActive())
        m_waiting.append({event, arrivedUs});
    else
        hand(event, arrivedUs);
}

void HostSession::hand(const protocol::InputEvent &event, int64_t arrivedUs) {
    m_input->handle(event, arrivedUs);
    if (event.type == protocol::InputEvent::Type::KeyDown)
        emit keyPressed();
}

void HostSession::waitForKeys() {
    if (!m_ended)
        m_waitLimit.start(kWaitForKeysMs);
}

void HostSession::goOn() {
    m_waitLimit.stop();
    const auto waiting = std::exchange(m_waiting, {});
    for (const auto &[event, arrivedUs] : waiting)
        if (m_input && !m_ended)
            hand(event, arrivedUs);
}

void HostSession::textArrived(const QString &text) {
    if (text == QLatin1String("request-keyframe") && m_source && m_started) {
        ++m_keyframeAsks;
        m_source->requestKeyframe();
        return;
    }
    const QJsonObject message = QJsonDocument::fromJson(text.toUtf8()).object();
    const QString type = message.value("type").toString();
    if (type == QLatin1String("ping")) {
        // At once, on the channel keys come on, so the viewer learns how long they take.
        sendText(compact(QJsonObject{{"type", "pong"}, {"id", message.value("id")}}));
        const qint64 now = m_clock.elapsed();
        if (m_lastPingMs >= 0 && now - m_lastPingMs > kPingGapMs)
            say(QStringLiteral("No ping from the viewer for %1 ms").arg(now - m_lastPingMs));
        m_lastPingMs = now;
        ++m_pings;
        return;
    }
    if (type == QLatin1String("keys")) {
        if (!m_ended)
            emit keysWanted();
        return;
    }
    if (type == QLatin1String("sound")) {
        m_soundWanted = message.value("on").toBool();
        say(m_soundWanted ? QStringLiteral("The viewer wants the sound") : QStringLiteral("The viewer wants no sound"));
        if (!m_ended)
            emit soundChanged();
        return;
    }
    if (type == QLatin1String("screen") && !m_screen.isEmpty() && !m_ended) {
        const ScreenSpec spec = ScreenSpec::fromJson(message);
        say(QStringLiteral("The viewer wants its screen %1 × %2 at scale %3")
                .arg(spec.pixels.width())
                .arg(spec.pixels.height())
                .arg(spec.scale));
        m_resizing = true;
        m_resizeSinceMs = m_clock.elapsed();
        emit screenWanted(spec);
    }
}

void HostSession::screenApplied(const ScreenSpec &spec, const QString &error) {
    const qint64 took = m_resizeSinceMs >= 0 ? m_clock.elapsed() - m_resizeSinceMs : -1;
    if (error.isEmpty())
        say(QStringLiteral("Screen now %1 × %2 at scale %3, %4 ms after it was asked for")
                .arg(spec.pixels.width())
                .arg(spec.pixels.height())
                .arg(spec.scale)
                .arg(took));
    else
        say(QStringLiteral("Couldn't resize the screen in %1 ms: %2").arg(took).arg(error));
    m_resizing = false;
    m_resizeSinceMs = -1;
    m_sent->resizedUs = steadyUs();
    QJsonObject message = spec.toJson();
    message["type"] = "screen";
    if (!error.isEmpty())
        message["error"] = error;
    sendText(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
}

bool HostSession::pointerSeen(const QPointF &pointer, const QRectF &screen) {
    if (!m_input || m_ended || screen.isEmpty())
        return true;
    const bool moved = !m_area.isEmpty() && screen != m_area;
    m_area = screen;
    const auto viewers = m_input->pointer();
    if (!viewers)
        return true;
    if (moved) {
        // The screen went elsewhere on the layout, from under the pointer.
        m_input->placePointer();
        return true;
    }
    if (PacedInput::nowUs() - viewers->atUs < kPointerRestUs)
        return false;
    const bool inside = pointer.x() >= screen.left() && pointer.x() < screen.right() && pointer.y() >= screen.top()
                        && pointer.y() < screen.bottom();
    if (!inside) {
        m_input->pointerWentAway();
        return true;
    }
    const auto apart = [&screen](const QPointF &a, const QPointF &b) {
        return std::max(std::abs(a.x() - b.x()) * screen.width(), std::abs(a.y() - b.y()) * screen.height());
    };
    const QPointF at((pointer.x() - screen.left()) / screen.width(), (pointer.y() - screen.top()) / screen.height());
    const QPointF own(viewers->x, viewers->y);
    if (apart(at, own) < kPointerSlack || (m_told && m_told->second == own && apart(at, m_told->first) < kPointerSlack))
        return true;
    m_told = {at, own};
    ++m_pointerTold;
    sendText(compact(QJsonObject{
        {"type", "pointer"}, {"x", at.x()}, {"y", at.y()}, {"after", qint64(viewers->sequence)}}));
    return true;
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
    const auto sent = m_sent;
    const QString tag = this->tag();
    VideoSource::Sink sink;
    sink.frame = [video, start, sent, tag](const uint8_t *data, size_t size, bool keyframe) {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        rtc::FrameInfo info(uint32_t(elapsed * 9 / 100));
        info.isKeyFrame = keyframe;
        const int64_t now = steadyUs();
        ++sent->frames;
        sent->bytes += size;
        if (keyframe)
            ++sent->keyframes;
        sent->lastUs = now;
        if (const int64_t resized = sent->resizedUs.exchange(0); resized > 0)
            Log::line(QStringLiteral("[%1] First picture after the resize, %2 ms after it (%3 KB%4)")
                          .arg(tag)
                          .arg((now - resized) / 1000)
                          .arg(size / 1024)
                          .arg(keyframe ? QStringLiteral(", a keyframe") : QString()));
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
    say(QStringLiteral("Sending %1").arg(m_request.display));
    if (!m_source->start(std::move(sink), &error))
        sourceFailed(error);
}

bool HostSession::hearsSound() const {
    return !m_ended && m_soundWanted && m_sound && m_sound->isOpen();
}

HostSession::SendSound HostSession::soundSender() const {
    return [track = m_sound, sent = m_sent](const std::vector<uint8_t> &payload, uint32_t timestamp) {
        try {
            if (!track->isOpen())
                return;
            track->sendFrame(reinterpret_cast<const rtc::byte *>(payload.data()), payload.size(),
                             rtc::FrameInfo(timestamp));
            ++sent->sound;
        } catch (const std::exception &) {
        }
    };
}

void HostSession::sourceFailed(const QString &why) {
    say(QStringLiteral("The screen's pictures stopped: %1").arg(why));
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
    if (m_beat.isActive())
        summarize();
    m_beat.stop();
    m_summary.stop();
    m_ended = true;
    *m_alive = false;
    m_gatherLimit.stop();
    m_connectLimit.stop();
    m_dropLimit.stop();
    m_waitLimit.stop();
    m_waiting.clear();
    if (m_clipboard)
        m_share->remove(m_clipboard);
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

void HostSession::beat() {
    if (m_ended)
        return;
    const qint64 now = m_clock.elapsed();
    // The timer fires on the host's main loop: late means that loop was busy.
    if (m_lastBeatMs >= 0 && now - m_lastBeatMs > kBeatMs + kLateBeatMs)
        say(QStringLiteral("The host was busy: a beat went %1 ms late").arg(now - m_lastBeatMs - kBeatMs));
    m_lastBeatMs = now;
    QJsonObject beat{
        {"type", "beat"},
        {"seq", ++m_beatSeq},
        {"every", kBeatMs},
        {"frames", qint64(m_sent->frames.load())},
    };
    if (const int64_t last = m_sent->lastUs.load(); last > 0)
        beat["sinceFrameMs"] = qint64((steadyUs() - last) / 1000);
    if (m_desktopState) {
        const DesktopState state = m_desktopState(display());
        if (state.locked >= 0)
            beat["locked"] = state.locked == 1;
        if (state.screenOn >= 0)
            beat["screenOn"] = state.screenOn == 1;
    }
    if (!m_screen.isEmpty())
        beat["resizing"] = m_resizing;
    if (m_keysHere)
        beat["keys"] = *m_keysHere;
    sendText(compact(beat));
}

void HostSession::summarize() {
    const qint64 now = m_clock.elapsed();
    const double seconds = std::max<qint64>(1, now - m_lastSummaryMs) / 1000.0;
    const uint64_t frames = m_sent->frames, keyframes = m_sent->keyframes, bytes = m_sent->bytes;
    const int64_t last = m_sent->lastUs;
    size_t unsent = 0;
    try {
        if (m_inputChannel)
            unsent = m_inputChannel->bufferedAmount();
    } catch (const std::exception &) {
    }
    QString line = QStringLiteral("Sent %1 pictures (%2 keyframes) at %3 Mbit/s, the last %4 ms ago; "
                                  "%5 keyframes asked for; %6 pings; %7 bytes waiting to go")
                       .arg(frames - m_summaryFrames)
                       .arg(keyframes - m_summaryKeyframes)
                       .arg((bytes - m_summaryBytes) * 8 / seconds / 1e6, 0, 'f', 2)
                       .arg(last > 0 ? (steadyUs() - last) / 1000 : -1)
                       .arg(m_keyframeAsks)
                       .arg(m_pings)
                       .arg(unsent);
    if (m_input) {
        const PacedInput::Numbers input = m_input->takeNumbers();
        if (input.events > 0 || input.writeFailures > 0)
            line += QStringLiteral("; input: %1 events, %2 paced, %3 queued at most, held %4 ms at most, "
                                   "%5%6 keys the desktop refused")
                        .arg(input.events)
                        .arg(input.paced)
                        .arg(input.deepest)
                        .arg(input.longestHoldUs / 1000)
                        .arg(input.worstLateMs >= 0
                                 ? QStringLiteral("%1 ms later than the quickest at most, ").arg(input.worstLateMs)
                                 : QString())
                        .arg(input.writeFailures);
    }
    if (const uint64_t sound = m_sent->sound; sound > m_summarySound) {
        line += QStringLiteral("; %1 packets of sound").arg(sound - m_summarySound);
        m_summarySound = sound;
    }
    if (m_pointerTold > 0)
        line += QStringLiteral("; the desktop moved the pointer %1 times").arg(m_pointerTold);
    say(line);
    m_lastSummaryMs = now;
    m_summaryFrames = frames;
    m_summaryKeyframes = keyframes;
    m_summaryBytes = bytes;
    m_keyframeAsks = 0;
    m_pings = 0;
    m_pointerTold = 0;
}

#include "moc_hostsession.cpp"
