#include "models/Details.hpp"

#include "api/Endpoints.hpp"

namespace noctara::models {

namespace {

QVariant count(std::int64_t value)
{
    return value < 0 ? QVariant() : QVariant::fromValue<qint64>(value);
}

QString webProfileLabel(const api::WebProfile& profile)
{
    if (const QString title = profile.title.trimmed(); !title.isEmpty()) {
        return title;
    }
    const QString network = profile.network.trimmed();
    if (!network.isEmpty() && network != u"personal" && network != u"other") {
        QString label = network;
        label[0] = label[0].toUpper();
        return label;
    }
    const QString host = QUrl(profile.url).host();
    return host.startsWith(u"www.") ? host.sliced(4) : host;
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
        m_loading = true;
        // Saved as the playlist (header, without tracks) followed by its tracks. Load the local snapshot first so
        // m_savedTag is populated before the API answer arrives (otherwise a cached HTTP hit can beat disk I/O and
        // falsely trigger a full re-hydration).
        m_snapshots->load(snapshotKey(), this, [this](std::optional<api::Snapshot> snapshot) {
            if (!m_fetched && snapshot && !snapshot->entries.empty() && snapshot->complete) {
                if (auto* header = std::get_if<api::Playlist>(&snapshot->entries.front().item);
                    header != nullptr && header->id == m_id) {
                    m_playlist = std::move(*header);
                    m_savedTag = snapshot->tag;
                    snapshot->entries.erase(snapshot->entries.begin());
                    applyTracksWithOverlay(std::move(snapshot->entries));
                    Q_EMIT changed();
                }
            }
            if (m_generation == 0) {
                reload();
            }
        });
    } else {
        reload();
    }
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
    const qint64 extra = m_localSources != nullptr ? m_localSources->playlistLocalDurationMs(m_id) : 0;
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
    const int generation = ++m_generation;
    m_loading = true;
    m_error = -1;
    Q_EMIT changed();
    m_request =
        api::fetch(m_client, api::endpoints::playlist(m_id), this, [this, generation](Result<api::Playlist> playlist) {
            if (generation != m_generation) {
                return;
            }
            m_loading = false;
            if (!playlist) {
                m_error = static_cast<int>(playlist.error().code);
                Q_EMIT changed();
                return;
            }
            m_fetched = true;
            m_playlist = std::move(*playlist);
            const bool unchanged =
                !m_savedTag.isEmpty() && m_savedTag == m_playlist.lastModified && m_tracks.count() > 0;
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

UserDetail::UserDetail(api::IApiClient& client, api::Id id, int pageSize, api::LocalSourceStore* localSources,
                       QObject* parent)
    : QObject(parent)
    , m_client(client)
    , m_id(id)
    , m_pageSize(pageSize)
    , m_spotlight(client)
    , m_all(client)
    , m_topTracks(client)
    , m_tracks(client)
    , m_albums(client)
    , m_playlists(client)
    , m_reposts(client)
    , m_likes(client)
    , m_following(client)
    , m_followers(client)
{
    for (CollectionModel* model : {&m_spotlight, &m_all, &m_topTracks, &m_tracks, &m_reposts, &m_likes}) {
        model->setLocalSources(localSources);
    }
    reload();
}

void UserDetail::reload()
{
    m_request.cancel();
    m_webProfilesRequest.cancel();
    const int generation = ++m_generation;
    m_loading = true;
    m_error = -1;
    Q_EMIT changed();
    m_request = api::fetch(m_client, api::endpoints::user(m_id), this, [this, generation](Result<api::User> user) {
        if (generation != m_generation) {
            return;
        }
        m_loading = false;
        if (!user) {
            m_error = static_cast<int>(user.error().code);
        } else {
            m_user = std::move(*user);
        }
        Q_EMIT changed();
    });
    m_webProfilesRequest = api::fetch(m_client, api::endpoints::userWebProfiles(m_id), this,
                                      [this, generation](Result<std::vector<api::WebProfile>> profiles) {
                                          if (generation != m_generation || !profiles) {
                                              return;  // links are optional; the profile renders cleanly without them
                                          }
                                          m_webProfiles = std::move(*profiles);
                                          Q_EMIT changed();
                                      });
    m_spotlight.setSource([id = m_id](int limit) { return api::endpoints::userSpotlight(id, limit); }, 10);
    m_tracks.setSource([id = m_id](int limit) { return api::endpoints::userTracks(id, limit); }, m_pageSize);
    const auto reloadIfLoaded = [this](bool& loaded, const QString& tab) {
        if (loaded) {
            loaded = false;
            loadTab(tab);
        }
    };
    reloadIfLoaded(m_allLoaded, QStringLiteral("all"));
    reloadIfLoaded(m_topTracksLoaded, QStringLiteral("popular"));
    reloadIfLoaded(m_albumsLoaded, QStringLiteral("albums"));
    reloadIfLoaded(m_playlistsLoaded, QStringLiteral("playlists"));
    reloadIfLoaded(m_repostsLoaded, QStringLiteral("reposts"));
    reloadIfLoaded(m_likesLoaded, QStringLiteral("likes"));
    reloadIfLoaded(m_followingLoaded, QStringLiteral("following"));
    reloadIfLoaded(m_followersLoaded, QStringLiteral("followers"));
}

void UserDetail::loadTab(const QString& tab)
{
    if (tab == u"all") {
        if (!m_allLoaded) {
            m_allLoaded = true;
            m_all.setSource([id = m_id](int limit) { return api::endpoints::userStream(id, limit); }, m_pageSize);
        }
    } else if (tab == u"popular") {
        if (!m_topTracksLoaded) {
            m_topTracksLoaded = true;
            m_topTracks.setSource([id = m_id](int limit) { return api::endpoints::userTopTracks(id, limit); },
                                  m_pageSize);
        }
    } else if (tab == u"albums") {
        if (!m_albumsLoaded) {
            m_albumsLoaded = true;
            m_albums.setSource([id = m_id](int limit) { return api::endpoints::userAlbums(id, limit); }, m_pageSize);
        }
    } else if (tab == u"playlists") {
        if (!m_playlistsLoaded) {
            m_playlistsLoaded = true;
            m_playlists.setSource(
                [id = m_id](int limit) { return api::endpoints::userPlaylistsWithoutAlbums(id, limit); }, m_pageSize);
        }
    } else if (tab == u"reposts") {
        if (!m_repostsLoaded) {
            m_repostsLoaded = true;
            m_reposts.setSource([id = m_id](int limit) { return api::endpoints::userReposts(id, limit); }, m_pageSize);
        }
    } else if (tab == u"likes") {
        if (!m_likesLoaded) {
            m_likesLoaded = true;
            m_likes.setSource([id = m_id](int limit) { return api::endpoints::userLikes(id, limit); }, m_pageSize);
        }
    } else if (tab == u"following") {
        if (!m_followingLoaded) {
            m_followingLoaded = true;
            m_following.setSource([id = m_id](int limit) { return api::endpoints::followings(id, limit); }, m_pageSize);
        }
    } else if (tab == u"followers" && !m_followersLoaded) {
        m_followersLoaded = true;
        m_followers.setSource([id = m_id](int limit) { return api::endpoints::userFollowers(id, limit); }, m_pageSize);
    }
}

void UserDetail::loadPlaylists()
{
    loadTab(QStringLiteral("playlists"));
}

QString UserDetail::avatar() const
{
    return m_user.avatarUrl.isEmpty() ? QString() : api::sizedArtwork(m_user.avatarUrl, 500);
}

QString UserDetail::location() const
{
    QString city = m_user.city.trimmed();
    QString country = m_user.countryCode.trimmed();
    if (city.isEmpty()) {
        return country;
    }
    if (country.isEmpty() || city.endsWith(country, Qt::CaseInsensitive)) {
        return city;
    }
    return city + QStringLiteral(", ") + country;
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

QVariant UserDetail::playlistCount() const
{
    return count(m_user.playlistCount);
}

QVariant UserDetail::likesCount() const
{
    return count(m_user.likesCount);
}

QVariant UserDetail::repostsCount() const
{
    return count(m_user.repostsCount);
}

QVariantList UserDetail::webProfiles() const
{
    QVariantList out;
    out.reserve(static_cast<qsizetype>(m_webProfiles.size()));
    for (const api::WebProfile& profile : m_webProfiles) {
        out.append(QVariantMap{{QStringLiteral("network"), profile.network},
                               {QStringLiteral("label"), webProfileLabel(profile)},
                               {QStringLiteral("url"), profile.url}});
    }
    return out;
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
    const int generation = ++m_generation;
    m_loading = true;
    m_error = -1;
    Q_EMIT changed();
    m_request =
        api::fetch(m_client, api::endpoints::trackDetail(m_id), this, [this, generation](Result<api::Track> track) {
            if (generation != m_generation) {
                return;
            }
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
    const int generation = ++m_waveformGeneration;
    if (m_track.waveformUrl.isEmpty()) {
        return;
    }
    m_waveformRequest = api::fetch(m_client, api::endpoints::waveform(m_track.waveformUrl), this,
                                   [this, generation](Result<api::Waveform> waveform) {
                                       if (generation != m_waveformGeneration || !waveform) {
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
