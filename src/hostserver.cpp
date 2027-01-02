#include "hostserver.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QRandomGenerator>
#include <QSet>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <utility>

#include "heap.h"
#include "hostsession.h"

namespace {

// An offer is a few kilobytes; nothing a viewer sends comes near this.
constexpr qsizetype kMaxRequest = 1 << 20;
constexpr int kRequestLimitMs = 10000;
constexpr int kTailscaleLimitMs = 5000;
// How long tailscaled's word on an address holds. A refusal is kept short so
// a device just signed in waits a minute at most.
constexpr qint64 kAllowedForMs = 10 * 60 * 1000;
constexpr qint64 kRefusedForMs = 60 * 1000;
// The sound stays with the viewers this long after the last one, who may be
// starting over, and is tried again this long after it failed.
constexpr int kSoundRestMs = 3000;
constexpr int kSoundAgainMs = 5000;

const char *reason(int code) {
    switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

QString randomId() {
    QString id;
    for (int i = 0; i < 4; ++i)
        id += QStringLiteral("%1").arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'));
    return id;
}

} // namespace

TailnetGuard::TailnetGuard(const QString &tailscale, bool allowLocal, QObject *parent)
    : QObject(parent), m_tailscale(tailscale), m_allowLocal(allowLocal) {
    m_clock.start();
}

QString TailnetGuard::findTailscale() {
    const QString found = QStandardPaths::findExecutable(QStringLiteral("tailscale"));
    if (!found.isEmpty())
        return found;
    for (const char *path : {"/usr/bin/tailscale", "/usr/local/bin/tailscale", "/run/system-manager/sw/bin/tailscale",
                             "/run/current-system/sw/bin/tailscale"}) {
        if (QFileInfo(QString::fromLatin1(path)).isExecutable())
            return QString::fromLatin1(path);
    }
    return {};
}

QHostAddress TailnetGuard::plain(const QHostAddress &address) {
    bool isV4 = false;
    const quint32 v4 = address.toIPv4Address(&isV4);
    return isV4 ? QHostAddress(v4) : address;
}

void TailnetGuard::check(const QHostAddress &peer, std::function<void(bool allowed)> done) {
    const QHostAddress address = plain(peer);
    if (address.isLoopback()) {
        done(m_allowLocal);
        return;
    }
    const QString key = address.toString();
    if (const auto verdict = m_verdicts.constFind(key); verdict != m_verdicts.constEnd()
                                                         && verdict->until > m_clock.elapsed()) {
        done(verdict->allowed);
        return;
    }
    auto &waiting = m_waiting[key];
    waiting.append(std::move(done));
    if (waiting.size() == 1)
        lookUp(key);
}

void TailnetGuard::lookUp(const QString &address) {
    const auto whois = [this, address] {
        run({QStringLiteral("whois"), QStringLiteral("--json"), address}, [this, address](bool ok, const QByteArray &out) {
            const qint64 user =
                ok ? QJsonDocument::fromJson(out).object().value("UserProfile").toObject().value("ID").toInteger() : 0;
            // An address tailscaled doesn't know is no one's: refused.
            settle(address, user != 0 && user == m_self, kRefusedForMs);
        });
    };
    if (m_self) {
        whois();
        return;
    }
    run({QStringLiteral("status"), QStringLiteral("--json"), QStringLiteral("--peers=false")},
        [this, address, whois](bool ok, const QByteArray &out) {
            m_self = ok ? QJsonDocument::fromJson(out).object().value("Self").toObject().value("UserID").toInteger() : 0;
            if (m_self)
                whois();
            else
                settle(address, false, 0); // tailscaled is down: ask again next time
        });
}

void TailnetGuard::settle(const QString &address, bool allowed, qint64 forMs) {
    m_verdicts.insert(address, {allowed, m_clock.elapsed() + (allowed ? kAllowedForMs : forMs)});
    const QList<std::function<void(bool)>> waiting = m_waiting.take(address);
    for (const auto &done : waiting)
        done(allowed);
}

void TailnetGuard::run(const QStringList &arguments, std::function<void(bool, const QByteArray &)> done) {
    if (m_tailscale.isEmpty()) {
        done(false, {});
        return;
    }
    auto *process = new QProcess(this);
    auto finish = std::make_shared<std::function<void(bool, const QByteArray &)>>(std::move(done));
    const auto once = [process, finish](bool ok, const QByteArray &out) {
        if (!*finish)
            return;
        auto call = std::move(*finish);
        *finish = nullptr;
        process->deleteLater();
        call(ok, out);
    };
    connect(process, &QProcess::finished, this, [process, once](int code, QProcess::ExitStatus status) {
        once(status == QProcess::NormalExit && code == 0, process->readAllStandardOutput());
    });
    connect(process, &QProcess::errorOccurred, this, [process, once](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            once(false, {});
        else if (error == QProcess::Timedout)
            process->kill();
    });
    QTimer::singleShot(kTailscaleLimitMs, process, [process] { process->kill(); });
    process->setStandardErrorFile(QProcess::nullDevice());
    process->start(m_tailscale, arguments);
}

HostServer::HostServer(const Options &options, Hooks hooks, QObject *parent)
    : QObject(parent), m_options(options), m_hooks(std::move(hooks)) {
    if (m_options.name.isEmpty())
        m_options.name = QSysInfo::machineHostName();
    if (m_options.tailscale.isEmpty())
        m_options.tailscale = TailnetGuard::findTailscale();
    m_guard = new TailnetGuard(m_options.tailscale, m_options.allowLocal, this);
    connect(&m_server, &QTcpServer::newConnection, this, &HostServer::incoming);
    m_soundRest.setSingleShot(true);
    m_soundAgain.setSingleShot(true);
    connect(&m_soundRest, &QTimer::timeout, this, [this] {
        m_sound.reset();
        emit note(QStringLiteral("The sound plays here again"));
    });
    connect(&m_soundAgain, &QTimer::timeout, this, &HostServer::updateSound);
}

HostServer::~HostServer() {
    // Before the sessions it sends to.
    m_sound.reset();
    // Each session ends as it goes, and nothing here should hear of it; the
    // screens made for them go too.
    const QList<HostSession *> sessions = m_sessions;
    m_sessions.clear();
    for (HostSession *session : sessions) {
        session->disconnect(this);
        const QString screen = session->takeScreen();
        delete session;
        if (!screen.isEmpty())
            m_hooks.removeScreen(screen, {});
    }
    for (const QString &clientId : m_parked.keys()) {
        if (const QString screen = unpark(clientId); !screen.isEmpty())
            m_hooks.removeScreen(screen, {});
    }
}

bool HostServer::listen(QString *error) {
    if (m_server.listen(m_options.address, m_options.port))
        return true;
    if (error)
        *error = QStringLiteral("Can't listen on port %1: %2").arg(m_options.port).arg(m_server.errorString());
    return false;
}

quint16 HostServer::port() const {
    return m_server.serverPort();
}

void HostServer::incoming() {
    while (QTcpSocket *socket = m_server.nextPendingConnection()) {
        connect(socket, &QTcpSocket::readyRead, this, [this, socket] { readRequest(socket); });
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        // A request that never finishes arriving doesn't hold a socket forever.
        QTimer::singleShot(kRequestLimitMs, socket, [socket] {
            socket->abort();
            socket->deleteLater();
        });
    }
}

void HostServer::readRequest(QTcpSocket *socket) {
    if (socket->property("tailviewRead").toBool()) {
        socket->readAll();
        return;
    }
    QByteArray buffer = socket->property("tailviewBuffer").toByteArray() + socket->readAll();
    if (buffer.size() > kMaxRequest) {
        socket->setProperty("tailviewRead", true);
        respondError(socket, 413, QStringLiteral("The request is too large."));
        return;
    }
    const qsizetype headerEnd = buffer.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        socket->setProperty("tailviewBuffer", buffer);
        return;
    }
    const QList<QByteArray> lines = buffer.left(headerEnd).split('\n');
    const QList<QByteArray> requestLine = lines.value(0).trimmed().split(' ');
    qsizetype length = 0;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const qsizetype colon = lines[i].indexOf(':');
        if (colon > 0 && lines[i].left(colon).trimmed().toLower() == "content-length")
            length = lines[i].mid(colon + 1).trimmed().toLongLong();
    }
    if (buffer.size() < headerEnd + 4 + length) {
        socket->setProperty("tailviewBuffer", buffer);
        return;
    }
    socket->setProperty("tailviewRead", true);
    socket->setProperty("tailviewBuffer", QVariant());
    if (requestLine.size() < 3 || length < 0) {
        respondError(socket, 400, QStringLiteral("That isn't an HTTP request."));
        return;
    }
    Request request;
    request.method = requestLine[0];
    request.path = QString::fromUtf8(requestLine[1]).section('?', 0, 0);
    request.body = buffer.mid(headerEnd + 4, length);

    const QHostAddress peer = TailnetGuard::plain(socket->peerAddress());
    QPointer<QTcpSocket> guard(socket);
    m_guard->check(peer, [this, guard, request, peer](bool allowed) {
        if (!guard)
            return;
        if (!allowed) {
            emit note(QStringLiteral("Turned away %1: not this computer's Tailscale account.").arg(peer.toString()));
            respondError(guard, 403, QStringLiteral("This computer only shares its screen with its own Tailscale account."));
            return;
        }
        route(guard, request);
    });
}

