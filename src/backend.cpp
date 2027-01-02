#include "backend.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>

#include "adb.h"
#include "clipboardshare.h"
#include "connection.h"
#include "heap.h"
#include "log.h"
#include "phonesession.h"
#include "programs.h"
#include "remotepicture.h"
#include "videodecoder.h"

namespace {

// Where tailview host listens. WireGuard encrypts the tailnet, so plain HTTP.
constexpr int kHostPort = 7450;
// A peer that runs no host answers at once or never; this is "never".
constexpr int kProbeTimeoutMs = 2500;
constexpr qint64 kSummaryMs = 10000;

QString settingsPath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/tailview/hosts.conf";
}

// The main display first, then as the host lists them.
QJsonArray mainFirst(const QJsonArray &displays) {
    QJsonArray sorted;
    for (const QJsonValue &display : displays)
        if (display.toObject().value("primary").toBool())
            sorted.append(display);
    for (const QJsonValue &display : displays)
        if (!display.toObject().value("primary").toBool())
            sorted.append(display);
    return sorted;
}

} // namespace

Backend::Backend(QObject *parent)
    : Backend(settingsPath(), QStandardPaths::findExecutable("tailscale"), parent) {}

Backend::Backend(const QString &settingsFile, const QString &tailscale, QObject *parent)
    : QObject(parent),
      m_settingsFile(settingsFile),
      m_tailscale(tailscale),
      m_network(new QNetworkAccessManager(this)),
      m_decoder(new VideoDecoder(this)),
      m_computer(new Connection(m_network, m_decoder, this)),
      m_phone(new PhoneSession(settingsFile, m_decoder, this)),
      m_connection(m_computer) {
    m_clock.start();
    m_statsTimer.setInterval(1000);
    connect(&m_statsTimer, &QTimer::timeout, this, &Backend::updateStats);
    follow(m_computer);
    follow(m_phone);
    connect(m_phone, &PhoneSession::setupNeeded, this, [this](PhoneFinder::Trouble trouble) {
        switch (trouble) {
        case PhoneFinder::Trouble::Unpaired: emit phoneSetupNeeded(QStringLiteral("unpaired")); break;
        case PhoneFinder::Trouble::Asking: emit phoneSetupNeeded(QStringLiteral("asking")); break;
        case PhoneFinder::Trouble::WrongCode: emit phoneSetupNeeded(QStringLiteral("wrongCode")); break;
        default: emit phoneSetupNeeded(QStringLiteral("closed")); break;
        }
    });
    loadManualHosts();
    refresh();
}

void Backend::follow(Session *session) {
    connect(session, &Session::stateChanged, this, [this] {
        const Session::State state = m_connection->state();
        if (state == Session::State::Streaming && !m_statsTimer.isActive()) {
            m_lastStatsMs = -1;
            m_statsTimer.start();
            updateStats();
            heap::giveBackSoon(this);
        } else if (state != Session::State::Streaming) {
            m_statsTimer.stop();
        }
        if (state == Session::State::Idle) {
            // The next session starts on a black screen, not this one's
            // last picture.
            m_decoder->rest();
            if (m_screen)
                m_screen->show(nullptr);
            heap::giveBackSoon(this);
            m_cursorName.clear();
            m_cursorEmbedded = false;
            emit cursorChanged();
        }
        emit stateChanged();
    });
    connect(session, &Session::ended, this, [this](const QString &reason) {
        setMessage(reason);
        refresh();
    });
    connect(session, &Session::cursorShapeChanged, this, [this](const QString &name) {
        m_cursorName = name;
        emit cursorChanged();
    });
    connect(session, &Session::pointerMoved, this, &Backend::pointerMoved);
    connect(session, &Session::cursorEmbeddedChanged, this, [this](bool embedded) {
        m_cursorEmbedded = embedded;
        emit cursorChanged();
    });
    connect(session, &Session::linkChanged, this, &Backend::linkChanged);
    connect(session, &Session::soundChanged, this, &Backend::soundChanged);
}

Backend::~Backend() {
    // Before the network and the decoder they use.
    delete m_computer;
    delete m_phone;
    // What came from there can still be pasted once this window is closed.
    if (const Clip clip = m_share ? m_share->toLeaveBehind() : Clip(); !clip.parts.isEmpty())
        programs::keepCopied(clip.packed());
}

