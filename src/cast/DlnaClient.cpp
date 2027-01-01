#include "cast/DlnaClient.hpp"

#include "core/Log.hpp"

#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QXmlStreamReader>

#include <algorithm>
#include <cmath>

namespace noctara::cast {

namespace {

constexpr auto kAvTransportService = "urn:schemas-upnp-org:service:AVTransport:1";
constexpr auto kRenderingControlService = "urn:schemas-upnp-org:service:RenderingControl:1";
constexpr int kSoapTimeoutMs = 5'000;
constexpr int kFastPollIntervalMs = 1'500;
constexpr int kPlayingPollIntervalMs = 3'000;
constexpr int kIdlePollIntervalMs = 5'000;
constexpr int kPositionTickMs = 250;
constexpr int kBackgroundPositionTickMs = 1'000;
constexpr int kMaxPollFailures = 4;

QString xmlEscape(const QString& text)
{
    QString out;
    out.reserve(text.size() + 16);
    for (const QChar ch : text) {
        switch (ch.unicode()) {
        case u'&': out.append(QStringLiteral("&amp;")); break;
        case u'<': out.append(QStringLiteral("&lt;")); break;
        case u'>': out.append(QStringLiteral("&gt;")); break;
        case u'"': out.append(QStringLiteral("&quot;")); break;
        case u'\'': out.append(QStringLiteral("&apos;")); break;
        default: out.append(ch); break;
        }
    }
    return out;
}

std::optional<QString> findXmlElementText(const QByteArray& xml, QStringView elementName)
{
    QXmlStreamReader reader(xml);
    while (!reader.atEnd()) {
        if (reader.readNext() == QXmlStreamReader::StartElement && reader.name() == elementName) {
            return reader.readElementText().trimmed();
        }
    }
    return std::nullopt;
}

}  // namespace

QString formatUpnpTime(std::int64_t ms)
{
    const std::int64_t totalSec = std::max<std::int64_t>(0, ms) / 1000;
    const std::int64_t hours = totalSec / 3600;
    const std::int64_t minutes = (totalSec % 3600) / 60;
    const std::int64_t seconds = totalSec % 60;
    return QStringLiteral("%1:%2:%3").arg(hours).arg(minutes, 2, 10, u'0').arg(seconds, 2, 10, u'0');
}

std::int64_t parseUpnpTime(const QString& text)
{
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() || trimmed.compare(u"NOT_IMPLEMENTED", Qt::CaseInsensitive) == 0) {
        return 0;
    }
    const QStringList parts = trimmed.split(u':');
    if (parts.size() != 3) {
        return 0;
    }
    bool okH = false;
    bool okM = false;
    bool okS = false;
    const std::int64_t h = parts.at(0).toLongLong(&okH);
    const std::int64_t m = parts.at(1).toLongLong(&okM);
    const double s = parts.at(2).toDouble(&okS);
    constexpr std::int64_t kMaxHours = 1'000'000;
    constexpr std::int64_t kMaxMinutes = 1'000'000;
    constexpr double kMaxSeconds = 1'000'000.0;
    if (!okH || !okM || !okS || h < 0 || h > kMaxHours || m < 0 || m > kMaxMinutes || !std::isfinite(s) || s < 0.0 ||
        s > kMaxSeconds) {
        return 0;
    }
    return (h * 3600 + m * 60) * 1000 + static_cast<std::int64_t>(std::llround(s * 1000.0));
}

