#include "cast/CastClient.hpp"

#include "core/Log.hpp"

#include <QRandomGenerator>
#include <QSslConfiguration>

#include <algorithm>

namespace noctara::cast {

namespace {

constexpr int kConnectTimeoutMs = 10'000;
constexpr int kHeartbeatIntervalMs = 5'000;
constexpr int kHeartbeatWatchdogMs = 16'000;
constexpr int kPositionTickMs = 250;
constexpr int kBackgroundPositionTickMs = 1'000;

QString makeSenderId()
{
    return QStringLiteral("sender-noctara-%1").arg(QRandomGenerator::global()->generate(), 8, 16, u'0');
}

}  // namespace

CastClient::CastClient(QObject* parent)
    : QObject(parent)
    , m_senderId(makeSenderId())
{
    m_connectTimeout.setSingleShot(true);
    m_connectTimeout.setInterval(kConnectTimeoutMs);
    connect(&m_connectTimeout, &QTimer::timeout, this, [this] {
        qCWarning(lcCast) << "Cast connection timed out";
        cleanupConnection(QStringLiteral("Connection timed out"), true);
    });

    m_heartbeatTimer.setTimerType(Qt::CoarseTimer);
    m_heartbeatTimer.setInterval(kHeartbeatIntervalMs);
    connect(&m_heartbeatTimer, &QTimer::timeout, this, [this] {
        if (m_connected) {
            sendMessage(makePing(m_senderId, QString::fromLatin1(kDefaultReceiverId)));
        }
    });

    m_heartbeatWatchdog.setSingleShot(true);
    m_heartbeatWatchdog.setTimerType(Qt::CoarseTimer);
    m_heartbeatWatchdog.setInterval(kHeartbeatWatchdogMs);
    connect(&m_heartbeatWatchdog, &QTimer::timeout, this, [this] {
        qCWarning(lcCast) << "Cast device stopped answering heartbeat";
        cleanupConnection(QStringLiteral("Heartbeat timed out"), true);
    });

    m_positionTick.setTimerType(Qt::CoarseTimer);
    m_positionTick.setInterval(kPositionTickMs);
    connect(&m_positionTick, &QTimer::timeout, this, [this] {
        if (m_connected && m_mediaState == MediaPlayerState::Playing) {
            Q_EMIT positionChanged();
        }
    });
}

CastClient::~CastClient()
{
    disconnectFromDevice(false);
}

int CastClient::nextRequestId()
{
    if (m_nextRequestId >= 1'000'000'000) {
        m_nextRequestId = 1;
    }
    return m_nextRequestId++;
}

void CastClient::connectToDevice(const CastDevice& device)
{
    disconnectFromDevice(false);
    m_device = device;
    m_connecting = true;
    m_connected = false;
    m_readBuffer.clear();
    m_activeApp.reset();
    m_connectedToApp = false;
    m_weLaunchedApp = false;
    m_desiredAppId.clear();
    m_launchingAppId.clear();
    m_pendingLoad.reset();
    m_mediaSessionId = 0;
    m_mediaState = MediaPlayerState::Idle;
    m_reportedPositionMs = 0;
    m_durationMs = 0;
    m_expectingEnd = false;
    m_positionClock.invalidate();

    auto* socket = new QSslSocket(this);  // NOLINT(cppcoreguidelines-owning-memory): child of CastClient
    QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
    // Cast devices present self-signed / Google Cast Device CA certificates over LAN IP addresses.
    ssl.setPeerVerifyMode(QSslSocket::VerifyNone);
    ssl.setProtocol(QSsl::TlsV1_2OrLater);
    socket->setSslConfiguration(ssl);

    connect(socket, &QSslSocket::encrypted, this, &CastClient::onEncrypted);
    connect(socket, &QIODevice::readyRead, this, &CastClient::onReadyRead);
    connect(socket, &QAbstractSocket::errorOccurred, this, &CastClient::onSocketError);
    connect(socket, &QAbstractSocket::disconnected, this, &CastClient::onSocketDisconnected);
    connect(socket, &QSslSocket::sslErrors, socket, [socket](const QList<QSslError>&) { socket->ignoreSslErrors(); });

    qCInfo(lcCast) << "connecting to Cast device" << device.name << "at" << device.address.toString() << ":"
                   << device.port;
    m_socket = socket;
    m_connectTimeout.start();
    m_socket->connectToHostEncrypted(device.address.toString(), device.port);
    Q_EMIT connectedChanged();
}

void CastClient::disconnectFromDevice(bool stopReceiverApp)
{
    if (m_socket && m_connected) {
        if (stopReceiverApp && m_weLaunchedApp && m_activeApp && !m_activeApp->sessionId.isEmpty()) {
            sendMessage(makeStopApp(m_senderId, m_activeApp->sessionId, nextRequestId()));
        }
        if (m_connectedToApp && m_activeApp && !m_activeApp->transportId.isEmpty()) {
            sendMessage(makeClose(m_senderId, m_activeApp->transportId));
        }
        sendMessage(makeClose(m_senderId, QString::fromLatin1(kDefaultReceiverId)));
        m_socket->flush();
    }
    const bool wasActive = m_connected || m_connecting;
    cleanupConnection({}, wasActive);
}

std::int64_t CastClient::positionMs() const noexcept
{
    std::int64_t pos = m_reportedPositionMs;
    if (m_mediaState == MediaPlayerState::Playing && m_positionClock.isValid()) {
        pos += m_positionClock.elapsed();
    }
    if (m_durationMs > 0) {
        pos = std::min(pos, m_durationMs);
    }
    return std::max<std::int64_t>(0, pos);
}

void CastClient::loadMedia(const CastMediaLoad& media, const QString& appId)
{
    if (!m_connected) {
        Q_EMIT loadFailed(QStringLiteral("Not connected"), media.drm.has_value());
        return;
    }
    const QString targetApp = appId.isEmpty() ? QString::fromLatin1(kDefaultReceiverAppId) : appId;
    m_pendingLoad = media;
    m_desiredAppId = targetApp;
    m_currentLoadIsDrm = media.drm.has_value();
    m_expectingEnd = false;
    m_reportedPositionMs = std::max<std::int64_t>(0, media.startMs);
    m_positionClock.invalidate();
    if (media.durationMs > 0) {
        m_durationMs = media.durationMs;
    }

    if (m_activeApp && m_activeApp->appId == targetApp && !m_activeApp->transportId.isEmpty()) {
        if (!m_connectedToApp) {
            sendMessage(makeConnect(m_senderId, m_activeApp->transportId));
            m_connectedToApp = true;
        }
        dispatchPendingLoad();
        return;
    }

    if (m_launchingAppId != targetApp) {
        if (m_connectedToApp && m_activeApp && !m_activeApp->transportId.isEmpty()) {
            sendMessage(makeClose(m_senderId, m_activeApp->transportId));
            m_connectedToApp = false;
        }
        m_launchingAppId = targetApp;
        m_weLaunchedApp = true;
        m_pendingLaunchRequestId = nextRequestId();
        qCInfo(lcCast) << "launching Cast receiver app" << targetApp;
        sendMessage(makeLaunch(m_senderId, targetApp, m_pendingLaunchRequestId));
    }
}

void CastClient::play()
{
    if (!m_connected || !m_connectedToApp || !m_activeApp || m_mediaSessionId <= 0) {
        return;
    }
    sendMessage(makePlay(m_senderId, m_activeApp->transportId, m_mediaSessionId, nextRequestId()));
}

void CastClient::pause()
{
    if (!m_connected || !m_connectedToApp || !m_activeApp || m_mediaSessionId <= 0) {
        return;
    }
    sendMessage(makePause(m_senderId, m_activeApp->transportId, m_mediaSessionId, nextRequestId()));
}

void CastClient::seek(std::int64_t positionMs)
{
    if (!m_connected || !m_connectedToApp || !m_activeApp || m_mediaSessionId <= 0) {
        return;
    }
    m_reportedPositionMs = std::max<std::int64_t>(0, positionMs);
    if (m_mediaState == MediaPlayerState::Playing) {
        m_positionClock.restart();
    }
    sendMessage(
        makeSeek(m_senderId, m_activeApp->transportId, m_mediaSessionId, m_reportedPositionMs, nextRequestId()));
    Q_EMIT positionChanged();
}

void CastClient::stopMedia()
{
    m_pendingLoad.reset();
    m_expectingEnd = false;
    m_positionTick.stop();
    m_positionClock.invalidate();
    if (m_connected && m_connectedToApp && m_activeApp && m_mediaSessionId > 0) {
        sendMessage(makeStopMedia(m_senderId, m_activeApp->transportId, m_mediaSessionId, nextRequestId()));
    }
    m_mediaSessionId = 0;
    if (m_mediaState != MediaPlayerState::Idle) {
        m_mediaState = MediaPlayerState::Idle;
        Q_EMIT mediaStateChanged();
    }
}

void CastClient::setVolume(double level)
{
    if (!m_connected) {
        return;
    }
    const double clamped = std::clamp(level, 0.0, 1.0);
    m_deviceVolume = clamped;
    if (clamped > 0.0 && m_deviceMuted) {
        m_deviceMuted = false;
        sendMessage(makeSetMuted(m_senderId, false, nextRequestId()));
    }
    sendMessage(makeSetVolume(m_senderId, clamped, nextRequestId()));
    Q_EMIT deviceVolumeChanged();
}

void CastClient::setMuted(bool muted)
{
    if (!m_connected) {
        return;
    }
    m_deviceMuted = muted;
    sendMessage(makeSetMuted(m_senderId, muted, nextRequestId()));
    Q_EMIT deviceVolumeChanged();
}

void CastClient::setUiVisible(bool visible)
{
    if (m_uiVisible == visible) {
        return;
    }
    m_uiVisible = visible;
    updatePositionTick();
    if (m_uiVisible && m_connected && m_mediaState == MediaPlayerState::Playing) {
        Q_EMIT positionChanged();
    }
}

void CastClient::updatePositionTick()
{
    const int interval = m_uiVisible ? kPositionTickMs : kBackgroundPositionTickMs;
    const Qt::TimerType type = m_uiVisible ? Qt::CoarseTimer : Qt::VeryCoarseTimer;
    if (m_positionTick.timerType() != type) {
        m_positionTick.setTimerType(type);
    }
    if (m_positionTick.interval() != interval) {
        m_positionTick.setInterval(interval);
    }
}

void CastClient::sendMessage(const CastMessage& msg)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    const QByteArray frame = frameCastMessage(msg);
    (void)m_socket->write(frame);
}

