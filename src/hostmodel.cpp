#include "hostmodel.h"

#include <QJsonObject>

void HostModel::setHosts(const QList<HostEntry> &hosts) {
    const int before = count();
    beginResetModel();
    m_hosts = hosts;
    m_rows.clear();
    for (int h = 0; h < m_hosts.size(); ++h) {
        const HostEntry &host = m_hosts[h];
        // A phone's own screen is what one comes for; a computer's desktop
        // shows best on a screen in the viewer's shape.
        if (host.screens && !host.android())
            m_rows.append({h, -1, true});
        for (int d = 0; d < host.displays.size(); ++d)
            m_rows.append({h, d});
        if (host.screens && host.android())
            m_rows.append({h, -1, true});
        if (!host.screens && host.displays.isEmpty() && (host.manual || host.android()))
            m_rows.append({h, -1});
    }
    endResetModel();
    if (count() != before)
        emit countChanged();
}

int HostModel::find(const QString &hostUrl, const QString &displayId) const {
    for (int i = 0; i < m_rows.size(); ++i) {
        const HostEntry &host = m_hosts[m_rows[i].host];
        if (host.url.toString() != hostUrl)
            continue;
        const QString id = m_rows[i].display >= 0
                               ? host.displays[m_rows[i].display].toObject().value("id").toString()
                               : QString();
        if (id == displayId)
            return i;
    }
    return -1;
}

int HostModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : count();
}

QVariant HostModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= m_rows.size())
        return {};
    const Row row = m_rows[index.row()];
    const HostEntry &host = m_hosts[row.host];
    const QJsonObject display = row.display >= 0 ? host.displays[row.display].toObject() : QJsonObject();
    switch (role) {
    case HostNameRole: return host.name;
    case HostUrlRole: return host.url.toString();
    case DisplayIdRole: return display.value("id").toString();
    case DisplayNameRole: {
        if (row.made)
            return tr("A screen of its own");
        const QString name = display.value("name").toString();
        return name.isEmpty() ? display.value("id").toString() : name;
    }
    case PixelWidthRole: return display.value("pixelWidth").toInt(display.value("width").toInt());
    case PixelHeightRole: return display.value("pixelHeight").toInt(display.value("height").toInt());
    case RefreshRateRole: return qRound(display.value("refreshRate").toDouble());
    case PrimaryRole: return display.value("primary").toBool();
    case ReachableRole: return row.made || row.display >= 0;
    case PendingRole: return host.pending;
    case ErrorRole: return host.error;
    case ManualRole: return host.manual;
    case MadeScreenRole: return row.made;
    case AndroidRole: return host.android();
    }
    return {};
}

QHash<int, QByteArray> HostModel::roleNames() const {
    return {
        {HostNameRole, "hostName"},       {HostUrlRole, "hostUrl"},         {DisplayIdRole, "displayId"},
        {DisplayNameRole, "displayName"}, {PixelWidthRole, "pixelWidth"},   {PixelHeightRole, "pixelHeight"},
        {RefreshRateRole, "refreshRate"}, {PrimaryRole, "primary"},         {ReachableRole, "reachable"},
        {PendingRole, "pending"},         {ErrorRole, "error"},             {ManualRole, "manual"},
        {MadeScreenRole, "madeScreen"},   {AndroidRole, "android"},
    };
}

#include "moc_hostmodel.cpp"
