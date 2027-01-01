#pragma once

#include <QDateTime>
#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QUdpSocket>
#include <QUrl>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace noctara::cast {

enum class CastDeviceKind : std::uint8_t {
    Tv,
    Speaker,
    Group,
};

enum class CastProtocolKind : std::uint8_t {
    GoogleCast,
    Dlna,
};

struct CastDevice {
    QString id;     // mDNS TXT "id", DLNA UDN, or "manual:<ip>:<port>"
    QString name;   // friendly name
    QString model;  // device model
    QHostAddress address;
    std::uint16_t port = 8009;
    CastDeviceKind kind = CastDeviceKind::Tv;
    CastProtocolKind protocol = CastProtocolKind::GoogleCast;
    QUrl avTransportUrl;       // DLNA only: UPnP AVTransport control URL
    QUrl renderingControlUrl;  // DLNA only: UPnP RenderingControl control URL
    bool manual = false;
    std::int64_t lastSeenMs = 0;

    [[nodiscard]] QString kindString() const;
    [[nodiscard]] QString protocolString() const;
    friend bool operator==(const CastDevice&, const CastDevice&) = default;
};

// Pure DNS-SD / mDNS helpers (exposed for unit testing).
struct MdnsRecord {
    enum class Type : std::uint16_t { A = 1, PTR = 12, TXT = 16, SRV = 33 };
    QString name;
    std::uint16_t type = 0;
    QString target;               // PTR or SRV target hostname
    std::uint16_t port = 0;       // SRV port
    QHostAddress address;         // A record IPv4
    QHash<QString, QString> txt;  // TXT key=value pairs
};

// Builds a standard mDNS PTR query for `_googlecast._tcp.local.` (with optional QU unicast-response bit).
[[nodiscard]] QByteArray buildGoogleCastMdnsQuery(bool unicastResponse = false);
// Parses A, PTR, TXT and SRV records from a raw mDNS UDP datagram (bounds-checked, pointer-loop-safe).
[[nodiscard]] std::vector<MdnsRecord> parseMdnsPacket(const QByteArray& packet);
// Classifies a Cast device from its TXT capability bitmask ("ca") and model ("md").
[[nodiscard]] CastDeviceKind classifyCastDevice(std::uint32_t capabilities, const QString& model);

// Cross-platform mDNS/DNS-SD discovery for `_googlecast._tcp.local.` using QUdpSocket only.
// Works on Linux, macOS and Windows with zero external libraries; also supports manually added IP endpoints.
class CastDiscovery : public QObject {
    Q_OBJECT

public:
    explicit CastDiscovery(QObject* parent = nullptr);
    ~CastDiscovery() override;
    CastDiscovery(const CastDiscovery&) = delete;
    CastDiscovery& operator=(const CastDiscovery&) = delete;
    CastDiscovery(CastDiscovery&&) = delete;
    CastDiscovery& operator=(CastDiscovery&&) = delete;

    void setEnabled(bool enabled);
    [[nodiscard]] bool enabled() const noexcept { return m_enabled; }
    // Controls whether multicast/unicast UDP sockets and periodic scans are active (preserves cached devices when off).
    void setScanning(bool scanning);
    [[nodiscard]] bool scanning() const noexcept { return m_scanning; }

    // Sends an immediate mDNS browse query across active LAN interfaces.
    void refresh();

    // Adds or updates a manually entered Cast device (returns its device id).
    [[nodiscard]] QString addManualDevice(const QHostAddress& address, std::uint16_t port = 8009,
                                          const QString& label = {});

    [[nodiscard]] int deviceCount() const noexcept { return static_cast<int>(m_devices.size()); }
    [[nodiscard]] std::vector<CastDevice> devices() const;
    [[nodiscard]] std::optional<CastDevice> findDevice(const QString& id) const;

    // Exposed for deterministic testing without real sockets.
    void ingestPacket(const QByteArray& packet, const QHostAddress& sender);

Q_SIGNALS:
    void devicesChanged();

private:
    struct PartialService {
        QString instanceName;
        QString hostName;
        std::uint16_t port = 8009;
        QHash<QString, QString> txt;
        std::int64_t updatedMs = 0;
    };

    void syncActiveState();
    void startSockets();
    void stopSockets();
    void sendQuery();
    void readSocket(QUdpSocket* socket);
    void rebuildDevice(const PartialService& svc, const QHostAddress& fallbackSender);
    void pruneStale();

    bool m_enabled = false;
    bool m_scanning = true;
    std::int64_t m_scanStartedMs = 0;
    std::unique_ptr<QUdpSocket> m_multicastSocket;
    std::vector<std::unique_ptr<QUdpSocket>> m_unicastSockets;
    QTimer m_refreshTimer;
    QHash<QString, PartialService> m_services;  // keyed by lower-cased instance name
    QHash<QString, QHostAddress> m_hosts;       // keyed by lower-cased hostname
    QHash<QString, CastDevice> m_devices;       // keyed by device id
};

}  // namespace noctara::cast
