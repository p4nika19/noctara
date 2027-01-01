#include "cast/CastDiscovery.hpp"

#include "core/Log.hpp"

#include <QNetworkInterface>
#include <QSet>

#include <algorithm>
#include <array>

namespace noctara::cast {

namespace {

constexpr auto kMdnsGroup = "224.0.0.251";
constexpr std::uint16_t kMdnsPort = 5353;
constexpr auto kGoogleCastService = "_googlecast._tcp.local";
constexpr std::int64_t kStaleTimeoutMs = 120'000;
constexpr int kPeriodicScanMs = 30'000;

std::uint16_t readU16(const QByteArray& data, qsizetype pos)
{
    const auto hi = static_cast<std::uint32_t>(static_cast<std::uint8_t>(data.at(pos)));
    const auto lo = static_cast<std::uint32_t>(static_cast<std::uint8_t>(data.at(pos + 1)));
    return static_cast<std::uint16_t>((hi << 8U) | lo);
}

std::uint32_t readU32(const QByteArray& data, qsizetype pos)
{
    const auto b0 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(data.at(pos)));
    const auto b1 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(data.at(pos + 1)));
    const auto b2 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(data.at(pos + 2)));
    const auto b3 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(data.at(pos + 3)));
    return (b0 << 24U) | (b1 << 16U) | (b2 << 8U) | b3;
}

// Decodes a DNS domain name with compression pointers (RFC 1035), guarding against loops and truncation.
bool readDnsName(const QByteArray& packet, qsizetype& pos, QString& out)
{
    out.clear();
    qsizetype cursor = pos;
    bool jumped = false;
    int hops = 0;
    constexpr int kMaxHops = 64;

    while (cursor < packet.size()) {
        if (++hops > kMaxHops) {
            return false;
        }
        const auto len = static_cast<std::uint8_t>(packet.at(cursor));
        if (len == 0U) {
            if (!jumped) {
                pos = cursor + 1;
            }
            return true;
        }
        if ((len & 0xC0U) == 0xC0U) {
            if (cursor + 1 >= packet.size()) {
                return false;
            }
            const auto ptr =
                static_cast<qsizetype>(((static_cast<std::uint32_t>(len) & 0x3FU) << 8U) |
                                       static_cast<std::uint32_t>(static_cast<std::uint8_t>(packet.at(cursor + 1))));
            if (ptr >= packet.size()) {
                return false;
            }
            if (!jumped) {
                pos = cursor + 2;
                jumped = true;
            }
            cursor = ptr;
            continue;
        }
        if ((len & 0xC0U) != 0U) {
            return false;
        }
        ++cursor;
        if (cursor + len > packet.size()) {
            return false;
        }
        if (!out.isEmpty()) {
            out.append(u'.');
        }
        out.append(QString::fromUtf8(packet.constData() + cursor, static_cast<qsizetype>(len)));
        cursor += len;
    }
    return false;
}

QString normalizeDnsName(const QString& name)
{
    QString lower = name.toLower();
    while (lower.endsWith(u'.')) {
        lower.chop(1);
    }
    return lower;
}

bool isCastInstanceName(const QString& name)
{
    const QString norm = normalizeDnsName(name);
    return norm.endsWith(QStringLiteral(".") + QLatin1StringView(kGoogleCastService));
}

}  // namespace

QString CastDevice::kindString() const
{
    switch (kind) {
    case CastDeviceKind::Tv: return QStringLiteral("tv");
    case CastDeviceKind::Speaker: return QStringLiteral("speaker");
    case CastDeviceKind::Group: return QStringLiteral("group");
    }
    return QStringLiteral("tv");
}

QString CastDevice::protocolString() const
{
    switch (protocol) {
    case CastProtocolKind::GoogleCast: return QStringLiteral("cast");
    case CastProtocolKind::Dlna: return QStringLiteral("dlna");
    }
    return QStringLiteral("cast");
}

QByteArray buildGoogleCastMdnsQuery(bool unicastResponse)
{
    QByteArray pkt;
    pkt.reserve(48);
    // DNS header: ID=0, Flags=0, QDCOUNT=1, ANCOUNT=0, NSCOUNT=0, ARCOUNT=0
    pkt.append(QByteArrayLiteral("\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00"));
    // QNAME: _googlecast._tcp.local.
    pkt.append(static_cast<char>(11));
    pkt.append(QByteArrayLiteral("_googlecast"));
    pkt.append(static_cast<char>(4));
    pkt.append(QByteArrayLiteral("_tcp"));
    pkt.append(static_cast<char>(5));
    pkt.append(QByteArrayLiteral("local"));
    pkt.append(static_cast<char>(0));
    // QTYPE = PTR (12)
    pkt.append(static_cast<char>(0x00));
    pkt.append(static_cast<char>(0x0C));
    // QCLASS = IN (1) | optional QU bit (0x8000)
    pkt.append(static_cast<char>(unicastResponse ? 0x80 : 0x00));
    pkt.append(static_cast<char>(0x01));
    return pkt;
}