void Backend::shareClipboard(std::unique_ptr<ClipboardShare> share) {
    m_share = std::move(share);
    for (Session *session : {m_computer, static_cast<Session *>(m_phone)})
        session->shareClipboard(m_share.get());
}

QString Backend::state() const {
    switch (m_connection->state()) {
    case Session::State::Idle: return QStringLiteral("idle");
    case Session::State::Starting: return QStringLiteral("starting");
    case Session::State::Streaming: return QStringLiteral("streaming");
    case Session::State::Reconnecting: return QStringLiteral("reconnecting");
    }
    return QStringLiteral("idle");
}

QString Backend::link() const {
    const LinkWatch::Status status = m_connection->link();
    return status == LinkWatch::Status::Fine ? QString() : QString::fromLatin1(LinkWatch::name(status));
}

int Backend::linkSeconds() const {
    return m_connection->stalledSeconds();
}

QString Backend::sound() const {
    return !m_connection->hasSound() ? QString()
        : m_connection->soundHere()  ? QStringLiteral("here")
                                     : QStringLiteral("there");
}

void Backend::moveSound() {
    if (m_connection->hasSound())
        m_connection->setSoundHere(!m_connection->soundHere());
}

void Backend::note(const QString &line) {
    m_connection->say(line);
}

QUrl Backend::hostUrl(const QString &address) {
    QString text = address.trimmed();
    if (text.isEmpty() || text.contains(' '))
        return {};
    if (!text.contains("://"))
        text.prepend("http://");
    QUrl url(text, QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty() || (url.scheme() != "http" && url.scheme() != "adb"))
        return {};
    if (url.port() < 0 && url.scheme() == "http")
        url.setPort(kHostPort);
    url.setPath({});
    url.setQuery(QString());
    url.setFragment(QString());
    url.setUserInfo({});
    return url;
}

HostEntry *Backend::entry(const QUrl &url) {
    for (HostEntry &host : m_hosts)
        if (host.url == url)
            return &host;
    return nullptr;
}

void Backend::loadManualHosts() {
    QSettings settings(m_settingsFile, QSettings::IniFormat);
    const int count = settings.beginReadArray("hosts");
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        const QUrl url(settings.value("url").toString());
        if (!url.isValid() || url.host().isEmpty() || entry(url))
            continue;
        HostEntry host;
        host.name = url.host();
        host.url = url;
        host.manual = true;
        m_hosts.append(host);
    }
    settings.endArray();
}

void Backend::saveManualHosts() {
    QDir().mkpath(QFileInfo(m_settingsFile).absolutePath());
    QSettings settings(m_settingsFile, QSettings::IniFormat);
    settings.remove("hosts");
    settings.beginWriteArray("hosts");
    int i = 0;
    for (const HostEntry &host : std::as_const(m_hosts)) {
        if (!host.manual)
            continue;
        settings.setArrayIndex(i++);
        settings.setValue("url", host.url.toString());
    }
    settings.endArray();
}

void Backend::refresh() {
    for (HostEntry &host : m_hosts)
        if (host.manual)
            probe(host.url);
    if (!m_tailscale.isEmpty() && !m_process) {
        auto *process = new QProcess(this);
        m_process = process;
        connect(process, &QProcess::finished, this, [this, process] {
            process->deleteLater();
            readTailnet(process->readAllStandardOutput());
        });
        connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
            if (error != QProcess::FailedToStart)
                return;
            process->deleteLater();
            readTailnet({});
        });
        // Tailscale that hangs costs the list nothing but the tailnet.
        QTimer::singleShot(4000, process, [process] { process->kill(); });
        process->start(m_tailscale, {"status", "--json"});
    }
    publish();
    updateSearching();
}

