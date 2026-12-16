#pragma once

#include "core/Error.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <optional>
#include <vector>

namespace noctara::cast {

// Standard CastV2 namespaces.
inline constexpr auto kNsConnection = "urn:x-cast:com.google.cast.tp.connection";
inline constexpr auto kNsHeartbeat = "urn:x-cast:com.google.cast.tp.heartbeat";
inline constexpr auto kNsReceiver = "urn:x-cast:com.google.cast.receiver";
inline constexpr auto kNsMedia = "urn:x-cast:com.google.cast.media";

inline constexpr auto kDefaultSenderId = "sender-0";
inline constexpr auto kDefaultReceiverId = "receiver-0";

// Google-hosted receiver application IDs.
// CC1AD845: Default Media Receiver (works on TVs, Nest Hub, audio-only speakers and speaker groups).
// A12D4273: AndroidX Media3 Default Media Receiver with Widevine/PlayReady DRM support via exoPlayerConfig.
inline constexpr auto kDefaultReceiverAppId = "CC1AD845";
inline constexpr auto kDrmReceiverAppId = "A12D4273";

// Sanity cap for a single CastV2 framed message (1 MiB).
inline constexpr std::uint32_t kMaxFrameBytes = 1024U * 1024U;

enum class PayloadType : std::uint8_t {
    String = 0,
    Binary = 1,
};

// Mirrors extensions.api.cast_channel.CastMessage (CASTV2_1_0).
struct CastMessage {
    std::uint32_t protocolVersion = 0;  // 0 = CASTV2_1_0
    QString sourceId;
    QString destinationId;
    QString ns;
    PayloadType payloadType = PayloadType::String;
    QByteArray payloadUtf8;
    QByteArray payloadBinary;
};

struct CastDrmConfig {
    QString licenseUrl;  // full URL including license_token query parameter
};

struct CastMediaLoad {
    QString contentId;
    QString contentUrl;
    QString contentType;
    QString title;
    QString artist;
    QString coverUrl;
    std::int64_t durationMs = 0;
    std::int64_t startMs = 0;
    bool autoplay = true;
    bool hlsFmp4 = false;
    std::optional<CastDrmConfig> drm;
};

struct ReceiverApp {
    QString appId;
    QString sessionId;
    QString transportId;
    QString displayName;
    QString statusText;
    bool supportsMedia = false;
};

struct ReceiverStatus {
    double volume = 1.0;
    bool muted = false;
    bool hasVolume = false;
    std::optional<ReceiverApp> app;
};

enum class MediaPlayerState : std::uint8_t {
    Unknown,
    Idle,
    Buffering,
    Playing,
    Paused,
};

struct MediaStatus {
    std::int64_t mediaSessionId = 0;
    MediaPlayerState playerState = MediaPlayerState::Unknown;
    QString idleReason;  // FINISHED, CANCELLED, INTERRUPTED, ERROR
    std::int64_t currentTimeMs = 0;
    std::int64_t durationMs = 0;
    bool hasDuration = false;
};

// Protobuf encoding/decoding for CastMessage (without requiring libprotobuf).
[[nodiscard]] QByteArray encodeCastMessage(const CastMessage& msg);
[[nodiscard]] Result<CastMessage> decodeCastMessage(const QByteArray& bytes);

// Framing: 4-byte big-endian length prefix + protobuf payload.
[[nodiscard]] QByteArray frameCastMessage(const CastMessage& msg);
// Extracts all complete frames from `buffer` (removing consumed bytes). Fails on overlong/corrupt frames.
[[nodiscard]] Result<std::vector<CastMessage>> extractFrames(QByteArray& buffer);

// JSON message builders for CastV2 namespaces.
[[nodiscard]] CastMessage makeJsonMessage(const QString& sourceId, const QString& destinationId, const QString& ns,
                                          const QJsonObject& payload);
[[nodiscard]] CastMessage makeConnect(const QString& sourceId, const QString& destinationId);
[[nodiscard]] CastMessage makeClose(const QString& sourceId, const QString& destinationId);
[[nodiscard]] CastMessage makePing(const QString& sourceId, const QString& destinationId);
[[nodiscard]] CastMessage makePong(const QString& sourceId, const QString& destinationId);
[[nodiscard]] CastMessage makeGetStatus(const QString& sourceId, int requestId);
[[nodiscard]] CastMessage makeLaunch(const QString& sourceId, const QString& appId, int requestId);
[[nodiscard]] CastMessage makeStopApp(const QString& sourceId, const QString& sessionId, int requestId);
[[nodiscard]] CastMessage makeSetVolume(const QString& sourceId, double level, int requestId);
[[nodiscard]] CastMessage makeSetMuted(const QString& sourceId, bool muted, int requestId);
[[nodiscard]] CastMessage makeLoad(const QString& sourceId, const QString& transportId, const CastMediaLoad& media,
                                   int requestId);
[[nodiscard]] CastMessage makePlay(const QString& sourceId, const QString& transportId, std::int64_t mediaSessionId,
                                   int requestId);
[[nodiscard]] CastMessage makePause(const QString& sourceId, const QString& transportId, std::int64_t mediaSessionId,
                                    int requestId);
[[nodiscard]] CastMessage makeSeek(const QString& sourceId, const QString& transportId, std::int64_t mediaSessionId,
                                   std::int64_t positionMs, int requestId);
[[nodiscard]] CastMessage makeStopMedia(const QString& sourceId, const QString& transportId,
                                        std::int64_t mediaSessionId, int requestId);
[[nodiscard]] CastMessage makeGetMediaStatus(const QString& sourceId, const QString& transportId, int requestId);

// Parsers for incoming JSON payloads.
[[nodiscard]] std::optional<QJsonObject> parseJsonPayload(const CastMessage& msg);
[[nodiscard]] std::optional<ReceiverStatus> parseReceiverStatus(const QJsonObject& json);
[[nodiscard]] std::optional<MediaStatus> parseMediaStatus(const QJsonObject& json);

// Strips query strings (e.g. license_token) and bridge tokens before logging.
[[nodiscard]] QString redactForLog(const QString& text);

}  // namespace noctara::cast