void CastClient::onEncrypted()
{
    m_connectTimeout.stop();
    m_connecting = false;
    m_connected = true;
    qCInfo(lcCast) << "Cast TLS session established with" << (m_device ? m_device->name : QStringLiteral("device"));
    sendMessage(makeConnect(m_senderId, QString::fromLatin1(kDefaultReceiverId)));
    sendMessage(makeGetStatus(m_senderId, nextRequestId()));
    m_heartbeatTimer.start();
    m_heartbeatWatchdog.start();
    Q_EMIT connectedChanged();
}

void CastClient::onReadyRead()
{
    if (!m_socket) {
        return;
    }
    m_readBuffer.append(m_socket->readAll());
    Result<std::vector<CastMessage>> frames = extractFrames(m_readBuffer);
    if (!frames) {
        qCWarning(lcCast) << "Cast protocol framing error:" << QString::fromStdString(frames.error().describe());
        cleanupConnection(QStringLiteral("Protocol error"), true);
        return;
    }
    for (const CastMessage& msg : *frames) {
        handleMessage(msg);
        if (!m_connected && !m_connecting) {
            return;
        }
    }
}

void CastClient::onSocketError()
{
    if (!m_socket) {
        return;
    }
    const QString err = m_socket->errorString();
    qCWarning(lcCast) << "Cast socket error:" << err;
    cleanupConnection(err, true);
}

