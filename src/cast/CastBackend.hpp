#pragma once

#include "api/LocalSources.hpp"
#include "cast/CastClient.hpp"
#include "cast/CastMediaServer.hpp"
#include "cast/DlnaClient.hpp"

#include "cache/AudioCache.hpp"
#include "media/PlaybackBackend.hpp"
#include "settings/SettingsStore.hpp"

#include <QObject>

#include <cstdint>
#include <optional>

namespace noctara::cast {

// Plays tracks on a connected Google Cast device (Chromecast, Android TV, Nest/Home speakers).
// Supports:
//  - Local LAN HTTP bridge (default): streams regular SoundCloud tracks from AudioCache (preserving proxy/DoH/cache)
//    and local/YouTube tracks from LocalSourceStore, transcoding HLS/exotic formats to WAV on the fly.
//  - Direct mode (optional setting): hands signed SoundCloud URLs straight to the Cast device (falling back to the
//    local bridge for local files or unsupported codecs).
//  - Protected (Widevine DRM) tracks: resolves a fresh ctr-encrypted-hls stream and plays it natively on the Cast
//    device via Google's DRM-capable receiver (A12D4273) and exoPlayerConfig. In bridge delivery mode (default),
//    the encrypted HLS playlist, fMP4 segments and binary Widevine license POSTs are relayed transparently in RAM
//    through CastMediaServer over Noctara's configured proxy/DNS (retrying direct HTTPS URLs once if the Cast device
//    rejects LAN HTTP); emits drmFallbackRequested() if the Cast device still cannot play it so PlaybackController
//    can fall back seamlessly to local playback.
class CastBackend : public media::IPlaybackBackend {
    Q_OBJECT

public:
    CastBackend(settings::SettingsStore& settings, cache::AudioCache& cache, CastClient& client, DlnaClient& dlnaClient,
                CastMediaServer& mediaServer, api::LocalSourceStore* localSources = nullptr, QObject* parent = nullptr);

    void load(const media::PlaybackSource& source, std::int64_t startMs, bool paused) override;
    void setNext(const std::optional<media::PlaybackSource>& source) override;
    void play() override;
    void pause() override;
    void stop() override;
    void seek(std::int64_t ms) override;
    void setGain(double gain) override;
    void setCrossfade(std::int64_t ms) override;
    void setUiVisible(bool visible) override;

    [[nodiscard]] media::BackendState state() const override { return m_state; }
    [[nodiscard]] std::int64_t position() const override;
    [[nodiscard]] bool buffering() const override { return m_buffering; }
    [[nodiscard]] std::vector<std::pair<double, double>> cachedRanges() const override { return {}; }

Q_SIGNALS:
    // Emitted when a DRM-protected track could not be played natively on the Cast device.
    void drmFallbackRequested(const QString& reason);

private:
    void loadLocalFile(const media::PlaybackSource& source, std::int64_t startMs, bool paused, std::uint64_t serial);
    void loadRegularBridge(const media::PlaybackSource& source, std::int64_t startMs, bool paused,
                           std::uint64_t serial);
    void loadRegularDirect(const media::PlaybackSource& source, std::int64_t startMs, bool paused,
                           std::uint64_t serial);
    void loadProtectedDrm(const media::PlaybackSource& source, std::int64_t startMs, bool paused, std::uint64_t serial,
                          bool useRelay);
    void sendToClient(const CastMediaLoad& load, const QString& appId);
    [[nodiscard]] QString resolveCoverUrl(const media::PlaybackSource& source, const QHostAddress& peer,
                                          bool proxyRemote) const;
    [[nodiscard]] QString receiverAppId(bool drm) const;
    [[nodiscard]] bool isAnyConnected() const noexcept;
    [[nodiscard]] bool isDlnaActive() const noexcept;
    [[nodiscard]] std::optional<QHostAddress> activePeerAddress() const;
    void setState(media::BackendState state);
    void setBuffering(bool buffering);
    void onClientMediaStateChanged(MediaPlayerState state);
    void onClientLoadFailed(const QString& reason, bool drm);

    settings::SettingsStore& m_settings;
    cache::AudioCache& m_cache;
    CastClient& m_client;
    DlnaClient& m_dlnaClient;
    CastMediaServer& m_mediaServer;
    api::LocalSourceStore* m_localSources = nullptr;

    std::optional<media::PlaybackSource> m_source;
    cache::AudioReaderPtr m_activeReader;
    std::uint64_t m_serial = 0;
    media::BackendState m_state = media::BackendState::Idle;
    bool m_buffering = false;
    bool m_wantPlay = false;
    bool m_rangeSeekable = true;
    std::int64_t m_streamOffsetMs = 0;  // added to Cast currentTime for non-range-seekable transcoded streams
    std::int64_t m_pendingSeekMs = 0;
    bool m_loadingDrm = false;
    bool m_drmTriedRelay = false;
    bool m_drmTriedDirect = false;
};

}  // namespace noctara::cast
