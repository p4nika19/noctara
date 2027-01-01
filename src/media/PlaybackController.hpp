#pragma once

#include "api/ApiClient.hpp"
#include "api/LocalSources.hpp"
#include "api/Streams.hpp"
#include "api/Types.hpp"

#include "cache/Prefetch.hpp"
#include "core/Error.hpp"
#include "media/PlaybackBackend.hpp"
#include "media/PlaybackQueue.hpp"
#include "media/QueueModel.hpp"
#include "media/SessionState.hpp"
#include "media/SpectrumAnalyzer.hpp"

#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include <functional>
#include <memory>

namespace noctara::settings {
class SettingsStore;
}

namespace noctara::cache {
class CacheService;
}

namespace noctara::models {
class CollectionModel;
}

namespace noctara::media {

class StreamUrlResolver;

// The QML "Player" singleton: the queue, the current track and its state, whichever backend plays it. Regular
// tracks play natively (decoded from the audio cache); protected tracks play in the DRM backend (the helper) and
// are never cached or prefetched. Stream URLs are resolved through the API client only when a backend needs them;
// the next item is prepared for a gapless start (or, for a protected one, the helper is warmed up) and the
// following regular ones are prefetched. GUI thread.
class PlaybackController : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool hasTrack READ hasTrack NOTIFY trackChanged)
    Q_PROPERTY(QString trackId READ trackId NOTIFY trackChanged)
    Q_PROPERTY(QString title READ title NOTIFY trackChanged)
    Q_PROPERTY(QString artist READ artist NOTIFY trackChanged)
    Q_PROPERTY(QString artworkUrl READ artworkUrl NOTIFY trackChanged)  // 500 px
    Q_PROPERTY(QString coverUrl READ coverUrl NOTIFY trackChanged)      // 300 px, for the bar
    Q_PROPERTY(QString permalink READ permalink NOTIFY trackChanged)
    Q_PROPERTY(qint64 artistId READ artistId NOTIFY trackChanged)
    Q_PROPERTY(QString context READ context NOTIFY trackChanged)
    Q_PROPERTY(bool preview READ preview NOTIFY trackChanged)
    Q_PROPERTY(bool hasLocalSource READ hasLocalSource NOTIFY trackChanged)
    Q_PROPERTY(bool canAttachSource READ canAttachSource NOTIFY trackChanged)
    Q_PROPERTY(qint64 duration READ duration NOTIFY durationChanged)
    Q_PROPERTY(qint64 position READ position NOTIFY positionChanged)
    Q_PROPERTY(qint64 positionSeconds READ positionSeconds NOTIFY positionSecondsChanged)
    Q_PROPERTY(bool uiVisible READ uiVisible WRITE setUiVisible NOTIFY uiVisibleChanged)
    // Playing or about to (not paused, not stopped).
    Q_PROPERTY(bool playing READ playing NOTIFY stateChanged)
    // Waiting for audio: opening a track, a seek, or a slow network.
    Q_PROPERTY(bool loading READ loading NOTIFY stateChanged)
    // ErrorCode of the current track's failure, -1 while there is none.
    Q_PROPERTY(int errorCode READ errorCode NOTIFY stateChanged)
    Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY volumeChanged)
    Q_PROPERTY(bool shuffle READ shuffle WRITE setShuffle NOTIFY modesChanged)
    Q_PROPERTY(QString repeat READ repeat WRITE setRepeat NOTIFY modesChanged)  // "off", "all", "one"
    Q_PROPERTY(bool canGoNext READ canGoNext NOTIFY queueChanged)
    Q_PROPERTY(bool canGoPrevious READ canGoPrevious NOTIFY queueChanged)
    Q_PROPERTY(QList<float> waveform READ waveform NOTIFY waveformChanged)
    // Stored parts of the current track: [from0, to0, from1, to1, …] as fractions.
    Q_PROPERTY(QList<qreal> cachedRanges READ cachedRanges NOTIFY cachedRangesChanged)
    Q_PROPERTY(noctara::media::QueueModel* queue READ queueModel CONSTANT)
    // Real-time audio spectrum bands (32 floats in 0…1) and gentle phase, active only while a visualizer is visible.
    Q_PROPERTY(bool visualizerActive READ visualizerActive WRITE setVisualizerActive NOTIFY visualizerActiveChanged)
    Q_PROPERTY(QList<float> visualizerLevels READ visualizerLevels NOTIFY visualizerLevelsChanged)
    Q_PROPERTY(qreal visualizerPhase READ visualizerPhase NOTIFY visualizerPhaseChanged)
    Q_PROPERTY(bool visualizerPermissionDenied READ visualizerPermissionDenied NOTIFY visualizerPermissionDeniedChanged)
    Q_PROPERTY(bool canOpenVisualizerPermissionSettings READ canOpenVisualizerPermissionSettings CONSTANT)