void HostServer::setCodecs(const QStringList &codecs, const QMap<QString, QSize> &limits) {
    m_hooks.codecs = codecs;
    m_hooks.limits = limits;
    for (const auto &ask : std::exchange(m_waiting, {}))
        ask();
}

void HostServer::route(QTcpSocket *socket, const Request &request) {
    if (m_hooks.codecs.isEmpty()) {
        m_waiting.push_back([this, guard = QPointer<QTcpSocket>(socket), request] {
            if (guard)
                route(guard, request);
        });
        return;
    }
    if (request.path == QLatin1String("/api/status")) {
        if (request.method != "GET")
            return respondError(socket, 405, QStringLiteral("Only GET."));
        return status(socket);
    }
    if (request.path == QLatin1String("/api/offer")) {
        if (request.method != "POST")
            return respondError(socket, 405, QStringLiteral("Only POST."));
        return offer(socket, request.body);
    }
    if (request.path.startsWith(QLatin1String("/api/sessions/"))) {
        if (request.method != "DELETE")
            return respondError(socket, 405, QStringLiteral("Only DELETE."));
        const QString id = request.path.mid(int(qstrlen("/api/sessions/")));
        for (HostSession *session : std::as_const(m_sessions)) {
            if (session->id() == id) {
                // A goodbye: the screen made for the viewer goes at once.
                if (const QString screen = session->takeScreen(); !screen.isEmpty())
                    removeScreen(screen);
                session->end(QStringLiteral("The viewer closed it."));
                return respond(socket, 200, {{"ended", true}});
            }
        }
        // The viewer's goodbye came after its connection closed.
        for (auto parked = m_parked.cbegin(); parked != m_parked.cend(); ++parked) {
            if (parked->session == id) {
                removeScreen(unpark(parked.key()));
                return respond(socket, 200, {{"ended", true}});
            }
        }
        return respondError(socket, 404, QStringLiteral("There is no such session."));
    }
    respondError(socket, 404, QStringLiteral("Nothing here."));
}

