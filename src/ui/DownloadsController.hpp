#pragma once

#include "models/CollectionModel.hpp"

#include <QObject>
#include <QTimer>

#include <chrono>

namespace noctara::api {
class LocalSourceStore;
}

namespace noctara::cache {
class CacheService;
}

namespace noctara::ui {

class CatalogController;

// QML "Downloads" singleton: the tracks stored offline (complete audio cache entries plus user-added custom tracks
// and attached alternative sources), most recently added/cached first, plus the Likes and Custom subsets. The lists
// load when the page first shows and follow the cache, likes and local sources while on screen (`watching`).
class DownloadsController : public QObject {
    Q_OBJECT
    Q_PROPERTY(noctara::models::CollectionModel* tracks READ tracks CONSTANT)
    Q_PROPERTY(noctara::models::CollectionModel* likedTracks READ likedTracks CONSTANT)
    Q_PROPERTY(noctara::models::CollectionModel* customTracks READ customTracks CONSTANT)
    Q_PROPERTY(qint64 totalDurationMs READ totalDurationMs NOTIFY durationsChanged)
    Q_PROPERTY(qint64 likedDurationMs READ likedDurationMs NOTIFY durationsChanged)
    Q_PROPERTY(qint64 customDurationMs READ customDurationMs NOTIFY durationsChanged)
    Q_PROPERTY(qint64 customBytes READ customBytes NOTIFY customChanged)
    Q_PROPERTY(int customCount READ customCount NOTIFY customChanged)
    // The cache has answered at least once.
    Q_PROPERTY(bool loaded READ loaded NOTIFY loadedChanged)
    // The page is on screen: changes in the cache show up as they happen.
    Q_PROPERTY(bool watching READ watching WRITE setWatching NOTIFY watchingChanged)

public:
    DownloadsController(cache::CacheService& cache, api::IApiClient& client, CatalogController* catalog = nullptr,
                        api::LocalSourceStore* localSources = nullptr, QObject* parent = nullptr);

    [[nodiscard]] models::CollectionModel* tracks() noexcept { return &m_tracks; }
    [[nodiscard]] models::CollectionModel* likedTracks() noexcept { return &m_likedTracks; }
    [[nodiscard]] models::CollectionModel* customTracks() noexcept { return &m_customTracks; }
    [[nodiscard]] qint64 totalDurationMs() const noexcept { return m_totalDurationMs; }
    [[nodiscard]] qint64 likedDurationMs() const noexcept { return m_likedDurationMs; }
    [[nodiscard]] qint64 customDurationMs() const noexcept { return m_customDurationMs; }
    [[nodiscard]] qint64 customBytes() const noexcept { return m_customBytes; }
    [[nodiscard]] int customCount() const noexcept { return m_customCount; }
    [[nodiscard]] bool loaded() const noexcept { return m_loaded; }
    [[nodiscard]] bool watching() const noexcept { return m_watching; }
    void setWatching(bool watching);

    Q_INVOKABLE void refresh();
    // Deletes the stored copy of a track (every quality of it).
    Q_INVOKABLE void remove(qint64 trackId);

    static constexpr std::chrono::milliseconds kFollowInterval{1500};

Q_SIGNALS:
    void loadedChanged();
    void watchingChanged();
    void durationsChanged();
    void customChanged();

private:
    void rebuildAll();
    void rebuildLiked();

    cache::CacheService& m_cache;
    CatalogController* m_catalog = nullptr;
    api::LocalSourceStore* m_localSources = nullptr;
    std::vector<api::Entry> m_cachedEntries;
    models::CollectionModel m_tracks;
    models::CollectionModel m_likedTracks;
    models::CollectionModel m_customTracks;
    qint64 m_totalDurationMs = 0;
    qint64 m_likedDurationMs = 0;
    qint64 m_customDurationMs = 0;
    qint64 m_customBytes = 0;
    int m_customCount = 0;
    QTimer m_follow;  // coalesces the cache's changes while watching
    bool m_loaded = false;
    bool m_watching = false;
    bool m_dirty = false;       // the cache changed while nobody was watching
    bool m_likedDirty = false;  // likes changed while nobody was watching
    int m_pending = 0;          // answers on their way; only the last one counts
};

}  // namespace noctara::ui
