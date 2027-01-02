#pragma once

// What the window shows and does: the Tailview hosts on the tailnet and
// those added by hand, their displays, the Android devices there, and the one
// display being watched, with how well that is going.

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QSize>
#include <QTimer>
#include <QVariantMap>

#include <memory>

#include "hostapi.h"
#include "hostmodel.h"
#include "phonefinder.h"
#include "session.h"

class ClipboardShare;
class PhoneSession;
class QNetworkAccessManager;
class RemotePicture;
class VideoDecoder;

class Backend : public QObject {
    Q_OBJECT
    Q_MOC_INCLUDE("remotepicture.h")
    Q_PROPERTY(HostModel *hosts READ hosts CONSTANT)
    Q_PROPERTY(bool searching READ searching NOTIFY searchingChanged)
    // idle, starting, streaming or reconnecting.
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)
    Q_PROPERTY(QString hostName READ hostName NOTIFY stateChanged)
    Q_PROPERTY(QString displayName READ displayName NOTIFY stateChanged)
    // Whether the session watches a screen the host made for this viewer.
    Q_PROPERTY(bool madeScreen READ madeScreen NOTIFY stateChanged)
    // Whether it watches an Android device.
    Q_PROPERTY(bool android READ android NOTIFY stateChanged)
    Q_PROPERTY(QVariantMap stats READ stats NOTIFY statsChanged)
    Q_PROPERTY(QString cursorName READ cursorName NOTIFY cursorChanged)
    Q_PROPERTY(bool cursorEmbedded READ cursorEmbedded NOTIFY cursorChanged)
    // What's wrong with the link while watching, or empty: stalled, slow,
    // pictureLost, locked, asleep, resizing or keysElsewhere.
    Q_PROPERTY(QString link READ link NOTIFY linkChanged)
    // How long the host hasn't been heard from, while stalled.
    Q_PROPERTY(int linkSeconds READ linkSeconds NOTIFY linkChanged)
    // Where the watched computer's sound plays: here, there, or empty when it
    // has none to send.
    Q_PROPERTY(QString sound READ sound NOTIFY soundChanged)

public:
    explicit Backend(QObject *parent = nullptr);
    // For the tests: where the hosts added by hand are kept, and the
    // tailscale command, which finds nothing when empty.
    Backend(const QString &settingsFile, const QString &tailscale, QObject *parent = nullptr);
    ~Backend() override;

    // Shares this desktop's clipboard with whatever is watched.
    void shareClipboard(std::unique_ptr<ClipboardShare> share);

    HostModel *hosts() { return &m_model; }
    bool searching() const { return m_searching; }
    QString state() const;
    QString message() const { return m_message; }
    QString hostName() const { return m_current.hostName; }
    QString displayName() const { return m_current.displayName; }
    bool madeScreen() const { return m_current.madeScreen; }
    bool android() const { return m_current.url.scheme() == QLatin1String("adb"); }
    QVariantMap stats() const { return m_stats; }
    QString cursorName() const { return m_cursorName; }
    bool cursorEmbedded() const { return m_cursorEmbedded; }
    QString link() const;
    int linkSeconds() const;
    QString sound() const;

    Q_INVOKABLE void refresh();
    // Starts watching the display on this row. viewer is where the picture
    // goes: width and height, the window's pixels, which a screen made for
    // it takes; scale, its device pixel ratio; refreshRate; and screenWidth
    // and screenHeight, the pixels of its screen, more than which a real
    // display's picture never has.
    Q_INVOKABLE void connectTo(int row, const QVariantMap &viewer = {});
    // The window changed: a screen made for it follows.
    Q_INVOKABLE void fitScreen(const QVariantMap &viewer);
    // Goes on with the device phoneSetupNeeded() was about, once its owner
    // did what it takes: with the code it shows, to pair with it, or empty.
    // keepOpen has it listen on adb's fixed port until it restarts.
    Q_INVOKABLE void setUpPhone(const QString &code, bool keepOpen, const QVariantMap &viewer);
    Q_INVOKABLE void stop();
    // Adds a host by its name or address on the tailnet. False when it
    // isn't one.
    Q_INVOKABLE bool addHost(const QString &address);
    Q_INVOKABLE void removeHost(int row);
    Q_INVOKABLE void dismissMessage();
    // Has the sound play here instead of there, or the other way round.
    Q_INVOKABLE void moveSound();
    // What in the window shows the pictures.
    Q_INVOKABLE void showOn(RemotePicture *screen);
    // A line for the log, about the window.
    Q_INVOKABLE void note(const QString &line);

    // Where the viewer's own shortcuts are set (shortcuts.h).
    QString shortcutsFile() const;

    // Whether the window is the active one, as Session::setTyping says.
    Q_INVOKABLE void setTyping(bool typing);
    // The window has the keys, as Session::sendKeysHere says.
    void sendKeysHere();
    bool sendInput(const QByteArray &message);
    bool sendHover(const QByteArray &message);

    // The address with the scheme and port a host listens on, HTTP on 7450
    // unless it says otherwise; adb:// and an address is an Android device,
    // whose port is looked for when it isn't there. Invalid when it isn't an
    // address.
    static QUrl hostUrl(const QString &address);
    // The screen a viewer (as connectTo has it) would have made for it.
    static ScreenSpec screenFor(const QVariantMap &viewer);

signals:
    void searchingChanged();
    void stateChanged();
    void messageChanged();
    void statsChanged();
    void cursorChanged();
    void linkChanged();
    void soundChanged();
    // The Android device chosen won't let this computer in yet: closed,
    // unpaired, asking or wrongCode, as PhoneFinder::Trouble has them.
    void phoneSetupNeeded(const QString &trouble);
    // The host's desktop moved its pointer, as Session::pointerMoved says.
    void pointerMoved(double x, double y, quint32 after);

private:
    struct Current {
        QUrl url;
        QString hostName;
        QString displayId;
        QString displayName;
        bool hostHasH265 = true;
        bool madeScreen = false;
    };

    HostEntry *entry(const QUrl &url);
    // Shows how this session goes, while it is the one watching.
    void follow(Session *session);
    void watch(const QVariantMap &viewer);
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
    // The sessions use it, and go first.
    std::unique_ptr<ClipboardShare> m_share;
    Session *m_computer;
    PhoneSession *m_phone;
    // The one of the two that watches, or did last.
    Session *m_connection;
    HostModel m_model;
    QList<HostEntry> m_hosts;
    QPointer<QProcess> m_process;
    QPointer<RemotePicture> m_screen;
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
    // The log hears how watching goes every so often.
    qint64 m_lastSummaryMs = -1;
    VideoReceiver::Stats m_summaryVideo;
    SoundReceiver::Stats m_summarySound;
    uint64_t m_summaryDecoded = 0;
    uint64_t m_summaryDropped = 0;
    uint64_t m_summaryFailed = 0;
};