void HostServer::status(QTcpSocket *socket) {
    QJsonArray displays;
    for (const DisplayInfo &display : m_hooks.displays()) {
        displays.append(QJsonObject{
            {"id", display.id},
            {"name", display.name},
            {"pixelWidth", display.pixelWidth},
            {"pixelHeight", display.pixelHeight},
            {"refreshRate", display.refreshRate},
            {"primary", display.primary},
        });
    }
    respond(socket, 200,
            {
                {"name", m_options.name},
                {"app", "tailview"},
                {"codecs", QJsonArray::fromStringList(m_hooks.codecs)},
                {"displays", displays},
                {"screens", canMakeScreens()},
                {"sessions", sessionCount()},
            });
}

void HostServer::offer(QTcpSocket *socket, const QByteArray &body) {
    const QJsonObject json = QJsonDocument::fromJson(body).object();
    const QString sdp = json.value("sdp").toString();
    if (sdp.isEmpty())
        return respondError(socket, 400, QStringLiteral("The offer has no SDP."));

    const QString codec = chooseCodec(offeredCodecs(sdp), m_hooks.codecs, json.value("codec").toString(),
                                      json.value("preferredCodec").toString());
    if (codec.isEmpty())
        return respondError(socket, 400,
                            QStringLiteral("The viewer and this computer have no video codec in common (this one sends %1).")
                                .arg(m_hooks.codecs.join(QStringLiteral(", "))));

    StreamRequest request;
    request.codec = codec == QLatin1String("H265") ? VideoCodec::H265 : VideoCodec::H264;
    // Up to the viewer's own refresh rate.
    request.fps = std::clamp(json.value("fps").toInt(60), 1, 240);

    if (!json.value("screen").isObject()) {
        const QList<DisplayInfo> displays = m_hooks.displays();
        if (displays.isEmpty())
            return respondError(socket, 503, QStringLiteral("This computer has no screen to share right now."));
        const QString wanted = json.value("displayID").toString();
        auto display = std::find_if(displays.begin(), displays.end(), [&](const DisplayInfo &info) {
            return wanted.isEmpty() ? info.primary : info.id == wanted;
        });
        if (display == displays.end() && wanted.isEmpty())
            display = displays.begin();
        if (display == displays.end())
            return respondError(socket, 404, QStringLiteral("There is no display named %1 here.").arg(wanted));
        request.display = display->id;
        // No more than the viewer can show, or the encoder can take.
        const QSize viewerMax(json.value("maxWidth").toInt(), json.value("maxHeight").toInt());
        const QSize encoderMax = limit(request.codec);
        if (viewerMax.width() >= 16 && viewerMax.height() >= 16)
            request.maxSize = encoderMax.isEmpty() ? viewerMax : viewerMax.boundedTo(encoderMax);
        else
            request.maxSize = encoderMax;
        return startSession(socket, json, request, codec, {}, {});
    }

    // A screen of the viewer's own, its picture sent as it is.
    if (!canMakeScreens())
        return respondError(socket, 400, QStringLiteral("This computer can't make a screen for a viewer."));
    const ScreenSpec spec = ScreenSpec::fitted(ScreenSpec::fromJson(json.value("screen").toObject()), limit(request.codec));
    if (!spec.isValid())
        return respondError(socket, 400, QStringLiteral("That isn't a screen this computer can make."));

    // A viewer starting over keeps its screen, and the windows on it.
    const QString clientId = json.value("clientId").toString();
    const int generation = ++m_offers[clientId];
    QString kept = clientId.isEmpty() ? QString() : unpark(clientId);
    for (HostSession *session : std::as_const(m_sessions)) {
        if (!clientId.isEmpty() && session->clientId() == clientId && !session->screen().isEmpty() && kept.isEmpty())
            kept = session->takeScreen();
    }
    QPointer<HostServer> self(this);
    QPointer<QTcpSocket> guard(socket);
    auto made = [self, guard, json, request, codec, spec, clientId, generation](const QString &display,
                                                                                 const QString &error) {
        if (!self)
            return;
        // The viewer gave up on this offer, or made another since.
        if (!guard || self->m_offers.value(clientId) != generation) {
            if (!display.isEmpty())
                self->removeScreen(display);
            return;
        }
        if (!error.isEmpty() || display.isEmpty()) {
            if (!display.isEmpty())
                self->removeScreen(display);
            return self->respondError(guard, 503, QStringLiteral("Couldn't make a screen: %1").arg(error));
        }
        StreamRequest made = request;
        made.display = display;
        self->startSession(guard, json, made, codec, display, spec);
    };
    if (!kept.isEmpty())
        m_hooks.resizeScreen(kept, spec, [kept, made](const QString &error) { made(kept, error); });
    else
        m_hooks.makeScreen(spec, made);
}