QString buildDidlLiteMetadata(const CastMediaLoad& media, bool rangeSeekable)
{
    const QString mime = media.contentType.isEmpty() ? QStringLiteral("audio/mpeg") : media.contentType;
    // DLNA.ORG_OP=01 advertises byte-range seeking (accepted by LG webOS & Samsung Tizen); 00 for chunked streams.
    const QString dlnaFlags = rangeSeekable
                                  ? QStringLiteral("DLNA.ORG_OP=01;DLNA.ORG_FLAGS=01700000000000000000000000000000")
                                  : QStringLiteral("DLNA.ORG_OP=00;DLNA.ORG_FLAGS=01700000000000000000000000000000");
    const QString protocolInfo = QStringLiteral("http-get:*:%1:%2").arg(mime, dlnaFlags);
    const QString durationAttr =
        media.durationMs > 0 ? QStringLiteral(" duration=\"%1\"").arg(formatUpnpTime(media.durationMs)) : QString();

    QString didl = QStringLiteral("<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
                                  "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
                                  "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">"
                                  "<item id=\"0\" parentID=\"-1\" restricted=\"1\">"
                                  "<dc:title>%1</dc:title>"
                                  "<upnp:class>object.item.audioItem.musicTrack</upnp:class>")
                       .arg(xmlEscape(media.title.isEmpty() ? QStringLiteral("Noctara") : media.title));
    if (!media.artist.isEmpty()) {
        const QString escapedArtist = xmlEscape(media.artist);
        didl += QStringLiteral("<upnp:artist>%1</upnp:artist><dc:creator>%1</dc:creator>").arg(escapedArtist);
    }
    if (!media.coverUrl.isEmpty()) {
        didl += QStringLiteral("<upnp:albumArtURI>%1</upnp:albumArtURI>").arg(xmlEscape(media.coverUrl));
    }
    didl += QStringLiteral("<res protocolInfo=\"%1\"%2>%3</res></item></DIDL-Lite>")
                .arg(xmlEscape(protocolInfo), durationAttr, xmlEscape(media.contentUrl));
    return didl;
}

QByteArray buildSoapEnvelope(const QString& serviceType, const QString& action, const QString& bodyXml)
{
    const QString xml = QStringLiteral("<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                                       "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                                       "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                                       "<s:Body><u:%1 xmlns:u=\"%2\">%3</u:%1></s:Body></s:Envelope>")
                            .arg(action, serviceType, bodyXml);
    return xml.toUtf8();
}

MediaPlayerState parseDlnaTransportState(const QByteArray& soapXml)
{
    const std::optional<QString> state = findXmlElementText(soapXml, u"CurrentTransportState");
    if (!state) {
        return MediaPlayerState::Unknown;
    }
    if (*state == u"PLAYING") {
        return MediaPlayerState::Playing;
    }
    if (*state == u"PAUSED_PLAYBACK" || *state == u"PAUSED_RECORDING") {
        return MediaPlayerState::Paused;
    }
    if (*state == u"TRANSITIONING") {
        return MediaPlayerState::Buffering;
    }
    if (*state == u"STOPPED" || *state == u"NO_MEDIA_PRESENT") {
        return MediaPlayerState::Idle;
    }
    return MediaPlayerState::Unknown;
}

std::optional<DlnaPositionInfo> parseDlnaPositionInfo(const QByteArray& soapXml)
{
    QXmlStreamReader reader(soapXml);
    DlnaPositionInfo info;
    bool foundAny = false;
    while (!reader.atEnd()) {
        if (reader.readNext() == QXmlStreamReader::StartElement) {
            if (reader.name() == u"RelTime") {
                info.relTimeMs = parseUpnpTime(reader.readElementText());
                foundAny = true;
            } else if (reader.name() == u"TrackDuration") {
                const std::int64_t dur = parseUpnpTime(reader.readElementText());
                if (dur > 0) {
                    info.durationMs = dur;
                    info.hasDuration = true;
                }
                foundAny = true;
            }
        }
    }
    if (!foundAny) {
        return std::nullopt;
    }
    return info;
}

std::optional<double> parseDlnaVolume(const QByteArray& soapXml)
{
    const std::optional<QString> text = findXmlElementText(soapXml, u"CurrentVolume");
    if (!text) {
        return std::nullopt;
    }
    bool ok = false;
    const int vol = text->toInt(&ok);
    if (!ok) {
        return std::nullopt;
    }
    return std::clamp(static_cast<double>(vol) / 100.0, 0.0, 1.0);
}

std::optional<bool> parseDlnaMute(const QByteArray& soapXml)
{
    const std::optional<QString> text = findXmlElementText(soapXml, u"CurrentMute");
    if (!text) {
        return std::nullopt;
    }
    return *text == u"1" || text->compare(u"true", Qt::CaseInsensitive) == 0;
}

DlnaClient::DlnaClient(QObject* parent)
    : QObject(parent)
    , m_http(this)
{
    m_http.setProxy(QNetworkProxy::NoProxy);
    m_http.setTransferTimeout(kSoapTimeoutMs);

    m_pollTimer.setTimerType(Qt::CoarseTimer);
    m_pollTimer.setInterval(kFastPollIntervalMs);
    connect(&m_pollTimer, &QTimer::timeout, this, &DlnaClient::pollStatus);

    m_positionTick.setTimerType(Qt::CoarseTimer);
    m_positionTick.setInterval(kPositionTickMs);
    connect(&m_positionTick, &QTimer::timeout, this, [this] {
        if (m_connected && m_mediaState == MediaPlayerState::Playing) {
            Q_EMIT positionChanged();
        }
    });
}