void CastClient::onSocketDisconnected()
{
    if (m_connected || m_connecting) {
        qCInfo(lcCast) << "Cast device closed the connection";
        cleanupConnection(QStringLiteral("Connection closed"), true);
    }
}

void CastClient::handleMessage(const CastMessage& msg)
{
    const std::optional<QJsonObject> json = parseJsonPayload(msg);
    if (!json) {
        return;
    }
    // Any valid incoming frame proves the connection is alive.
    m_heartbeatWatchdog.start();
    const QString type = json->value(QStringLiteral("type")).toString();

    if (msg.ns == QLatin1StringView(kNsHeartbeat)) {
        // Defer our next outgoing PING since the link just exchanged a heartbeat frame.
        if (m_connected) {
            m_heartbeatTimer.start();
        }
        if (type == u"PING") {
            sendMessage(makePong(m_senderId, msg.sourceId));
        }
        return;
    }

    if (msg.ns == QLatin1StringView(kNsConnection)) {
        if (type == u"CLOSE") {
            if (m_activeApp && msg.sourceId == m_activeApp->transportId) {
                m_connectedToApp = false;
                m_activeApp.reset();
                m_mediaSessionId = 0;
                m_positionTick.stop();
                m_mediaState = MediaPlayerState::Idle;
                Q_EMIT mediaStateChanged();
            } else if (msg.sourceId == QLatin1StringView(kDefaultReceiverId)) {
                cleanupConnection(QStringLiteral("Receiver closed connection"), true);
            }
        }
        return;
    }

    if (msg.ns == QLatin1StringView(kNsReceiver)) {
        if (type == u"RECEIVER_STATUS") {
            if (const std::optional<ReceiverStatus> status = parseReceiverStatus(*json)) {
                handleReceiverStatus(*status);
            }
        } else if (type == u"LAUNCH_ERROR") {
            const QString reason = json->value(QStringLiteral("reason")).toString(QStringLiteral("LAUNCH_ERROR"));
            qCWarning(lcCast) << "Cast launch failed:" << reason << "for app" << m_launchingAppId;
            m_launchingAppId.clear();
            const bool drm = m_currentLoadIsDrm;
            m_pendingLoad.reset();
            Q_EMIT loadFailed(reason, drm);
        }
        return;
    }

    if (msg.ns == QLatin1StringView(kNsMedia)) {
        if (type == u"MEDIA_STATUS") {
            if (const std::optional<MediaStatus> status = parseMediaStatus(*json)) {
                handleMediaStatus(*status);
            }
        } else if (type == u"LOAD_FAILED" || type == u"LOAD_CANCELLED" || type == u"INVALID_REQUEST") {
            const int reqId = json->value(QStringLiteral("requestId")).toInt(0);
            const QString reason = json->value(QStringLiteral("reason")).toString(type);
            qCWarning(lcCast) << "Cast media command rejected:" << type << reason;
            if (reqId == 0 || reqId == m_pendingLoadRequestId) {
                const bool drm = m_currentLoadIsDrm;
                m_expectingEnd = false;
                m_mediaState = MediaPlayerState::Idle;
                m_positionTick.stop();
                Q_EMIT mediaStateChanged();
                Q_EMIT loadFailed(reason, drm);
            }
        }
    }
}