void HostServer::startSession(QTcpSocket *socket, const QJsonObject &offer, const StreamRequest &request,
                              const QString &codec, const QString &screen, const ScreenSpec &spec) {
    // One session per viewer, and only so many at once.
    const QString clientId = offer.value("clientId").toString();
    if (!clientId.isEmpty()) {
        for (HostSession *session : QList<HostSession *>(m_sessions)) {
            if (session->clientId() == clientId)
                session->end(QStringLiteral("The viewer started over."));
        }
    }
    while (!m_sessions.isEmpty() && m_sessions.size() >= std::max(1, m_options.maxSessions)) {
        HostSession *oldest = m_sessions.first();
        oldest->end(QStringLiteral("Another viewer took its place."));
        removeSession(oldest);
    }

    std::unique_ptr<VideoSource> source = m_hooks.source ? m_hooks.source(request) : nullptr;
    if (!source) {
        if (!screen.isEmpty())
            removeScreen(screen);
        return respondError(socket, 500, QStringLiteral("Can't capture %1.").arg(request.display));
    }
    std::unique_ptr<InputSink> input = m_hooks.input ? m_hooks.input(request.display) : nullptr;

    const QString id = randomId();
    const QString peer = TailnetGuard::plain(socket->peerAddress()).toString();
    auto *session = new HostSession(id, clientId, request, std::move(source), std::move(input), this);
    session->setScreen(screen);
    session->setDesktopState(m_hooks.desktopState);
    session->setPeer(peer);
    session->offerSound(bool(m_hooks.sound), offer.value("sound").toBool(true));
    session->shareClipboard(m_hooks.clipboard);
    connect(session, &HostSession::soundChanged, this, &HostServer::updateSound);
    m_sessions.append(session);
    connect(session, &HostSession::ended, this, [this, session, peer](const QString &why) {
        emit note(QStringLiteral("[%1] %2 stopped watching %3: %4")
                      .arg(session->tag(), peer, session->display(), why.isEmpty() ? QStringLiteral("closed") : why));
        // Its screen waits for the viewer to come back, unless the viewer
        // said goodbye or took it into a new session already.
        if (const QString screen = session->takeScreen(); !screen.isEmpty())
            park(session, screen);
        removeSession(session);
    });
    connect(session, &HostSession::keyPressed, this, &HostServer::keyPressed);
    // Its screen may have taken the keys as it was made.
    m_keysWith = nullptr;
    connect(session, &HostSession::keysWanted, this, [this, session] { giveKeys(session); });
    connect(session, &HostSession::inputComes, this, [this, session](bool key) {
        if (session == m_keysWith)
            return;
        if (key)
            giveKeys(session);
        else
            m_keysWith = nullptr;
    });
    connect(session, &HostSession::screenWanted, this,
            [this, session](const ScreenSpec &wanted) { resizeScreen(session, wanted); });
    heap::giveBackSoon(this);
    emit sessionsChanged(sessionCount());
    if (screen.isEmpty())
        emit note(QStringLiteral("[%1] %2 watches %3 (%4, %5 fps)")
                      .arg(session->tag(), peer, request.display, codec)
                      .arg(request.fps));
    else
        emit note(QStringLiteral("[%1] %2 watches a screen of its own, %3, %4 × %5 at scale %6 (%7, %8 fps)")
                      .arg(session->tag(), peer, screen)
                      .arg(spec.pixels.width())
                      .arg(spec.pixels.height())
                      .arg(spec.scale)
                      .arg(codec)
                      .arg(request.fps));

    QPointer<QTcpSocket> guard(socket);
    const QHostAddress local = TailnetGuard::plain(socket->localAddress());
    QJsonObject reply{{"sessionID", id}, {"codec", codec}, {"sound", bool(m_hooks.sound)},
                      {"clipboard", m_hooks.clipboard != nullptr}};
    if (!screen.isEmpty())
        reply["screen"] = spec.toJson();
    session->answer(offer.value("sdp").toString(), local,
                    [this, guard, reply](const QString &answer, const QString &error) {
                        if (!guard)
                            return;
                        if (!error.isEmpty())
                            return respondError(guard, 500, error);
                        QJsonObject body = reply;
                        body["sdp"] = answer;
                        respond(guard, 200, body);
                    });
}

