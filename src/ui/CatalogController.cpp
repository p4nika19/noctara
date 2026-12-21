#include "ui/CatalogController.hpp"

#include "api/ApiService.hpp"
#include "api/LocalSources.hpp"

#include "i18n/ErrorMessages.hpp"
#include "net/Transport.hpp"
#include "ui/AccountController.hpp"

#include <QCoreApplication>
#include <QQmlEngine>

#include <chrono>

namespace noctara::ui {

namespace {

api::endpoints::SearchKind toSearchKind(const QString& kind)
{
    using api::endpoints::SearchKind;
    if (kind == u"tracks") {
        return SearchKind::Tracks;
    }
    if (kind == u"playlists") {
        return SearchKind::Playlists;
    }
    if (kind == u"albums") {
        return SearchKind::Albums;
    }
    if (kind == u"users") {
        return SearchKind::Users;
    }
    return SearchKind::All;
}

}  // namespace

struct Genre {
    const char* id;
    const char* label;
};

// The genres SoundCloud keeps trending playlists for (soundcloud:system-playlists:trending-by-genre:<id>). Labels
// are ours, so they are translated.
constexpr Genre kGenres[] = {
    {"all-genres", QT_TRANSLATE_NOOP("Genres", "All genres")},
    {"afrobeat", QT_TRANSLATE_NOOP("Genres", "Afrobeat")},
    {"alternative-hip-hop", QT_TRANSLATE_NOOP("Genres", "Alternative Hip-hop")},
    {"alternative-rock", QT_TRANSLATE_NOOP("Genres", "Alternative Rock")},
    {"ambient", QT_TRANSLATE_NOOP("Genres", "Ambient")},
    {"dancehall", QT_TRANSLATE_NOOP("Genres", "Dancehall")},
    {"dubstep", QT_TRANSLATE_NOOP("Genres", "Dubstep")},
    {"electronic", QT_TRANSLATE_NOOP("Genres", "Electronic")},
    {"folk", QT_TRANSLATE_NOOP("Genres", "Folk")},
    {"hardcore", QT_TRANSLATE_NOOP("Genres", "Hardcore")},
    {"hip-hop", QT_TRANSLATE_NOOP("Genres", "Hip-hop")},
    {"house", QT_TRANSLATE_NOOP("Genres", "House")},
    {"indie", QT_TRANSLATE_NOOP("Genres", "Indie")},
    {"latin", QT_TRANSLATE_NOOP("Genres", "Latin")},
    {"metal", QT_TRANSLATE_NOOP("Genres", "Metal")},
    {"pop", QT_TRANSLATE_NOOP("Genres", "Pop")},
    {"r-n-b", QT_TRANSLATE_NOOP("Genres", "R&B")},
    {"reggae", QT_TRANSLATE_NOOP("Genres", "Reggae")},
    {"rock", QT_TRANSLATE_NOOP("Genres", "Rock")},
    {"trap", QT_TRANSLATE_NOOP("Genres", "Trap")},
};

CatalogController::CatalogController(api::ApiService& api, AccountController& account, api::SnapshotStore& snapshots,
                                     api::LocalSourceStore* localSources, QObject* parent)
    : QObject(parent)
    , m_api(api)
    , m_account(account)
    , m_snapshots(snapshots)
    , m_localSources(localSources)
    , m_search(api.client())
    , m_feed(api.client())
    , m_likes(api.client())
    , m_history(api.client())
    , m_library(api.client())
    , m_following(api.client())
    , m_charts(api.client())
    , m_dailyDrops(api.client())
    , m_weeklyWave(api.client())
{
    for (models::CollectionModel* model :
         {&m_search, &m_feed, &m_likes, &m_history, &m_charts, &m_dailyDrops, &m_weeklyWave}) {
        model->setLocalSources(m_localSources);
    }
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(kTypingPause);
    connect(&m_debounce, &QTimer::timeout, this, &CatalogController::start);
    connect(&m_search, &models::CollectionModel::stateChanged, this, &CatalogController::onSearchStateChanged);
    connect(&m_account, &AccountController::changed, this, &CatalogController::accountChanged);
    connect(&m_likes, &models::CollectionModel::listChanged, this, &CatalogController::likesChanged);
    if (m_localSources != nullptr) {
        connect(m_localSources, &api::LocalSourceStore::likesChanged, this, [this] {
            mergeLocalLikes();
            ++m_likedRevision;
            Q_EMIT likedChanged();
        });
        connect(m_localSources, &api::LocalSourceStore::sourceChanged, this, [this](qint64 id) {
            if (id < 0) {
                mergeLocalLikes();
            }
        });
    }
}

QVariantList CatalogController::genres() const
{
    QVariantList out;
    for (const Genre& genre : kGenres) {
        out.append(QVariantMap{{QStringLiteral("id"), QString::fromLatin1(genre.id)},
                               {QStringLiteral("label"), QCoreApplication::translate("Genres", genre.label)}});
    }
    return out;
}

void CatalogController::accountChanged()
{
    const qint64 id = m_account.userId();
    if (id == m_accountId || (id == 0 && m_account.signedIn())) {
        return;  // unchanged, or signed in but not confirmed yet (the remembered account stands in meanwhile)
    }
    if (m_account.state() == AccountController::Verifying) {
        return;  // a candidate token is being checked: the account changes only once it is accepted
    }
    const qint64 previous = m_accountId;
    m_accountId = id;
    ++m_accountGeneration;
    m_likeOverrides.clear();
    m_likeSeq.clear();
    m_playlistWrites.clear();
    m_playlistTrackIds.clear();
    m_loadedTrackPlaylists.clear();
    ++m_likedRevision;
    Q_EMIT likedChanged();
    // Saved lists belong to one account: another account (or none) never sees them, and they are deleted.
    m_snapshots.setAccount(std::max<qint64>(id, 0));
    if (previous > 0 && previous != id) {
        m_snapshots.forget(previous);
    }
    if (previous <= 0 && id > 0) {
        // The signed-in account became known (/me answered): lists loaded so far already belong to it. Likes and
        // following, which need the id, load when their page asks again.
        return;
    }
    // Personal lists belong to the account: reload those already shown for another account, forget the others.
    // Signed out, nothing is reloaded: the lists would only fail, and the next sign-in would then take them as
    // loaded for it (above). Pages ask again once signed in.
    const QStringList shown = m_loaded;
    m_loaded.clear();
    for (models::CollectionModel* model :
         {&m_feed, &m_likes, &m_history, &m_library, &m_following, &m_dailyDrops, &m_weeklyWave}) {
        model->clear();
    }
    for (const QString& list : shown) {
        if (list == u"charts") {
            m_loaded.append(list);
        } else if (id > 0) {
            ensure(list);
        }
    }
}

void CatalogController::ensure(const QString& list)
{
    if (m_loaded.contains(list)) {
        return;
    }
    load(list);
}

api::Id CatalogController::accountId()
{
    api::Id me = m_account.userId();
    if (me == 0 && m_account.signedIn() && m_accountId <= 0) {
        // A saved session: until SoundCloud confirms who it is, the account the saved lists belong to stands in,
        // so they show at once. accountChanged() replaces them if /me says otherwise.
        me = m_snapshots.lastAccount();
        if (me > 0) {
            m_accountId = me;
            m_snapshots.setAccount(me);
        }
    }
    return me > 0 ? me : std::max<qint64>(m_accountId, 0);
}

void CatalogController::load(const QString& list)
{
    const api::Id me = accountId();
    const int page = m_api.pageSize();
    if (list == u"charts") {
        m_charts.clear();
        m_charts.setSource([genre = m_chartGenre](int /*limit*/) { return api::endpoints::trending(genre); }, page);
    } else if (list == u"daily-drops") {
        if (me == 0) {
            return;
        }
        m_dailyDrops.setSource([](int /*limit*/) { return api::endpoints::dailyDrops(); }, page);
    } else if (list == u"weekly-wave") {
        if (me == 0) {
            return;
        }
        m_weeklyWave.setSource([](int /*limit*/) { return api::endpoints::weeklyWave(); }, page);
    } else if (list == u"feed") {
        m_feed.setSource([](int limit) { return api::endpoints::stream(limit); }, page);
    } else if (list == u"history") {
        m_history.setSource([](int limit) { return api::endpoints::history(limit); }, page);
    } else if (list == u"library") {
        if (me == 0) {
            return;  // the snapshot belongs to the account: wait until it is known
        }
        // Loaded completely, shown from the snapshot meanwhile.
        m_library.setSyncedSource([](int limit) { return api::endpoints::library(limit); }, &m_snapshots,
                                  QStringLiteral("library"));
    } else if (list == u"likes") {
        if (me == 0) {
            return;  // known once /me answered; accountChanged() loads it then
        }
        m_likes.setSyncedSource([me](int limit) { return api::endpoints::userLikes(me, limit); }, &m_snapshots,
                                QStringLiteral("likes"));
    } else if (list == u"following") {
        if (me == 0) {
            return;
        }
        m_following.setSource([me](int limit) { return api::endpoints::followings(me, limit); }, page);
    } else {
        return;
    }
    m_loaded.append(list);
}

void CatalogController::setChartGenre(const QString& genre)
{
    if (genre == m_chartGenre) {
        return;
    }
    m_chartGenre = genre.isEmpty() ? QStringLiteral("all-genres") : genre;
    Q_EMIT chartChanged();
    m_loaded.removeAll(QStringLiteral("charts"));
    load(QStringLiteral("charts"));
}

template <class Detail, class Make>
Detail* CatalogController::detail(QHash<qint64, std::shared_ptr<Detail>>& cache, QList<qint64>& recent, qint64 id,
                                  Make make)
{
    auto it = cache.find(id);
    if (it == cache.end()) {
        auto created = std::shared_ptr<Detail>(make(), [](Detail* d) { d->deleteLater(); });
        // Parent to the controller so shutdown (~QObject) still frees entries whose deleteLater() runs after exec().
        created->setParent(this);
        QQmlEngine::setObjectOwnership(created.get(), QQmlEngine::CppOwnership);
        it = cache.insert(id, std::move(created));
    }
    Detail* detail = it->get();
    recent.removeAll(id);
    recent.append(id);
    while (recent.size() > kKeptDetails) {
        // The deleter uses deleteLater(): QML may still hold the oldest page until the event loop runs.
        cache.remove(recent.takeFirst());
    }
    return detail;
}

api::Id CatalogController::currentAccountId() const noexcept
{
    const api::Id me = m_account.userId();
    return me > 0 ? me : std::max<qint64>(m_accountId, 0);
}

QString CatalogController::playlistTitle(api::Id playlistId) const
{
    if (const auto it = m_playlists.constFind(playlistId); it != m_playlists.cend() && !(*it)->title().isEmpty()) {
        return (*it)->title();
    }
    for (const api::Entry& entry : m_library.entries()) {
        if (const auto* pl = std::get_if<api::Playlist>(&entry.item); pl != nullptr && pl->id == playlistId) {
            return pl->title;
        }
    }
    return {};
}

void CatalogController::mergeLocalLikes()
{
    if (m_localSources == nullptr || m_mergingLikes) {
        return;
    }
    const api::Id me = currentAccountId();
    std::vector<api::Entry> locals = m_localSources->likedLocalEntries(me);
    std::vector<api::Entry> remote;
    remote.reserve(m_likes.entries().size());
    for (const api::Entry& entry : m_likes.entries()) {
        if (api::itemId(entry.item) >= 0) {
            remote.push_back(entry);
        }
    }
    std::vector<api::Entry> merged;
    merged.reserve(remote.size() + locals.size());
    std::size_t li = 0;
    for (api::Entry& r : remote) {
        while (li < locals.size() && (!r.at.isValid() || locals[li].at >= r.at)) {
            merged.push_back(std::move(locals[li++]));
        }
        merged.push_back(std::move(r));
    }
    while (li < locals.size()) {
        merged.push_back(std::move(locals[li++]));
    }
    bool same = merged.size() == m_likes.entries().size();
    for (std::size_t i = 0; same && i < merged.size(); ++i) {
        if (api::itemId(merged[i].item) != api::itemId(m_likes.entries()[i].item)) {
            same = false;
        }
    }
    if (same) {
        return;
    }
    m_mergingLikes = true;
    m_likes.applyEntries(std::move(merged));
    m_mergingLikes = false;
}

models::PlaylistDetail* CatalogController::playlist(qint64 id)
{
    return detail(m_playlists, m_recentPlaylists, id, [&] {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): owned by the shared_ptr, deleted via deleteLater()
        return new models::PlaylistDetail(m_api.client(), id, &m_snapshots, m_localSources);
    });
}

