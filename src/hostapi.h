#pragma once

// A Tailview host's HTTP API: its status and displays, the WebRTC offer, and
// the session's end. The host answers only devices of its own Tailscale
// account, so a request carries nothing to prove who sent it.

#include <QJsonObject>
#include <QString>
#include <QUrl>

#include <functional>

class QNetworkAccessManager;
class QObject;

namespace hostapi {

struct Reply {
    QJsonObject body;
    int status = 0;
    QString error;
    bool ok() const { return error.isEmpty(); }
};

using Done = std::function<void(const Reply &reply)>;

// A request to the host at base, its answer read as JSON. The callback runs
// on context's thread, and not at all once context is gone.
void request(QNetworkAccessManager *network, const QUrl &base, const QByteArray &method, const QString &path,
             const QJsonObject &body, int timeoutMs, QObject *context, Done done);

inline void get(QNetworkAccessManager *network, const QUrl &base, const QString &path, int timeoutMs,
                QObject *context, Done done) {
    request(network, base, "GET", path, {}, timeoutMs, context, std::move(done));
}

} // namespace hostapi