DlnaClient::~DlnaClient()
{
    disconnectFromDevice(false);
}

void DlnaClient::connectToDevice(const CastDevice& device)
{
    disconnectFromDevice(false);
    if (!device.avTransportUrl.isValid()) {
        Q_EMIT disconnected(QStringLiteral("Missing UPnP AVTransport URL"));
        return;
    }
    ++m_sessionSerial;
    const std::uint64_t serial = m_sessionSerial;
    m_device = device;
    m_connecting = true;
    m_connected = false;
    m_consecutivePollFailures = 0;
    Q_EMIT connectedChanged();

    qCInfo(lcCast) << "connecting to DLNA renderer" << device.name << "at" << device.avTransportUrl.toString();
    sendSoap(device.avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("GetTransportInfo"),
             QStringLiteral("<InstanceID>0</InstanceID>"),
             [this, serial](bool ok, const QByteArray& body, const QString& err) {
                 if (serial != m_sessionSerial) {
                     return;
                 }
                 if (!ok) {
                     qCWarning(lcCast) << "DLNA connect probe failed:" << err;
                     cleanup(err, true);
                     return;
                 }
                 m_connecting = false;
                 m_connected = true;
                 setMediaState(parseDlnaTransportState(body));
                 m_pollTimer.start();
                 pollVolume();
                 qCInfo(lcCast) << "DLNA session ready with" << (m_device ? m_device->name : QStringLiteral("device"));
                 Q_EMIT connectedChanged();
             });
}

void DlnaClient::disconnectFromDevice(bool stopPlayback)
{
    if (stopPlayback && m_connected && m_device && m_device->avTransportUrl.isValid()) {
        sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("Stop"),
                 QStringLiteral("<InstanceID>0</InstanceID>"));
    }
    const bool wasActive = m_connected || m_connecting;
    cleanup({}, wasActive);
}

std::int64_t DlnaClient::positionMs() const noexcept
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

void DlnaClient::loadMedia(const CastMediaLoad& media, bool rangeSeekable)
{
    if (!m_connected || !m_device || !m_device->avTransportUrl.isValid()) {
        Q_EMIT loadFailed(QStringLiteral("Not connected to DLNA renderer"));
        return;
    }
    ++m_loadSerial;
    const std::uint64_t loadSerial = m_loadSerial;
    m_expectingEnd = false;
    m_reportedPositionMs = std::max<std::int64_t>(0, media.startMs);
    m_pendingStartSeekMs = (rangeSeekable && media.startMs > 0) ? media.startMs : 0;
    m_durationMs = std::max<std::int64_t>(0, media.durationMs);
    m_positionClock.invalidate();
    m_positionTick.stop();
    setMediaState(MediaPlayerState::Buffering);

    qCInfo(lcCast) << "loading track on DLNA renderer:" << media.title << "type=" << media.contentType
                   << "url=" << redactForLog(media.contentUrl);
    setTransportUri(media, rangeSeekable, loadSerial, true);
}

