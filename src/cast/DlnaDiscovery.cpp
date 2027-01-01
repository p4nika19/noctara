#include "cast/DlnaDiscovery.hpp"

#include "core/Log.hpp"

#include <QDateTime>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QXmlStreamReader>

#include <algorithm>

namespace noctara::cast {

namespace {

constexpr auto kSsdpGroup = "239.255.255.250";
constexpr std::uint16_t kSsdpPort = 1900;
constexpr auto kTargetMediaRenderer = "urn:schemas-upnp-org:device:MediaRenderer:1";
constexpr auto kTargetAvTransport = "urn:schemas-upnp-org:service:AVTransport:1";
constexpr std::int64_t kStaleTimeoutMs = 120'000;
constexpr int kPeriodicScanMs = 30'000;
constexpr int kHttpTimeoutMs = 4'000;
constexpr qint64 kMaxDescriptionBytes = 256LL * 1024LL;

bool isLanDescriptionUrl(const QUrl& url)
{
    if (!url.isValid() || url.scheme() != u"http") {
        return false;
    }
    QHostAddress addr;
    if (!addr.setAddress(url.host()) || addr.protocol() != QAbstractSocket::IPv4Protocol) {
        return false;
    }
    return addr.isPrivateUse() || addr.isLoopback() || addr.isLinkLocal();
}

CastDeviceKind classifyDlnaDevice(const QString& name, const QString& model)
{
    const QString combined = name + u' ' + model;
    if (combined.contains(u"speaker", Qt::CaseInsensitive) || combined.contains(u"sonos", Qt::CaseInsensitive) ||
        combined.contains(u"soundbar", Qt::CaseInsensitive) || combined.contains(u"receiver", Qt::CaseInsensitive) ||
        combined.contains(u"avr", Qt::CaseInsensitive) || combined.contains(u"wiim", Qt::CaseInsensitive) ||
        combined.contains(u"audio", Qt::CaseInsensitive)) {
        return CastDeviceKind::Speaker;
    }
    return CastDeviceKind::Tv;
}

}  // namespace

QByteArray buildSsdpSearchPacket(const QString& searchTarget)
{
    return QByteArrayLiteral("M-SEARCH * HTTP/1.1\r\n"
                             "HOST: 239.255.255.250:1900\r\n"
                             "MAN: \"ssdp:discover\"\r\n"
                             "MX: 2\r\n"
                             "ST: ") +
           searchTarget.toUtf8() + QByteArrayLiteral("\r\n\r\n");
}

std::optional<SsdpAnnouncement> parseSsdpResponse(const QByteArray& datagram)
{
    const QList<QByteArray> lines = datagram.split('\n');
    if (lines.isEmpty()) {
        return std::nullopt;
    }
    const QByteArray first = lines.first().trimmed();
    if (!first.startsWith("HTTP/1.") && !first.startsWith("NOTIFY ")) {
        return std::nullopt;
    }

    SsdpAnnouncement out;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const qsizetype colon = line.indexOf(':');
        if (colon <= 0) {
            continue;
        }
        const QByteArray key = line.left(colon).trimmed().toLower();
        const QString value = QString::fromUtf8(line.mid(colon + 1).trimmed());
        if (key == "location") {
            out.location = QUrl(value);
        } else if (key == "st" || key == "nt") {
            if (out.st.isEmpty()) {
                out.st = value;
            }
        } else if (key == "usn") {
            out.usn = value;
        } else if (key == "server") {
            out.server = value;
        }
    }
    if (!out.location.isValid()) {
        return std::nullopt;
    }
    return out;
}

