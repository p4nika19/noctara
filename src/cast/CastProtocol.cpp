#include "cast/CastProtocol.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <limits>

namespace noctara::cast {

namespace {

void appendVarint(QByteArray& out, std::uint64_t value)
{
    while (value >= 0x80U) {
        out.append(static_cast<char>((value & 0x7FU) | 0x80U));
        value >>= 7U;
    }
    out.append(static_cast<char>(value));
}

void appendTag(QByteArray& out, std::uint32_t fieldNumber, std::uint32_t wireType)
{
    appendVarint(out, (static_cast<std::uint64_t>(fieldNumber) << 3U) | wireType);
}

void appendBytesField(QByteArray& out, std::uint32_t fieldNumber, const QByteArray& data)
{
    appendTag(out, fieldNumber, 2U);
    appendVarint(out, static_cast<std::uint64_t>(data.size()));
    out.append(data);
}

void appendStringField(QByteArray& out, std::uint32_t fieldNumber, const QString& value)
{
    appendBytesField(out, fieldNumber, value.toUtf8());
}

bool readVarint(const QByteArray& in, qsizetype& pos, std::uint64_t& out)
{
    out = 0;
    unsigned int shift = 0;
    while (pos < in.size()) {
        const auto byte = static_cast<std::uint8_t>(in.at(pos++));
        if (shift >= 64U) {
            return false;
        }
        out |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
        if ((byte & 0x80U) == 0U) {
            return true;
        }
        shift += 7U;
    }
    return false;
}

bool readLengthDelimited(const QByteArray& in, qsizetype& pos, QByteArray& out)
{
    std::uint64_t len = 0;
    if (!readVarint(in, pos, len)) {
        return false;
    }
    const auto remaining = static_cast<std::uint64_t>(in.size() - pos);
    if (len > remaining) {
        return false;
    }
    out = in.mid(pos, static_cast<qsizetype>(len));
    pos += static_cast<qsizetype>(len);
    return true;
}

bool skipUnknownField(const QByteArray& in, qsizetype& pos, std::uint32_t wireType)
{
    std::uint64_t dummy = 0;
    QByteArray skipped;
    switch (wireType) {
    case 0U: return readVarint(in, pos, dummy);
    case 1U:
        if (in.size() - pos < 8) {
            return false;
        }
        pos += 8;
        return true;
    case 2U: return readLengthDelimited(in, pos, skipped);
    case 5U:
        if (in.size() - pos < 4) {
            return false;
        }
        pos += 4;
        return true;
    default: return false;
    }
}

std::int64_t secondsToMs(double seconds)
{
    if (!std::isfinite(seconds) || seconds <= 0.0) {
        return 0;
    }
    const double scaled = std::round(seconds * 1000.0);
    constexpr double kMax = 4.6116860184273879e+18;  // ~INT64_MAX / 2, exact in IEEE-754 double
    if (scaled >= kMax) {
        return static_cast<std::int64_t>(kMax);
    }
    return static_cast<std::int64_t>(scaled);
}

}  // namespace

QByteArray encodeCastMessage(const CastMessage& msg)
{
    QByteArray out;
    out.reserve(msg.payloadUtf8.size() + msg.payloadBinary.size() + 128);
    // field 1: protocol_version (required enum, 0 = CASTV2_1_0)
    appendTag(out, 1U, 0U);
    appendVarint(out, msg.protocolVersion);
    // field 2: source_id
    appendStringField(out, 2U, msg.sourceId);
    // field 3: destination_id
    appendStringField(out, 3U, msg.destinationId);
    // field 4: namespace
    appendStringField(out, 4U, msg.ns);
    // field 5: payload_type (required enum)
    appendTag(out, 5U, 0U);
    appendVarint(out, static_cast<std::uint64_t>(msg.payloadType));
    // field 6 or 7: payload
    if (msg.payloadType == PayloadType::String) {
        appendBytesField(out, 6U, msg.payloadUtf8);
    } else {
        appendBytesField(out, 7U, msg.payloadBinary);
    }
    return out;
}

Result<CastMessage> decodeCastMessage(const QByteArray& bytes)
{
    CastMessage msg;
    qsizetype pos = 0;
    bool hasSource = false;
    bool hasDest = false;
    bool hasNs = false;
    while (pos < bytes.size()) {
        std::uint64_t tag = 0;
        if (!readVarint(bytes, pos, tag)) {
            return fail(ErrorCode::ParseError, "truncated CastMessage tag");
        }
        const auto fieldNumber = static_cast<std::uint32_t>(tag >> 3U);
        const auto wireType = static_cast<std::uint32_t>(tag & 0x07U);
        if (fieldNumber == 0U) {
            return fail(ErrorCode::ParseError, "zero field number in CastMessage");
        }
        switch (fieldNumber) {
        case 1U: {
            if (wireType != 0U) {
                return fail(ErrorCode::ParseError, "invalid wire type for protocol_version");
            }
            std::uint64_t value = 0;
            if (!readVarint(bytes, pos, value)) {
                return fail(ErrorCode::ParseError, "truncated protocol_version");
            }
            msg.protocolVersion = static_cast<std::uint32_t>(value);
            break;
        }
        case 2U: {
            QByteArray raw;
            if (wireType != 2U || !readLengthDelimited(bytes, pos, raw)) {
                return fail(ErrorCode::ParseError, "invalid source_id");
            }
            msg.sourceId = QString::fromUtf8(raw);
            hasSource = true;
            break;
        }
        case 3U: {
            QByteArray raw;
            if (wireType != 2U || !readLengthDelimited(bytes, pos, raw)) {
                return fail(ErrorCode::ParseError, "invalid destination_id");
            }
            msg.destinationId = QString::fromUtf8(raw);
            hasDest = true;
            break;
        }
        case 4U: {
            QByteArray raw;
            if (wireType != 2U || !readLengthDelimited(bytes, pos, raw)) {
                return fail(ErrorCode::ParseError, "invalid namespace");
            }
            msg.ns = QString::fromUtf8(raw);
            hasNs = true;
            break;
        }
        case 5U: {
            if (wireType != 0U) {
                return fail(ErrorCode::ParseError, "invalid wire type for payload_type");
            }
            std::uint64_t value = 0;
            if (!readVarint(bytes, pos, value) || value > 1U) {
                return fail(ErrorCode::ParseError, "invalid payload_type");
            }
            msg.payloadType = value == 0U ? PayloadType::String : PayloadType::Binary;
            break;
        }
        case 6U: {
            if (wireType != 2U || !readLengthDelimited(bytes, pos, msg.payloadUtf8)) {
                return fail(ErrorCode::ParseError, "invalid payload_utf8");
            }
            break;
        }
        case 7U: {
            if (wireType != 2U || !readLengthDelimited(bytes, pos, msg.payloadBinary)) {
                return fail(ErrorCode::ParseError, "invalid payload_binary");
            }
            break;
        }
        default:
            if (!skipUnknownField(bytes, pos, wireType)) {
                return fail(ErrorCode::ParseError, "corrupt unknown field in CastMessage");
            }
            break;
        }
    }
    if (!hasSource || !hasDest || !hasNs) {
        return fail(ErrorCode::ParseError, "CastMessage missing required header fields");
    }
    return msg;
}

QByteArray frameCastMessage(const CastMessage& msg)
{
    const QByteArray body = encodeCastMessage(msg);
    const auto len = static_cast<std::uint32_t>(body.size());
    QByteArray frame;
    frame.reserve(body.size() + 4);
    frame.append(static_cast<char>((len >> 24U) & 0xFFU));
    frame.append(static_cast<char>((len >> 16U) & 0xFFU));
    frame.append(static_cast<char>((len >> 8U) & 0xFFU));
    frame.append(static_cast<char>(len & 0xFFU));
    frame.append(body);
    return frame;
}

Result<std::vector<CastMessage>> extractFrames(QByteArray& buffer)
{
    std::vector<CastMessage> messages;
    qsizetype offset = 0;
    while (buffer.size() - offset >= 4) {
        const auto b0 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(buffer.at(offset)));
        const auto b1 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(buffer.at(offset + 1)));
        const auto b2 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(buffer.at(offset + 2)));
        const auto b3 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(buffer.at(offset + 3)));
        const std::uint32_t len = (b0 << 24U) | (b1 << 16U) | (b2 << 8U) | b3;
        if (len == 0U || len > kMaxFrameBytes) {
            buffer.clear();
            return fail(ErrorCode::ParseError, "CastV2 frame length out of bounds");
        }
        if (buffer.size() - offset - 4 < static_cast<qsizetype>(len)) {
            break;
        }
        const QByteArray payload = buffer.mid(offset + 4, static_cast<qsizetype>(len));
        offset += 4 + static_cast<qsizetype>(len);
        Result<CastMessage> decoded = decodeCastMessage(payload);
        if (!decoded) {
            buffer.remove(0, offset);
            return std::unexpected(decoded.error());
        }
        messages.push_back(std::move(*decoded));
    }
    if (offset > 0) {
        buffer.remove(0, offset);
    }
    return messages;
}