std::vector<MdnsRecord> parseMdnsPacket(const QByteArray& packet)
{
    std::vector<MdnsRecord> records;
    if (packet.size() < 12) {
        return records;
    }
    const std::uint16_t qdCount = readU16(packet, 4);
    const std::uint16_t anCount = readU16(packet, 6);
    const std::uint16_t nsCount = readU16(packet, 8);
    const std::uint16_t arCount = readU16(packet, 10);

    qsizetype pos = 12;
    // Skip question section.
    for (std::uint16_t i = 0; i < qdCount; ++i) {
        QString qname;
        if (!readDnsName(packet, pos, qname) || pos + 4 > packet.size()) {
            return records;
        }
        pos += 4;
    }

    const std::uint32_t totalRr =
        static_cast<std::uint32_t>(anCount) + static_cast<std::uint32_t>(nsCount) + static_cast<std::uint32_t>(arCount);
    for (std::uint32_t i = 0; i < totalRr; ++i) {
        QString name;
        if (!readDnsName(packet, pos, name) || pos + 10 > packet.size()) {
            break;
        }
        const std::uint16_t type = readU16(packet, pos);
        // class at pos + 2, ttl at pos + 4
        const std::uint16_t rdLen = readU16(packet, pos + 8);
        pos += 10;
        if (pos + rdLen > packet.size()) {
            break;
        }
        const qsizetype rdataStart = pos;
        const qsizetype rdataEnd = pos + rdLen;

        MdnsRecord rec;
        rec.name = name;
        rec.type = type;

        if (type == static_cast<std::uint16_t>(MdnsRecord::Type::A) && rdLen == 4) {
            rec.address = QHostAddress(readU32(packet, rdataStart));
            records.push_back(std::move(rec));
        } else if (type == static_cast<std::uint16_t>(MdnsRecord::Type::PTR)) {
            qsizetype rpos = rdataStart;
            if (readDnsName(packet, rpos, rec.target)) {
                records.push_back(std::move(rec));
            }
        } else if (type == static_cast<std::uint16_t>(MdnsRecord::Type::SRV) && rdLen >= 6) {
            rec.port = readU16(packet, rdataStart + 4);
            qsizetype rpos = rdataStart + 6;
            if (readDnsName(packet, rpos, rec.target)) {
                records.push_back(std::move(rec));
            }
        } else if (type == static_cast<std::uint16_t>(MdnsRecord::Type::TXT)) {
            qsizetype rpos = rdataStart;
            while (rpos < rdataEnd) {
                const auto entryLen = static_cast<std::uint8_t>(packet.at(rpos++));
                if (rpos + entryLen > rdataEnd) {
                    break;
                }
                const QString entry = QString::fromUtf8(packet.constData() + rpos, static_cast<qsizetype>(entryLen));
                rpos += entryLen;
                const qsizetype eq = entry.indexOf(u'=');
                if (eq > 0) {
                    rec.txt.insert(entry.left(eq), entry.mid(eq + 1));
                }
            }
            records.push_back(std::move(rec));
        }

        pos = rdataEnd;
    }
    return records;
}

CastDeviceKind classifyCastDevice(std::uint32_t capabilities, const QString& model)
{
    // Bit 5 (0x0020): Multizone group; Google Cast speaker groups also report model "Google Cast Group".
    if ((capabilities & 0x0020U) != 0U || model.contains(u"Group", Qt::CaseInsensitive)) {
        return CastDeviceKind::Group;
    }
    // Bit 0 (0x0001): Video out supported (Android TV, Google TV, Chromecast, Nest Hub).
    if ((capabilities & 0x0001U) != 0U) {
        return CastDeviceKind::Tv;
    }
    // Audio-only speaker (Nest Mini, Nest Audio, Google Home, Cast speakers).
    if ((capabilities & 0x0004U) != 0U) {
        return CastDeviceKind::Speaker;
    }
    return CastDeviceKind::Tv;
}

CastDiscovery::CastDiscovery(QObject* parent)
    : QObject(parent)
{
    m_refreshTimer.setTimerType(Qt::VeryCoarseTimer);
    m_refreshTimer.setInterval(kPeriodicScanMs);
    connect(&m_refreshTimer, &QTimer::timeout, this, [this] {
        pruneStale();
        if (m_enabled && m_scanning) {
            sendQuery();
        }
    });
}