std::optional<CastDevice> parseDlnaDeviceDescription(const QByteArray& xml, const QUrl& descriptionUrl)
{
    if (xml.isEmpty() || !descriptionUrl.isValid()) {
        return std::nullopt;
    }

    QXmlStreamReader reader(xml);
    QUrl urlBase = descriptionUrl;

    struct DeviceFrame {
        QString deviceType;
        QString friendlyName;
        QString modelName;
        QString udn;
        QString avTransportControl;
        QString renderingControl;
    };

    std::vector<DeviceFrame> stack;
    std::optional<DeviceFrame> matched;
    bool inService = false;
    QString currentServiceType;
    QString currentControlUrl;

    while (!reader.atEnd()) {
        const auto token = reader.readNext();
        if (token == QXmlStreamReader::StartElement) {
            const QStringView name = reader.name();
            if (name == u"URLBase" && stack.empty()) {
                const QUrl parsed(reader.readElementText().trimmed());
                if (parsed.isValid()) {
                    urlBase = parsed;
                }
            } else if (name == u"device") {
                stack.emplace_back();
            } else if (name == u"service" && !stack.empty()) {
                inService = true;
                currentServiceType.clear();
                currentControlUrl.clear();
            } else if (inService && !stack.empty()) {
                if (name == u"serviceType") {
                    currentServiceType = reader.readElementText().trimmed();
                } else if (name == u"controlURL") {
                    currentControlUrl = reader.readElementText().trimmed();
                }
            } else if (!stack.empty()) {
                if (name == u"deviceType") {
                    stack.back().deviceType = reader.readElementText().trimmed();
                } else if (name == u"friendlyName") {
                    stack.back().friendlyName = reader.readElementText().trimmed();
                } else if (name == u"modelName") {
                    stack.back().modelName = reader.readElementText().trimmed();
                } else if (name == u"UDN") {
                    stack.back().udn = reader.readElementText().trimmed();
                }
            }
        } else if (token == QXmlStreamReader::EndElement) {
            const QStringView name = reader.name();
            if (name == u"service" && inService && !stack.empty()) {
                if (currentServiceType.contains(u"AVTransport", Qt::CaseInsensitive) && !currentControlUrl.isEmpty()) {
                    stack.back().avTransportControl = currentControlUrl;
                } else if (currentServiceType.contains(u"RenderingControl", Qt::CaseInsensitive) &&
                           !currentControlUrl.isEmpty()) {
                    stack.back().renderingControl = currentControlUrl;
                }
                inService = false;
            } else if (name == u"device" && !stack.empty()) {
                DeviceFrame finished = std::move(stack.back());
                stack.pop_back();
                if (!finished.avTransportControl.isEmpty() &&
                    (!matched || finished.deviceType.contains(u"MediaRenderer", Qt::CaseInsensitive))) {
                    matched = std::move(finished);
                }
            }
        }
    }

    if (reader.hasError() || !matched || matched->avTransportControl.isEmpty()) {
        return std::nullopt;
    }

    QHostAddress address;
    if (!address.setAddress(descriptionUrl.host())) {
        return std::nullopt;
    }

    const QUrl avUrl = urlBase.resolved(QUrl(matched->avTransportControl));
    if (!avUrl.isValid()) {
        return std::nullopt;
    }
    const QUrl rcUrl = matched->renderingControl.isEmpty() ? QUrl() : urlBase.resolved(QUrl(matched->renderingControl));

    QString uniqueId = matched->udn;
    if (uniqueId.isEmpty()) {
        uniqueId = QStringLiteral("%1:%2").arg(descriptionUrl.host(), QString::number(descriptionUrl.port(80)));
    }

    CastDevice dev;
    dev.id = QStringLiteral("dlna:") + uniqueId;
    dev.name = matched->friendlyName.isEmpty() ? descriptionUrl.host() : matched->friendlyName;
    dev.model = matched->modelName.isEmpty() ? QStringLiteral("DLNA MediaRenderer") : matched->modelName;
    dev.address = std::move(address);
    dev.port = static_cast<std::uint16_t>(std::clamp(descriptionUrl.port(80), 1, 65535));
    dev.kind = classifyDlnaDevice(dev.name, dev.model);
    dev.protocol = CastProtocolKind::Dlna;
    dev.avTransportUrl = avUrl;
    dev.renderingControlUrl = rcUrl;
    dev.manual = false;
    dev.lastSeenMs = QDateTime::currentMSecsSinceEpoch();
    return dev;
}