void Backend::readTailnet(const QByteArray &json) {
    QSet<QUrl> online;
    const QJsonObject peers = QJsonDocument::fromJson(json).object().value("Peer").toObject();
    for (const QJsonValue &value : peers) {
        const QJsonObject peer = value.toObject();
        // By its IPv4 address, which needs no MagicDNS to reach.
        QString address;
        for (const QJsonValue &ip : peer.value("TailscaleIPs").toArray()) {
            if (ip.toString().contains('.')) {
                address = ip.toString();
                break;
            }
        }
        if (!peer.value("Online").toBool() || address.isEmpty())
            continue;
        QString name = peer.value("DNSName").toString().section('.', 0, 0);
        QUrl url;
        url.setHost(address);
        if (peer.value("OS").toString() == QLatin1String("android")) {
            url.setScheme("adb");
        } else {
            url.setScheme("http");
            url.setPort(kHostPort);
        }
        online.insert(url);
        if (HostEntry *host = entry(url)) {
            if (!host->manual)
                probe(url);
            continue;
        }
        HostEntry host;
        host.name = name.isEmpty() ? peer.value("HostName").toString(address) : name;
        host.url = url;
        m_hosts.append(host);
        probe(url);
    }
    m_hosts.removeIf([&](const HostEntry &host) { return !host.manual && !online.contains(host.url); });
    // Cleared last: the probes above already count as searching.
    m_process = nullptr;
    publish();
    updateSearching();
}

void Backend::probe(const QUrl &url) {
    HostEntry *host = entry(url);
    if (!host)
        return;
    if (host->android()) {
        // Asking a phone anything takes its owner, so it is asked once
        // someone wants to watch it.
        host->pending = false;
        const bool can = adb::installed();
        host->displays = can ? QJsonArray{QJsonObject{{"id", "screen"}, {"name", tr("Android screen")}}} : QJsonArray();
        host->screens = can;
        host->error = can ? QString() : tr("Install Android's adb on this computer to watch it.");
        return;
    }
    host->pending = true;
    hostapi::get(m_network, url, "/api/status", kProbeTimeoutMs, this,
                 [this, url](const hostapi::Reply &reply) { probed(url, reply); });
}

void Backend::probed(const QUrl &url, const hostapi::Reply &reply) {
    HostEntry *host = entry(url);
    if (!host)
        return;
    host->pending = false;
    if (reply.ok() && reply.body.value("displays").isArray()) {
        host->error.clear();
        host->displays = mainFirst(reply.body.value("displays").toArray());
        host->codecs.clear();
        for (const QJsonValue &codec : reply.body.value("codecs").toArray())
            host->codecs << codec.toString();
        host->screens = reply.body.value("screens").toBool();
        if (const QString name = reply.body.value("name").toString(); !name.isEmpty())
            host->name = name;
        if (host->displays.isEmpty() && !host->screens)
            host->error = tr("The host has no display to show.");
    } else {
        host->displays = {};
        host->screens = false;
        host->error = reply.ok() ? tr("This computer isn't sharing its screen.") : reply.error;
    }
    publish();
    updateSearching();
}

