#pragma once

#include "cast/CastDiscovery.hpp"
#include "cast/CastProtocol.hpp"

#include <QElapsedTimer>
#include <QNetworkAccessManager>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <optional>

namespace noctara::cast {

struct DlnaPositionInfo {
    std::int64_t relTimeMs = 0;
    std::int64_t durationMs = 0;
    bool hasDuration = false;
};

// Pure UPnP SOAP / DIDL-Lite helpers (exposed for unit testing).
[[nodiscard]] QString formatUpnpTime(std::int64_t ms);
[[nodiscard]] std::int64_t parseUpnpTime(const QString& text);
[[nodiscard]] QString buildDidlLiteMetadata(const CastMediaLoad& media, bool rangeSeekable);
[[nodiscard]] QByteArray buildSoapEnvelope(const QString& serviceType, const QString& action, const QString& bodyXml);
[[nodiscard]] MediaPlayerState parseDlnaTransportState(const QByteArray& soapXml);
[[nodiscard]] std::optional<DlnaPositionInfo> parseDlnaPositionInfo(const QByteArray& soapXml);
[[nodiscard]] std::optional<double> parseDlnaVolume(const QByteArray& soapXml);
[[nodiscard]] std::optional<bool> parseDlnaMute(const QByteArray& soapXml);

// Controls a UPnP / DLNA MediaRenderer (LG webOS TV, Samsung Tizen, Sony, AV receivers, Sonos, etc.)
// over local LAN HTTP SOAP (AVTransport:1 + RenderingControl:1). Uses QNetworkProxy::NoProxy so LAN
// device traffic never leaks through an internet proxy.
class DlnaClient : public QObject {
    Q_OBJECT

public:
    explicit DlnaClient(QObject* parent = nullptr);
    ~DlnaClient() override;
    DlnaClient(const DlnaClient&) = delete;
    DlnaClient& operator=(const DlnaClient&) = delete;
    DlnaClient(DlnaClient&&) = delete;
    DlnaClient& operator=(DlnaClient&&) = delete;

    void connectToDevice(const CastDevice& device);
    void disconnectFromDevice(bool stopPlayback = true);

    [[nodiscard]] bool connected() const noexcept { return m_connected; }
    [[nodiscard]] bool connecting() const noexcept { return m_connecting; }
    [[nodiscard]] const std::optional<CastDevice>& device() const noexcept { return m_device; }

    [[nodiscard]] double deviceVolume() const noexcept { return m_deviceVolume; }
    [[nodiscard]] bool deviceMuted() const noexcept { return m_deviceMuted; }

    [[nodiscard]] MediaPlayerState mediaState() const noexcept { return m_mediaState; }
    [[nodiscard]] std::int64_t positionMs() const noexcept;
    [[nodiscard]] std::int64_t durationMs() const noexcept { return m_durationMs; }

    void loadMedia(const CastMediaLoad& media, bool rangeSeekable);
    void play();
    void pause();
    void seek(std::int64_t positionMs);
    void stopMedia();
    void setVolume(double level);
    void setMuted(bool muted);
    void setUiVisible(bool visible);

Q_SIGNALS:
    void connectedChanged();
    void deviceVolumeChanged();
    void mediaStateChanged();
    void positionChanged();
    void durationChanged(std::int64_t durationMs);
    void mediaEnded();
    void loadFailed(const QString& reason);
    void disconnected(const QString& reason);

private:
    using SoapCallback = std::function<void(bool ok, const QByteArray& body, const QString& error)>;

    void sendSoap(const QUrl& controlUrl, const QString& serviceType, const QString& action, const QString& bodyXml,
                  SoapCallback done = {});
    void setTransportUri(const CastMediaLoad& media, bool rangeSeekable, std::uint64_t loadSerial, bool allowStopRetry);
    void pollStatus();
    void pollVolume();
    void updateTimers();
    void setMediaState(MediaPlayerState state);
    void cleanup(const QString& reason, bool emitDisconnected);

    QNetworkAccessManager m_http;
    std::optional<CastDevice> m_device;
    bool m_connecting = false;
    bool m_connected = false;
    std::uint64_t m_sessionSerial = 0;
    std::uint64_t m_loadSerial = 0;

    double m_deviceVolume = 1.0;
    bool m_deviceMuted = false;

    MediaPlayerState m_mediaState = MediaPlayerState::Idle;
    std::int64_t m_reportedPositionMs = 0;
    QElapsedTimer m_positionClock;
    std::int64_t m_durationMs = 0;
    std::int64_t m_pendingStartSeekMs = 0;
    bool m_expectingEnd = false;
    bool m_pollInFlight = false;
    bool m_uiVisible = true;
    int m_consecutivePollFailures = 0;

    QTimer m_pollTimer;
    QTimer m_positionTick;
};

}  // namespace noctara::cast