DlnaDiscovery::DlnaDiscovery(QObject* parent)
    : QObject(parent)
    , m_http(this)
{
    // UPnP device descriptions live on the local LAN and must never route through an internet proxy.
    m_http.setProxy(QNetworkProxy::NoProxy);
    m_http.setTransferTimeout(kHttpTimeoutMs);

    m_refreshTimer.setTimerType(Qt::VeryCoarseTimer);
    m_refreshTimer.setInterval(kPeriodicScanMs);
    connect(&m_refreshTimer, &QTimer::timeout, this, [this] {
        pruneStale();
        if (m_enabled && m_scanning) {
            sendSearch();
        }
    });
}

DlnaDiscovery::~DlnaDiscovery()
{
    stopSockets();
}

void DlnaDiscovery::setEnabled(bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    syncActiveState();
    if (!m_enabled) {
        m_fetchedLocations.clear();
        if (!m_devices.isEmpty()) {
            m_devices.clear();
            Q_EMIT devicesChanged();
        }
    }
}

void DlnaDiscovery::setScanning(bool scanning)
{
    if (m_scanning == scanning) {
        return;
    }
    m_scanning = scanning;
    syncActiveState();
}

void DlnaDiscovery::syncActiveState()
{
    const bool active = m_enabled && m_scanning;
    if (active) {
        const bool wasInactive = m_sockets.empty();
        if (wasInactive) {
            m_scanStartedMs = QDateTime::currentMSecsSinceEpoch();
            startSockets();
        }
        sendSearch();
        if (!m_refreshTimer.isActive()) {
            m_refreshTimer.start();
        }
    } else {
        m_refreshTimer.stop();
        stopSockets();
    }
}

void DlnaDiscovery::refresh()
{
    if (!m_enabled || !m_scanning) {
        return;
    }
    m_fetchedLocations.clear();
    if (m_sockets.empty()) {
        m_scanStartedMs = QDateTime::currentMSecsSinceEpoch();
        startSockets();
    }
    pruneStale();
    sendSearch();
}

std::vector<CastDevice> DlnaDiscovery::devices() const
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

std::optional<CastDevice> DlnaDiscovery::findDevice(const QString& id) const
{
    const auto it = m_devices.constFind(id);
    if (it == m_devices.constEnd()) {
        return std::nullopt;
    }
    return *it;
}

void DlnaDiscovery::startSockets()
{
    for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
        const auto flags = iface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning) ||
            flags.testFlag(QNetworkInterface::IsLoopBack) || flags.testFlag(QNetworkInterface::IsPointToPoint) ||
            !flags.testFlag(QNetworkInterface::CanMulticast)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            const QHostAddress ip = entry.ip();
            if (ip.protocol() != QAbstractSocket::IPv4Protocol || ip.isLoopback()) {
                continue;
            }
            auto sock = std::make_unique<QUdpSocket>(this);
            if (sock->bind(ip, 0)) {
                sock->setMulticastInterface(iface);
                sock->setSocketOption(QAbstractSocket::MulticastTtlOption, 2);
                connect(sock.get(), &QUdpSocket::readyRead, this, [this, s = sock.get()] { readSocket(s); });
                m_sockets.push_back(std::move(sock));
            }
        }
    }
    if (m_sockets.empty()) {
        auto fallback = std::make_unique<QUdpSocket>(this);
        if (fallback->bind(QHostAddress::AnyIPv4, 0)) {
            fallback->setSocketOption(QAbstractSocket::MulticastTtlOption, 2);
            connect(fallback.get(), &QUdpSocket::readyRead, this, [this, s = fallback.get()] { readSocket(s); });
            m_sockets.push_back(std::move(fallback));
        }
    }
}

void DlnaDiscovery::stopSockets()
{
    m_sockets.clear();
    m_inFlightLocations.clear();
}