void CastClient::handleReceiverStatus(const ReceiverStatus& status)
{
    if (status.hasVolume) {
        const bool volChanged =
            !qFuzzyCompare(m_deviceVolume + 1.0, status.volume + 1.0) || m_deviceMuted != status.muted;
        m_deviceVolume = status.volume;
        m_deviceMuted = status.muted;
        if (volChanged) {
            Q_EMIT deviceVolumeChanged();
        }
    }

    const QString prevTransport = m_activeApp ? m_activeApp->transportId : QString();
    m_activeApp = status.app;
    if (!m_activeApp || m_activeApp->transportId != prevTransport) {
        m_connectedToApp = false;
    }

    if (m_activeApp && !m_desiredAppId.isEmpty() && m_activeApp->appId == m_desiredAppId &&
        !m_activeApp->transportId.isEmpty()) {
        const QString transportId = m_activeApp->transportId;
        m_launchingAppId.clear();
        if (!m_connectedToApp) {
            sendMessage(makeConnect(m_senderId, transportId));
            m_connectedToApp = true;
            sendMessage(makeGetMediaStatus(m_senderId, transportId, nextRequestId()));
        }
        if (m_pendingLoad) {
            dispatchPendingLoad();
        }
    }
}

void CastClient::handleMediaStatus(const MediaStatus& status)
{
    if (status.mediaSessionId > 0) {
        m_mediaSessionId = status.mediaSessionId;
    }
    if (status.hasDuration && status.durationMs != m_durationMs) {
        m_durationMs = status.durationMs;
        Q_EMIT durationChanged(m_durationMs);
    }

    m_reportedPositionMs = status.currentTimeMs;
    if (status.playerState == MediaPlayerState::Playing) {
        m_positionClock.restart();
        updatePositionTick();
        if (!m_positionTick.isActive()) {
            m_positionTick.start();
        }
        m_expectingEnd = true;
    } else {
        m_positionClock.invalidate();
        m_positionTick.stop();
    }

    const MediaPlayerState prev = m_mediaState;
    m_mediaState = status.playerState;
    if (m_mediaState != prev) {
        Q_EMIT mediaStateChanged();
    }
    Q_EMIT positionChanged();

    if (status.playerState == MediaPlayerState::Idle) {
        if (status.idleReason == u"FINISHED" && m_expectingEnd) {
            m_expectingEnd = false;
            m_mediaSessionId = 0;
            Q_EMIT mediaEnded();
        } else if (status.idleReason == u"ERROR") {
            m_expectingEnd = false;
            m_mediaSessionId = 0;
            Q_EMIT loadFailed(QStringLiteral("MEDIA_ERROR"), m_currentLoadIsDrm);
        }
    }
}