public:
    struct Dependencies {
        settings::SettingsStore& settings;
        api::IApiClient& api;
        cache::CacheService* cache = nullptr;  // prefetching; optional (tests)
        IPlaybackBackend& native;
        IPlaybackBackend* protectedBackend = nullptr;   // protected tracks; null: they are reported and skipped
        IPlaybackBackend* castBackend = nullptr;        // Google Cast backend; active when connected to a Cast device
        api::LocalSourceStore* localSources = nullptr;  // user-attached and standalone local audio files
        std::function<bool()> metered;                  // the connection is metered right now
        QString statePath;                              // session.json; empty: not persisted
    };

    explicit PlaybackController(Dependencies dependencies, QObject* parent = nullptr);
    ~PlaybackController() override;
    PlaybackController(const PlaybackController&) = delete;
    PlaybackController& operator=(const PlaybackController&) = delete;
    PlaybackController(PlaybackController&&) = delete;
    PlaybackController& operator=(PlaybackController&&) = delete;

    // Plays a row of a list: a track (the list's other tracks become the queue) or a playlist (its tracks).
    // `context`: the playlist or page it plays from (shown in MPRIS and the queue). The queue then follows the
    // list: tracks it gains later (a synced list still loading) join the queue, at random upcoming places when
    // shuffling, and tracks it loses leave it (except the one playing).
    Q_INVOKABLE void playCollection(noctara::models::CollectionModel* model, int row, const QString& context = {});
    // Plays a list's tracks shuffled, starting at a random one (system-seeded randomness).
    Q_INVOKABLE void shufflePlay(noctara::models::CollectionModel* model, const QString& context = {});
    // Adds a row (a track, or a playlist's tracks) after the current item or at the end of the queue.
    Q_INVOKABLE void enqueueCollection(noctara::models::CollectionModel* model, int row, bool next);
    // Adds every track in a list to the queue: either to the end (next = false), right after current (next = true),
    // and optionally shuffled (shuffle = true).
    Q_INVOKABLE void enqueueEntireCollection(noctara::models::CollectionModel* model, bool next, bool shuffle = false,
                                             const QString& context = {});
    void playTracks(std::vector<api::Track> tracks, int start, const QString& context);
    // A resolved SoundCloud link: a track, or a playlist's tracks.
    void playItem(const api::Item& item);

    Q_INVOKABLE void play();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void playPause();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void next();
    // Restarts the track when more than a few seconds have played, otherwise goes to the previous one.
    Q_INVOKABLE void previous();
    Q_INVOKABLE void seek(qint64 ms);
    Q_INVOKABLE void seekBy(qint64 deltaMs);
    Q_INVOKABLE void playQueueItem(int index);
    Q_INVOKABLE void removeQueueItem(int index);
    Q_INVOKABLE void moveQueueItem(int from, int to);
    Q_INVOKABLE void clearUpcoming();
    Q_INVOKABLE void toggleMute();
    Q_INVOKABLE void toggleShuffle();
    Q_INVOKABLE void cycleRepeat();
    Q_INVOKABLE void retryVisualizerPermission();
    Q_INVOKABLE void openVisualizerPermissionSettings();

    [[nodiscard]] bool hasTrack() const noexcept { return m_queue.currentItem() != nullptr; }
    [[nodiscard]] const api::Track* currentTrack() const noexcept;
    [[nodiscard]] QString trackId() const;
    [[nodiscard]] QString title() const;
    [[nodiscard]] QString artist() const;
    [[nodiscard]] QString artworkUrl() const;
    [[nodiscard]] QString coverUrl() const;
    [[nodiscard]] QString permalink() const;
    [[nodiscard]] qint64 artistId() const;
    [[nodiscard]] QString context() const;
    [[nodiscard]] bool preview() const;
    [[nodiscard]] bool hasLocalSource() const;
    [[nodiscard]] bool canAttachSource() const;
    [[nodiscard]] qint64 duration() const noexcept { return m_duration; }
    [[nodiscard]] qint64 position() const;
    [[nodiscard]] qint64 positionSeconds() const { return position() / 1000; }
    [[nodiscard]] bool uiVisible() const noexcept { return m_uiVisible; }
    void setUiVisible(bool visible);
    [[nodiscard]] bool playing() const noexcept;
    [[nodiscard]] bool loading() const noexcept;
    [[nodiscard]] int errorCode() const noexcept { return m_error; }
    [[nodiscard]] double volume() const noexcept { return m_session.volume; }
    void setVolume(double volume);
    [[nodiscard]] bool muted() const noexcept { return m_session.muted; }
    void setMuted(bool muted);
    [[nodiscard]] bool shuffle() const noexcept { return m_queue.shuffle(); }
    void setShuffle(bool shuffle);
    [[nodiscard]] QString repeat() const;
    void setRepeat(const QString& repeat);
    [[nodiscard]] bool canGoNext() const noexcept { return m_queue.hasNext(); }
    [[nodiscard]] bool canGoPrevious() const noexcept { return m_queue.hasPrevious(); }
    [[nodiscard]] const QList<float>& waveform() const noexcept { return m_waveform; }
    [[nodiscard]] const QList<qreal>& cachedRanges() const noexcept { return m_cachedRanges; }
    [[nodiscard]] bool visualizerActive() const noexcept { return m_visualizerActive; }
    void setVisualizerActive(bool active);
    // Lowers the live visualizer cadence from ~60 Hz to ~30 Hz while energy saving is active.
    void setVisualizerEnergySaving(bool saving);
    [[nodiscard]] int visualizerIntervalMs() const noexcept { return m_visualizerTimer.interval(); }
    [[nodiscard]] const QList<float>& visualizerLevels() const noexcept { return m_visualizerLevels; }
    [[nodiscard]] qreal visualizerPhase() const noexcept { return m_visualizerPhase; }
    [[nodiscard]] bool visualizerPermissionDenied() const noexcept { return m_visualizerPermissionDenied; }
    [[nodiscard]] bool canOpenVisualizerPermissionSettings() const noexcept;
    [[nodiscard]] QueueModel* queueModel() noexcept { return &m_queueModel; }
    [[nodiscard]] const PlaybackQueue& queue() const noexcept { return m_queue; }
    void invalidateBlockedTracks();
    // Switches active output between local backends and the Cast backend without losing track position.
    void setCastActive(bool active);
    // Plays the current protected track locally when the Cast device could not play it natively.
    void fallbackCastDrmToLocal();

    // Loudness curve of the volume slider: what the mixer multiplies by.
    [[nodiscard]] static double gainFor(double volume, bool muted) noexcept;

    static constexpr qint64 kRestartThresholdMs = 3000;
    static constexpr int kAutoplayCount = 20;
    // The next item is prepared (opened and decoded ahead) this long before the current one ends, plus the
    // crossfade; earlier would download it even if the queue changes or playback stops.
    static constexpr qint64 kPrepareLeadMs = 30000;
    // How often the position is announced during normal playback.
    static constexpr qint64 kPositionIntervalMs = 250;