void HostServer::resizeScreen(HostSession *session, const ScreenSpec &wanted) {
    const ScreenSpec spec = ScreenSpec::fitted(wanted, limit(session->codec()));
    if (session->screen().isEmpty() || !spec.isValid()) {
        session->screenApplied(spec, QStringLiteral("That isn't a screen this computer can make."));
        return;
    }
    QPointer<HostSession> guard(session);
    m_hooks.resizeScreen(session->screen(), spec, [guard, spec](const QString &error) {
        if (guard && !guard->hasEnded())
            guard->screenApplied(spec, error);
    });
}

void HostServer::giveKeys(HostSession *session) {
    m_keysWith = session;
    const QString display = session->display();
    // A screen that mirrors another, or is off, has no window of its own.
    if (!m_hooks.focusDisplay || m_focused == display || (!m_places.isEmpty() && !m_places.contains(display)))
        return;
    if (!m_focused.isEmpty())
        emit note(QStringLiteral("[%1] The keys go to %2, from %3").arg(session->tag(), display, m_focused));
    m_typed = session;
    session->waitForKeys();
    m_hooks.focusDisplay(display, [guard = QPointer<HostSession>(session)] {
        if (guard)
            guard->goOn();
    });
}

void HostServer::removeScreen(const QString &screen) {
    ++m_removing;
    m_hooks.removeScreen(screen, [guard = QPointer<HostServer>(this)] {
        if (!guard || --guard->m_removing > 0)
            return;
        // Whichever screen the desktop put in use meanwhile, no one meant it.
        guard->m_keysWith = nullptr;
        guard->m_focused.clear();
        if (guard->m_typed)
            guard->giveKeys(guard->m_typed);
    });
}