void DlnaClient::setTransportUri(const CastMediaLoad& media, bool rangeSeekable, std::uint64_t loadSerial,
                                 bool allowStopRetry)
{
    if (!m_connected || !m_device) {
        return;
    }
    const QString didl = buildDidlLiteMetadata(media, rangeSeekable);
    const QString body = QStringLiteral("<InstanceID>0</InstanceID>"
                                        "<CurrentURI>%1</CurrentURI>"
                                        "<CurrentURIMetaData>%2</CurrentURIMetaData>")
                             .arg(xmlEscape(media.contentUrl), xmlEscape(didl));
    const std::uint64_t sessionSerial = m_sessionSerial;

    sendSoap(
        m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("SetAVTransportURI"), body,
        [this, media, rangeSeekable, loadSerial, sessionSerial, allowStopRetry](bool ok, const QByteArray&,
                                                                                const QString& err) {
            if (sessionSerial != m_sessionSerial || loadSerial != m_loadSerial || !m_device) {
                return;
            }
            if (!ok) {
                if (allowStopRetry) {
                    // Some LG webOS renderers require Stop before SetAVTransportURI when switching tracks.
                    sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("Stop"),
                             QStringLiteral("<InstanceID>0</InstanceID>"),
                             [this, media, rangeSeekable, loadSerial, sessionSerial](bool, const QByteArray&,
                                                                                     const QString&) {
                                 if (sessionSerial == m_sessionSerial && loadSerial == m_loadSerial) {
                                     setTransportUri(media, rangeSeekable, loadSerial, false);
                                 }
                             });
                    return;
                }
                qCWarning(lcCast) << "DLNA SetAVTransportURI failed:" << err;
                setMediaState(MediaPlayerState::Idle);
                Q_EMIT loadFailed(err);
                return;
            }
            if (media.autoplay) {
                sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("Play"),
                         QStringLiteral("<InstanceID>0</InstanceID><Speed>1</Speed>"),
                         [this, loadSerial, sessionSerial](bool playOk, const QByteArray&, const QString& playErr) {
                             if (sessionSerial != m_sessionSerial || loadSerial != m_loadSerial) {
                                 return;
                             }
                             if (!playOk) {
                                 qCWarning(lcCast) << "DLNA Play failed:" << playErr;
                                 setMediaState(MediaPlayerState::Idle);
                                 Q_EMIT loadFailed(playErr);
                                 return;
                             }
                             m_expectingEnd = true;
                             m_positionClock.restart();
                             m_positionTick.start();
                             setMediaState(MediaPlayerState::Playing);
                             if (m_pendingStartSeekMs > 0) {
                                 const std::int64_t target = m_pendingStartSeekMs;
                                 m_pendingStartSeekMs = 0;
                                 seek(target);
                             }
                         });
            } else {
                setMediaState(MediaPlayerState::Paused);
            }
        });
}

void DlnaClient::play()
{
    if (!m_connected || !m_device) {
        return;
    }
    const std::uint64_t serial = m_sessionSerial;
    sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("Play"),
             QStringLiteral("<InstanceID>0</InstanceID><Speed>1</Speed>"),
             [this, serial](bool ok, const QByteArray&, const QString&) {
                 if (serial == m_sessionSerial && ok) {
                     m_expectingEnd = true;
                     m_positionClock.restart();
                     m_positionTick.start();
                     setMediaState(MediaPlayerState::Playing);
                 }
             });
}

void DlnaClient::pause()
{
    if (!m_connected || !m_device) {
        return;
    }
    const std::uint64_t serial = m_sessionSerial;
    sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("Pause"),
             QStringLiteral("<InstanceID>0</InstanceID>"), [this, serial](bool ok, const QByteArray&, const QString&) {
                 if (serial == m_sessionSerial && ok) {
                     m_reportedPositionMs = positionMs();
                     m_positionClock.invalidate();
                     m_positionTick.stop();
                     setMediaState(MediaPlayerState::Paused);
                 }
             });
}

void DlnaClient::seek(std::int64_t positionMs)
{
    if (!m_connected || !m_device) {
        return;
    }
    const std::int64_t target = std::max<std::int64_t>(0, positionMs);
    m_reportedPositionMs = target;
    if (m_mediaState == MediaPlayerState::Playing) {
        m_positionClock.restart();
    }
    const QString body = QStringLiteral("<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>%1</Target>")
                             .arg(formatUpnpTime(target));
    sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("Seek"), body);
    Q_EMIT positionChanged();
}

void DlnaClient::stopMedia()
{
    ++m_loadSerial;
    m_expectingEnd = false;
    m_pendingStartSeekMs = 0;
    m_positionClock.invalidate();
    m_positionTick.stop();
    if (m_connected && m_device) {
        sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("Stop"),
                 QStringLiteral("<InstanceID>0</InstanceID>"));
    }
    setMediaState(MediaPlayerState::Idle);
}