models::UserDetail* CatalogController::user(qint64 id)
{
    return detail(m_users, m_recentUsers, id, [&] {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): owned by the shared_ptr, deleted via deleteLater()
        return new models::UserDetail(m_api.client(), id, m_api.pageSize(), m_localSources);
    });
}

models::TrackDetail* CatalogController::track(qint64 id)
{
    return detail(m_tracks, m_recentTracks, id, [&] {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): owned by the shared_ptr, deleted via deleteLater()
        return new models::TrackDetail(m_api.client(), id, m_api.pageSize());
    });
}

void CatalogController::likesChanged()
{
    if (!m_mergingLikes) {
        mergeLocalLikes();
    }
    m_likedIds.clear();
    for (const api::Entry& entry : m_likes.entries()) {
        if (const auto* track = std::get_if<api::Track>(&entry.item); track != nullptr && track->id > 0) {
            m_likedIds.insert(track->id);
        }
    }
    ++m_likedRevision;
    Q_EMIT likedChanged();
}

bool CatalogController::isLiked(qint64 trackId) const
{
    if (trackId < 0) {
        return m_localSources != nullptr && m_localSources->isLocalLiked(currentAccountId(), trackId);
    }
    const auto pending = m_likeOverrides.constFind(trackId);
    return pending != m_likeOverrides.cend() ? *pending : m_likedIds.contains(trackId);
}