void HostServer::park(HostSession *session, const QString &screen) {
    const QString clientId = session->clientId();
    if (clientId.isEmpty()) {
        removeScreen(screen);
        return;
    }
    if (const QString older = unpark(clientId); !older.isEmpty())
        removeScreen(older);
    auto *limit = new QTimer(this);
    limit->setSingleShot(true);
    connect(limit, &QTimer::timeout, this, [this, clientId] {
        if (const QString screen = unpark(clientId); !screen.isEmpty())
            removeScreen(screen);
    });
    limit->start(HostSession::kDropLimitMs);
    m_parked.insert(clientId, {screen, session->id(), limit});
}

QString HostServer::unpark(const QString &clientId) {
    const Parked parked = m_parked.take(clientId);
    if (parked.limit)
        parked.limit->deleteLater();
    return parked.screen;
}

QSize HostServer::limit(VideoCodec codec) const {
    return m_hooks.limits.value(codec == VideoCodec::H265 ? QStringLiteral("H265") : QStringLiteral("H264"));
}

void HostServer::respond(QTcpSocket *socket, int code, const QJsonObject &body) {
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    QByteArray head = "HTTP/1.1 " + QByteArray::number(code) + ' ' + reason(code) + "\r\n";
    head += "Content-Type: application/json\r\n";
    head += "Content-Length: " + QByteArray::number(json.size()) + "\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    socket->write(head + json);
    socket->disconnectFromHost();
}

