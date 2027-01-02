#include "session.h"

#include <QMetaEnum>

#include <algorithm>

#include "log.h"
#include "videodecoder.h"

namespace {

// How often the link is judged.
constexpr int kLinkCheckMs = 250;
// A keyframe asked for because pictures went missing, at most this often.
constexpr int kKeyframeAskMs = 1000;
// Pictures that stay lost this long, keyframes asked for all the while, won't
// come back by asking: the session starts over.
constexpr int kStayLostMs = 5000;
// A session that worked tries this long to come back: its host may be
// restarting. One that never did gives up after a few tries.
constexpr int kComeBackMs = 60000;
constexpr int kTries = 3;
constexpr int kLongestWaitMs = 2000;

} // namespace

Session::Session(VideoDecoder *decoder, QObject *parent) : QObject(parent), m_decoder(decoder) {
    m_clock.start();
    m_linkTimer.setInterval(kLinkCheckMs);
    connect(&m_linkTimer, &QTimer::timeout, this, &Session::watchLink);
    m_pingTimer.setInterval(kPingMs);
    connect(&m_pingTimer, &QTimer::timeout, this, [this] { ping(); });
    m_watchdog.setSingleShot(true);
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, &Session::openAgain);
    connect(&m_watchdog, &QTimer::timeout, this, [this] {
        // No picture yet: ask for a keyframe once, then start over.
        if (!live() || m_hasPicture)
            return;
        if (++m_watchdogStrikes == 1) {
            say(QStringLiteral("No picture yet: asking for a keyframe"));
            requestKeyframe();
            m_watchdog.start(4000);
        } else {
            retry(tr("No picture arrived from the host."));
        }
    });
    connect(decoder, &VideoDecoder::picture, this, [this](const QSize &size) {
        if (!live())
            return;
        if (m_hasPicture && size != m_pictureSize) {
            say(m_screenAskedMs >= 0 ? QStringLiteral("Pictures now %1, %2 ms after the window asked for its screen")
                                           .arg(sizeText(size))
                                           .arg(now() - m_screenAskedMs)
                                     : QStringLiteral("Pictures now %1").arg(sizeText(size)));
            m_screenAskedMs = -1;
        }
        m_pictureSize = size;
        if (m_hasPicture)
            return;
        m_hasPicture = true;
        m_attempts = 0;
        m_brokeMs = -1;
        m_watchdog.stop();
        say(QStringLiteral("First picture, %1, %2 ms after asking").arg(sizeText(size)).arg(now() - m_openedMs));
        firstPicture();
        setState(State::Streaming);
        // The window may have changed while the session started.
        if (m_options.screen.isValid() && m_options.screen != m_screenAsked)
            sendScreen();
    });
    connect(decoder, &VideoDecoder::keyframeNeeded, this, [this] {
        if (live())
            askForKeyframe(QStringLiteral("the decoder couldn't use a frame"));
    });
}

void Session::start(const QUrl &host, const Options &options) {
    stop();
    m_host = host;
    m_options = options;
    m_attempts = 0;
    m_brokeMs = -1;
    say(m_options.screen.isValid() ? QStringLiteral("Watching a screen of its own, %1 at scale %2")
                                         .arg(sizeText(m_options.screen.pixels))
                                         .arg(m_options.screen.scale)
                                   : QStringLiteral("Watching %1").arg(m_options.display));
    setState(State::Starting);
    openAgain();
}

void Session::stop() {
    if (m_state != State::Idle)
        say(QStringLiteral("Stopped"));
    ++m_generation;
    m_watchdog.stop();
    m_retry.stop();
    m_screenPending = false;
    retire(true);
    setState(State::Idle);
}

void Session::openAgain() {
    ++m_generation;
    m_screenPending = false;
    retire(false);
    m_hasPicture = false;
    m_watchdogStrikes = 0;
    m_watch.reset();
    m_stallEndedMs = -1;
    m_lostSinceMs = -1;
    m_pictureSize = {};
    m_screenAskedMs = -1;
    m_openedMs = now();
    if (m_decoder)
        m_decoder->reset();
    open();
}

