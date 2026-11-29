#include "models/Details.hpp"

#include "api/Endpoints.hpp"

namespace noctara::models {

namespace {

QVariant count(std::int64_t value)
{
    return value < 0 ? QVariant() : QVariant::fromValue<qint64>(value);
}

}  // namespace

PlaylistDetail::PlaylistDetail(api::IApiClient& client, api::Id id, api::SnapshotStore* snapshots,
                               api::LocalSourceStore* localSources, QObject* parent)
    : QObject(parent)
    , m_client(client)
    , m_id(id)
    , m_snapshots(snapshots)
    , m_localSources(localSources)
    , m_tracks(client)
{
    m_tracks.setLocalSources(m_localSources);
    connect(&m_tracks, &CollectionModel::hydrated, this, &PlaylistDetail::save);
    if (m_localSources != nullptr) {
        connect(m_localSources, &api::LocalSourceStore::playlistChanged, this, [this](qint64 playlistId) {
            if (playlistId == m_id) {
                refreshLocalOverlay();
            }
        });
        connect(m_localSources, &api::LocalSourceStore::sourceChanged, this, [this](qint64 trackId) {
            if (trackId < 0 && m_localSources->playlistContainsLocal(m_id, trackId)) {
                refreshLocalOverlay();
            }
        });
    }
    if (m_snapshots != nullptr) {
        // Saved as the playlist (header, without tracks) followed by its tracks.
        m_snapshots->load(snapshotKey(), this, [this](std::optional<api::Snapshot> snapshot) {
            if (m_fetched || !snapshot || snapshot->entries.empty() || !snapshot->complete) {
                return;
            }
            auto* header = std::get_if<api::Playlist>(&snapshot->entries.front().item);
            if (header == nullptr || header->id != m_id) {
                return;
            }
            m_playlist = std::move(*header);
            m_savedTag = snapshot->tag;
            snapshot->entries.erase(snapshot->entries.begin());
            applyTracksWithOverlay(std::move(snapshot->entries));
            Q_EMIT changed();
        });
    }
    reload();
}

void PlaylistDetail::applyTracksWithOverlay(std::vector<api::Entry> remoteEntries)
{
    if (m_localSources != nullptr) {
        std::vector<api::Entry> locals = m_localSources->playlistLocalEntries(m_id);
        remoteEntries.insert(remoteEntries.end(), std::make_move_iterator(locals.begin()),
                             std::make_move_iterator(locals.end()));
    }
    m_tracks.applyEntries(std::move(remoteEntries));
}

void PlaylistDetail::refreshLocalOverlay()
{
    std::vector<api::Entry> remote;
    remote.reserve(m_tracks.entries().size());
    for (const api::Entry& entry : m_tracks.entries()) {
        if (api::itemId(entry.item) >= 0) {
            remote.push_back(entry);
        }
    }
    applyTracksWithOverlay(std::move(remote));
    Q_EMIT changed();
}

qint64 PlaylistDetail::trackCount() const
{
    const qint64 extra =
        m_localSources != nullptr ? static_cast<qint64>(m_localSources->playlistLocalIds(m_id).size()) : 0;
    return m_playlist.trackCount + extra;
}

qint64 PlaylistDetail::duration() const
{
    qint64 extra = 0;
    if (m_localSources != nullptr) {
        for (const api::Entry& entry : m_localSources->playlistLocalEntries(m_id)) {
            if (const auto* track = std::get_if<api::Track>(&entry.item)) {
                extra += std::max<qint64>(0, track->durationMs);
            }
        }
    }
    return m_playlist.durationMs + extra;
}

QString PlaylistDetail::snapshotKey() const
{
    return QStringLiteral("playlist-%1").arg(m_id);
}

bool PlaylistDetail::containsTrack(qint64 trackId) const
{
    for (const api::Entry& entry : m_tracks.entries()) {
        if (const auto* track = std::get_if<api::Track>(&entry.item); track != nullptr && track->id == trackId) {
            return true;
        }
    }
    return false;
}

void PlaylistDetail::reload()
{
    m_request.cancel();
    m_loading = true;
    m_error = -1;
    Q_EMIT changed();
    m_request = api::fetch(m_client, api::endpoints::playlist(m_id), this, [this](Result<api::Playlist> playlist) {
        m_loading = false;
        if (!playlist) {
            m_error = static_cast<int>(playlist.error().code);
            Q_EMIT changed();
            return;
        }
        m_fetched = true;
        m_playlist = std::move(*playlist);
        const bool unchanged = !m_savedTag.isEmpty() && m_savedTag == m_playlist.lastModified && m_tracks.count() > 0;
        if (!unchanged) {
            std::vector<api::Entry> entries;
            entries.reserve(m_playlist.tracks.size());
            for (const api::Track& track : m_playlist.tracks) {
                entries.push_back({.item = track, .at = {}, .repostedBy = std::nullopt});
            }
            applyTracksWithOverlay(std::move(entries));
            if (m_snapshots != nullptr) {
                m_tracks.hydrateAll();  // then save() keeps the whole list for next time
            }
        } else {
            refreshLocalOverlay();
        }
        Q_EMIT changed();
    });
}

void PlaylistDetail::save()
{
    if (m_snapshots == nullptr || !m_fetched) {
        return;
    }
    api::Snapshot snapshot{.entries = {}, .tag = m_playlist.lastModified, .complete = true};
    api::Playlist header = m_playlist;
    header.artworkUrl = m_playlist.artwork();  // the first track's cover when it has none: the tracks stay out
    header.tracks.clear();
    snapshot.entries.reserve(m_tracks.entries().size() + 1);
    snapshot.entries.push_back({.item = std::move(header), .at = {}, .repostedBy = std::nullopt});
    // Local overlay tracks (id < 0) live in LocalSourceStore and are never written into SoundCloud snapshots.
    for (const api::Entry& entry : m_tracks.entries()) {
        if (api::itemId(entry.item) >= 0) {
            snapshot.entries.push_back(entry);
        }
    }
    m_snapshots->save(snapshotKey(), std::move(snapshot));
    m_savedTag = m_playlist.lastModified;
}

QString PlaylistDetail::artwork() const
{
    const QString url = m_playlist.artwork();
    return url.isEmpty() ? QString() : api::sizedArtwork(url, 500);
}

QVariant PlaylistDetail::likes() const
{
    return count(m_playlist.likesCount);
}

QDateTime PlaylistDetail::published() const
{
    return m_playlist.publishedAt.isValid() ? m_playlist.publishedAt : m_playlist.createdAt;
}

UserDetail::UserDetail(api::IApiClient& client, api::Id id, int pageSize, QObject* parent)
    : QObject(parent)
    , m_client(client)
    , m_id(id)
    , m_pageSize(pageSize)
    , m_tracks(client)
    , m_playlists(client)
{
    reload();
}

void UserDetail::reload()
{
    m_request.cancel();
    m_loading = true;
    m_error = -1;
    Q_EMIT changed();
    m_request = api::fetch(m_client, api::endpoints::user(m_id), this, [this](Result<api::User> user) {
        m_loading = false;
        if (!user) {
            m_error = static_cast<int>(user.error().code);
        } else {
            m_user = std::move(*user);
        }
        Q_EMIT changed();
    });
    m_tracks.setSource([id = m_id](int limit) { return api::endpoints::userTracks(id, limit); }, m_pageSize);
    if (m_playlistsLoaded) {
        m_playlistsLoaded = false;
        loadPlaylists();
    }
}

void UserDetail::loadPlaylists()
{
    if (m_playlistsLoaded) {
        return;
    }
    m_playlistsLoaded = true;
    m_playlists.setSource([id = m_id](int limit) { return api::endpoints::userPlaylists(id, limit); }, m_pageSize);
}

QString UserDetail::avatar() const
{
    return m_user.avatarUrl.isEmpty() ? QString() : api::sizedArtwork(m_user.avatarUrl, 500);
}

QString UserDetail::location() const
{
    return m_user.city;
}

QVariant UserDetail::followers() const
{
    return count(m_user.followersCount);
}

QVariant UserDetail::followings() const
{
    return count(m_user.followingsCount);
}

QVariant UserDetail::trackCount() const
{
    return count(m_user.trackCount);
}

TrackDetail::TrackDetail(api::IApiClient& client, api::Id id, int pageSize, QObject* parent)
    : QObject(parent)
    , m_client(client)
    , m_id(id)
    , m_pageSize(pageSize)
    , m_self(client)
    , m_related(client)
    , m_playlists(client)
    , m_comments(client)
{
    reload();
}

void TrackDetail::reload()
{
    m_request.cancel();
    m_loading = true;
    m_error = -1;
    Q_EMIT changed();
    m_request = api::fetch(m_client, api::endpoints::trackDetail(m_id), this, [this](Result<api::Track> track) {
        m_loading = false;
        if (!track) {
            m_error = static_cast<int>(track.error().code);
            Q_EMIT changed();
            return;
        }
        const bool newWaveform = track->waveformUrl != m_track.waveformUrl;
        m_track = std::move(*track);
        m_self.setEntries({{.item = m_track, .at = {}, .repostedBy = std::nullopt}});
        Q_EMIT changed();
        if (newWaveform || m_waveform.isEmpty()) {
            loadWaveform();
        }
    });
    m_related.setSource([id = m_id](int limit) { return api::endpoints::related(id, limit); }, m_pageSize);
    if (m_playlistsLoaded) {
        m_playlistsLoaded = false;
        loadPlaylists();
    }
    if (m_commentsLoaded) {
        m_commentsLoaded = false;
        loadComments();
    }
}

void TrackDetail::loadWaveform()
{
    m_waveformRequest.cancel();
    if (m_track.waveformUrl.isEmpty()) {
        return;
    }
    m_waveformRequest = api::fetch(m_client, api::endpoints::waveform(m_track.waveformUrl), this,
                                   [this](Result<api::Waveform> waveform) {
                                       if (!waveform) {
                                           return;  // the page simply shows no waveform
                                       }
                                       m_waveform = QList<float>(waveform->samples.begin(), waveform->samples.end());
                                       Q_EMIT changed();
                                   });
}

void TrackDetail::loadPlaylists()
{
    if (m_playlistsLoaded) {
        return;
    }
    m_playlistsLoaded = true;
    m_playlists.setSource([id = m_id](int limit) { return api::endpoints::trackPlaylists(id, limit); }, m_pageSize);
}

void TrackDetail::loadComments()
{
    if (m_commentsLoaded) {
        return;
    }
    m_commentsLoaded = true;
    m_comments.load(m_id, m_pageSize);
}

QString TrackDetail::artwork() const
{
    const QString& url = m_track.artwork();
    return url.isEmpty() ? QString() : api::sizedArtwork(url, 500);
}

QVariant TrackDetail::plays() const
{
    return count(m_track.playbackCount);
}

QVariant TrackDetail::likes() const
{
    return count(m_track.likesCount);
}

QVariant TrackDetail::reposts() const
{
    return count(m_track.repostsCount);
}

QVariant TrackDetail::comments() const
{
    return count(m_track.commentCount);
}

QStringList TrackDetail::tags() const
{
    QStringList tags = api::splitTags(m_track.tagList);
    // The genre is shown on its own.
    tags.removeIf([this](const QString& tag) { return tag.compare(m_track.genre, Qt::CaseInsensitive) == 0; });
    return tags;
}

QDateTime TrackDetail::released() const
{
    return m_track.releasedAt.isValid() ? m_track.releasedAt : m_track.createdAt;
}

}  // namespace noctara::models