void DlnaDiscovery::sendSearch()
{
    const QHostAddress group(QString::fromLatin1(kSsdpGroup));
    const QByteArray rendererPkt = buildSsdpSearchPacket(QString::fromLatin1(kTargetMediaRenderer));
    const QByteArray transportPkt = buildSsdpSearchPacket(QString::fromLatin1(kTargetAvTransport));
    for (const std::unique_ptr<QUdpSocket>& sock : m_sockets) {
        if (sock) {
            (void)sock->writeDatagram(rendererPkt, group, kSsdpPort);
            (void)sock->writeDatagram(transportPkt, group, kSsdpPort);
        }
    }
}

void DlnaDiscovery::readSocket(QUdpSocket* socket)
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
            ingestSsdpDatagram(datagram, sender);
        }
    }
}

void DlnaDiscovery::ingestSsdpDatagram(const QByteArray& datagram, const QHostAddress& /*sender*/)
{
    const std::optional<SsdpAnnouncement> ann = parseSsdpResponse(datagram);
    if (!ann || !isLanDescriptionUrl(ann->location)) {
        return;
    }
    const bool relevant = ann->st.contains(u"MediaRenderer", Qt::CaseInsensitive) ||
                          ann->st.contains(u"AVTransport", Qt::CaseInsensitive) ||
                          ann->usn.contains(u"MediaRenderer", Qt::CaseInsensitive) ||
                          ann->usn.contains(u"AVTransport", Qt::CaseInsensitive);
    if (!relevant) {
        return;
    }
    fetchDescription(ann->location);
}

void DlnaDiscovery::fetchDescription(const QUrl& location)
{
    const QString key = location.toString();
    const std::int64_t now = QDateTime::currentMSecsSinceEpoch();
    // Reuse cached UPnP XML descriptions for 5 minutes: periodic SSDP responses just refresh device TTL.
    if (const auto cached = m_fetchedLocations.constFind(key);
        cached != m_fetchedLocations.constEnd() && (now - cached->fetchedMs) < 300'000) {
        if (const auto devIt = m_devices.find(cached->deviceId); devIt != m_devices.end()) {
            devIt->lastSeenMs = now;
            return;
        }
    }
    if (m_inFlightLocations.contains(key)) {
        return;
    }
    m_inFlightLocations.insert(key);

    QNetworkRequest req(location);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply* reply = m_http.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, key, location] {
        m_inFlightLocations.remove(key);
        reply->deleteLater();
        if (!m_enabled || reply->error() != QNetworkReply::NoError) {
            return;
        }
        const QByteArray body = reply->read(kMaxDescriptionBytes);
        if (std::optional<CastDevice> dev = parseDlnaDeviceDescription(body, location)) {
            m_fetchedLocations.insert(
                key, CachedLocation{.deviceId = dev->id, .fetchedMs = QDateTime::currentMSecsSinceEpoch()});
            upsertDevice(std::move(*dev));
        }
    });
}

void DlnaDiscovery::upsertDevice(CastDevice device)
{
    const auto existing = m_devices.find(device.id);
    if (existing != m_devices.end()) {
        const bool meaningful = existing->name != device.name || existing->model != device.model ||
                                existing->address != device.address || existing->port != device.port ||
                                existing->avTransportUrl != device.avTransportUrl ||
                                existing->renderingControlUrl != device.renderingControlUrl;
        *existing = std::move(device);
        if (meaningful) {
            Q_EMIT devicesChanged();
        }
        return;
    }
    qCInfo(lcCast) << "discovered DLNA renderer" << device.name << "(" << device.model << ") at"
                   << device.address.toString() << ":" << device.port;
    const QString id = device.id;
    m_devices.insert(id, std::move(device));
    Q_EMIT devicesChanged();
}

void DlnaDiscovery::pruneStale()
{
    const std::int64_t now = QDateTime::currentMSecsSinceEpoch();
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
