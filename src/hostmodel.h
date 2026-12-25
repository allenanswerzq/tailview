#pragma once

// The hosts and their displays as one list for the window: a row per
// display, grouped by host, led by a row for a screen of the viewer's own
// where the host can make one, and one row for a host added by hand that
// doesn't answer, so it can be removed or tried again.

#include <QAbstractListModel>
#include <QJsonArray>
#include <QStringList>
#include <QUrl>

struct HostEntry {
    QString name;
    QUrl url;
    bool manual = false;
    bool pending = true;
    QString error;
    QJsonArray displays;
    QStringList codecs;
    // Whether the host makes a screen for each viewer.
    bool screens = false;

    // An Android device, watched over adb; anything else runs a host.
    bool android() const { return url.scheme() == QLatin1String("adb"); }
};

class HostModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Role {
        HostNameRole = Qt::UserRole + 1,
        HostUrlRole,
        DisplayIdRole,
        DisplayNameRole,
        PixelWidthRole,
        PixelHeightRole,
        RefreshRateRole,
        PrimaryRole,
        ReachableRole,
        PendingRole,
        ErrorRole,
        ManualRole,
        MadeScreenRole,
        AndroidRole,
    };
    struct Row {
        int host = -1;
        // -1 for the row of a host that has no displays to show, and for
        // the screen it makes.
        int display = -1;
        bool made = false;
    };

    using QAbstractListModel::QAbstractListModel;

    void setHosts(const QList<HostEntry> &hosts);
    const QList<HostEntry> &hosts() const { return m_hosts; }
    Row row(int index) const { return m_rows.value(index); }
    int count() const { return int(m_rows.size()); }
    // The row of this host's display, to keep the selection on it as the
    // list changes, or -1.
    Q_INVOKABLE int find(const QString &hostUrl, const QString &displayId) const;

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

signals:
    void countChanged();

private:
    QList<HostEntry> m_hosts;
    QList<Row> m_rows;
};