void CatalogController::toggleLike(qint64 trackId)
{
    if (trackId < 0) {
        if (m_localSources == nullptr) {
            return;
        }
        const api::Id me = m_account.signedIn() ? accountId() : 0;
        const bool liked = m_localSources->toggleLocalLike(me, trackId);
        Q_EMIT notice(QStringLiteral("info"), liked ? tr("Added to local likes.") : tr("Removed from local likes."));
        return;
    }
    const api::Id me = accountId();
    if (me <= 0 || !m_account.signedIn()) {
        Q_EMIT notice(QStringLiteral("info"), tr("Sign in to like tracks."));
        return;
    }
    ensure(QStringLiteral("likes"));
    const bool like = !isLiked(trackId);
    const quint64 seq = ++m_nextLikeSeq;
    m_likeSeq.insert(trackId, seq);
    m_likeOverrides.insert(trackId, like);
    ++m_likedRevision;
    Q_EMIT likedChanged();
    const quint64 generation = m_accountGeneration;
    api::fetch(m_api.client(), api::endpoints::likeTrack(me, trackId, like), this,
               [this, trackId, like, generation, seq](Result<api::Done> done) {
                   if (generation != m_accountGeneration || m_likeSeq.value(trackId) != seq) {
                       return;
                   }
                   if (!done) {
                       m_likeSeq.remove(trackId);
                       m_likeOverrides.remove(trackId);
                       ++m_likedRevision;
                       Q_EMIT likedChanged();
                       Q_EMIT notice(QStringLiteral("error"),
                                     tr("Could not change the like: %1").arg(i18n::errorMessage(done.error().code)));
                       return;
                   }
                   if (!like) {
                       m_likeSeq.remove(trackId);
                       std::vector<api::Entry> entries = m_likes.entries();
                       std::erase_if(entries, [trackId](const api::Entry& entry) {
                           const auto* track = std::get_if<api::Track>(&entry.item);
                           return track != nullptr && track->id == trackId;
                       });
                       m_likeOverrides.remove(trackId);
                       m_likes.applyEntries(std::move(entries));
                       return;
                   }
                   // The new like goes on top of the list, as SoundCloud orders it.
                   api::fetch(m_api.client(), api::endpoints::track(trackId), this,
                              [this, trackId, generation, seq](Result<api::Track> track) {
                                  if (generation != m_accountGeneration || m_likeSeq.value(trackId) != seq) {
                                      return;
                                  }
                                  m_likeSeq.remove(trackId);
                                  m_likeOverrides.remove(trackId);
                                  if (track) {
                                      std::vector<api::Entry> entries = m_likes.entries();
                                      entries.insert(entries.begin(), {.item = std::move(*track),
                                                                       .at = QDateTime::currentDateTimeUtc(),
                                                                       .repostedBy = std::nullopt});
                                      m_likes.applyEntries(std::move(entries));
                                  } else {
                                      m_likes.reload();  // liked, but the track could not be read: sync instead
                                      likesChanged();
                                  }
                              });
               });
}