void HostServer::respondError(QTcpSocket *socket, int code, const QString &message) {
    respond(socket, code, {{"error", message}});
}

void HostServer::removeSession(HostSession *session) {
    if (!m_sessions.removeOne(session))
        return;
    m_keysWith = nullptr;
    if (m_typed == session)
        m_typed = nullptr;
    session->disconnect(this);
    session->deleteLater();
    updateSound();
    heap::giveBackSoon(this);
    emit sessionsChanged(sessionCount());
}

void HostServer::updateSound() {
    if (!m_hooks.sound)
        return;
    std::vector<HostSession::SendSound> all;
    QSet<QString> computers;
    for (const HostSession *session : std::as_const(m_sessions)) {
        if (!session->hearsSound() || computers.contains(session->peer()))
            continue;
        computers.insert(session->peer());
        all.push_back(session->soundSender());
    }
    const bool wanted = !all.empty();
    {
        const std::lock_guard lock(m_listeners->mutex);
        m_listeners->all = std::move(all);
    }
    if (!wanted) {
        m_soundAgain.stop();
        if (m_sound && !m_soundRest.isActive())
            m_soundRest.start(kSoundRestMs);
        return;
    }
    m_soundRest.stop();
    if (m_sound || m_soundAgain.isActive())
        return;
    m_sound = m_hooks.sound();
    if (!m_sound)
        return;
    SoundSource::Sink sink;
    sink.packet = [listeners = m_listeners](const std::vector<uint8_t> &payload, uint32_t timestamp) {
        const std::lock_guard lock(listeners->mutex);
        for (const auto &send : listeners->all)
            send(payload, timestamp);
    };
    // Said more than once, or late, it is about one that is gone already.
    const SoundSource *source = m_sound.get();
    sink.failed = [guard = QPointer<HostServer>(this), source](const QString &why) {
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [guard, source, why] {
                if (guard && guard->m_sound.get() == source)
                    guard->soundFailed(why);
            },
            Qt::QueuedConnection);
    };
    QString error;
    if (!m_sound->start(std::move(sink), &error))
        return soundFailed(error);
    emit note(QStringLiteral("The sound goes to the viewer now"));
}

void HostServer::soundFailed(const QString &why) {
    emit note(QStringLiteral("The sound can't go to a viewer: %1").arg(why));
    m_sound.reset();
    m_soundAgain.start(kSoundAgainMs);
}

QStringList HostServer::watched() const {
    QStringList displays;
    for (const HostSession *session : m_sessions) {
        if (!displays.contains(session->display()))
            displays.append(session->display());
    }
    return displays;
}

bool HostServer::pointerSeen(const QPointF &pointer, const QHash<QString, QRectF> &screens, const QString &focused) {
    m_places = screens;
    m_focused = focused;
    // As a screen goes, the desktop puts others in use, one after the other.
    if (m_removing == 0 && (!m_typed || m_typed->display() != focused)) {
        const auto typed = std::find_if(m_sessions.cbegin(), m_sessions.cend(),
                                        [&](const HostSession *session) { return session->display() == focused; });
        m_typed = typed == m_sessions.cend() ? nullptr : *typed;
    }
    bool sure = true;
    for (HostSession *session : std::as_const(m_sessions)) {
        const QString display = session->display();
        session->setKeysHere(focused.isEmpty() || !screens.contains(display) ? std::nullopt
                                                                             : std::optional(focused == display));
        sure = session->pointerSeen(pointer, screens.value(display)) && sure;
    }
    return sure;
}

#include "moc_hostserver.cpp"
