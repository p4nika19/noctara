#include "cast/CastBackend.hpp"

#include "api/Endpoints.hpp"

#include "core/Handoff.hpp"
#include "core/Log.hpp"
#include "settings/Keys.hpp"

#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <cmath>

namespace noctara::cast {

namespace {

QString directMimeFor(const cache::TrackInfo& info)
{
    if (info.protocol == cache::StreamProtocol::Hls) {
        return QStringLiteral("application/x-mpegurl");
    }
    if (info.mimeType.startsWith(u"audio/", Qt::CaseInsensitive)) {
        return info.mimeType.section(u';', 0, 0).trimmed();
    }
    if (info.key.preset.contains(u"mp3", Qt::CaseInsensitive) || info.codec == u"mp3") {
        return QStringLiteral("audio/mpeg");
    }
    if (info.key.preset.contains(u"aac", Qt::CaseInsensitive) || info.codec == u"aac") {
        return QStringLiteral("audio/mp4");
    }
    return QStringLiteral("audio/mpeg");
}

bool supportsDirectCast(const cache::TrackInfo& info, bool dlna)
{
    // Progressive MP3/AAC works directly on both Google Cast and DLNA; DLNA renderers (such as LG webOS)
    // generally reject HLS playlists, so HLS always goes through the local bridge for DLNA.
    if (info.protocol == cache::StreamProtocol::Progressive) {
        return true;
    }
    if (dlna) {
        return false;
    }
    return info.key.preset.contains(u"aac", Qt::CaseInsensitive) ||
           info.key.preset.contains(u"mp3", Qt::CaseInsensitive) || info.codec == u"aac" || info.codec == u"mp3";
}

}  // namespace

CastBackend::CastBackend(settings::SettingsStore& settings, cache::AudioCache& cache, CastClient& client,
                         DlnaClient& dlnaClient, CastMediaServer& mediaServer, api::LocalSourceStore* localSources,
                         QObject* parent)
    : IPlaybackBackend(parent)
    , m_settings(settings)
    , m_cache(cache)
    , m_client(client)
    , m_dlnaClient(dlnaClient)
    , m_mediaServer(mediaServer)
    , m_localSources(localSources)
{
    connect(&m_client, &CastClient::mediaStateChanged, this, [this] {
        if (!isDlnaActive()) {
            onClientMediaStateChanged(m_client.mediaState());
        }
    });
    connect(&m_client, &CastClient::positionChanged, this, [this] {
        if (!isDlnaActive()) {
            Q_EMIT positionChanged();
        }
    });
    connect(&m_client, &CastClient::durationChanged, this, [this](std::int64_t ms) {
        if (!isDlnaActive() && m_source && ms > 0) {
            Q_EMIT durationKnown(ms);
        }
    });
    connect(&m_client, &CastClient::mediaEnded, this, [this] {
        if (isDlnaActive() || !m_source) {
            return;
        }
        setBuffering(false);
        setState(media::BackendState::Ended);
        Q_EMIT ended();
    });
    connect(&m_client, &CastClient::loadFailed, this, [this](const QString& reason, bool drm) {
        if (!isDlnaActive()) {
            onClientLoadFailed(reason, drm);
        }
    });

    connect(&m_dlnaClient, &DlnaClient::mediaStateChanged, this, [this] {
        if (isDlnaActive()) {
            onClientMediaStateChanged(m_dlnaClient.mediaState());
        }
    });
    connect(&m_dlnaClient, &DlnaClient::positionChanged, this, [this] {
        if (isDlnaActive()) {
            Q_EMIT positionChanged();
        }
    });
    connect(&m_dlnaClient, &DlnaClient::durationChanged, this, [this](std::int64_t ms) {
        if (isDlnaActive() && m_source && ms > 0) {
            Q_EMIT durationKnown(ms);
        }
    });
    connect(&m_dlnaClient, &DlnaClient::mediaEnded, this, [this] {
        if (!isDlnaActive() || !m_source) {
            return;
        }
        setBuffering(false);
        setState(media::BackendState::Ended);
        Q_EMIT ended();
    });
    connect(&m_dlnaClient, &DlnaClient::loadFailed, this, [this](const QString& reason) {
        if (isDlnaActive()) {
            onClientLoadFailed(reason, false);
        }
    });
}

bool CastBackend::isAnyConnected() const noexcept
{
    return (m_client.connected() && m_client.device().has_value()) ||
           (m_dlnaClient.connected() && m_dlnaClient.device().has_value());
}

bool CastBackend::isDlnaActive() const noexcept
{
    return m_dlnaClient.connected() && !m_client.connected();
}

std::optional<QHostAddress> CastBackend::activePeerAddress() const
{
    if (isDlnaActive() && m_dlnaClient.device()) {
        return m_dlnaClient.device()->address;
    }
    if (m_client.connected() && m_client.device()) {
        return m_client.device()->address;
    }
    return std::nullopt;
}

void CastBackend::load(const media::PlaybackSource& source, std::int64_t startMs, bool paused)
{
    ++m_serial;
    m_source = source;
    m_activeReader.reset();
    m_wantPlay = !paused;
    m_rangeSeekable = true;
    m_streamOffsetMs = 0;
    m_pendingSeekMs = std::max<std::int64_t>(0, startMs);
    m_loadingDrm = source.info.drm;
    m_drmTriedRelay = false;
    m_drmTriedDirect = false;

    if (!isAnyConnected()) {
        setState(media::BackendState::Failed);
        Q_EMIT failed({ErrorCode::CastConnectionFailed, "not connected to a Cast device"});
        return;
    }

    setState(media::BackendState::Loading);
    setBuffering(true);

    const std::uint64_t serial = m_serial;
    if (!source.localFile.isEmpty()) {
        loadLocalFile(source, m_pendingSeekMs, paused, serial);
        return;
    }
    const QString delivery = m_settings.stringValue(settings::keys::CastDelivery);
    if (source.info.drm) {
        if (isDlnaActive()) {
            // DLNA / UPnP does not support Widevine DRM; hand off smoothly to the local player.
            setBuffering(false);
            Q_EMIT drmFallbackRequested(QStringLiteral("DLNA does not support Widevine DRM"));
            return;
        }
        const bool useRelay = delivery != u"direct" && m_mediaServer.hasTransport();
        loadProtectedDrm(source, m_pendingSeekMs, paused, serial, useRelay);
        return;
    }
    if (delivery == u"direct" && supportsDirectCast(source.info, isDlnaActive()) && source.urls) {
        loadRegularDirect(source, m_pendingSeekMs, paused, serial);
        return;
    }
    loadRegularBridge(source, m_pendingSeekMs, paused, serial);
}

void CastBackend::setNext(const std::optional<media::PlaybackSource>& /*source*/)
{
    // Cast tracks advance cleanly via onEnded() in PlaybackController; no gapless crossfade on remote Cast.
}

void CastBackend::play()
{
    m_wantPlay = true;
    if (isDlnaActive()) {
        m_dlnaClient.play();
    } else if (m_client.connected()) {
        m_client.play();
    }
}

void CastBackend::pause()
{
    m_wantPlay = false;
    if (isDlnaActive()) {
        m_dlnaClient.pause();
    } else if (m_client.connected()) {
        m_client.pause();
    }
}

void CastBackend::stop()
{
    ++m_serial;
    m_source.reset();
    m_activeReader.reset();
    m_wantPlay = false;
    m_loadingDrm = false;
    m_drmTriedRelay = false;
    m_drmTriedDirect = false;
    m_streamOffsetMs = 0;
    m_pendingSeekMs = 0;
    m_mediaServer.clearMedia();
    if (m_client.connected()) {
        m_client.stopMedia();
    }
    if (m_dlnaClient.connected()) {
        m_dlnaClient.stopMedia();
    }
    setBuffering(false);
    setState(media::BackendState::Idle);
}

void CastBackend::seek(std::int64_t ms)
{
    if (!m_source || !isAnyConnected()) {
        return;
    }
    const std::int64_t target = std::max<std::int64_t>(0, ms);
    if (m_rangeSeekable) {
        if (isDlnaActive()) {
            m_dlnaClient.seek(target);
        } else {
            m_client.seek(target);
        }
        return;
    }
    // Non-range-seekable transcoded stream (e.g. SoundCloud HLS -> WAV): reload from the exact target segment.
    const media::PlaybackSource src = *m_source;
    const bool paused = !m_wantPlay && m_state != media::BackendState::Playing;
    load(src, target, paused);
}

void CastBackend::setGain(double /*gain*/)
{
    // Cast hardware volume is controlled separately via CastClient::setVolume() / CastService so local
    // volume curve and desktop gain do not clobber the TV's physical volume unexpectedly.
}

void CastBackend::setCrossfade(std::int64_t /*ms*/) {}

void CastBackend::setUiVisible(bool visible)
{
    m_client.setUiVisible(visible);
    m_dlnaClient.setUiVisible(visible);
}

std::int64_t CastBackend::position() const
{
    const MediaPlayerState remoteState = isDlnaActive() ? m_dlnaClient.mediaState() : m_client.mediaState();
    if (m_state == media::BackendState::Loading && remoteState == MediaPlayerState::Idle) {
        return m_pendingSeekMs;
    }
    const std::int64_t remotePos = isDlnaActive() ? m_dlnaClient.positionMs() : m_client.positionMs();
    return m_streamOffsetMs + remotePos;
}

void CastBackend::loadLocalFile(const media::PlaybackSource& source, std::int64_t startMs, bool paused,
                                std::uint64_t serial)
{
    const std::optional<QHostAddress> peer = activePeerAddress();
    if (serial != m_serial || !peer) {
        return;
    }
    const auto port =
        static_cast<std::uint16_t>(std::clamp<qint64>(m_settings.intValue(settings::keys::CastPort), 0, 65535));
    if (Result<std::uint16_t> started = m_mediaServer.start(port); !started) {
        setBuffering(false);
        setState(media::BackendState::Failed);
        Q_EMIT failed(started.error());
        return;
    }
    Result<PublishedMedia> pub = m_mediaServer.publishLocalFile(source.localFile, *peer);
    if (!pub) {
        setBuffering(false);
        setState(media::BackendState::Failed);
        Q_EMIT failed(pub.error());
        return;
    }
    m_rangeSeekable = pub->rangeSeekable;
    m_streamOffsetMs = pub->rangeSeekable ? 0 : startMs;

    CastMediaLoad media;
    media.contentId = source.info.key.trackId;
    media.contentUrl = pub->url.toString();
    media.contentType = pub->contentType;
    media.title = source.info.title;
    media.artist = source.info.artist;
    media.coverUrl = resolveCoverUrl(source, *peer, true);
    media.durationMs = source.info.durationMs;
    media.startMs = pub->rangeSeekable ? startMs : 0;
    media.autoplay = !paused;
    sendToClient(media, receiverAppId(false));
}

void CastBackend::loadRegularBridge(const media::PlaybackSource& source, std::int64_t startMs, bool paused,
                                    std::uint64_t serial)
{
    if (!source.urls) {
        setBuffering(false);
        setState(media::BackendState::Failed);
        Q_EMIT failed({ErrorCode::NotPlayable, "track has no stream URL provider"});
        return;
    }
    const auto port =
        static_cast<std::uint16_t>(std::clamp<qint64>(m_settings.intValue(settings::keys::CastPort), 0, 65535));
    if (Result<std::uint16_t> started = m_mediaServer.start(port); !started) {
        setBuffering(false);
        setState(media::BackendState::Failed);
        Q_EMIT failed(started.error());
        return;
    }

    m_cache.open(source.info, source.urls, this,
                 [this, source, startMs, paused, serial](Result<cache::AudioReaderPtr> reader) {
                     if (serial != m_serial) {
                         return;
                     }
                     if (!reader) {
                         setBuffering(false);
                         setState(media::BackendState::Failed);
                         Q_EMIT failed(reader.error());
                         return;
                     }
                     const std::optional<QHostAddress> peer = activePeerAddress();
                     if (!peer) {
                         setBuffering(false);
                         setState(media::BackendState::Failed);
                         Q_EMIT failed({ErrorCode::CastConnectionFailed, "Cast device disconnected while opening"});
                         return;
                     }
                     m_activeReader = *reader;
                     Result<PublishedMedia> pub = m_mediaServer.publishCacheReader(m_activeReader, *peer, startMs);
                     if (!pub) {
                         setBuffering(false);
                         setState(media::BackendState::Failed);
                         Q_EMIT failed(pub.error());
                         return;
                     }
                     m_rangeSeekable = pub->rangeSeekable;
                     m_streamOffsetMs = pub->rangeSeekable ? 0 : startMs;

                     CastMediaLoad media;
                     media.contentId = source.info.key.trackId;
                     media.contentUrl = pub->url.toString();
                     media.contentType = pub->contentType;
                     media.title = source.info.title;
                     media.artist = source.info.artist;
                     media.coverUrl = resolveCoverUrl(source, *peer, true);
                     media.durationMs = source.info.durationMs;
                     media.startMs = pub->rangeSeekable ? startMs : 0;
                     media.autoplay = !paused;
                     sendToClient(media, receiverAppId(false));
                 });
}

void CastBackend::loadRegularDirect(const media::PlaybackSource& source, std::int64_t startMs, bool paused,
                                    std::uint64_t serial)
{
    source.urls(false, [this, source, startMs, paused, serial](Result<QUrl> url) {
        // UrlProvider may invoke its callback on the API/network thread; hop back to the backend's thread.
        handoff::post(this, [this, source, startMs, paused, serial, url = std::move(url)] {
            if (serial != m_serial) {
                return;
            }
            if (!url || !url->isValid()) {
                qCInfo(lcCast) << "direct stream URL resolution failed, falling back to local bridge";
                loadRegularBridge(source, startMs, paused, serial);
                return;
            }
            const std::optional<QHostAddress> peer = activePeerAddress();
            if (!peer) {
                setBuffering(false);
                setState(media::BackendState::Failed);
                Q_EMIT failed({ErrorCode::CastConnectionFailed, "Cast device disconnected"});
                return;
            }
            m_rangeSeekable = true;
            m_streamOffsetMs = 0;

            CastMediaLoad media;
            media.contentId = source.info.key.trackId;
            media.contentUrl = url->toString();
            media.contentType = directMimeFor(source.info);
            media.title = source.info.title;
            media.artist = source.info.artist;
            media.coverUrl = resolveCoverUrl(source, *peer, false);
            media.durationMs = source.info.durationMs;
            media.startMs = startMs;
            media.autoplay = !paused;
            media.hlsFmp4 =
                source.info.protocol == cache::StreamProtocol::Hls &&
                (source.info.key.preset.contains(u"aac", Qt::CaseInsensitive) || source.info.codec == u"aac");
            sendToClient(media, receiverAppId(false));
        });
    });
}

void CastBackend::loadProtectedDrm(const media::PlaybackSource& source, std::int64_t startMs, bool paused,
                                   std::uint64_t serial, bool useRelay)
{
    if (!source.protectedStream) {
        Q_EMIT drmFallbackRequested(QStringLiteral("No protected stream resolver"));
        return;
    }
    if (useRelay) {
        m_drmTriedRelay = true;
    } else {
        m_drmTriedDirect = true;
    }
    // Resolve a fresh short-lived ctr-encrypted-hls playlist + license_token; never cached or stored.
    source.protectedStream(this, [this, source, startMs, paused, serial,
                                  useRelay](Result<api::ProtectedStream> stream) {
        if (serial != m_serial) {
            return;
        }
        if (!stream) {
            qCWarning(lcCast) << "protected stream resolution for Cast failed:"
                              << QString::fromStdString(stream.error().describe());
            Q_EMIT drmFallbackRequested(QString::fromStdString(stream.error().describe()));
            return;
        }
        if (!m_client.connected() || !m_client.device()) {
            setBuffering(false);
            setState(media::BackendState::Failed);
            Q_EMIT failed({ErrorCode::CastConnectionFailed, "Cast device disconnected"});
            return;
        }
        const QHostAddress peer = m_client.device()->address;
        QUrl license = api::endpoints::widevineLicense();
        QUrlQuery query(license);
        query.addQueryItem(QStringLiteral("license_token"),
                           QString::fromUtf8(QUrl::toPercentEncoding(stream->licenseToken)));
        license.setQuery(query);

        QString contentUrl = stream->url.toString();
        QString licenseUrl = license.toString();
        bool proxied = false;
        if (useRelay && m_mediaServer.hasTransport()) {
            const auto port =
                static_cast<std::uint16_t>(std::clamp<qint64>(m_settings.intValue(settings::keys::CastPort), 0, 65535));
            const Result<std::uint16_t> started = m_mediaServer.start(port);
            if (!started) {
                qCWarning(lcCast) << "Cast DRM relay server start failed:"
                                  << QString::fromStdString(started.error().describe());
            } else if (const Result<PublishedDrmMedia> pub = m_mediaServer.publishDrmRelay(stream->url, license, peer);
                       pub) {
                contentUrl = pub->playlistUrl.toString();
                licenseUrl = pub->licenseUrl.toString();
                proxied = true;
            } else {
                qCWarning(lcCast) << "Cast DRM relay publish failed:" << QString::fromStdString(pub.error().describe());
            }
            if (!proxied) {
                if (!m_drmTriedDirect) {
                    m_drmTriedDirect = true;
                } else {
                    setBuffering(false);
                    Q_EMIT drmFallbackRequested(QStringLiteral("Cast DRM relay unavailable"));
                    return;
                }
            }
        } else {
            m_mediaServer.clearMedia();
        }

        m_rangeSeekable = true;
        m_streamOffsetMs = 0;

        CastMediaLoad media;
        media.contentId = source.info.key.trackId;
        media.contentUrl = contentUrl;
        media.contentType = QStringLiteral("application/x-mpegurl");
        media.title = source.info.title;
        media.artist = source.info.artist;
        media.coverUrl = resolveCoverUrl(source, peer, proxied);
        media.durationMs = source.info.durationMs;
        media.startMs = startMs;
        media.autoplay = !paused;
        media.hlsFmp4 = true;
        media.drm = CastDrmConfig{.licenseUrl = licenseUrl};

        qCInfo(lcCast) << "casting protected track" << (proxied ? "via local DRM proxy relay" : "directly")
                       << "to Widevine receiver" << receiverAppId(true);
        sendToClient(media, receiverAppId(true));
    });
}

void CastBackend::sendToClient(const CastMediaLoad& load, const QString& appId)
{
    if (isDlnaActive()) {
        m_dlnaClient.loadMedia(load, m_rangeSeekable);
        return;
    }
    m_client.loadMedia(load, appId);
}

QString CastBackend::resolveCoverUrl(const media::PlaybackSource& source, const QHostAddress& peer,
                                     bool proxyRemote) const
{
    const QUrl cover = source.info.artworkUrl;
    if (!cover.isValid()) {
        return {};
    }
    if (cover.scheme() == u"https" || cover.scheme() == u"http") {
        if (proxyRemote && m_mediaServer.hasTransport()) {
            const auto port =
                static_cast<std::uint16_t>(std::clamp<qint64>(m_settings.intValue(settings::keys::CastPort), 0, 65535));
            if (m_mediaServer.running() || m_mediaServer.start(port)) {
                if (const QUrl proxied = m_mediaServer.publishRemoteCover(cover, peer); proxied.isValid()) {
                    return proxied.toString();
                }
            }
        }
        return cover.toString();
    }
    if (cover.isLocalFile() && m_localSources != nullptr) {
        const QString localPath = cover.toLocalFile();
        if (m_localSources->ownsCoverFile(localPath)) {
            const auto port =
                static_cast<std::uint16_t>(std::clamp<qint64>(m_settings.intValue(settings::keys::CastPort), 0, 65535));
            if (m_mediaServer.running() || m_mediaServer.start(port)) {
                return m_mediaServer.publishCoverFile(localPath, peer).toString();
            }
        }
    }
    return {};
}

QString CastBackend::receiverAppId(bool drm) const
{
    QString custom = m_settings.stringValue(settings::keys::CastReceiverAppId).trimmed().toUpper();
    if (custom.size() == 8) {
        return custom;
    }
    return drm ? QString::fromLatin1(kDrmReceiverAppId) : QString::fromLatin1(kDefaultReceiverAppId);
}

void CastBackend::setState(media::BackendState state)
{
    if (m_state == state) {
        return;
    }
    m_state = state;
    Q_EMIT stateChanged();
}

void CastBackend::setBuffering(bool buffering)
{
    if (m_buffering == buffering) {
        return;
    }
    m_buffering = buffering;
    Q_EMIT bufferingChanged();
}

void CastBackend::onClientMediaStateChanged(MediaPlayerState state)
{
    if (!m_source) {
        return;
    }
    switch (state) {
    case MediaPlayerState::Playing:
        setBuffering(false);
        setState(media::BackendState::Playing);
        break;
    case MediaPlayerState::Paused:
        setBuffering(false);
        setState(media::BackendState::Paused);
        break;
    case MediaPlayerState::Buffering:
        setBuffering(true);
        if (m_state != media::BackendState::Playing && m_state != media::BackendState::Paused) {
            setState(media::BackendState::Loading);
        }
        break;
    case MediaPlayerState::Idle:
    case MediaPlayerState::Unknown: break;
    }
}

void CastBackend::onClientLoadFailed(const QString& reason, bool drm)
{
    if (!m_source) {
        return;
    }
    const media::PlaybackSource current = *m_source;
    setBuffering(false);
    if (drm || m_loadingDrm) {
        if (m_drmTriedRelay && !m_drmTriedDirect && current.protectedStream && m_client.connected()) {
            qCWarning(lcCast) << "Cast DRM proxy relay failed (" << reason << "), retrying direct HTTPS URLs";
            setBuffering(true);
            setState(media::BackendState::Loading);
            loadProtectedDrm(current, m_pendingSeekMs, !m_wantPlay, m_serial, false);
            return;
        }
        if (m_drmTriedDirect && !m_drmTriedRelay && m_mediaServer.hasTransport() && current.protectedStream &&
            m_client.connected()) {
            qCWarning(lcCast) << "Cast direct DRM failed (" << reason << "), retrying via local DRM proxy relay";
            setBuffering(true);
            setState(media::BackendState::Loading);
            loadProtectedDrm(current, m_pendingSeekMs, !m_wantPlay, m_serial, true);
            return;
        }
        qCWarning(lcCast) << "Cast DRM playback failed (" << reason << "), falling back to local player";
        Q_EMIT drmFallbackRequested(reason);
        return;
    }
    // If direct delivery failed on a regular track, try once more over the local bridge.
    const QString delivery = m_settings.stringValue(settings::keys::CastDelivery);
    if (delivery == u"direct" && !m_activeReader && current.localFile.isEmpty() && current.urls) {
        qCInfo(lcCast) << "Cast direct playback failed (" << reason << "), retrying via local bridge";
        setBuffering(true);
        setState(media::BackendState::Loading);
        loadRegularBridge(current, m_pendingSeekMs, !m_wantPlay, m_serial);
        return;
    }
    setState(media::BackendState::Failed);
    Q_EMIT failed({ErrorCode::CastPlaybackFailed, reason.toStdString()});
}

}  // namespace noctara::cast