Q_SIGNALS:
    void trackChanged();
    void durationChanged();
    void positionChanged();
    void positionSecondsChanged();
    void uiVisibleChanged();
    // A jump in position (seek, restart), for MPRIS.
    void seeked(qint64 ms);
    void stateChanged();
    void volumeChanged();
    void modesChanged();
    void queueChanged();
    void waveformChanged();
    void cachedRangesChanged();
    void visualizerActiveChanged();
    void visualizerLevelsChanged();
    void visualizerPhaseChanged();
    void visualizerPermissionDeniedChanged();
    // Emitted when OS audio capture permission is denied and the visualizer automatically reverts to the ambient wave.
    void visualizerPermissionReverted();
    // Something the user should know about (ErrorCode as int): shown as a toast.
    void problem(int code);

private:
    void startCurrent(std::int64_t startMs, bool paused);
    void publishCurrent();
    void prepareFollowing();
    void prefetchUpcoming();
    void playPlaylist(const api::Playlist& playlist, std::optional<bool> enqueueNext);
    void restoreQueue(const SessionState& saved);
    void hydrateStubs();
    void hydrate(const std::vector<api::Id>& ids, std::function<void()> then);
    [[nodiscard]] std::optional<PlaybackSource> sourceFor(const QueueItem& item, ErrorCode* why = nullptr) const;
    [[nodiscard]] api::StreamPreference preference() const;
    void onAdvanced();
    void onEnded();
    void onFailed(const Error& error);
    void onLocalSourceChanged(api::Id id, bool audioChanged);
    // Moves on past an item that cannot play; the next one starts paused when `paused`.
    void skipAfterError(ErrorCode code, bool paused);
    void autoplay();
    void loadWaveform();
    void updateCachedRanges(bool force);
    void emitPositionSignals();
    [[nodiscard]] int desiredVisualizerIntervalMs() const noexcept;
    void updateVisualizerTimer();
    void tickVisualizer();
    void onVisualizerPermissionDenied();
    void applyGain();
    void applySettings();
    void connectBackend(IPlaybackBackend& backend);
    // The backend for a source; switching stops the other one.
    void activate(IPlaybackBackend& backend);
    [[nodiscard]] IPlaybackBackend& backendFor(const PlaybackSource& source) noexcept;
    void saveSession();
    void queueEdited();
    void follow(models::CollectionModel* model);
    void unfollow();
    void reconcileFollowed();
    [[nodiscard]] static std::vector<QueueItem> itemsFrom(std::vector<api::Track> tracks, const QString& context);

    settings::SettingsStore& m_settings;
    api::IApiClient& m_api;
    cache::CacheService* m_cache;
    IPlaybackBackend& m_native;
    IPlaybackBackend* m_protected;
    IPlaybackBackend* m_cast = nullptr;
    api::LocalSourceStore* m_localSources = nullptr;
    IPlaybackBackend* m_active;  // the backend of the current item
    bool m_castActive = false;
    std::uint64_t m_castDrmFallbackSerial = 0;
    std::function<bool()> m_metered;
    SessionStore m_store;
    SessionState m_session;
    PlaybackQueue m_queue;
    QueueModel m_queueModel;
    std::unique_ptr<cache::Prefetcher> m_prefetcher;
    std::shared_ptr<StreamUrlResolver> m_resolver;
    QObject m_requests;  // context of API answers; deleted with the controller, which drops them
    std::uint64_t m_trackSerial = 0;
    bool m_started = false;      // the current item was handed to a backend
    bool m_pendingPlay = false;  // meant to play (while it is hydrated, and when an error skips it)
    bool m_ended = false;        // the queue played to its end
    bool m_nextPrepared = false;
    // The saved queue is still being looked up, or that failed: until a queue exists, it stays saved as it was.
    bool m_restorePending = false;
    int m_failuresInRow = 0;
    qint64 m_resumeAt = 0;  // a restored queue starts here when played
    qint64 m_duration = 0;
    int m_error = -1;
    QList<float> m_waveform;
    QList<qreal> m_cachedRanges;
    QElapsedTimer m_rangesAge;
    QElapsedTimer m_positionAge;
    qint64 m_lastPosition = 0;
    qint64 m_lastPositionSeconds = 0;
    bool m_uiVisible = true;
    net::RequestHandle m_waveformRequest;
    std::uint64_t m_autoplayFor = 0;  // the track serial the related tracks being asked for would continue
    // The list the queue follows (see playCollection()).
    QPointer<models::CollectionModel> m_followed;
    QMetaObject::Connection m_followConnection;
    QMetaObject::Connection m_followResetConnection;
    QString m_followContext;
    QSet<api::Id> m_followKnown;       // tracks of the list already offered to the queue (removed ones stay out)
    QSet<std::uint64_t> m_followUids;  // queue items that came from the list
    QSet<api::Id> m_hydratingUnplayable;
    bool m_reconcileQueued = false;
    bool m_visualizerActive = false;
    bool m_visualizerEnergySaving = false;
    bool m_visualizerHasEnergy = false;
    bool m_visualizerPermissionDenied = false;
    SpectrumAnalyzer m_spectrum;
    QList<float> m_visualizerLevels;
    qreal m_visualizerPhase = 0.0;
    QElapsedTimer m_visualizerClock;
    QTimer m_visualizerTimer;
};

}  // namespace noctara::media