void DlnaClient::setVolume(double level)
{
    if (!m_connected || !m_device || !m_device->renderingControlUrl.isValid()) {
        return;
    }
    const QUrl controlUrl = m_device->renderingControlUrl;
    const double clamped = std::clamp(level, 0.0, 1.0);
    const int pct = static_cast<int>(std::llround(clamped * 100.0));
    m_deviceVolume = clamped;
    if (pct > 0 && m_deviceMuted) {
        m_deviceMuted = false;
        sendSoap(controlUrl, QString::fromLatin1(kRenderingControlService), QStringLiteral("SetMute"),
                 QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredMute>0</DesiredMute>"));
    }
    sendSoap(controlUrl, QString::fromLatin1(kRenderingControlService), QStringLiteral("SetVolume"),
             QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>%1</DesiredVolume>")
                 .arg(pct));
    Q_EMIT deviceVolumeChanged();
}

void DlnaClient::setMuted(bool muted)
{
    if (!m_connected || !m_device || !m_device->renderingControlUrl.isValid()) {
        return;
    }
    m_deviceMuted = muted;
    sendSoap(m_device->renderingControlUrl, QString::fromLatin1(kRenderingControlService), QStringLiteral("SetMute"),
             QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredMute>%1</DesiredMute>")
                 .arg(muted ? 1 : 0));
    Q_EMIT deviceVolumeChanged();
}

void DlnaClient::setUiVisible(bool visible)
{
    if (m_uiVisible == visible) {
        return;
    }
    m_uiVisible = visible;
    updateTimers();
    if (m_uiVisible && m_connected && m_mediaState == MediaPlayerState::Playing) {
        Q_EMIT positionChanged();
    }
}

void DlnaClient::updateTimers()
{
    const int posInterval = m_uiVisible ? kPositionTickMs : kBackgroundPositionTickMs;
    const Qt::TimerType posType = m_uiVisible ? Qt::CoarseTimer : Qt::VeryCoarseTimer;
    if (m_positionTick.timerType() != posType) {
        m_positionTick.setTimerType(posType);
    }
    if (m_positionTick.interval() != posInterval) {
        m_positionTick.setInterval(posInterval);
    }

    int pollInterval = kIdlePollIntervalMs;
    Qt::TimerType pollType = Qt::VeryCoarseTimer;
    if (m_mediaState == MediaPlayerState::Buffering) {
        pollInterval = kFastPollIntervalMs;
        pollType = Qt::CoarseTimer;
    } else if (m_mediaState == MediaPlayerState::Playing) {
        const bool nearEnd = m_durationMs > 0 && (m_durationMs - positionMs()) <= 15'000;
        pollInterval = nearEnd ? kFastPollIntervalMs : kPlayingPollIntervalMs;
        pollType = Qt::CoarseTimer;
    }
    if (m_pollTimer.timerType() != pollType) {
        m_pollTimer.setTimerType(pollType);
    }
    if (m_pollTimer.interval() != pollInterval) {
        m_pollTimer.setInterval(pollInterval);
    }
}

void DlnaClient::sendSoap(const QUrl& controlUrl, const QString& serviceType, const QString& action,
                          const QString& bodyXml, SoapCallback done)
{
    if (!controlUrl.isValid()) {
        if (done) {
            done(false, {}, QStringLiteral("Invalid control URL"));
        }
        return;
    }
    QNetworkRequest req(controlUrl);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("text/xml; charset=\"utf-8\""));
    req.setRawHeader("SOAPACTION", QStringLiteral("\"%1#%2\"").arg(serviceType, action).toUtf8());
    const QByteArray payload = buildSoapEnvelope(serviceType, action, bodyXml);
    QNetworkReply* reply = m_http.post(req, payload);
    connect(reply, &QNetworkReply::finished, this, [reply, done = std::move(done)] {
        const QByteArray body = reply->readAll();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool ok = reply->error() == QNetworkReply::NoError && status >= 200 && status < 300;
        const QString err =
            ok ? QString() : (status > 0 ? QStringLiteral("HTTP %1").arg(status) : reply->errorString());
        reply->deleteLater();
        if (done) {
            done(ok, body, err);
        }
    });
}