void Backend::publish() {
    std::stable_sort(m_hosts.begin(), m_hosts.end(), [](const HostEntry &a, const HostEntry &b) {
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    m_model.setHosts(m_hosts);
}

void Backend::updateSearching() {
    const bool searching = m_process || std::any_of(m_hosts.cbegin(), m_hosts.cend(),
                                                    [](const HostEntry &host) { return host.pending; });
    if (searching != m_searching) {
        m_searching = searching;
        emit searchingChanged();
    }
}

ScreenSpec Backend::screenFor(const QVariantMap &viewer) {
    ScreenSpec spec;
    spec.pixels = QSize(viewer.value("width").toInt(), viewer.value("height").toInt());
    spec.scale = viewer.value("scale", 1.0).toDouble();
    spec.refreshRate = viewer.value("refreshRate").toDouble();
    return spec.isValid() ? spec : ScreenSpec();
}

void Backend::connectTo(int row, const QVariantMap &viewer) {
    const HostModel::Row at = m_model.row(row);
    if (at.host < 0 || at.host >= m_model.hosts().size())
        return;
    const HostEntry host = m_model.hosts()[at.host];
    if (at.display < 0 && !at.made) {
        // A host that didn't answer: ask again.
        probe(host.url);
        updateSearching();
        return;
    }
    m_current.url = host.url;
    m_current.hostName = host.name;
    m_current.hostHasH265 = host.codecs.isEmpty() || host.codecs.contains("H265");
    m_current.madeScreen = at.made;
    if (at.made) {
        m_current.displayId.clear();
        m_current.displayName = tr("A screen of its own");
    } else {
        const QJsonObject display = host.displays[at.display].toObject();
        m_current.displayId = display.value("id").toString();
        m_current.displayName = display.value("name").toString(m_current.displayId);
    }
    // What was said of the device picked before doesn't go for this one.
    m_phone->introduce({}, false);
    watch(viewer);
}

void Backend::setUpPhone(const QString &code, bool keepOpen, const QVariantMap &viewer) {
    if (!android())
        return;
    m_phone->introduce(code, keepOpen);
    watch(viewer);
}

void Backend::watch(const QVariantMap &viewer) {
    Session::Options options;
    if (m_current.madeScreen) {
        options.screen = screenFor(viewer);
        if (!options.screen.isValid())
            return;
    } else {
        // As many pixels as the viewer's screen has, and no more: a bigger
        // picture costs bandwidth and decoding for detail that can't be shown.
        options.maxSize = QSize(viewer.value("screenWidth").toInt(), viewer.value("screenHeight").toInt());
    }
    setMessage({});
    m_lastSummaryMs = -1;

    options.display = m_current.displayId;
    options.hostHasH265 = m_current.hostHasH265;
    // As many pictures a second as the viewer's screen shows.
    if (const double rate = viewer.value("refreshRate").toDouble(); rate >= 1)
        options.fps = int(std::lround(rate));
    m_connection->stop();
    m_connection = android() ? static_cast<Session *>(m_phone) : m_computer;
    m_connection->start(m_current.url, options);
}

void Backend::fitScreen(const QVariantMap &viewer) {
    if (m_current.madeScreen)
        m_connection->fitScreen(screenFor(viewer));
}

void Backend::stop() {
    m_connection->stop();
    refresh();
}

bool Backend::addHost(const QString &address) {
    const QUrl url = hostUrl(address);
    if (!url.isValid())
        return false;
    if (HostEntry *host = entry(url)) {
        host->manual = true;
    } else {
        HostEntry added;
        added.name = url.host();
        added.url = url;
        added.manual = true;
        m_hosts.append(added);
    }
    saveManualHosts();
    probe(url);
    publish();
    updateSearching();
    return true;
}

void Backend::removeHost(int row) {
    const HostModel::Row at = m_model.row(row);
    if (at.host < 0 || at.host >= m_model.hosts().size())
        return;
    const QUrl url = m_model.hosts()[at.host].url;
    // One on the tailnet comes back with the next look around.
    m_hosts.removeIf([&](const HostEntry &host) { return host.url == url && host.manual; });
    saveManualHosts();
    publish();
    updateSearching();
}

void Backend::dismissMessage() {
    setMessage({});
}

void Backend::setMessage(const QString &message) {
    if (m_message == message)
        return;
    m_message = message;
    emit messageChanged();
}

void Backend::showOn(RemotePicture *screen) {
    m_screen = screen;
    m_decoder->setScreen(screen);
    connect(screen, &RemotePicture::drawnFrom, this,
            [this](const QString &where) { m_connection->say(QStringLiteral("The pictures are drawn from %1").arg(where)); });
}

QString Backend::shortcutsFile() const {
    return QFileInfo(m_settingsFile).dir().filePath(QStringLiteral("shortcuts.conf"));
}

void Backend::setTyping(bool typing) {
    m_connection->setTyping(typing);
}

void Backend::sendKeysHere() {
    m_connection->sendKeysHere();
}

bool Backend::sendInput(const QByteArray &message) {
    return m_connection->sendInput(message);
}

bool Backend::sendHover(const QByteArray &message) {
    return m_connection->sendHover(message);
}

void Backend::updateStats() {
    const VideoDecoder::Stats decoded = m_decoder->stats();
    const Session::Stats session = m_connection->stats();
    const qint64 now = m_clock.elapsed();
    QVariantMap stats;
    stats["codec"] = m_connection->codecName();
    stats["width"] = decoded.size.width();
    stats["height"] = decoded.size.height();
    stats["hardware"] = decoded.hardware;
    stats["decodeMs"] = qRound(decoded.decodeMs * 10) / 10.0;
    stats["rttMs"] = session.roundTripMs;
    stats["lost"] = qint64(session.video.lost);
    stats["recovered"] = qint64(session.video.recovered);
    const LinkWatch &watch = m_connection->watch();
    stats["pingMs"] = watch.roundTripMs();
    stats["bestPingMs"] = watch.bestRoundTripMs();
    stats["sound"] = session.sound.packets > 0;
    stats["soundGaps"] = qint64(session.sound.gaps);
    stats["soundWaitMs"] = session.sound.waitMs;
    stats["fps"] = 0;
    stats["mbps"] = 0.0;
    // A new session starts its counts over.
    if (m_lastStatsMs >= 0 && now > m_lastStatsMs && decoded.decoded >= m_lastDecoded
        && session.video.bytes >= m_lastBytes) {
        const double seconds = (now - m_lastStatsMs) / 1000.0;
        stats["fps"] = qRound((decoded.decoded - m_lastDecoded) / seconds);
        stats["mbps"] = qRound((session.video.bytes - m_lastBytes) * 8 / seconds / 1e5) / 10.0;
    }
    m_lastStatsMs = now;
    m_lastDecoded = decoded.decoded;
    m_lastBytes = session.video.bytes;
    m_stats = stats;
    emit statsChanged();

    // A line now and then, with how the stretch since the last one went.
    if (m_lastSummaryMs < 0 || session.video.packets < m_summaryVideo.packets || decoded.decoded < m_summaryDecoded) {
        m_lastSummaryMs = now;
        m_summaryVideo = session.video;
        m_summarySound = session.sound;
        m_summaryDecoded = decoded.decoded;
        m_summaryDropped = decoded.dropped;
        m_summaryFailed = decoded.failed;
        return;
    }
    if (now - m_lastSummaryMs < kSummaryMs)
        return;
    const double seconds = (now - m_lastSummaryMs) / 1000.0;
    const VideoReceiver::Stats &was = m_summaryVideo;
    QString sound;
    if (const uint64_t packets = session.sound.packets - m_summarySound.packets; packets > 0)
        sound = QStringLiteral("; %1 packets of sound, %2 missed, waiting %3 ms for the late ones")
                    .arg(packets)
                    .arg(session.sound.gaps - m_summarySound.gaps)
                    .arg(session.sound.waitMs);
    m_connection->say(
        QStringLiteral("%1 fps, %2 Mbit/s, %3 × %4 %5 decoded on the %6 in %7 ms (%8 dropped, %19 failed); packets %9 "
                       "come, %10 asked for again, %11 recovered, %12 lost, making %20 pictures (%21 keyframes); "
                       "%13 keyframes asked for; round trip %14 ms "
                       "(ICE %15 ms, best %16 ms); beats every %17 ms, jitter %18 ms")
            .arg(qRound((decoded.decoded - m_summaryDecoded) / seconds))
            .arg((session.video.bytes - was.bytes) * 8 / seconds / 1e6, 0, 'f', 2)
            .arg(decoded.size.width())
            .arg(decoded.size.height())
            .arg(m_connection->codecName(), decoded.hardware ? QStringLiteral("GPU") : QStringLiteral("CPU"))
            .arg(decoded.decodeMs, 0, 'f', 1)
            .arg(decoded.dropped - m_summaryDropped)
            .arg(session.video.packets - was.packets)
            .arg(session.video.nacked - was.nacked)
            .arg(session.video.recovered - was.recovered)
            .arg(session.video.lost - was.lost)
            .arg(m_connection->takeKeyframeAsks())
            .arg(watch.roundTripMs())
            .arg(session.roundTripMs)
            .arg(watch.bestRoundTripMs())
            .arg(watch.lastBeat().everyMs)
            .arg(watch.jitterMs())
            .arg(decoded.failed - m_summaryFailed)
            .arg(session.video.frames - was.frames)
            .arg(session.video.keyframes - was.keyframes)
        + sound);
    m_lastSummaryMs = now;
    m_summaryVideo = session.video;
    m_summarySound = session.sound;
    m_summaryDecoded = decoded.decoded;
    m_summaryDropped = decoded.dropped;
    m_summaryFailed = decoded.failed;
}

#include "moc_backend.cpp"