QVariantList CatalogController::ownPlaylists(qint64 trackId)
{
    ensure(QStringLiteral("library"));
    const api::Id me = accountId();
    QVariantList out;
    for (const api::Entry& entry : m_library.entries()) {
        const auto* playlist = std::get_if<api::Playlist>(&entry.item);
        if (playlist == nullptr || playlist->album || playlist->user.id != me) {
            continue;
        }
        bool inPlaylist = false;
        if (trackId < 0) {
            inPlaylist = m_localSources != nullptr && m_localSources->playlistContainsLocal(playlist->id, trackId);
        } else if (trackId > 0) {
            if (const auto it = m_playlistTrackIds.constFind(playlist->id); it != m_playlistTrackIds.cend()) {
                inPlaylist = it->contains(trackId);
            }
            if (!inPlaylist) {
                if (const auto it2 = m_playlists.constFind(playlist->id); it2 != m_playlists.cend()) {
                    inPlaylist = (*it2)->containsTrack(trackId);
                }
            }
        }
        const qint64 extraLocal =
            m_localSources != nullptr ? static_cast<qint64>(m_localSources->playlistLocalIds(playlist->id).size()) : 0;
        out.append(
            QVariantMap{{QStringLiteral("id"), QVariant::fromValue<qint64>(playlist->id)},
                        {QStringLiteral("title"), playlist->title},
                        {QStringLiteral("trackCount"), QVariant::fromValue<qint64>(playlist->trackCount + extraLocal)},
                        {QStringLiteral("alreadyIn"), inPlaylist}});
    }
    return out;
}

