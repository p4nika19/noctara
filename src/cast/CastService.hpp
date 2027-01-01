#pragma once

#include "api/LocalSources.hpp"
#include "cast/CastBackend.hpp"
#include "cast/CastClient.hpp"
#include "cast/CastDiscovery.hpp"
#include "cast/CastMediaServer.hpp"
#include "cast/DlnaClient.hpp"
#include "cast/DlnaDiscovery.hpp"

#include "cache/AudioCache.hpp"
#include "net/Transport.hpp"
#include "settings/SettingsStore.hpp"

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>

namespace noctara::cast {

// QML "Cast" singleton and service coordinator: owns discovery, CastV2 client, LAN media server and CastBackend.
class CastService : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled NOTIFY enabledChanged)
    Q_PROPERTY(bool connected READ connected NOTIFY connectionChanged)
    Q_PROPERTY(bool connecting READ connecting NOTIFY connectionChanged)
    Q_PROPERTY(QString deviceId READ deviceId NOTIFY connectionChanged)
    Q_PROPERTY(QString deviceName READ deviceName NOTIFY connectionChanged)
    Q_PROPERTY(QString deviceModel READ deviceModel NOTIFY connectionChanged)
    Q_PROPERTY(QString deviceKind READ deviceKind NOTIFY connectionChanged)
    Q_PROPERTY(QString deviceProtocol READ deviceProtocol NOTIFY connectionChanged)
    Q_PROPERTY(double deviceVolume READ deviceVolume NOTIFY volumeChanged)
    Q_PROPERTY(bool deviceMuted READ deviceMuted NOTIFY volumeChanged)
    Q_PROPERTY(QVariantList devices READ devices NOTIFY devicesChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusChanged)

public:
    CastService(settings::SettingsStore& settings, cache::AudioCache& cache,
                api::LocalSourceStore* localSources = nullptr, net::INetworkTransport* transport = nullptr,
                QObject* parent = nullptr);
    ~CastService() override;
    CastService(const CastService&) = delete;
    CastService& operator=(const CastService&) = delete;
    CastService(CastService&&) = delete;
    CastService& operator=(CastService&&) = delete;

    [[nodiscard]] CastBackend& backend() noexcept { return m_backend; }
    [[nodiscard]] CastDiscovery& discovery() noexcept { return m_discovery; }
    [[nodiscard]] DlnaDiscovery& dlnaDiscovery() noexcept { return m_dlnaDiscovery; }
    [[nodiscard]] CastClient& client() noexcept { return m_client; }
    [[nodiscard]] DlnaClient& dlnaClient() noexcept { return m_dlnaClient; }

    [[nodiscard]] bool enabled() const noexcept { return m_enabled; }
    [[nodiscard]] bool connected() const noexcept { return m_client.connected() || m_dlnaClient.connected(); }
    [[nodiscard]] bool connecting() const noexcept { return m_client.connecting() || m_dlnaClient.connecting(); }
    [[nodiscard]] QString deviceId() const;
    [[nodiscard]] QString deviceName() const;
    [[nodiscard]] QString deviceModel() const;
    [[nodiscard]] QString deviceKind() const;
    [[nodiscard]] QString deviceProtocol() const;
    [[nodiscard]] double deviceVolume() const noexcept;
    [[nodiscard]] bool deviceMuted() const noexcept;
    [[nodiscard]] QVariantList devices() const;
    [[nodiscard]] QString statusText() const;

    Q_INVOKABLE void beginDiscovery();
    Q_INVOKABLE void endDiscovery();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void connectDevice(const QString& id);
    Q_INVOKABLE void connectManual(const QString& hostOrIp);
    Q_INVOKABLE void disconnectDevice();
    Q_INVOKABLE void setDeviceVolume(double level);
    Q_INVOKABLE void toggleDeviceMute();

Q_SIGNALS:
    void enabledChanged();
    void connectionChanged();
    void activeChanged(bool active);
    void volumeChanged();
    void devicesChanged();
    void statusChanged();
    void drmFallbackRequested();
    void notice(const QString& kind, const QString& message);

private:
    void applyEnabledSetting();
    void startDiscoveryBurst();
    void syncDiscoveryScanning();
    void onConnectionStateChanged();
    [[nodiscard]] const std::optional<CastDevice>& activeDevice() const noexcept;

    settings::SettingsStore& m_settings;
    CastDiscovery m_discovery;
    DlnaDiscovery m_dlnaDiscovery;
    CastClient m_client;
    DlnaClient m_dlnaClient;
    CastMediaServer m_mediaServer;
    CastBackend m_backend;
    QTimer m_burstTimer;
    int m_discoveryWatchers = 0;
    bool m_enabled = false;
    bool m_wasConnected = false;
    bool m_userDisconnect = false;
};

}  // namespace noctara::cast