CastMessage makeJsonMessage(const QString& sourceId, const QString& destinationId, const QString& ns,
                            const QJsonObject& payload)
{
    CastMessage msg;
    msg.protocolVersion = 0;
    msg.sourceId = sourceId;
    msg.destinationId = destinationId;
    msg.ns = ns;
    msg.payloadType = PayloadType::String;
    msg.payloadUtf8 = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    return msg;
}

CastMessage makeConnect(const QString& sourceId, const QString& destinationId)
{
    return makeJsonMessage(sourceId, destinationId, QString::fromLatin1(kNsConnection),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("CONNECT")}});
}

CastMessage makeClose(const QString& sourceId, const QString& destinationId)
{
    return makeJsonMessage(sourceId, destinationId, QString::fromLatin1(kNsConnection),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("CLOSE")}});
}

CastMessage makePing(const QString& sourceId, const QString& destinationId)
{
    return makeJsonMessage(sourceId, destinationId, QString::fromLatin1(kNsHeartbeat),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("PING")}});
}

CastMessage makePong(const QString& sourceId, const QString& destinationId)
{
    return makeJsonMessage(sourceId, destinationId, QString::fromLatin1(kNsHeartbeat),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("PONG")}});
}

CastMessage makeGetStatus(const QString& sourceId, int requestId)
{
    return makeJsonMessage(
        sourceId, QString::fromLatin1(kDefaultReceiverId), QString::fromLatin1(kNsReceiver),
        QJsonObject{{QStringLiteral("type"), QStringLiteral("GET_STATUS")}, {QStringLiteral("requestId"), requestId}});
}