void CastClient::dispatchPendingLoad()
{
    if (!m_pendingLoad || !m_activeApp || m_activeApp->transportId.isEmpty()) {
        return;
    }
    const QString transportId = m_activeApp->transportId;
    const CastMediaLoad load = std::move(*m_pendingLoad);
    m_pendingLoad.reset();
    m_pendingLoadRequestId = nextRequestId();
    m_mediaState = MediaPlayerState::Buffering;
    Q_EMIT mediaStateChanged();
    qCInfo(lcCast) << "loading track on Cast device:" << load.title << "type=" << load.contentType
                   << "drm=" << load.drm.has_value() << "url=" << redactForLog(load.contentUrl);
    sendMessage(makeLoad(m_senderId, transportId, load, m_pendingLoadRequestId));
}

void CastClient::cleanupConnection(const QString& reason, bool emitDisconnected)
{
    m_connectTimeout.stop();
    m_heartbeatTimer.stop();
    m_heartbeatWatchdog.stop();
    m_positionTick.stop();
    m_positionClock.invalidate();

    if (m_socket != nullptr) {
        m_socket->disconnect(this);
        m_socket->abort();
        m_socket->deleteLater();  // we may be inside one of its own signals (errorOccurred / disconnected / readyRead)
        m_socket = nullptr;
    }
    const bool changed = m_connected || m_connecting;
    m_connected = false;
    m_connecting = false;
    m_connectedToApp = false;
    m_weLaunchedApp = false;
    m_activeApp.reset();
    m_desiredAppId.clear();
    m_launchingAppId.clear();
    m_pendingLoad.reset();
    m_readBuffer.clear();
    m_mediaSessionId = 0;
    m_expectingEnd = false;
    if (m_mediaState != MediaPlayerState::Idle) {
        m_mediaState = MediaPlayerState::Idle;
        Q_EMIT mediaStateChanged();
    }
    if (changed) {
        Q_EMIT connectedChanged();
    }
    if (emitDisconnected) {
        Q_EMIT disconnected(reason);
    }
}

}  // namespace noctara::cast
