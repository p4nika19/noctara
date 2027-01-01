#include "cast/CastService.hpp"

#include "core/Log.hpp"
#include "settings/Keys.hpp"

#include <QCoreApplication>
#include <QHostAddress>
#include <QHostInfo>
#include <QVariantMap>

#include <algorithm>

namespace noctara::cast {

namespace {

bool parseHostAndPort(const QString& input, QString& hostOut, std::uint16_t& portOut)
{
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    portOut = 8009;
    const qsizetype colon = trimmed.lastIndexOf(u':');
    if (colon > 0 && trimmed.indexOf(u':') == colon) {
        bool ok = false;
        const int parsed = trimmed.mid(colon + 1).toInt(&ok);
        if (!ok || parsed <= 0 || parsed > 65535) {
            return false;
        }
        hostOut = trimmed.left(colon).trimmed();
        portOut = static_cast<std::uint16_t>(parsed);
        return !hostOut.isEmpty();
    }
    hostOut = trimmed;
    return true;
}

}  // namespace

CastService::CastService(settings::SettingsStore& settings, cache::AudioCache& cache,
                         api::LocalSourceStore* localSources, net::INetworkTransport* transport, QObject* parent)
    : QObject(parent)
    , m_settings(settings)
    , m_discovery(this)
    , m_dlnaDiscovery(this)
    , m_client(this)
    , m_dlnaClient(this)
    , m_mediaServer(transport, this)
    , m_backend(settings, cache, m_client, m_dlnaClient, m_mediaServer, localSources, this)
{
    connect(&m_discovery, &CastDiscovery::devicesChanged, this, [this] {
        Q_EMIT devicesChanged();
        Q_EMIT statusChanged();
    });
    connect(&m_dlnaDiscovery, &DlnaDiscovery::devicesChanged, this, [this] {
        Q_EMIT devicesChanged();
        Q_EMIT statusChanged();
    });

    connect(&m_client, &CastClient::connectedChanged, this, &CastService::onConnectionStateChanged);
    connect(&m_dlnaClient, &DlnaClient::connectedChanged, this, &CastService::onConnectionStateChanged);

    connect(&m_client, &CastClient::deviceVolumeChanged, this, &CastService::volumeChanged);
    connect(&m_dlnaClient, &DlnaClient::deviceVolumeChanged, this, &CastService::volumeChanged);

    const auto handleDisconnect = [this](const QString& reason, const QString& name) {
        if (!connected() && !connecting()) {
            m_mediaServer.stop();
        } else if (!connected()) {
            m_mediaServer.clearMedia();
        }
        const bool voluntary = m_userDisconnect;
        m_userDisconnect = false;
        if (!voluntary && !reason.isEmpty()) {
            Q_EMIT notice(QStringLiteral("warning"),
                          QCoreApplication::translate("Cast", "Disconnected from %1").arg(name));
        }
    };
    connect(&m_client, &CastClient::disconnected, this, [this, handleDisconnect](const QString& reason) {
        handleDisconnect(reason, m_client.device() ? m_client.device()->name : deviceName());
    });
    connect(&m_dlnaClient, &DlnaClient::disconnected, this, [this, handleDisconnect](const QString& reason) {
        handleDisconnect(reason, m_dlnaClient.device() ? m_dlnaClient.device()->name : deviceName());
    });

    connect(&m_backend, &CastBackend::drmFallbackRequested, this, [this](const QString&) {
        Q_EMIT notice(
            QStringLiteral("info"),
            QCoreApplication::translate(
                "Cast", "This Cast device could not play the protected track; playing it on this computer instead."));
        Q_EMIT drmFallbackRequested();
    });

    connect(&m_settings, &settings::SettingsStore::valueChanged, this, [this](const QString& key) {
        if (key == QLatin1StringView(settings::keys::CastEnabled) ||
            key == QLatin1StringView(settings::keys::CastDlnaEnabled)) {
            applyEnabledSetting();
        } else if (key == QLatin1StringView(settings::keys::CastPort) && m_mediaServer.running()) {
            const auto port =
                static_cast<std::uint16_t>(std::clamp<qint64>(m_settings.intValue(settings::keys::CastPort), 0, 65535));
            if (Result<std::uint16_t> res = m_mediaServer.start(port); !res) {
                qCWarning(lcCast) << "Cast media server port change failed:"
                                  << QString::fromStdString(res.error().describe());
            }
        }
    });

    // Keep sockets closed in the background after the one-shot 5 s startup discovery burst completes.
    m_discovery.setScanning(false);
    m_dlnaDiscovery.setScanning(false);
    m_burstTimer.setSingleShot(true);
    m_burstTimer.setTimerType(Qt::CoarseTimer);
    m_burstTimer.setInterval(5'000);
    connect(&m_burstTimer, &QTimer::timeout, this, &CastService::syncDiscoveryScanning);

    applyEnabledSetting();
}

CastService::~CastService()
{
    m_userDisconnect = true;
    m_client.disconnectFromDevice(true);
    m_dlnaClient.disconnectFromDevice(true);
    m_mediaServer.stop();
}

const std::optional<CastDevice>& CastService::activeDevice() const noexcept
{
    if (m_dlnaClient.connected() || m_dlnaClient.connecting()) {
        return m_dlnaClient.device();
    }
    return m_client.device();
}

void CastService::onConnectionStateChanged()
{
    const bool nowConnected = connected();
    Q_EMIT connectionChanged();
    Q_EMIT volumeChanged();
    Q_EMIT devicesChanged();
    Q_EMIT statusChanged();
    if (nowConnected != m_wasConnected) {
        m_wasConnected = nowConnected;
        if (nowConnected) {
            Q_EMIT notice(QStringLiteral("info"),
                          QCoreApplication::translate("Cast", "Connected to %1").arg(deviceName()));
        }
        Q_EMIT activeChanged(nowConnected);
    }
}

QString CastService::deviceId() const
{
    const auto& dev = activeDevice();
    return dev ? dev->id : QString();
}

QString CastService::deviceName() const
{
    const auto& dev = activeDevice();
    return dev ? dev->name : QString();
}

QString CastService::deviceModel() const
{
    const auto& dev = activeDevice();
    return dev ? dev->model : QString();
}

QString CastService::deviceKind() const
{
    const auto& dev = activeDevice();
    return dev ? dev->kindString() : QStringLiteral("tv");
}

QString CastService::deviceProtocol() const
{
    const auto& dev = activeDevice();
    return dev ? dev->protocolString() : QStringLiteral("cast");
}

double CastService::deviceVolume() const noexcept
{
    return m_dlnaClient.connected() ? m_dlnaClient.deviceVolume() : m_client.deviceVolume();
}

bool CastService::deviceMuted() const noexcept
{
    return m_dlnaClient.connected() ? m_dlnaClient.deviceMuted() : m_client.deviceMuted();
}

QVariantList CastService::devices() const
{
    std::vector<CastDevice> combined = m_discovery.devices();
    std::vector<CastDevice> dlna = m_dlnaDiscovery.devices();
    combined.insert(combined.end(), std::make_move_iterator(dlna.begin()), std::make_move_iterator(dlna.end()));
    std::ranges::sort(combined, [](const CastDevice& a, const CastDevice& b) {
        if (a.name.compare(b.name, Qt::CaseInsensitive) != 0) {
            return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
        }
        if (a.protocol != b.protocol) {
            return a.protocol == CastProtocolKind::GoogleCast;
        }
        return a.id < b.id;
    });

    QVariantList out;
    const QString activeId = (connected() || connecting()) ? deviceId() : QString();
    for (const CastDevice& dev : combined) {
        QVariantMap map;
        map.insert(QStringLiteral("id"), dev.id);
        map.insert(QStringLiteral("name"), dev.name);
        map.insert(QStringLiteral("model"), dev.model);
        map.insert(QStringLiteral("address"), dev.address.toString());
        map.insert(QStringLiteral("port"), static_cast<int>(dev.port));
        map.insert(QStringLiteral("kind"), dev.kindString());
        map.insert(QStringLiteral("protocol"), dev.protocolString());
        map.insert(QStringLiteral("connected"), connected() && dev.id == activeId);
        map.insert(QStringLiteral("connecting"), connecting() && dev.id == activeId);
        out.append(map);
    }
    return out;
}

QString CastService::statusText() const
{
    if (!m_enabled) {
        return QCoreApplication::translate("Cast", "Off");
    }
    if (connected()) {
        return QCoreApplication::translate("Cast", "Casting to %1").arg(deviceName());
    }
    if (connecting()) {
        return QCoreApplication::translate("Cast", "Connecting to %1…").arg(deviceName());
    }
    const int count = m_discovery.deviceCount() + m_dlnaDiscovery.deviceCount();
    if (count == 0) {
        return QCoreApplication::translate("Cast", "No devices found on this network");
    }
    return QCoreApplication::translate("Cast", "%n device(s) found", nullptr, count);
}

void CastService::beginDiscovery()
{
    ++m_discoveryWatchers;
    m_burstTimer.stop();
    syncDiscoveryScanning();
}

void CastService::endDiscovery()
{
    m_discoveryWatchers = std::max(0, m_discoveryWatchers - 1);
    syncDiscoveryScanning();
}

void CastService::startDiscoveryBurst()
{
    if (!m_enabled) {
        return;
    }
    m_burstTimer.start();
    syncDiscoveryScanning();
}

void CastService::syncDiscoveryScanning()
{
    const bool scan = m_enabled && (m_discoveryWatchers > 0 || m_burstTimer.isActive());
    m_discovery.setScanning(scan);
    m_dlnaDiscovery.setScanning(scan);
}

void CastService::refresh()
{
    if (!m_enabled) {
        return;
    }
    if (m_discoveryWatchers > 0) {
        m_discovery.refresh();
        m_dlnaDiscovery.refresh();
    } else {
        startDiscoveryBurst();
    }
}

void CastService::connectDevice(const QString& id)
{
    if (!m_enabled) {
        return;
    }
    if (const std::optional<CastDevice> dlnaDev = m_dlnaDiscovery.findDevice(id)) {
        m_userDisconnect = true;
        m_client.disconnectFromDevice(true);
        m_userDisconnect = false;
        m_dlnaClient.connectToDevice(*dlnaDev);
        return;
    }
    if (const std::optional<CastDevice> castDev = m_discovery.findDevice(id)) {
        m_userDisconnect = true;
        m_dlnaClient.disconnectFromDevice(true);
        m_userDisconnect = false;
        m_client.connectToDevice(*castDev);
    }
}

void CastService::connectManual(const QString& hostOrIp)
{
    if (!m_enabled) {
        return;
    }
    QString host;
    std::uint16_t port = 8009;
    if (!parseHostAndPort(hostOrIp, host, port)) {
        Q_EMIT notice(
            QStringLiteral("error"),
            QCoreApplication::translate("Cast", "Enter a valid IP address or host name (e.g. 192.168.1.50)."));
        return;
    }
    QHostAddress addr;
    if (addr.setAddress(host) && addr.protocol() == QAbstractSocket::IPv4Protocol) {
        const QString id = m_discovery.addManualDevice(addr, port);
        connectDevice(id);
        return;
    }
    // Resolve LAN hostname asynchronously (e.g. "living-room-tv.local").
    QHostInfo::lookupHost(host, this, [this, host, port](const QHostInfo& info) {
        if (info.error() != QHostInfo::NoError) {
            Q_EMIT notice(QStringLiteral("error"),
                          QCoreApplication::translate("Cast", "Could not find Cast device at %1.").arg(host));
            return;
        }
        for (const QHostAddress& candidate : info.addresses()) {
            if (candidate.protocol() == QAbstractSocket::IPv4Protocol) {
                const QString id = m_discovery.addManualDevice(candidate, port, host);
                connectDevice(id);
                return;
            }
        }
        Q_EMIT notice(QStringLiteral("error"),
                      QCoreApplication::translate("Cast", "No IPv4 address found for %1.").arg(host));
    });
}

void CastService::disconnectDevice()
{
    m_userDisconnect = true;
    m_mediaServer.stop();
    m_client.disconnectFromDevice(true);
    m_dlnaClient.disconnectFromDevice(true);
    Q_EMIT notice(QStringLiteral("info"), QCoreApplication::translate("Cast", "Stopped casting"));
}

void CastService::setDeviceVolume(double level)
{
    if (m_dlnaClient.connected()) {
        m_dlnaClient.setVolume(level);
    } else {
        m_client.setVolume(level);
    }
}

void CastService::toggleDeviceMute()
{
    if (m_dlnaClient.connected()) {
        m_dlnaClient.setMuted(!m_dlnaClient.deviceMuted());
    } else {
        m_client.setMuted(!m_client.deviceMuted());
    }
}

void CastService::applyEnabledSetting()
{
    const bool next = m_settings.boolValue(settings::keys::CastEnabled);
    const bool dlnaNext = next && m_settings.boolValue(settings::keys::CastDlnaEnabled);
    const bool wasEnabled = m_enabled;
    const bool enabledChangedFlag = (m_enabled != next);
    m_enabled = next;
    const bool dlnaWasEnabled = m_dlnaDiscovery.enabled();
    m_discovery.setEnabled(m_enabled);
    m_dlnaDiscovery.setEnabled(dlnaNext);
    if (!dlnaNext && (m_dlnaClient.connected() || m_dlnaClient.connecting())) {
        m_userDisconnect = true;
        m_dlnaClient.disconnectFromDevice(true);
    }
    if (!m_enabled) {
        m_burstTimer.stop();
        syncDiscoveryScanning();
        if (m_client.connected() || m_client.connecting()) {
            m_userDisconnect = true;
            m_client.disconnectFromDevice(true);
        }
        m_mediaServer.stop();
    } else if (!wasEnabled || (dlnaNext && !dlnaWasEnabled)) {
        // Run a one-shot 5-second burst at startup or when enabling Cast/DLNA so devices are ready on first click.
        startDiscoveryBurst();
    } else {
        syncDiscoveryScanning();
    }
    if (enabledChangedFlag) {
        Q_EMIT enabledChanged();
    }
    Q_EMIT devicesChanged();
    Q_EMIT statusChanged();
}

}  // namespace noctara::cast
