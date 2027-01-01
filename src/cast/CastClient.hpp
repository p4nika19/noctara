#pragma once

#include "cast/CastDiscovery.hpp"
#include "cast/CastProtocol.hpp"

#include "core/Error.hpp"

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QSslSocket>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <memory>
#include <optional>

namespace noctara::cast {

// Manages a single CastV2 TLS connection (port 8009) to one Google Cast / Chromecast / Android TV device.
// Handles heartbeat, receiver app launch/reuse/switching (e.g. CC1AD845 <-> A12D4273 for Widevine DRM),
// media commands, hardware volume sync, and smooth position interpolation between MEDIA_STATUS messages.
class CastClient : public QObject {
    Q_OBJECT

public:
    explicit CastClient(QObject* parent = nullptr);
    ~CastClient() override;
    CastClient(const CastClient&) = delete;
    CastClient& operator=(const CastClient&) = delete;
    CastClient(CastClient&&) = delete;
    CastClient& operator=(CastClient&&) = delete;

    void connectToDevice(const CastDevice& device);
    void disconnectFromDevice(bool stopReceiverApp = true);

    [[nodiscard]] bool connected() const noexcept { return m_connected; }
    [[nodiscard]] bool connecting() const noexcept { return m_connecting; }
    [[nodiscard]] const std::optional<CastDevice>& device() const noexcept { return m_device; }

    [[nodiscard]] double deviceVolume() const noexcept { return m_deviceVolume; }
    [[nodiscard]] bool deviceMuted() const noexcept { return m_deviceMuted; }

    [[nodiscard]] MediaPlayerState mediaState() const noexcept { return m_mediaState; }
    [[nodiscard]] std::int64_t positionMs() const noexcept;
    [[nodiscard]] std::int64_t durationMs() const noexcept { return m_durationMs; }

    // Ensures `appId` is launched and connected, then sends LOAD with `media`.
    void loadMedia(const CastMediaLoad& media, const QString& appId);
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
    void loadFailed(const QString& reason, bool drm);
    void disconnected(const QString& reason);

private:
    int nextRequestId();
    void sendMessage(const CastMessage& msg);
    void onEncrypted();
    void onReadyRead();
    void onSocketError();
    void onSocketDisconnected();
    void handleMessage(const CastMessage& msg);
    void handleReceiverStatus(const ReceiverStatus& status);
    void handleMediaStatus(const MediaStatus& status);
    void dispatchPendingLoad();
    void updatePositionTick();
    void cleanupConnection(const QString& reason, bool emitDisconnected);

    QString m_senderId;
    std::optional<CastDevice> m_device;
    QSslSocket* m_socket = nullptr;
    QByteArray m_readBuffer;
    bool m_connecting = false;
    bool m_connected = false;

    int m_nextRequestId = 1;
    int m_pendingLoadRequestId = 0;
    int m_pendingLaunchRequestId = 0;

    std::optional<ReceiverApp> m_activeApp;
    bool m_connectedToApp = false;
    bool m_weLaunchedApp = false;
    QString m_desiredAppId;
    QString m_launchingAppId;
    std::optional<CastMediaLoad> m_pendingLoad;
    bool m_currentLoadIsDrm = false;

    double m_deviceVolume = 1.0;
    bool m_deviceMuted = false;

    std::int64_t m_mediaSessionId = 0;
    MediaPlayerState m_mediaState = MediaPlayerState::Idle;
    std::int64_t m_reportedPositionMs = 0;
    QElapsedTimer m_positionClock;
    std::int64_t m_durationMs = 0;
    bool m_expectingEnd = false;
    bool m_uiVisible = true;

    QTimer m_connectTimeout;
    QTimer m_heartbeatTimer;
    QTimer m_heartbeatWatchdog;
    QTimer m_positionTick;
};

}  // namespace noctara::cast
