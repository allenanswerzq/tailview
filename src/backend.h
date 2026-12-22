#pragma once

// What the window shows and does: the TailRemote hosts on the tailnet and
// those added by hand, their displays, and the one display being watched,
// with how well that is going.

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QSize>
#include <QTimer>
#include <QVariantMap>

#include "connection.h"
#include "hostapi.h"
#include "hostmodel.h"

class QNetworkAccessManager;
class QVideoSink;
class VideoDecoder;

class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(HostModel *hosts READ hosts CONSTANT)
    Q_PROPERTY(bool searching READ searching NOTIFY searchingChanged)
    // idle, starting, streaming or reconnecting.
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)
    Q_PROPERTY(QString hostName READ hostName NOTIFY stateChanged)
    Q_PROPERTY(QString displayName READ displayName NOTIFY stateChanged)
    Q_PROPERTY(QVariantMap stats READ stats NOTIFY statsChanged)
    Q_PROPERTY(QString cursorName READ cursorName NOTIFY cursorChanged)
    Q_PROPERTY(bool cursorEmbedded READ cursorEmbedded NOTIFY cursorChanged)

public:
    explicit Backend(QObject *parent = nullptr);
    // For the tests: where the hosts added by hand are kept, and the
    // tailscale command, which finds nothing when empty.
    Backend(const QString &settingsFile, const QString &tailscale, QObject *parent = nullptr);
    ~Backend() override;

    HostModel *hosts() { return &m_model; }
    bool searching() const { return m_searching; }
    QString state() const;
    QString message() const { return m_message; }
    QString hostName() const { return m_current.hostName; }
    QString displayName() const { return m_current.displayName; }
    QVariantMap stats() const { return m_stats; }
    QString cursorName() const { return m_cursorName; }
    bool cursorEmbedded() const { return m_cursorEmbedded; }

    Q_INVOKABLE void refresh();
    // Starts watching the display on this row, asking for no more pixels
    // than the screen has.
    Q_INVOKABLE void connectTo(int row, int screenWidth = 0, int screenHeight = 0);
    Q_INVOKABLE void stop();
    // Adds a host by its address: a name on the tailnet, or with a token,
    // the address of a host in Direct mode. False when it isn't an address.
    Q_INVOKABLE bool addHost(const QString &address, const QString &token);
    Q_INVOKABLE void removeHost(int row);
    Q_INVOKABLE void dismissMessage();
    Q_INVOKABLE void setVideoSink(QObject *sink);

    bool sendInput(const QByteArray &message);
    bool sendHover(const QByteArray &message);

    // The address with the scheme and port TailRemote uses: HTTPS on 7443
    // on the tailnet, HTTP on 7444 in Direct mode. Invalid when it isn't one.
    static QUrl hostUrl(const QString &address, bool direct);

signals:
    void searchingChanged();
    void stateChanged();
    void messageChanged();
    void statsChanged();
    void cursorChanged();

private:
    struct Current {
        QUrl url;
        QString hostName;
        QString displayId;
        QString displayName;
        bool hostHasH265 = true;
    };

    HostEntry *entry(const QUrl &url);
    void loadManualHosts();
    void saveManualHosts();
    void readTailnet(const QByteArray &json);
    void probe(const QUrl &url);
    void probed(const QUrl &url, const hostapi::Reply &reply);
    void publish();
    void updateSearching();
    void setMessage(const QString &message);
    void updateStats();

    QString m_settingsFile;
    QString m_tailscale;
    QNetworkAccessManager *m_network;
    VideoDecoder *m_decoder;
    Connection *m_connection;
    HostModel m_model;
    QList<HostEntry> m_hosts;
    QPointer<QProcess> m_process;
    QPointer<QVideoSink> m_sink;
    bool m_searching = false;
    QString m_message;
    Current m_current;
    QVariantMap m_stats;
    QTimer m_statsTimer;
    QElapsedTimer m_clock;
    QString m_cursorName;
    bool m_cursorEmbedded = false;
    uint64_t m_lastDecoded = 0;
    uint64_t m_lastBytes = 0;
    qint64 m_lastStatsMs = -1;
};