void Session::retry(const QString &why, bool counts) {
    say(QStringLiteral("Starting over%1: %2")
            .arg(counts ? QStringLiteral(" (attempt %1)").arg(m_attempts + 1) : QString(),
                 why.isEmpty() ? QStringLiteral("the host's displays changed") : why));
    if (m_state == State::Streaming)
        m_brokeMs = now();
    if (counts && ++m_attempts > kTries && (m_brokeMs < 0 || now() - m_brokeMs > kComeBackMs)) {
        finish(why);
        return;
    }
    ++m_generation;
    m_watchdog.stop();
    m_screenPending = false;
    retire(false);
    setState(State::Reconnecting);
    m_retry.start(counts ? std::min(400 * m_attempts, kLongestWaitMs) : 0);
}

void Session::finish(const QString &reason) {
    say(QStringLiteral("Ended: %1").arg(reason));
    stop();
    emit ended(reason);
}

void Session::setState(State state) {
    if (m_state == state)
        return;
    say(QStringLiteral("Now %1").arg(QLatin1String(QMetaEnum::fromType<State>().valueToKey(int(state)))));
    m_state = state;
    if (state == State::Streaming) {
        m_linkSinceMs = now();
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

void Session::expectPicture(int withinMs) {
    m_watchdog.start(withinMs);
}

void Session::fitScreen(const ScreenSpec &screen) {
    if (!m_options.screen.isValid() || !screen.isValid() || screen == m_options.screen)
        return;
    // Kept for the next try too, should the session start over.
    m_options.screen = screen;
    say(QStringLiteral("The window is now %1 at scale %2").arg(sizeText(screen.pixels)).arg(screen.scale));
    if (m_state == State::Streaming && !m_screenPending)
        sendScreen();
}

QString Session::sizeText(const QSize &size) {
    return QStringLiteral("%1 × %2").arg(size.width()).arg(size.height());
}

void Session::say(const QString &line) const {
    Log::line(QStringLiteral("[%1] %2").arg(tag(), line));
}

LinkWatch::Status Session::link() const {
    return m_state == State::Streaming ? m_link : LinkWatch::Status::Fine;
}

int Session::stalledSeconds() const {
    return m_link == LinkWatch::Status::Stalled ? m_stalledSeconds : 0;
}

void Session::askForKeyframe(const QString &why) {
    ++m_keyframeAsks;
    if (m_lastKeyframeAskMs < 0 || now() - m_lastKeyframeAskMs >= kKeyframeAskMs)
        say(QStringLiteral("Asking for a keyframe: %1").arg(why));
    m_lastKeyframeAskMs = now();
    requestKeyframe();
}

void Session::setTyping(bool typing) {
    m_watch.setTyping(typing);
    if (m_link == LinkWatch::Status::KeysElsewhere)
        watchLink();
}

void Session::watchLink() {
    if (!live() || m_state != State::Streaming)
        return;
    const qint64 now = this->now();
    const Stats stats = this->stats();
    const VideoDecoder::Stats decoded = m_decoder ? m_decoder->stats() : VideoDecoder::Stats();
    m_watch.video(decoded.decoded, stats.video.packets, stats.video.lost, now);
    if (decoded.decoded != m_shown) {
        m_shown = decoded.decoded;
        m_lostSinceMs = -1;
    }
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
    } else if (status == LinkWatch::Status::PictureLost) {
        if (m_lostSinceMs < 0)
            m_lostSinceMs = now;
        if (now - m_lostSinceMs >= kStayLostMs) {
            say(QStringLiteral("Still no picture after %1 ms; in all, %2 packets came and %3 were lost, making %4 whole "
                               "pictures (%5 keyframes); %6 were decoded and %7 couldn't be")
                    .arg(now - m_lostSinceMs)
                    .arg(stats.video.packets)
                    .arg(stats.video.lost)
                    .arg(stats.video.frames)
                    .arg(stats.video.keyframes)
                    .arg(decoded.decoded)
                    .arg(decoded.failed));
            retry(tr("No picture arrived from the host."));
        } else if (m_lastKeyframeAskMs < 0 || now - m_lastKeyframeAskMs >= kKeyframeAskMs) {
            askForKeyframe(QStringLiteral("pictures the host sent never showed"));
        }
    }
}

#include "moc_session.cpp"