CastMessage makeLaunch(const QString& sourceId, const QString& appId, int requestId)
{
    return makeJsonMessage(sourceId, QString::fromLatin1(kDefaultReceiverId), QString::fromLatin1(kNsReceiver),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("LAUNCH")},
                                       {QStringLiteral("appId"), appId},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makeStopApp(const QString& sourceId, const QString& sessionId, int requestId)
{
    return makeJsonMessage(sourceId, QString::fromLatin1(kDefaultReceiverId), QString::fromLatin1(kNsReceiver),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("STOP")},
                                       {QStringLiteral("sessionId"), sessionId},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makeSetVolume(const QString& sourceId, double level, int requestId)
{
    const double clamped = std::clamp(level, 0.0, 1.0);
    return makeJsonMessage(sourceId, QString::fromLatin1(kDefaultReceiverId), QString::fromLatin1(kNsReceiver),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("SET_VOLUME")},
                                       {QStringLiteral("volume"), QJsonObject{{QStringLiteral("level"), clamped}}},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makeSetMuted(const QString& sourceId, bool muted, int requestId)
{
    return makeJsonMessage(sourceId, QString::fromLatin1(kDefaultReceiverId), QString::fromLatin1(kNsReceiver),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("SET_VOLUME")},
                                       {QStringLiteral("volume"), QJsonObject{{QStringLiteral("muted"), muted}}},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makeLoad(const QString& sourceId, const QString& transportId, const CastMediaLoad& media, int requestId)
{
    QJsonObject metadata;
    metadata.insert(QStringLiteral("metadataType"), 3);  // MusicTrackMediaMetadata
    if (!media.title.isEmpty()) {
        metadata.insert(QStringLiteral("title"), media.title);
    }
    if (!media.artist.isEmpty()) {
        metadata.insert(QStringLiteral("artist"), media.artist);
        metadata.insert(QStringLiteral("subtitle"), media.artist);
    }
    if (!media.coverUrl.isEmpty()) {
        metadata.insert(QStringLiteral("images"), QJsonArray{QJsonObject{{QStringLiteral("url"), media.coverUrl}}});
    }

    QJsonObject mediaJson;
    mediaJson.insert(QStringLiteral("contentId"), media.contentId.isEmpty() ? media.contentUrl : media.contentId);
    if (!media.contentUrl.isEmpty()) {
        mediaJson.insert(QStringLiteral("contentUrl"), media.contentUrl);
    }
    mediaJson.insert(QStringLiteral("contentType"), media.contentType);
    mediaJson.insert(QStringLiteral("streamType"), QStringLiteral("BUFFERED"));
    mediaJson.insert(QStringLiteral("metadata"), metadata);
    if (media.durationMs > 0) {
        mediaJson.insert(QStringLiteral("duration"), static_cast<double>(media.durationMs) / 1000.0);
    }
    if (media.hlsFmp4) {
        mediaJson.insert(QStringLiteral("hlsSegmentFormat"), QStringLiteral("fmp4"));
        mediaJson.insert(QStringLiteral("hlsVideoSegmentFormat"), QStringLiteral("fmp4"));
    }
    if (media.drm && !media.drm->licenseUrl.isEmpty()) {
        // Format consumed by Google's AndroidX Media3 Default Media Receiver with DRM (A12D4273)
        // and compatible custom CAF receivers.
        QJsonObject headers;
        headers.insert(QStringLiteral("Content-Type"), QStringLiteral("application/octet-stream"));
        QJsonObject exoConfig;
        exoConfig.insert(QStringLiteral("withCredentials"), false);
        exoConfig.insert(QStringLiteral("protectionSystem"), QStringLiteral("widevine"));
        exoConfig.insert(QStringLiteral("licenseUrl"), media.drm->licenseUrl);
        exoConfig.insert(QStringLiteral("headers"), headers);

        QJsonObject customData;
        customData.insert(QStringLiteral("exoPlayerConfig"), exoConfig);
        mediaJson.insert(QStringLiteral("customData"), customData);
    }

    QJsonObject payload;
    payload.insert(QStringLiteral("type"), QStringLiteral("LOAD"));
    payload.insert(QStringLiteral("requestId"), requestId);
    payload.insert(QStringLiteral("media"), mediaJson);
    payload.insert(QStringLiteral("autoplay"), media.autoplay);
    if (media.startMs > 0) {
        payload.insert(QStringLiteral("currentTime"), static_cast<double>(media.startMs) / 1000.0);
    }
    return makeJsonMessage(sourceId, transportId, QString::fromLatin1(kNsMedia), payload);
}

CastMessage makePlay(const QString& sourceId, const QString& transportId, std::int64_t mediaSessionId, int requestId)
{
    return makeJsonMessage(sourceId, transportId, QString::fromLatin1(kNsMedia),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("PLAY")},
                                       {QStringLiteral("mediaSessionId"), static_cast<qint64>(mediaSessionId)},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makePause(const QString& sourceId, const QString& transportId, std::int64_t mediaSessionId, int requestId)
{
    return makeJsonMessage(sourceId, transportId, QString::fromLatin1(kNsMedia),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("PAUSE")},
                                       {QStringLiteral("mediaSessionId"), static_cast<qint64>(mediaSessionId)},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makeSeek(const QString& sourceId, const QString& transportId, std::int64_t mediaSessionId,
                     std::int64_t positionMs, int requestId)
{
    return makeJsonMessage(sourceId, transportId, QString::fromLatin1(kNsMedia),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("SEEK")},
                                       {QStringLiteral("mediaSessionId"), static_cast<qint64>(mediaSessionId)},
                                       {QStringLiteral("currentTime"),
                                        static_cast<double>(std::max<std::int64_t>(0, positionMs)) / 1000.0},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makeStopMedia(const QString& sourceId, const QString& transportId, std::int64_t mediaSessionId,
                          int requestId)
{
    return makeJsonMessage(sourceId, transportId, QString::fromLatin1(kNsMedia),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("STOP")},
                                       {QStringLiteral("mediaSessionId"), static_cast<qint64>(mediaSessionId)},
                                       {QStringLiteral("requestId"), requestId}});
}

CastMessage makeGetMediaStatus(const QString& sourceId, const QString& transportId, int requestId)
{
    return makeJsonMessage(
        sourceId, transportId, QString::fromLatin1(kNsMedia),
        QJsonObject{{QStringLiteral("type"), QStringLiteral("GET_STATUS")}, {QStringLiteral("requestId"), requestId}});
}

std::optional<QJsonObject> parseJsonPayload(const CastMessage& msg)
{
    if (msg.payloadType != PayloadType::String || msg.payloadUtf8.isEmpty()) {
        return std::nullopt;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(msg.payloadUtf8, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return std::nullopt;
    }
    return doc.object();
}

std::optional<ReceiverStatus> parseReceiverStatus(const QJsonObject& json)
{
    if (json.value(QStringLiteral("type")).toString() != u"RECEIVER_STATUS") {
        return std::nullopt;
    }
    const QJsonObject status = json.value(QStringLiteral("status")).toObject();
    ReceiverStatus result;
    if (const QJsonValue volVal = status.value(QStringLiteral("volume")); volVal.isObject()) {
        const QJsonObject vol = volVal.toObject();
        if (vol.contains(QStringLiteral("level"))) {
            result.volume = std::clamp(vol.value(QStringLiteral("level")).toDouble(1.0), 0.0, 1.0);
            result.hasVolume = true;
        }
        if (vol.contains(QStringLiteral("muted"))) {
            result.muted = vol.value(QStringLiteral("muted")).toBool(false);
            result.hasVolume = true;
        }
    }
    const QJsonArray apps = status.value(QStringLiteral("applications")).toArray();
    if (!apps.isEmpty() && apps.first().isObject()) {
        const QJsonObject appObj = apps.first().toObject();
        ReceiverApp app;
        app.appId = appObj.value(QStringLiteral("appId")).toString();
        app.sessionId = appObj.value(QStringLiteral("sessionId")).toString();
        app.transportId = appObj.value(QStringLiteral("transportId")).toString();
        app.displayName = appObj.value(QStringLiteral("displayName")).toString();
        app.statusText = appObj.value(QStringLiteral("statusText")).toString();
        for (const QJsonValue nsVal : appObj.value(QStringLiteral("namespaces")).toArray()) {
            if (nsVal.toObject().value(QStringLiteral("name")).toString() == QLatin1StringView(kNsMedia)) {
                app.supportsMedia = true;
                break;
            }
        }
        result.app = std::move(app);
    }
    return result;
}

std::optional<MediaStatus> parseMediaStatus(const QJsonObject& json)
{
    if (json.value(QStringLiteral("type")).toString() != u"MEDIA_STATUS") {
        return std::nullopt;
    }
    const QJsonArray list = json.value(QStringLiteral("status")).toArray();
    if (list.isEmpty() || !list.first().isObject()) {
        return std::nullopt;
    }
    const QJsonObject item = list.first().toObject();
    MediaStatus status;
    const double rawSessionId = item.value(QStringLiteral("mediaSessionId")).toDouble(0.0);
    if (std::isfinite(rawSessionId) && rawSessionId >= 0.0 && rawSessionId < 9223372036854775808.0) {
        status.mediaSessionId = static_cast<std::int64_t>(rawSessionId);
    }
    const QString stateStr = item.value(QStringLiteral("playerState")).toString();
    if (stateStr == u"PLAYING") {
        status.playerState = MediaPlayerState::Playing;
    } else if (stateStr == u"PAUSED") {
        status.playerState = MediaPlayerState::Paused;
    } else if (stateStr == u"BUFFERING") {
        status.playerState = MediaPlayerState::Buffering;
    } else if (stateStr == u"IDLE") {
        status.playerState = MediaPlayerState::Idle;
    }
    status.idleReason = item.value(QStringLiteral("idleReason")).toString();
    status.currentTimeMs = secondsToMs(item.value(QStringLiteral("currentTime")).toDouble(0.0));
    if (const QJsonValue mediaVal = item.value(QStringLiteral("media")); mediaVal.isObject()) {
        const QJsonObject mediaObj = mediaVal.toObject();
        if (mediaObj.contains(QStringLiteral("duration"))) {
            const double dur = mediaObj.value(QStringLiteral("duration")).toDouble(0.0);
            if (std::isfinite(dur) && dur > 0.0) {
                status.durationMs = secondsToMs(dur);
                status.hasDuration = true;
            }
        }
    }
    return status;
}

QString redactForLog(const QString& text)
{
    static const QRegularExpression kQuery(QStringLiteral("\\?[^\\s\"'<>)]*"));
    QString out = text;
    out.replace(kQuery, QStringLiteral("?<redacted>"));
    return out;
}

}  // namespace noctara::cast