void CatalogController::loadTrackPlaylists(qint64 trackId)
{
    if (trackId <= 0 || m_loadedTrackPlaylists.contains(trackId)) {
        return;
    }
    m_loadedTrackPlaylists.insert(trackId);
    const quint64 generation = m_accountGeneration;
    api::fetch(m_api.client(), api::endpoints::trackPlaylists(trackId, 50), this,
               [this, trackId, generation](Result<api::Page<api::Entry>> result) {
                   if (generation != m_accountGeneration) {
                       return;
                   }
                   if (!result) {
                       m_loadedTrackPlaylists.remove(trackId);  // allow retry after transient failure
                       return;
                   }
                   for (const api::Entry& entry : result->items) {
                       if (const auto* playlist = std::get_if<api::Playlist>(&entry.item)) {
                           m_playlistTrackIds[playlist->id].insert(trackId);
                       }
                   }
                   Q_EMIT trackPlaylistsChanged(trackId);
               });
}

void CatalogController::addToPlaylist(qint64 playlistId, qint64 trackId)
{
    if (playlistId <= 0 || trackId == 0) {
        return;
    }
    if (trackId < 0) {
        if (m_localSources == nullptr) {
            return;
        }
        const QString title = playlistTitle(playlistId);
        if (m_localSources->addLocalToPlaylist(playlistId, trackId)) {
            Q_EMIT notice(QStringLiteral("success"),
                          title.isEmpty() ? tr("Added to playlist locally.") : tr("Added to “%1” locally.").arg(title));
        } else {
            Q_EMIT notice(QStringLiteral("info"),
                          title.isEmpty() ? tr("Already in this playlist.") : tr("Already in “%1”.").arg(title));
        }
        return;
    }
    if (!m_account.signedIn()) {
        Q_EMIT notice(QStringLiteral("info"), tr("Sign in to add tracks to playlists."));
        return;
    }
    std::deque<PlaylistWrite>& queue = m_playlistWrites[playlistId];
    queue.push_back({.trackId = trackId, .add = true});
    if (queue.size() == 1) {
        writeNextToPlaylist(playlistId);
    }
}