CastDiscovery::~CastDiscovery()
{
    stopSockets();
}

void CastDiscovery::setEnabled(bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    syncActiveState();
}

void CastDiscovery::setScanning(bool scanning)
{
    if (m_scanning == scanning) {
        return;
    }
    m_scanning = scanning;
    syncActiveState();
}

void CastDiscovery::syncActiveState()
{
    const bool active = m_enabled && m_scanning;
    if (active) {
        const bool wasInactive = !m_multicastSocket && m_unicastSockets.empty();
        if (wasInactive) {
            m_scanStartedMs = QDateTime::currentMSecsSinceEpoch();
            startSockets();
        }
        sendQuery();
        if (!m_refreshTimer.isActive()) {
            m_refreshTimer.start();
        }
    } else {
        m_refreshTimer.stop();
        stopSockets();
    }
}

void CastDiscovery::refresh()
{
    if (!m_enabled || !m_scanning) {
        return;
    }
    if (!m_multicastSocket && m_unicastSockets.empty()) {
        m_scanStartedMs = QDateTime::currentMSecsSinceEpoch();
        startSockets();
    }
    pruneStale();
    sendQuery();
}

QString CastDiscovery::addManualDevice(const QHostAddress& address, std::uint16_t port, const QString& label)
{
    const QString id = QStringLiteral("manual:%1:%2").arg(address.toString(), QString::number(port));
    CastDevice dev;
    dev.id = id;
    dev.name = label.trimmed().isEmpty() ? address.toString() : label.trimmed();
    dev.model = QStringLiteral("Google Cast");
    dev.address = address;
    dev.port = port;
    dev.kind = CastDeviceKind::Tv;
    dev.manual = true;
    dev.lastSeenMs = QDateTime::currentMSecsSinceEpoch();
    m_devices.insert(id, dev);
    Q_EMIT devicesChanged();
    return id;
}

std::vector<CastDevice> CastDiscovery::devices() const
{
    std::vector<CastDevice> out;
    out.reserve(static_cast<std::size_t>(m_devices.size()));
    for (const CastDevice& dev : m_devices) {
        out.push_back(dev);
    }
    std::ranges::sort(out, [](const CastDevice& a, const CastDevice& b) {
        if (a.name.compare(b.name, Qt::CaseInsensitive) != 0) {
            return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
        }
        return a.id < b.id;
    });
    return out;
}

std::optional<CastDevice> CastDiscovery::findDevice(const QString& id) const
{
    const auto it = m_devices.constFind(id);
    if (it == m_devices.constEnd()) {
        return std::nullopt;
    }
    return *it;
}

void CastDiscovery::startSockets()
{
    const QHostAddress group(QString::fromLatin1(kMdnsGroup));

    const auto isLanInterface = [](const QNetworkInterface& iface) {
        const auto flags = iface.flags();
        return flags.testFlag(QNetworkInterface::IsUp) && flags.testFlag(QNetworkInterface::IsRunning) &&
               !flags.testFlag(QNetworkInterface::IsLoopBack) && !flags.testFlag(QNetworkInterface::IsPointToPoint) &&
               flags.testFlag(QNetworkInterface::CanMulticast);
    };

    // Socket 1: listen on shared mDNS port 5353 and join 224.0.0.251 across active LAN interfaces (skipping VPNs).
    auto multicast = std::make_unique<QUdpSocket>(this);
    if (multicast->bind(QHostAddress::AnyIPv4, kMdnsPort,
                        QAbstractSocket::ShareAddress | QAbstractSocket::ReuseAddressHint)) {
        multicast->setSocketOption(QAbstractSocket::MulticastTtlOption, 255);
        bool joinedAny = false;
        for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
            if (!isLanInterface(iface)) {
                continue;
            }
            if (multicast->joinMulticastGroup(group, iface)) {
                joinedAny = true;
            }
        }
        if (!joinedAny) {
            (void)multicast->joinMulticastGroup(group);
        }
        connect(multicast.get(), &QUdpSocket::readyRead, this, [this, sock = multicast.get()] { readSocket(sock); });
        m_multicastSocket = std::move(multicast);
    } else {
        qCInfo(lcCast) << "mDNS port 5353 bind unavailable, relying on unicast QU queries:" << multicast->errorString();
    }

    // Socket 2+: one ephemeral socket per active LAN IPv4 address for unicast-response (QU) queries.
    // Explicitly binding IP_MULTICAST_IF ensures queries leave over the LAN even when a VPN tunnel is up.
    for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
        if (!isLanInterface(iface)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            const QHostAddress ip = entry.ip();
            if (ip.protocol() != QAbstractSocket::IPv4Protocol || ip.isLoopback()) {
                continue;
            }
            auto unicast = std::make_unique<QUdpSocket>(this);
            if (unicast->bind(ip, 0)) {
                unicast->setMulticastInterface(iface);
                unicast->setSocketOption(QAbstractSocket::MulticastTtlOption, 255);
                connect(unicast.get(), &QUdpSocket::readyRead, this,
                        [this, sock = unicast.get()] { readSocket(sock); });
                m_unicastSockets.push_back(std::move(unicast));
            }
        }
    }
    if (m_unicastSockets.empty()) {
        auto fallback = std::make_unique<QUdpSocket>(this);
        if (fallback->bind(QHostAddress::AnyIPv4, 0)) {
            fallback->setSocketOption(QAbstractSocket::MulticastTtlOption, 255);
            connect(fallback.get(), &QUdpSocket::readyRead, this, [this, sock = fallback.get()] { readSocket(sock); });
            m_unicastSockets.push_back(std::move(fallback));
        }
    }
}

