#pragma once

#include "cast/CastDiscovery.hpp"

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QUdpSocket>
#include <QUrl>

#include <memory>
#include <optional>
#include <vector>

namespace noctara::cast {

struct SsdpAnnouncement {
    QUrl location;
    QString st;
    QString usn;
    QString server;
};

// Pure SSDP / UPnP XML helpers (exposed for unit testing).
[[nodiscard]] QByteArray buildSsdpSearchPacket(const QString& searchTarget);
[[nodiscard]] std::optional<SsdpAnnouncement> parseSsdpResponse(const QByteArray& datagram);
[[nodiscard]] std::optional<CastDevice> parseDlnaDeviceDescription(const QByteArray& xml, const QUrl& descriptionUrl);

// Cross-platform SSDP/UPnP discovery for DLNA MediaRenderer devices (LG webOS, Samsung Tizen, Sony, AV receivers,
// Sonos, Kodi, etc.) using QUdpSocket + QNetworkAccessManager (NoProxy) with zero external dependencies.
class DlnaDiscovery : public QObject {
    Q_OBJECT

public:
    explicit DlnaDiscovery(QObject* parent = nullptr);
    ~DlnaDiscovery() override;
    DlnaDiscovery(const DlnaDiscovery&) = delete;
    DlnaDiscovery& operator=(const DlnaDiscovery&) = delete;
    DlnaDiscovery(DlnaDiscovery&&) = delete;
    DlnaDiscovery& operator=(DlnaDiscovery&&) = delete;

    void setEnabled(bool enabled);
    [[nodiscard]] bool enabled() const noexcept { return m_enabled; }
    // Controls whether SSDP sockets and periodic scans are active (preserves cached devices when off).
    void setScanning(bool scanning);
    [[nodiscard]] bool scanning() const noexcept { return m_scanning; }

    void refresh();

    [[nodiscard]] int deviceCount() const noexcept { return static_cast<int>(m_devices.size()); }
    [[nodiscard]] std::vector<CastDevice> devices() const;
    [[nodiscard]] std::optional<CastDevice> findDevice(const QString& id) const;

    // Exposed for deterministic testing without multicast sockets.
    void ingestSsdpDatagram(const QByteArray& datagram, const QHostAddress& sender);

Q_SIGNALS:
    void devicesChanged();

private:
    struct CachedLocation {
        QString deviceId;
        std::int64_t fetchedMs = 0;
    };

    void syncActiveState();
    void startSockets();
    void stopSockets();
    void sendSearch();
    void readSocket(QUdpSocket* socket);
    void fetchDescription(const QUrl& location);
    void upsertDevice(CastDevice device);
    void pruneStale();

    bool m_enabled = false;
    bool m_scanning = true;
    std::int64_t m_scanStartedMs = 0;
    std::vector<std::unique_ptr<QUdpSocket>> m_sockets;
    QNetworkAccessManager m_http;
    QTimer m_refreshTimer;
    QSet<QString> m_inFlightLocations;
    QHash<QString, CachedLocation> m_fetchedLocations;
    QHash<QString, CastDevice> m_devices;  // keyed by device id ("dlna:<udn>")
};

}  // namespace noctara::cast