// Read, then write the whole list back: SoundCloud replaces a playlist's tracks as a whole, so every add and remove
// is applied to the list as it is now (never to a cached copy), serialized one change at a time per playlist.
void CatalogController::writeNextToPlaylist(api::Id playlistId)
{
    const auto queue = m_playlistWrites.constFind(playlistId);
    if (queue == m_playlistWrites.cend() || queue->empty()) {
        m_playlistWrites.remove(playlistId);
        return;
    }
    const PlaylistWrite edit = queue->front();
    const quint64 generation = m_accountGeneration;
    const auto failed = [this, add = edit.add](ErrorCode code) {
        Q_EMIT notice(QStringLiteral("error"),
                      (add ? tr("Could not add the track: %1") : tr("Could not remove the track: %1"))
                          .arg(i18n::errorMessage(code)));
    };
    api::fetch(m_api.client(), api::endpoints::playlistForEdit(playlistId), this,
               [this, playlistId, edit, failed, generation](Result<api::Playlist> current) {
                   if (generation != m_accountGeneration) {
                       return;
                   }
                   if (!current) {
                       failed(current.error().code);
                       finishPlaylistWrite(playlistId);
                       return;
                   }
                   std::vector<api::Id> ids;
                   ids.reserve(current->tracks.size() + (edit.add ? 1 : 0));
                   if (edit.add) {
                       for (const api::Track& track : current->tracks) {
                           ids.push_back(track.id);
                       }
                       if (std::ranges::find(ids, edit.trackId) != ids.end()) {
                           Q_EMIT notice(QStringLiteral("info"), tr("Already in “%1”.").arg(current->title));
                           finishPlaylistWrite(playlistId);
                           return;
                       }
                       ids.push_back(edit.trackId);
                   } else {
                       bool found = false;
                       for (const api::Track& track : current->tracks) {
                           if (track.id == edit.trackId && !found) {
                               found = true;
                               continue;
                           }
                           ids.push_back(track.id);
                       }
                       if (!found) {
                           finishPlaylistWrite(playlistId);
                           return;
                       }
                   }
                   api::fetch(m_api.client(), api::endpoints::setPlaylistTracks(playlistId, ids), this,
                              [this, playlistId, edit, failed, generation](Result<api::Playlist> updated) {
                                  if (generation != m_accountGeneration) {
                                      return;
                                  }
                                  if (!updated) {
                                      failed(updated.error().code);
                                  } else {
                                      if (edit.add) {
                                          m_playlistTrackIds[playlistId].insert(edit.trackId);
                                          Q_EMIT notice(QStringLiteral("success"),
                                                        tr("Added to “%1”.").arg(updated->title));
                                      } else {
                                          m_playlistTrackIds[playlistId].remove(edit.trackId);
                                          Q_EMIT notice(QStringLiteral("success"),
                                                        tr("Removed from “%1”.").arg(updated->title));
                                      }
                                      playlistUpdated(*updated);
                                  }
                                  finishPlaylistWrite(playlistId);
                              });
               });
}

void CatalogController::removeFromPlaylist(qint64 playlistId, qint64 trackId)
{
    if (playlistId <= 0 || trackId == 0) {
        return;
    }
    if (trackId < 0) {
        if (m_localSources != nullptr && m_localSources->removeLocalFromPlaylist(playlistId, trackId)) {
            const QString title = playlistTitle(playlistId);
            Q_EMIT notice(QStringLiteral("success"),
                          title.isEmpty() ? tr("Removed from playlist.") : tr("Removed from “%1”.").arg(title));
        }
        return;
    }
    if (!m_account.signedIn()) {
        Q_EMIT notice(QStringLiteral("info"), tr("Sign in to edit playlists."));
        return;
    }
    std::deque<PlaylistWrite>& queue = m_playlistWrites[playlistId];
    queue.push_back({.trackId = trackId, .add = false});
    if (queue.size() == 1) {
        writeNextToPlaylist(playlistId);
    }
}

void CatalogController::finishPlaylistWrite(api::Id playlistId)
{
    const auto queue = m_playlistWrites.find(playlistId);
    if (queue != m_playlistWrites.end() && !queue->empty()) {
        queue->pop_front();
    }
    writeNextToPlaylist(playlistId);
}

void CatalogController::createPlaylist(const QString& title, bool isPrivate, qint64 trackId)
{
    createPlaylistWithTracks(title, isPrivate, trackId != 0 ? QVariantList{trackId} : QVariantList{});
}