void CastDiscovery::stopSockets()
{
    m_multicastSocket.reset();
    m_unicastSockets.clear();
}

void CastDiscovery::sendQuery()
{
    const QHostAddress group(QString::fromLatin1(kMdnsGroup));
    if (m_multicastSocket) {
        const QByteArray query = buildGoogleCastMdnsQuery(false);
        bool sentOnIface = false;
        for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
            const auto flags = iface.flags();
            if (!flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning) ||
                flags.testFlag(QNetworkInterface::IsLoopBack) || flags.testFlag(QNetworkInterface::IsPointToPoint) ||
                !flags.testFlag(QNetworkInterface::CanMulticast)) {
                continue;
            }
            m_multicastSocket->setMulticastInterface(iface);
            if (m_multicastSocket->writeDatagram(query, group, kMdnsPort) > 0) {
                sentOnIface = true;
            }
        }
        if (!sentOnIface) {
            (void)m_multicastSocket->writeDatagram(query, group, kMdnsPort);
        }
    }
    const QByteArray quQuery = buildGoogleCastMdnsQuery(true);
    for (const std::unique_ptr<QUdpSocket>& sock : m_unicastSockets) {
        if (sock) {
            (void)sock->writeDatagram(quQuery, group, kMdnsPort);
        }
    }
}

void CastDiscovery::readSocket(QUdpSocket* socket)
{
    while (socket != nullptr && socket->hasPendingDatagrams()) {
        const qint64 size = socket->pendingDatagramSize();
        if (size <= 0 || size > 65535) {
            QByteArray discard;
            (void)socket->readDatagram(discard.data(), 0);
            continue;
        }
        QByteArray datagram(static_cast<qsizetype>(size), Qt::Uninitialized);
        QHostAddress sender;
        quint16 senderPort = 0;
        const qint64 read = socket->readDatagram(datagram.data(), datagram.size(), &sender, &senderPort);
        if (read > 0) {
            datagram.resize(static_cast<qsizetype>(read));
            ingestPacket(datagram, sender);
        }
    }
}

