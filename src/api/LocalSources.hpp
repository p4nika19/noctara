#pragma once

#include "api/Types.hpp"

#include "core/Error.hpp"

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <cstdint>
#include <optional>
#include <vector>

namespace noctara::api {

// A user-added local audio source stored permanently under <dataDir>/sources (separate from the evictable LRU audio
// cache). Positive trackId overrides a preview/unavailable SoundCloud track everywhere; negative trackId is a
// standalone custom track (imported from YouTube or a local audio file).
struct LocalSource {
    Id trackId = 0;
    QString audioFile;  // file name inside <root>/files
    QString coverFile;  // optional file name inside <root>/covers
    QString title;
    QString artist;
    QString album;
    std::int64_t durationMs = 0;
    std::int64_t fileBytes = 0;
    QString codec;
    int bitrateKbps = 0;
    QString origin;       // "youtube" | "file"
    QString sourceUrl;    // original YouTube URL, if origin == "youtube"
    QString sourceTitle;  // original video/file title
    QDateTime addedAt;
    std::vector<float> waveform;  // peak heights in [0, 1]
};

// Persistent store of local audio sources, plus local Likes and Playlist overlays for standalone tracks (trackId < 0)
// that do not exist on SoundCloud's servers. Lives on the GUI thread.
class LocalSourceStore : public QObject {
    Q_OBJECT

public:
    explicit LocalSourceStore(QString root, QObject* parent = nullptr);
    ~LocalSourceStore() override;

    [[nodiscard]] const QString& root() const noexcept { return m_root; }
    [[nodiscard]] QString filesDir() const;
    [[nodiscard]] QString coversDir() const;
    [[nodiscard]] QString tmpDir() const;

    [[nodiscard]] bool hasSource(Id trackId) const;
    [[nodiscard]] std::optional<LocalSource> find(Id trackId) const;
    [[nodiscard]] QString audioPath(Id trackId) const;
    [[nodiscard]] QString coverPath(Id trackId) const;
    [[nodiscard]] QString coverUrl(Id trackId) const;
    // Security check: true only when `localPath` resolves inside coversDir().
    [[nodiscard]] bool ownsCoverFile(const QString& localPath) const;

    [[nodiscard]] std::vector<LocalSource> allSources() const;
    [[nodiscard]] std::vector<LocalSource> standaloneSources() const;
    [[nodiscard]] int count() const noexcept { return static_cast<int>(m_sources.size()); }
    [[nodiscard]] std::int64_t totalBytes() const noexcept;
    [[nodiscard]] std::int64_t totalDurationMs() const noexcept;

    // Builds an api::Track representing `source` (for standalone tracks and the Downloaded → Custom list).
    [[nodiscard]] Track toTrack(const LocalSource& source) const;
    // Applies a stored local source to `track` (for overrides: marks localSource, replaces duration; for standalone:
    // refreshes edited metadata/cover). Returns true if `track` was modified.
    bool applyOverride(Track& track) const;

    // Allocates the next unused negative track id for a new standalone custom track.
    [[nodiscard]] Id allocateLocalId();

    Result<void> upsert(LocalSource source);
    Result<void> updateMetadata(Id trackId, const QString& title, const QString& artist, const QString& album,
                                const std::optional<QString>& newCoverFile = std::nullopt);
    Result<void> remove(Id trackId);

    // Local Likes overlay for standalone custom tracks (trackId < 0).
    [[nodiscard]] bool isLocalLiked(Id accountId, Id localTrackId) const;
    bool toggleLocalLike(Id accountId, Id localTrackId);
    [[nodiscard]] std::vector<Entry> likedLocalEntries(Id accountId) const;

    // Local Playlist overlay for standalone custom tracks (trackId < 0).
    [[nodiscard]] bool playlistContainsLocal(Id playlistId, Id localTrackId) const;
    bool addLocalToPlaylist(Id playlistId, Id localTrackId);
    bool removeLocalFromPlaylist(Id playlistId, Id localTrackId);
    [[nodiscard]] std::vector<Entry> playlistLocalEntries(Id playlistId) const;
    [[nodiscard]] std::vector<Id> playlistLocalIds(Id playlistId) const;
    [[nodiscard]] std::int64_t playlistLocalDurationMs(Id playlistId) const noexcept;

    // Optional YouTube authentication method for yt-dlp (never stores cookie secrets: only browser id or file path).
    [[nodiscard]] const QString& ytDlpCookiesBrowser() const noexcept { return m_ytDlpCookiesBrowser; }
    [[nodiscard]] const QString& ytDlpCookiesFile() const noexcept { return m_ytDlpCookiesFile; }
    void setYtDlpCookies(const QString& browser, const QString& file);

    static constexpr int kSchemaVersion = 1;

Q_SIGNALS:
    void changed();
    // `audioChanged` is true when audio bytes were added, replaced or removed; false for metadata-only edits.
    void sourceChanged(qint64 trackId, bool audioChanged);
    void likesChanged();
    void playlistChanged(qint64 playlistId);

private:
    struct LikedLocal {
        Id trackId = 0;
        QDateTime likedAt;
    };

    void load();
    Result<void> save();
    void scheduleSave();
    void flushAsyncSave();
    [[nodiscard]] QByteArray serializeIndex() const;
    [[nodiscard]] QString indexPath() const;
    [[nodiscard]] static bool isSafeFileName(const QString& name);

    QString m_root;
    Id m_nextLocalId = -1;
    QHash<Id, LocalSource> m_sources;
    QHash<Id, bool> m_hasCover;                  // cached cover file existence to avoid per-row stat()
    QHash<Id, QList<LikedLocal>> m_likedLocals;  // accountId (0 when signed out) -> liked local tracks
    QHash<Id, QList<Id>> m_playlistLocals;       // playlistId -> local track ids
    QString m_ytDlpCookiesBrowser;               // "", "firefox", "chrome", ..., or "file"
    QString m_ytDlpCookiesFile;                  // user-selected cookies.txt path when browser == "file"
    QTimer m_saveTimer;
    QThreadPool m_io;
    bool m_dirty = false;
};

}  // namespace noctara::api
