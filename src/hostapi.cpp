#include "hostapi.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>

namespace hostapi {

QByteArray origin(const QUrl &base) {
    return (base.scheme() + "://" + base.authority()).toUtf8();
}

void request(QNetworkAccessManager *network, const QUrl &base, const QByteArray &method, const QString &path,
             const QJsonObject &body, int timeoutMs, QObject *context, Done done) {
    QUrl url = base;
    url.setPath(path);
    QNetworkRequest request(url);
    request.setTransferTimeout(timeoutMs);
    request.setRawHeader("Cache-Control", "no-store");
    QByteArray payload;
    if (method != "GET") {
        request.setRawHeader("Origin", origin(base));
        if (!body.isEmpty()) {
            request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
            payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
        }
    }
    QNetworkReply *reply = network->sendCustomRequest(request, method, payload);
    QPointer<QObject> guard(context);
    QObject::connect(reply, &QNetworkReply::finished, context, [reply, guard, done = std::move(done)] {
        reply->deleteLater();
        if (!guard)
            return;
        Reply result;
        result.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray text = reply->readAll();
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(text, &parseError);
        if (document.isObject())
            result.body = document.object();
        if (reply->error() != QNetworkReply::NoError) {
            result.error = result.body.value("error").toString();
            if (result.error.isEmpty())
                result.error = reply->errorString();
        } else if (!text.isEmpty() && !document.isObject()) {
            result.error = QObject::tr("The host answered with something other than JSON.");
        }
        done(result);
    });
}

} // namespace hostapi
