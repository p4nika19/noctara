#pragma once

#include "api/Types.hpp"

#include "core/Error.hpp"
#include "net/Transport.hpp"

#include <QByteArray>
#include <QUrl>

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace noctara::api {

// Whether the user's OAuth token is sent. It is only ever sent to SoundCloud's API hosts (isApiHost).
enum class Auth : std::uint8_t {
    None,      // public data that must not depend on the account (waveforms)
    Optional,  // sent when signed in: the answer may include private items the account can see
    Required,  // fails with ErrorCode::SignInRequired before any request when nobody is signed in
};

struct ApiRequest {
    net::Method method = net::Method::Get;
    QUrl url;  // absolute; the client adds client_id
    QByteArray body;
    Auth auth = Auth::Optional;
    bool clientId = true;  // append the web client's client_id (not for media hosts)
    net::CacheMode cache = net::CacheMode::Default;
    std::chrono::seconds cacheTtl{0};  // freshness when SoundCloud sends no Cache-Control
    bool background = false;
    // Sent instead of the session's token, to check a token before it is kept (sign-in). A 401 then only means
    // that this token is wrong: the session is not reported as rejected and the request is not repeated.
    QByteArray candidateToken;
};

// A request plus the parser of its answer.
template <class T> struct Endpoint {
    ApiRequest request;
    Result<T> (*parse)(const QByteArray& json) = nullptr;
};

inline constexpr const char* kApiBase = "https://api-v2.soundcloud.com";

// SoundCloud's API hosts over https: the only hosts that ever get the OAuth token or the client_id.
[[nodiscard]] bool isApiHost(const QUrl& url);

struct ParsedSoundCloudUrl {
    QUrl url;
    bool shortLink = false;  // true for on.soundcloud.com/<id> redirect links
};

// Recognises a SoundCloud track, playlist, album, user or on.soundcloud.com short link (with or without scheme).
// Normalises mobile/www hosts to https://soundcloud.com, strips fragments and tracking parameters while keeping
// secret_token, and returns std::nullopt for plain search text, bare domain roots, or non-SoundCloud hosts.
[[nodiscard]] std::optional<ParsedSoundCloudUrl> parseSoundCloudUrl(QStringView text);

namespace endpoints {

enum class SearchKind : std::uint8_t { All, Tracks, Users, Playlists, Albums };

[[nodiscard]] Endpoint<Item> resolve(const QUrl& permalink);
[[nodiscard]] Endpoint<Page<Entry>> resolveAsPage(const QUrl& permalink);
[[nodiscard]] Endpoint<Track> track(Id id);
// At most kMaxTrackIds per request; IApiClient::lookupTracks batches larger sets.
[[nodiscard]] Endpoint<std::vector<Track>> tracks(std::span<const Id> ids);
inline constexpr std::size_t kMaxTrackIds = 50;
[[nodiscard]] Endpoint<User> user(Id id);
[[nodiscard]] Endpoint<User> me();
// /me for a token that is not the session's yet, always answered by SoundCloud (never by the HTTP cache).
[[nodiscard]] Endpoint<User> verifyToken(const QByteArray& token);
[[nodiscard]] Endpoint<Playlist> playlist(Id id);
// A track for its own page (with its tags).
[[nodiscard]] Endpoint<Track> trackDetail(Id id);
// Playlists (not albums) the track is in.
[[nodiscard]] Endpoint<Page<Entry>> trackPlaylists(Id track, int limit);
// The track's comments, newest first.
[[nodiscard]] Endpoint<Page<Comment>> comments(Id track, int limit);

// Writes, for the signed-in account (Auth::Required, never cached). The bodies follow what SoundCloud's web client
// sends; see docs/api.md.
[[nodiscard]] Endpoint<Done> likeTrack(Id track, bool like);
[[nodiscard]] Endpoint<Done> likeTrack(Id me, Id track, bool like);
// A playlist as SoundCloud has it now (revalidated, not from the cache): what a change is applied to.
[[nodiscard]] Endpoint<Playlist> playlistForEdit(Id id);
// Replaces the playlist's tracks; the answer is the updated playlist.
[[nodiscard]] Endpoint<Playlist> setPlaylistTracks(Id playlist, std::span<const Id> tracks);
[[nodiscard]] Endpoint<Playlist> createPlaylist(const QString& title, bool isPrivate, std::span<const Id> tracks);

[[nodiscard]] Endpoint<Page<Entry>> search(const QString& query, SearchKind kind, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userStream(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userTopTracks(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userTracks(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userAlbums(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userPlaylists(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userPlaylistsWithoutAlbums(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userReposts(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userSpotlight(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userLikes(Id user, int limit);
[[nodiscard]] Endpoint<Page<Entry>> userFollowers(Id user, int limit);
// The people a user follows.
[[nodiscard]] Endpoint<Page<Entry>> followings(Id user, int limit);
// External social / website links shown on a user's profile (requires the URN path).
[[nodiscard]] Endpoint<std::vector<WebProfile>> userWebProfiles(Id user);
// The signed-in user's library: their own and liked playlists and albums.
[[nodiscard]] Endpoint<Page<Entry>> library(int limit);
[[nodiscard]] Endpoint<Page<Entry>> related(Id track, int limit);
[[nodiscard]] Endpoint<Page<Entry>> stream(int limit);   // the signed-in user's feed
[[nodiscard]] Endpoint<Page<Entry>> history(int limit);  // recently played tracks
// SoundCloud's trending tracks by genre (its former /charts became these system playlists, Oct 2026). genre: the
// last part of "soundcloud:system-playlists:trending-by-genre:<genre>" ("all-genres", "electronic", "hip-hop", …).
// One page of up to 50 tracks; later tracks arrive as ids and are hydrated by the list.
[[nodiscard]] Endpoint<Page<Entry>> trending(const QString& genre);

// Personalized discovery system playlists. The generic permalink (no user suffix) resolves to the signed-in
// account's own list: Daily Drops (fresh uploads daily) or Weekly Wave (updated Mondays). The answer carries
// stub tracks only; CollectionModel hydrates them. No pagination and no ordinary public/playlist cache.
[[nodiscard]] Endpoint<Page<Entry>> dailyDrops();
[[nodiscard]] Endpoint<Page<Entry>> weeklyWave();
// The page after `page`, from its next_href, with the same auth and freshness as the first request. A next_href
// that does not point at an API host yields a request the client refuses.
template <class T> [[nodiscard]] Endpoint<Page<T>> next(const Endpoint<Page<T>>& first, const QString& href)
{
    Endpoint<Page<T>> endpoint = first;
    const QUrl url(href);
    endpoint.request.url = isApiHost(url) ? url : QUrl();
    return endpoint;
}

[[nodiscard]] Endpoint<Waveform> waveform(const QString& url);
// The signed, short-lived media URL of a transcoding. Never cached: the signature expires.
[[nodiscard]] Endpoint<QUrl> streamUrl(const Transcoding& transcoding, const QString& trackAuthorization);
// An encrypted transcoding (ctr-encrypted-hls) for the protected player: playlist URL and license token.
[[nodiscard]] Endpoint<ProtectedStream> protectedStream(const Transcoding& transcoding,
                                                        const QString& trackAuthorization);
// SoundCloud's Widevine license server; the protected player adds the license token to every request.
[[nodiscard]] QUrl widevineLicense();

}  // namespace endpoints

}  // namespace noctara::api