void CatalogController::createPlaylistWithTracks(const QString& title, bool isPrivate, const QVariantList& trackIds)
{
    if (!m_account.signedIn()) {
        Q_EMIT notice(QStringLiteral("info"), tr("Sign in to create playlists."));
        return;
    }
    const QString name = title.trimmed();
    if (name.isEmpty()) {
        return;
    }
    std::vector<api::Id> ids;
    std::vector<api::Id> localIds;
    ids.reserve(static_cast<std::size_t>(std::max<qsizetype>(trackIds.size(), 0)));
    for (const QVariant& v : trackIds) {
        bool ok = false;
        const qint64 id = v.toLongLong(&ok);
        if (ok && id > 0) {
            ids.push_back(id);
        } else if (ok && id < 0) {
            localIds.push_back(id);
        }
    }
    api::fetch(
        m_api.client(), api::endpoints::createPlaylist(name, isPrivate, ids), this,
        [this, localIds = std::move(localIds), generation = m_accountGeneration](Result<api::Playlist> created) {
            if (generation != m_accountGeneration) {
                return;
            }
            if (!created) {
                Q_EMIT notice(QStringLiteral("error"),
                              tr("Could not create the playlist: %1").arg(i18n::errorMessage(created.error().code)));
                return;
            }
            if (m_localSources != nullptr) {
                for (const api::Id localId : localIds) {
                    m_localSources->addLocalToPlaylist(created->id, localId);
                }
            }
            Q_EMIT notice(QStringLiteral("success"), tr("Created “%1”.").arg(created->title));
            playlistUpdated(*created);
            if (m_loaded.contains(QStringLiteral("library"))) {
                std::vector<api::Entry> entries = m_library.entries();
                entries.insert(entries.begin(),
                               {.item = *created, .at = QDateTime::currentDateTimeUtc(), .repostedBy = std::nullopt});
                m_library.applyEntries(std::move(entries));
            }
        });
}

void CatalogController::playlistUpdated(const api::Playlist& playlist)
{
    auto& set = m_playlistTrackIds[playlist.id];
    set.clear();
    for (const api::Track& t : playlist.tracks) {
        set.insert(t.id);
    }
    if (const auto page = m_playlists.constFind(playlist.id); page != m_playlists.cend()) {
        (*page)->reload();  // the write dropped the cached copy, so this reads the new list
    }
    std::vector<api::Entry> entries = m_library.entries();
    for (api::Entry& entry : entries) {
        if (auto* listed = std::get_if<api::Playlist>(&entry.item); listed != nullptr && listed->id == playlist.id) {
            // Library rows carry neither tracks nor artwork: keep them that way, with the new count and title.
            listed->title = playlist.title;
            listed->trackCount = playlist.trackCount;
            listed->durationMs = playlist.durationMs;
            listed->lastModified = playlist.lastModified;
            m_library.applyEntries(std::move(entries));
            return;
        }
    }
}

void CatalogController::search(const QString& text, const QString& kind)
{
    const QString query = text.simplified();
    if (query == m_query && kind == m_kind) {
        return;
    }
    const bool queryChangedNow = query != m_query;
    const bool kindChanged = kind != m_kind;
    m_query = query;
    m_kind = kind;
    if (queryChangedNow) {
        m_openResolvedOnLoad = false;
        m_shortLinkRequest.cancel();
        ++m_shortLinkSerial;
    }
    Q_EMIT queryChanged();
    if (m_query.isEmpty()) {
        m_debounce.stop();
        m_started.clear();
        m_searchIsUrl = false;
        m_openResolvedOnLoad = false;
        m_search.clear();
        return;
    }
    // Switching the kind is a deliberate click: start at once without treating it as an Enter-to-open action.
    if (kindChanged) {
        m_debounce.stop();
        start();
    } else {
        m_debounce.start();
    }
}

void CatalogController::searchNow()
{
    m_debounce.stop();
    if (const std::optional<api::ParsedSoundCloudUrl> parsed = api::parseSoundCloudUrl(m_query)) {
        const QString key = QStringLiteral("url\n") + parsed->url.toString();
        if (m_searchIsUrl && m_started == key && !m_search.loading()) {
            if (m_search.errorCode() < 0 && m_search.count() == 1) {
                emitResolvedItem();
                return;
            }
            // Retry a previously failed URL lookup and open its full page once resolved.
            m_started.clear();
        }
        m_openResolvedOnLoad = true;
        start();
        return;
    }
    m_openResolvedOnLoad = false;
    start();
}

