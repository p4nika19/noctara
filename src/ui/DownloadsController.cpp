#include "ui/DownloadsController.hpp"

#include "api/LocalSources.hpp"
#include "api/Streams.hpp"

#include "cache/CacheService.hpp"
#include "ui/CatalogController.hpp"

#include <QHash>
#include <QSet>

#include <algorithm>

namespace noctara::ui {

DownloadsController::DownloadsController(cache::CacheService& cache, api::IApiClient& client,
                                         CatalogController* catalog, api::LocalSourceStore* localSources,
                                         QObject* parent)
    : QObject(parent)
    , m_cache(cache)
    , m_catalog(catalog)
    , m_localSources(localSources)
    , m_tracks(client)
    , m_likedTracks(client)
    , m_customTracks(client)
{
    m_tracks.setLocalSources(m_localSources);
    m_likedTracks.setLocalSources(m_localSources);
    m_customTracks.setLocalSources(m_localSources);
    m_follow.setSingleShot(true);
    m_follow.setTimerType(Qt::CoarseTimer);
    m_follow.setInterval(kFollowInterval);
    connect(&m_follow, &QTimer::timeout, this, &DownloadsController::refresh);
    // Fires for every stored piece while something downloads: re-read at most once per interval.
    connect(&m_cache, &cache::CacheService::usageChanged, this, [this] {
        if (!m_loaded) {
            return;
        }
        if (m_watching) {
            if (!m_follow.isActive()) {
                m_follow.start();
            }
        } else {
            m_dirty = true;
        }
    });
    if (m_catalog != nullptr) {
        connect(m_catalog, &CatalogController::likedChanged, this, [this] {
            if (!m_watching) {
                if (m_loaded) {
                    m_likedDirty = true;
                    return;
                }
                if (m_localSources == nullptr || m_localSources->count() == 0) {
                    return;  // neither cached nor custom tracks exist yet
                }
            }
            if (m_localSources != nullptr && m_localSources->count() > 0) {
                rebuildAll();
            } else {
                rebuildLiked();
            }
        });
    }
    if (m_localSources != nullptr) {
        connect(m_localSources, &api::LocalSourceStore::changed, this, &DownloadsController::rebuildAll);
        rebuildAll();
    }
}

void DownloadsController::setWatching(bool watching)
{
    if (watching == m_watching) {
        return;
    }
    m_watching = watching;
    Q_EMIT watchingChanged();
    if (!m_watching) {
        if (m_follow.isActive()) {
            m_follow.stop();
            m_dirty = true;
        }
        return;
    }
    if (!m_loaded || m_dirty) {
        refresh();
    } else if (std::exchange(m_likedDirty, false)) {
        if (m_localSources != nullptr && m_localSources->count() > 0) {
            rebuildAll();
        } else {
            rebuildLiked();
        }
    }
}

void DownloadsController::refresh()
{
    m_dirty = false;
    m_likedDirty = false;
    m_follow.stop();
    const int request = ++m_pending;
    m_cache.completeTracks(this, [this, request](const std::vector<cache::TrackInfo>& infos) {
        if (request != m_pending) {
            return;  // a newer answer follows
        }
        m_cachedEntries.clear();
        m_cachedEntries.reserve(infos.size());
        for (const cache::TrackInfo& info : infos) {
            m_cachedEntries.push_back({.item = api::trackFromCache(info), .at = info.cachedAt, .repostedBy = {}});
        }
        rebuildAll();
        if (!m_loaded) {
            m_loaded = true;
            Q_EMIT loadedChanged();
        }
    });
}

void DownloadsController::rebuildAll()
{
    std::vector<api::Entry> customEntries;
    qint64 customDuration = 0;
    qint64 customBytes = 0;
    int customCount = 0;
    QSet<api::Id> customIds;

    if (m_localSources != nullptr && m_localSources->count() > 0) {
        // SoundCloud tracks with an attached alternative source keep their official SoundCloud artwork when known
        // from the audio cache or the account's Likes/History, falling back to any locally stored cover otherwise.
        QHash<api::Id, QString> knownArtwork;
        for (const api::Entry& entry : m_cachedEntries) {
            if (const auto* track = std::get_if<api::Track>(&entry.item);
                track != nullptr && track->id > 0 && !track->artworkUrl.isEmpty()) {
                knownArtwork.insert(track->id, track->artworkUrl);
            }
        }
        if (m_catalog != nullptr) {
            for (const models::CollectionModel* list : {m_catalog->likes(), m_catalog->history()}) {
                if (list == nullptr) {
                    continue;
                }
                for (const api::Entry& entry : list->entries()) {
                    if (const auto* track = std::get_if<api::Track>(&entry.item);
                        track != nullptr && track->id > 0 && !track->artworkUrl.isEmpty()) {
                        knownArtwork.insert(track->id, track->artworkUrl);
                    }
                }
            }
        }

        const std::vector<api::LocalSource> sources = m_localSources->allSources();
        customEntries.reserve(sources.size());
        customBytes = m_localSources->totalBytes();
        customCount = static_cast<int>(sources.size());
        for (const api::LocalSource& s : sources) {
            customDuration += std::max<qint64>(0, s.durationMs);
            customIds.insert(s.trackId);
            api::Track track = m_localSources->toTrack(s);
            if (s.trackId > 0) {
                if (const QString scArt = knownArtwork.value(s.trackId); !scArt.isEmpty()) {
                    track.artworkUrl = scArt;
                }
            }
            customEntries.push_back({.item = std::move(track), .at = s.addedAt, .repostedBy = {}});
        }
    }
    m_customTracks.applyEntries(customEntries);

    std::vector<api::Entry> combined = std::move(customEntries);
    combined.reserve(combined.size() + m_cachedEntries.size());
    for (const api::Entry& entry : m_cachedEntries) {
        if (const auto* track = std::get_if<api::Track>(&entry.item);
            track != nullptr && !customIds.contains(track->id)) {
            combined.push_back(entry);
        }
    }
    std::ranges::stable_sort(combined, [](const api::Entry& a, const api::Entry& b) { return a.at > b.at; });

    qint64 totalDuration = 0;
    for (const api::Entry& entry : combined) {
        if (const auto* track = std::get_if<api::Track>(&entry.item)) {
            totalDuration += std::max<qint64>(0, track->durationMs);
        }
    }
    m_tracks.applyEntries(std::move(combined));

    const bool customStatsChanged = customBytes != m_customBytes || customCount != m_customCount;
    m_customBytes = customBytes;
    m_customCount = customCount;
    if (customStatsChanged) {
        Q_EMIT customChanged();
    }

    const bool durChanged = totalDuration != m_totalDurationMs || customDuration != m_customDurationMs;
    m_totalDurationMs = totalDuration;
    m_customDurationMs = customDuration;
    const qint64 previousLiked = m_likedDurationMs;
    rebuildLiked();
    if (durChanged && m_likedDurationMs == previousLiked) {
        Q_EMIT durationsChanged();
    }
}

void DownloadsController::rebuildLiked()
{
    std::vector<api::Entry> liked;
    qint64 likedDuration = 0;
    if (m_catalog != nullptr) {
        for (const api::Entry& entry : m_tracks.entries()) {
            const auto* track = std::get_if<api::Track>(&entry.item);
            if (track != nullptr && m_catalog->isLiked(track->id)) {
                likedDuration += std::max<qint64>(0, track->durationMs);
                liked.push_back(entry);
            }
        }
    }
    m_likedTracks.applyEntries(std::move(liked));
    if (likedDuration != m_likedDurationMs) {
        m_likedDurationMs = likedDuration;
        Q_EMIT durationsChanged();
    }
}

void DownloadsController::remove(qint64 trackId)
{
    if (trackId < 0 && m_localSources != nullptr) {
        if (const Result<void> removed = m_localSources->remove(trackId); !removed) {
            refresh();
        }
        return;
    }
    m_cache.removeTrack(QString::number(trackId), this, [this] { refresh(); });
}

}  // namespace noctara::ui