void DlnaClient::pollStatus()
{
    if (!m_connected || !m_device || m_pollInFlight) {
        return;
    }
    m_pollInFlight = true;
    const std::uint64_t serial = m_sessionSerial;
    const std::uint64_t loadSerial = m_loadSerial;

    sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService), QStringLiteral("GetTransportInfo"),
             QStringLiteral("<InstanceID>0</InstanceID>"),
             [this, serial, loadSerial](bool ok, const QByteArray& body, const QString& err) {
                 m_pollInFlight = false;
                 if (serial != m_sessionSerial || !m_connected || !m_device) {
                     return;
                 }
                 if (!ok) {
                     if (++m_consecutivePollFailures >= kMaxPollFailures) {
                         qCWarning(lcCast) << "DLNA renderer stopped answering:" << err;
                         cleanup(err, true);
                     }
                     return;
                 }
                 m_consecutivePollFailures = 0;
                 const MediaPlayerState state = parseDlnaTransportState(body);
                 if (state == MediaPlayerState::Playing) {
                     m_expectingEnd = true;
                     if (!m_positionTick.isActive()) {
                         m_positionClock.restart();
                         m_positionTick.start();
                     }
                     setMediaState(MediaPlayerState::Playing);
                 } else if (state == MediaPlayerState::Paused) {
                     m_positionClock.invalidate();
                     m_positionTick.stop();
                     setMediaState(MediaPlayerState::Paused);
                 } else if (state == MediaPlayerState::Buffering) {
                     m_positionClock.invalidate();
                     m_positionTick.stop();
                     setMediaState(MediaPlayerState::Buffering);
                 } else if (state == MediaPlayerState::Idle) {
                     m_positionClock.invalidate();
                     m_positionTick.stop();
                     setMediaState(MediaPlayerState::Idle);
                     if (m_expectingEnd && loadSerial == m_loadSerial) {
                         m_expectingEnd = false;
                         Q_EMIT mediaEnded();
                         return;
                     }
                 }

                 // Skip GetPositionInfo while paused: playback position does not advance on pause.
                 if (state == MediaPlayerState::Playing) {
                     sendSoap(m_device->avTransportUrl, QString::fromLatin1(kAvTransportService),
                              QStringLiteral("GetPositionInfo"), QStringLiteral("<InstanceID>0</InstanceID>"),
                              [this, serial, loadSerial](bool posOk, const QByteArray& posBody, const QString&) {
                                  if (!posOk || serial != m_sessionSerial || loadSerial != m_loadSerial) {
                                      return;
                                  }
                                  if (const std::optional<DlnaPositionInfo> pos = parseDlnaPositionInfo(posBody)) {
                                      m_reportedPositionMs = pos->relTimeMs;
                                      if (m_mediaState == MediaPlayerState::Playing) {
                                          m_positionClock.restart();
                                      }
                                      if (pos->hasDuration && pos->durationMs != m_durationMs) {
                                          m_durationMs = pos->durationMs;
                                          Q_EMIT durationChanged(m_durationMs);
                                      }
                                      updateTimers();
                                      Q_EMIT positionChanged();
                                  }
                              });
                 }
                 updateTimers();
             });
}

void DlnaClient::pollVolume()
{
    if (!m_connected || !m_device || !m_device->renderingControlUrl.isValid()) {
        return;
    }
    const QUrl controlUrl = m_device->renderingControlUrl;
    const std::uint64_t serial = m_sessionSerial;
    sendSoap(controlUrl, QString::fromLatin1(kRenderingControlService), QStringLiteral("GetVolume"),
             QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel>"),
             [this, serial](bool ok, const QByteArray& body, const QString&) {
                 if (!ok || serial != m_sessionSerial) {
                     return;
                 }
                 if (const std::optional<double> vol = parseDlnaVolume(body)) {
                     if (!qFuzzyCompare(m_deviceVolume + 1.0, *vol + 1.0)) {
                         m_deviceVolume = *vol;
                         Q_EMIT deviceVolumeChanged();
                     }
                 }
             });
    sendSoap(controlUrl, QString::fromLatin1(kRenderingControlService), QStringLiteral("GetMute"),
             QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel>"),
             [this, serial](bool ok, const QByteArray& body, const QString&) {
                 if (!ok || serial != m_sessionSerial) {
                     return;
                 }
                 if (const std::optional<bool> muted = parseDlnaMute(body)) {
                     if (m_deviceMuted != *muted) {
                         m_deviceMuted = *muted;
                         Q_EMIT deviceVolumeChanged();
                     }
                 }
             });
}

void DlnaClient::setMediaState(MediaPlayerState state)
{
    if (m_mediaState == state) {
        return;
    }
    m_mediaState = state;
    updateTimers();
    Q_EMIT mediaStateChanged();
}

void DlnaClient::cleanup(const QString& reason, bool emitDisconnected)
{
    ++m_sessionSerial;
    ++m_loadSerial;
    m_pollTimer.stop();
    m_positionTick.stop();
    m_positionClock.invalidate();
    m_pollInFlight = false;
    m_expectingEnd = false;
    m_pendingStartSeekMs = 0;

    const bool changed = m_connected || m_connecting;
    m_connected = false;
    m_connecting = false;
    setMediaState(MediaPlayerState::Idle);
    if (changed) {
        Q_EMIT connectedChanged();
    }
    if (emitDisconnected) {
        Q_EMIT disconnected(reason);
    }
}

}  // namespace noctara::cast
