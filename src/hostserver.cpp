#include "hostserver.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>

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
}

HostServer::~HostServer() {
    // Each session ends as it goes, and nothing here should hear of it.
    const QList<HostSession *> sessions = m_sessions;
    m_sessions.clear();
    for (HostSession *session : sessions) {
        session->disconnect(this);
        delete session;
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

void HostServer::route(QTcpSocket *socket, const Request &request) {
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
                session->end(QStringLiteral("The viewer closed it."));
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
                {"sessions", sessionCount()},
            });
}

void HostServer::offer(QTcpSocket *socket, const QByteArray &body) {
    const QJsonObject json = QJsonDocument::fromJson(body).object();
    const QString sdp = json.value("sdp").toString();
    if (sdp.isEmpty())
        return respondError(socket, 400, QStringLiteral("The offer has no SDP."));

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

    const QString codec = chooseCodec(offeredCodecs(sdp), m_hooks.codecs, json.value("codec").toString(),
                                      json.value("preferredCodec").toString());
    if (codec.isEmpty())
        return respondError(socket, 400,
                            QStringLiteral("The viewer and this computer have no video codec in common (this one sends %1).")
                                .arg(m_hooks.codecs.join(QStringLiteral(", "))));

    StreamRequest request;
    request.display = display->id;
    request.codec = codec == QLatin1String("H265") ? VideoCodec::H265 : VideoCodec::H264;
    request.fps = std::clamp(json.value("fps").toInt(60), 1, 120);
    const QSize maxSize(json.value("maxWidth").toInt(), json.value("maxHeight").toInt());
    if (maxSize.width() >= 16 && maxSize.height() >= 16)
        request.maxSize = maxSize;

    // One session per viewer, and only so many at once.
    const QString clientId = json.value("clientId").toString();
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
    if (!source)
        return respondError(socket, 500, QStringLiteral("Can't capture %1.").arg(display->id));
    std::unique_ptr<InputSink> input = m_hooks.input ? m_hooks.input(display->id) : nullptr;

    const QString id = randomId();
    const QString peer = TailnetGuard::plain(socket->peerAddress()).toString();
    auto *session = new HostSession(id, clientId, request, std::move(source), std::move(input), this);
    m_sessions.append(session);
    connect(session, &HostSession::ended, this, [this, session, peer](const QString &why) {
        emit note(QStringLiteral("%1 stopped watching %2: %3").arg(peer, session->display(),
                                                       why.isEmpty() ? QStringLiteral("closed") : why));
        removeSession(session);
    });
    emit sessionsChanged(sessionCount());
    emit note(QStringLiteral("%1 watches %2 (%3, %4 fps)").arg(peer, request.display, codec).arg(request.fps));

    QPointer<QTcpSocket> guard(socket);
    const QHostAddress local = TailnetGuard::plain(socket->localAddress());
    session->answer(sdp, local, [this, guard, id, codec](const QString &answer, const QString &error) {
        if (!guard)
            return;
        if (!error.isEmpty())
            return respondError(guard, 500, error);
        respond(guard, 200, {{"sessionID", id}, {"sdp", answer}, {"codec", codec}});
    });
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
    session->disconnect(this);
    session->deleteLater();
    emit sessionsChanged(sessionCount());
}