void CatalogController::start()
{
    if (m_query.isEmpty()) {
        return;
    }
    if (const std::optional<api::ParsedSoundCloudUrl> parsed = api::parseSoundCloudUrl(m_query)) {
        const QString key = QStringLiteral("url\n") + parsed->url.toString();
        if (key == m_started) {
            return;
        }
        m_started = key;
        m_searchIsUrl = true;
        m_shortLinkRequest.cancel();
        ++m_shortLinkSerial;
        if (!parsed->shortLink) {
            m_search.clear();
            m_search.setSource([url = parsed->url](int) { return api::endpoints::resolveAsPage(url); }, 1);
            return;
        }
        expandShortLink(parsed->url, 0);
        return;
    }
    const QString key = m_kind + u'\n' + m_query;
    if (key == m_started) {
        return;
    }
    m_started = key;
    m_searchIsUrl = false;
    m_openResolvedOnLoad = false;
    m_shortLinkRequest.cancel();
    ++m_shortLinkSerial;
    m_search.clear();
    m_search.setSource([query = m_query,
                        kind = toSearchKind(m_kind)](int limit) { return api::endpoints::search(query, kind, limit); },
                       m_api.pageSize());
}

void CatalogController::expandShortLink(const QUrl& url, int depth, net::Method method)
{
    constexpr int kMaxShortLinkHops = 3;
    const quint64 serial = ++m_shortLinkSerial;
    m_shortLinkRequest.cancel();
    if (depth == 0) {
        m_search.beginExternalLoad([this, url] { expandShortLink(url, 0); });
    }
    net::Request req;
    req.method = method;
    req.url = url;
    req.maxRedirects = 0;  // inspect Location ourselves and enforce the SoundCloud host allowlist
    req.cache = net::CacheMode::Default;
    req.cacheTtl = std::chrono::hours(1);
    m_shortLinkRequest = m_api.transport().send(
        std::move(req), this, net::whenFinished([this, serial, url, depth, method](Result<net::Response> result) {
            if (serial != m_shortLinkSerial) {
                return;
            }
            if (!result) {
                if (result.error().code != ErrorCode::Cancelled) {
                    m_openResolvedOnLoad = false;
                    m_search.failExternalLoad(result.error().code);
                }
                return;
            }
            if (result->status == 405 && method == net::Method::Head) {
                expandShortLink(url, depth, net::Method::Get);
                return;
            }
            if (result->status == 301 || result->status == 302 || result->status == 303 || result->status == 307 ||
                result->status == 308) {
                const QByteArray location = result->header("location");
                if (!location.isEmpty()) {
                    const QUrl target = url.resolved(QUrl::fromEncoded(location));
                    if (const std::optional<api::ParsedSoundCloudUrl> parsed =
                            api::parseSoundCloudUrl(target.toString())) {
                        if (!parsed->shortLink) {
                            m_search.setSource(
                                [canonical = parsed->url](int) { return api::endpoints::resolveAsPage(canonical); }, 1);
                            return;
                        }
                        if (depth < kMaxShortLinkHops) {
                            expandShortLink(parsed->url, depth + 1);
                            return;
                        }
                    }
                }
            }
            m_openResolvedOnLoad = false;
            m_search.failExternalLoad(ErrorCode::NotFound);
        }));
}

void CatalogController::onSearchStateChanged()
{
    if (!m_openResolvedOnLoad || !m_searchIsUrl || m_search.loading()) {
        return;
    }
    m_openResolvedOnLoad = false;
    if (m_search.errorCode() < 0 && m_search.count() == 1) {
        emitResolvedItem();
    }
}

void CatalogController::emitResolvedItem()
{
    if (m_search.entries().empty()) {
        return;
    }
    const api::Item& item = m_search.entries().front().item;
    if (const auto* track = std::get_if<api::Track>(&item); track != nullptr && track->id > 0) {
        Q_EMIT resolvedItemOpened(QStringLiteral("track"), track->id);
    } else if (const auto* playlist = std::get_if<api::Playlist>(&item); playlist != nullptr && playlist->id > 0) {
        Q_EMIT resolvedItemOpened(QStringLiteral("playlist"), playlist->id);
    } else if (const auto* user = std::get_if<api::User>(&item); user != nullptr && user->id > 0) {
        Q_EMIT resolvedItemOpened(QStringLiteral("user"), user->id);
    }
}

}  // namespace noctara::ui