void CastDiscovery::ingestPacket(const QByteArray& packet, const QHostAddress& sender)
{
    const std::vector<MdnsRecord> records = parseMdnsPacket(packet);
    if (records.empty()) {
        return;
    }
    const std::int64_t now = QDateTime::currentMSecsSinceEpoch();
    QList<QString> touchedServices;
    QSet<QString> updatedHosts;

    // Pass 1: collect A records (hostname -> IPv4).
    for (const MdnsRecord& rec : records) {
        if (rec.type == static_cast<std::uint16_t>(MdnsRecord::Type::A) && !rec.address.isNull() &&
            rec.address.protocol() == QAbstractSocket::IPv4Protocol) {
            const QString host = normalizeDnsName(rec.name);
            if (m_hosts.value(host) != rec.address) {
                m_hosts.insert(host, rec.address);
                updatedHosts.insert(host);
            }
        }
    }

    // Pass 2: PTR, SRV, TXT for _googlecast._tcp.local.
    for (const MdnsRecord& rec : records) {
        if (rec.type == static_cast<std::uint16_t>(MdnsRecord::Type::PTR) &&
            normalizeDnsName(rec.name) == QLatin1StringView(kGoogleCastService) && isCastInstanceName(rec.target)) {
            const QString key = normalizeDnsName(rec.target);
            PartialService& svc = m_services[key];
            svc.instanceName = rec.target;
            svc.updatedMs = now;
            touchedServices.append(key);
        } else if (rec.type == static_cast<std::uint16_t>(MdnsRecord::Type::SRV) && isCastInstanceName(rec.name)) {
            const QString key = normalizeDnsName(rec.name);
            PartialService& svc = m_services[key];
            if (svc.instanceName.isEmpty()) {
                svc.instanceName = rec.name;
            }
            svc.hostName = normalizeDnsName(rec.target);
            if (rec.port > 0) {
                svc.port = rec.port;
            }
            svc.updatedMs = now;
            touchedServices.append(key);
        } else if (rec.type == static_cast<std::uint16_t>(MdnsRecord::Type::TXT) && isCastInstanceName(rec.name)) {
            const QString key = normalizeDnsName(rec.name);
            PartialService& svc = m_services[key];
            if (svc.instanceName.isEmpty()) {
                svc.instanceName = rec.name;
            }
            for (auto it = rec.txt.constBegin(); it != rec.txt.constEnd(); ++it) {
                svc.txt.insert(it.key(), it.value());
            }
            svc.updatedMs = now;
            touchedServices.append(key);
        }
    }

    // Also update any previously discovered service whose hostname just got a new or changed A record.
    if (!updatedHosts.isEmpty()) {
        for (auto it = m_services.constBegin(); it != m_services.constEnd(); ++it) {
            if (!it->hostName.isEmpty() && updatedHosts.contains(it->hostName) && !touchedServices.contains(it.key())) {
                touchedServices.append(it.key());
            }
        }
    }

    for (const QString& key : touchedServices) {
        const auto it = m_services.constFind(key);
        if (it != m_services.constEnd()) {
            rebuildDevice(*it, sender);
        }
    }
}

void CastDiscovery::rebuildDevice(const PartialService& svc, const QHostAddress& fallbackSender)
{
    QHostAddress addr;
    if (!svc.hostName.isEmpty()) {
        addr = m_hosts.value(svc.hostName);
    }
    if (addr.isNull() && !fallbackSender.isNull() && fallbackSender.protocol() == QAbstractSocket::IPv4Protocol) {
        addr = fallbackSender;
    }
    if (addr.isNull()) {
        return;
    }

    const QString friendlyName = svc.txt.value(QStringLiteral("fn")).trimmed();
    const QString model = svc.txt.value(QStringLiteral("md")).trimmed();
    QString id = svc.txt.value(QStringLiteral("id")).trimmed();
    if (id.isEmpty()) {
        id = normalizeDnsName(svc.instanceName);
    }
    if (id.isEmpty()) {
        return;
    }
    // Wait until we have at least a friendly name or a resolved SRV port + host.
    if (friendlyName.isEmpty() && svc.hostName.isEmpty()) {
        return;
    }

    bool caOk = false;
    const std::uint32_t caps = svc.txt.value(QStringLiteral("ca")).toUInt(&caOk, 10);

    CastDevice dev;
    dev.id = id;
    dev.name = friendlyName.isEmpty() ? svc.instanceName.section(u'.', 0, 0) : friendlyName;
    dev.model = model.isEmpty() ? QStringLiteral("Google Cast") : model;
    dev.address = addr;
    dev.port = svc.port > 0 ? svc.port : 8009;
    dev.kind = classifyCastDevice(caOk ? caps : 0U, dev.model);
    dev.manual = false;
    dev.lastSeenMs = svc.updatedMs;

    const auto existing = m_devices.find(id);
    if (existing != m_devices.end()) {
        const bool meaningfulChange = existing->name != dev.name || existing->model != dev.model ||
                                      existing->address != dev.address || existing->port != dev.port ||
                                      existing->kind != dev.kind;
        *existing = std::move(dev);
        if (meaningfulChange) {
            Q_EMIT devicesChanged();
        }
        return;
    }
    m_devices.insert(id, dev);
    qCInfo(lcCast) << "discovered Cast device" << dev.name << "(" << dev.model << "," << dev.kindString() << ") at"
                   << dev.address.toString() << ":" << dev.port;
    Q_EMIT devicesChanged();
}

void CastDiscovery::pruneStale()
{
    const std::int64_t now = QDateTime::currentMSecsSinceEpoch();
    // Give devices time to answer after waking discovery from idle before evicting cached entries.
    if (m_scanStartedMs > 0 && now - m_scanStartedMs < 15'000) {
        return;
    }
    bool removed = false;
    for (auto it = m_devices.begin(); it != m_devices.end();) {
        if (!it->manual && now - it->lastSeenMs > kStaleTimeoutMs) {
            it = m_devices.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed) {
        Q_EMIT devicesChanged();
    }
}

}  // namespace noctara::cast
