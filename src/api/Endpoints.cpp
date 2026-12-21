#include "api/Endpoints.hpp"

#include "api/Parse.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QUrlQuery>

namespace noctara::api {

namespace {

using namespace std::chrono_literals;

// Freshness when SoundCloud sends no Cache-Control; stale answers are revalidated (ETag) and still served
// while offline.
constexpr std::chrono::seconds kVolatile = 30s;    // feed, likes, history: change with every action
constexpr std::chrono::seconds kListing = 5min;    // search results, a user's uploads
constexpr std::chrono::seconds kMetadata = 1h;     // a track, user or playlist
constexpr std::chrono::seconds kImmutable = 720h;  // waveforms never change

QUrl apiUrl(const QString& path, const QList<std::pair<QString, QString>>& parameters = {})
{
    QUrl url(QString::fromLatin1(kApiBase) + path);
    if (!parameters.isEmpty()) {
        QUrlQuery query;
        for (const auto& [name, value] : parameters) {
            query.addQueryItem(name, QString::fromUtf8(QUrl::toPercentEncoding(value)));
        }
        url.setQuery(query);
    }
    return url;
}

template <class T>
Endpoint<T> get(QUrl url, Result<T> (*parse)(const QByteArray&), std::chrono::seconds ttl, Auth auth = Auth::Optional)
{
    Endpoint<T> endpoint;
    endpoint.request.url = std::move(url);
    endpoint.request.auth = auth;
    endpoint.request.cacheTtl = ttl;
    endpoint.parse = parse;
    return endpoint;
}

QList<std::pair<QString, QString>> paging(int limit)
{
    return {{QStringLiteral("limit"), QString::number(limit)},
            {QStringLiteral("linked_partitioning"), QStringLiteral("1")}};
}

Endpoint<Page<Entry>> list(const QString& path, int limit, std::chrono::seconds ttl, Auth auth = Auth::Optional,
                           QList<std::pair<QString, QString>> extra = {})
{
    extra.append(paging(limit));
    return get<Page<Entry>>(apiUrl(path, extra), parse::collection, ttl, auth);
}

QString idPath(const char* prefix, Id id, const char* suffix = "")
{
    return QLatin1StringView(prefix) + QString::number(id) + QLatin1StringView(suffix);
}

// A change for the signed-in account: never answered from or stored in the HTTP cache (a successful write also
// drops the cached GET of the same URL, see cache::CachingTransport).
template <class T>
Endpoint<T> write(net::Method method, QUrl url, const QJsonObject& body, Result<T> (*parse)(const QByteArray&))
{
    Endpoint<T> endpoint;
    endpoint.request.method = method;
    endpoint.request.url = std::move(url);
    if (!body.isEmpty()) {
        endpoint.request.body = QJsonDocument(body).toJson(QJsonDocument::Compact);
    }
    endpoint.request.auth = Auth::Required;
    endpoint.request.cache = net::CacheMode::Bypass;
    endpoint.parse = parse;
    return endpoint;
}

QJsonArray idArray(std::span<const Id> ids)
{
    QJsonArray array;
    for (const Id id : ids) {
        array.append(static_cast<qint64>(id));
    }
    return array;
}

}  // namespace

bool isApiHost(const QUrl& url)
{
    return url.scheme() == u"https" && url.port(443) == 443 &&
           (url.host() == u"api-v2.soundcloud.com" || url.host() == u"api.soundcloud.com");
}

std::optional<ParsedSoundCloudUrl> parseSoundCloudUrl(QStringView text)
{
    const QString trimmed = text.trimmed().toString();
    if (trimmed.isEmpty()) {
        return std::nullopt;
    }
    for (const QChar ch : trimmed) {
        if (ch.isSpace()) {
            return std::nullopt;
        }
    }

    QString candidate = trimmed;
    const bool hasScheme =
        candidate.startsWith(u"https://", Qt::CaseInsensitive) || candidate.startsWith(u"http://", Qt::CaseInsensitive);
    if (!hasScheme) {
        if (candidate.contains(u"://")) {
            return std::nullopt;
        }
        const QString lower = candidate.toLower();
        if (!lower.startsWith(u"soundcloud.com/") && !lower.startsWith(u"www.soundcloud.com/") &&
            !lower.startsWith(u"m.soundcloud.com/") && !lower.startsWith(u"on.soundcloud.com/")) {
            return std::nullopt;
        }
        candidate.prepend(QStringLiteral("https://"));
    }

    const QUrl raw(candidate, QUrl::StrictMode);
    if (!raw.isValid() || !raw.userInfo().isEmpty()) {
        return std::nullopt;
    }
    const QString scheme = raw.scheme().toLower();
    if (scheme != u"https" && scheme != u"http") {
        return std::nullopt;
    }
    const int port = raw.port(-1);
    if (port != -1 && port != 80 && port != 443) {
        return std::nullopt;
    }

    const QString host = raw.host().toLower();
    const bool shortLink = host == u"on.soundcloud.com";
    const bool webHost = host == u"soundcloud.com" || host == u"www.soundcloud.com" || host == u"m.soundcloud.com";
    if (!shortLink && !webHost) {
        return std::nullopt;
    }

    QString path = raw.path();
    while (path.size() > 1 && path.endsWith(u'/')) {
        path.chop(1);
    }
    if (path.isEmpty() || path == u"/") {
        return std::nullopt;
    }

    QUrl canonical;
    canonical.setScheme(QStringLiteral("https"));
    canonical.setHost(shortLink ? QStringLiteral("on.soundcloud.com") : QStringLiteral("soundcloud.com"));
    canonical.setPath(path);
    if (!shortLink && raw.hasQuery()) {
        const QUrlQuery incoming(raw);
        if (incoming.hasQueryItem(QStringLiteral("secret_token"))) {
            const QString secret = incoming.queryItemValue(QStringLiteral("secret_token"));
            if (!secret.isEmpty()) {
                QUrlQuery kept;
                kept.addQueryItem(QStringLiteral("secret_token"), secret);
                canonical.setQuery(kept);
            }
        }
    }
    if (!canonical.isValid()) {
        return std::nullopt;
    }
    return ParsedSoundCloudUrl{.url = std::move(canonical), .shortLink = shortLink};
}

namespace endpoints {

Endpoint<Item> resolve(const QUrl& permalink)
{
    return get<Item>(apiUrl(QStringLiteral("/resolve"), {{QStringLiteral("url"), permalink.toString()}}), parse::item,
                     kMetadata);
}

Endpoint<Page<Entry>> resolveAsPage(const QUrl& permalink)
{
    return get<Page<Entry>>(apiUrl(QStringLiteral("/resolve"), {{QStringLiteral("url"), permalink.toString()}}),
                            parse::itemAsPage, kMetadata);
}

Endpoint<Track> track(Id id)
{
    return get<Track>(apiUrl(idPath("/tracks/", id)), parse::track, kMetadata);
}

Endpoint<std::vector<Track>> tracks(std::span<const Id> ids)
{
    QStringList list;
    list.reserve(static_cast<qsizetype>(ids.size()));
    for (const Id id : ids) {
        list.append(QString::number(id));
    }
    return get<std::vector<Track>>(apiUrl(QStringLiteral("/tracks"), {{QStringLiteral("ids"), list.join(u',')}}),
                                   parse::tracks, kMetadata);
}

Endpoint<User> user(Id id)
{
    return get<User>(apiUrl(idPath("/users/", id)), parse::user, kMetadata);
}

Endpoint<User> me()
{
    return get<User>(apiUrl(QStringLiteral("/me")), parse::user, kVolatile, Auth::Required);
}

Endpoint<User> verifyToken(const QByteArray& token)
{
    Endpoint<User> endpoint = me();
    endpoint.request.candidateToken = token;
    endpoint.request.cache = net::CacheMode::Bypass;
    return endpoint;
}

Endpoint<Playlist> playlist(Id id)
{
    return get<Playlist>(apiUrl(idPath("/playlists/", id)), parse::playlist, kMetadata);
}

Endpoint<Track> trackDetail(Id id)
{
    return get<Track>(apiUrl(idPath("/tracks/", id)), parse::trackDetail, kMetadata);
}

Endpoint<Page<Entry>> trackPlaylists(Id track, int limit)
{
    return list(idPath("/tracks/", track, "/playlists_without_albums"), limit, kListing);
}

Endpoint<Page<Comment>> comments(Id track, int limit)
{
    QList<std::pair<QString, QString>> parameters{{QStringLiteral("threaded"), QStringLiteral("0")},
                                                  {QStringLiteral("filter_replies"), QStringLiteral("0")}};
    parameters.append(paging(limit));
    return get<Page<Comment>>(apiUrl(idPath("/tracks/", track, "/comments"), parameters), parse::comments, kVolatile);
}

Endpoint<Done> likeTrack(Id me, Id track, bool like)
{
    const QString path = me > 0 ? (idPath("/users/", me, "/track_likes/") + QString::number(track))
                                : (QStringLiteral("/me/track_likes/") + QString::number(track));
    Endpoint<Done> endpoint =
        write<Done>(like ? net::Method::Put : net::Method::Delete, apiUrl(path), {}, parse::nothing);
    if (like) {
        endpoint.request.body = QByteArrayLiteral("{}");
    }
    return endpoint;
}

Endpoint<Done> likeTrack(Id track, bool like)
{
    return likeTrack(0, track, like);
}

Endpoint<Playlist> playlistForEdit(Id id)
{
    Endpoint<Playlist> endpoint = playlist(id);
    endpoint.request.cache = net::CacheMode::Refresh;
    endpoint.request.auth = Auth::Required;
    return endpoint;
}

Endpoint<Playlist> setPlaylistTracks(Id playlist, std::span<const Id> tracks)
{
    QJsonObject body{{QStringLiteral("tracks"), idArray(tracks)}};
    return write<Playlist>(net::Method::Put, apiUrl(idPath("/playlists/", playlist)),
                           QJsonObject{{QStringLiteral("playlist"), body}}, parse::playlist);
}

Endpoint<Playlist> createPlaylist(const QString& title, bool isPrivate, std::span<const Id> tracks)
{
    QJsonObject body{{QStringLiteral("title"), title},
                     {QStringLiteral("sharing"), isPrivate ? QStringLiteral("private") : QStringLiteral("public")},
                     {QStringLiteral("tracks"), idArray(tracks)}};
    return write<Playlist>(net::Method::Post, apiUrl(QStringLiteral("/playlists")),
                           QJsonObject{{QStringLiteral("playlist"), body}}, parse::playlist);
}

Endpoint<Page<Entry>> search(const QString& query, SearchKind kind, int limit)
{
    QString path;
    switch (kind) {
    case SearchKind::All: path = QStringLiteral("/search"); break;
    case SearchKind::Tracks: path = QStringLiteral("/search/tracks"); break;
    case SearchKind::Users: path = QStringLiteral("/search/users"); break;
    case SearchKind::Playlists: path = QStringLiteral("/search/playlists_without_albums"); break;
    case SearchKind::Albums: path = QStringLiteral("/search/albums"); break;
    }
    return list(path, limit, kListing, Auth::Optional, {{QStringLiteral("q"), query}});
}

Endpoint<Page<Entry>> userStream(Id user, int limit)
{
    return list(idPath("/stream/users/", user), limit, kListing);
}

Endpoint<Page<Entry>> userTopTracks(Id user, int limit)
{
    return list(idPath("/users/", user, "/toptracks"), limit, kListing);
}

Endpoint<Page<Entry>> userTracks(Id user, int limit)
{
    return list(idPath("/users/", user, "/tracks"), limit, kListing);
}

Endpoint<Page<Entry>> userAlbums(Id user, int limit)
{
    return list(idPath("/users/", user, "/albums"), limit, kListing);
}

Endpoint<Page<Entry>> userPlaylists(Id user, int limit)
{
    return list(idPath("/users/", user, "/playlists"), limit, kListing);
}

Endpoint<Page<Entry>> userPlaylistsWithoutAlbums(Id user, int limit)
{
    return list(idPath("/users/", user, "/playlists_without_albums"), limit, kListing);
}

Endpoint<Page<Entry>> userReposts(Id user, int limit)
{
    return list(idPath("/stream/users/", user, "/reposts"), limit, kListing);
}

Endpoint<Page<Entry>> userSpotlight(Id user, int limit)
{
    return list(idPath("/users/", user, "/spotlight"), limit, kListing);
}

Endpoint<Page<Entry>> userLikes(Id user, int limit)
{
    return list(idPath("/users/", user, "/track_likes"), limit, kVolatile);
}

Endpoint<Page<Entry>> userFollowers(Id user, int limit)
{
    return list(idPath("/users/", user, "/followers"), limit, kListing);
}

Endpoint<Page<Entry>> followings(Id user, int limit)
{
    return list(idPath("/users/", user, "/followings"), limit, kListing);
}

Endpoint<std::vector<WebProfile>> userWebProfiles(Id user)
{
    return get<std::vector<WebProfile>>(apiUrl(idPath("/users/soundcloud:users:", user, "/web-profiles")),
                                        parse::webProfiles, kMetadata);
}

Endpoint<Page<Entry>> library(int limit)
{
    return list(QStringLiteral("/me/library/all"), limit, kVolatile, Auth::Required);
}

Endpoint<Page<Entry>> related(Id track, int limit)
{
    return list(idPath("/tracks/", track, "/related"), limit, kListing);
}

Endpoint<Page<Entry>> stream(int limit)
{
    return list(QStringLiteral("/stream"), limit, kVolatile, Auth::Required);
}

Endpoint<Page<Entry>> history(int limit)
{
    return list(QStringLiteral("/me/play-history/tracks"), limit, kVolatile, Auth::Required);
}

Endpoint<Page<Entry>> trending(const QString& genre)
{
    // Only safe characters reach the path: genres are fixed ids, but never trust a string in a URL.
    QString id = genre;
    id.removeIf([](QChar c) { return !(c.isLetterOrNumber() || c == u'-'); });
    return get<Page<Entry>>(
        apiUrl(QStringLiteral("/system-playlists/soundcloud:system-playlists:trending-by-genre:") + id),
        parse::playlistTracks, kListing);
}

namespace {

// A personalized system playlist, resolved for the signed-in account rather than for whoever the URL names.
Endpoint<Page<Entry>> personalized(const char* permalink)
{
    return get<Page<Entry>>(
        apiUrl(QStringLiteral("/resolve"), {{QStringLiteral("url"), QString::fromLatin1(permalink)}}),
        parse::playlistTracks, kListing, Auth::Required);
}

}  // namespace

Endpoint<Page<Entry>> dailyDrops()
{
    return personalized("https://soundcloud.com/discover/sets/new-for-you");
}

Endpoint<Page<Entry>> weeklyWave()
{
    return personalized("https://soundcloud.com/discover/sets/weekly");
}

Endpoint<Waveform> waveform(const QString& url)
{
    Endpoint<Waveform> endpoint = get<Waveform>(QUrl(url), parse::waveform, kImmutable, Auth::None);
    endpoint.request.clientId = false;
    return endpoint;
}

namespace {

QUrl transcodingUrl(const Transcoding& transcoding, const QString& trackAuthorization)
{
    QUrl url(transcoding.url);
    if (!trackAuthorization.isEmpty()) {
        QUrlQuery query(url);
        query.removeAllQueryItems(QStringLiteral("track_authorization"));
        query.addQueryItem(QStringLiteral("track_authorization"),
                           QString::fromUtf8(QUrl::toPercentEncoding(trackAuthorization)));
        url.setQuery(query);
    }
    return isApiHost(url) ? url : QUrl();
}

}  // namespace

Endpoint<QUrl> streamUrl(const Transcoding& transcoding, const QString& trackAuthorization)
{
    Endpoint<QUrl> endpoint =
        get<QUrl>(transcodingUrl(transcoding, trackAuthorization), parse::streamUrl, std::chrono::seconds(0));
    endpoint.request.cache = net::CacheMode::Bypass;
    return endpoint;
}

Endpoint<ProtectedStream> protectedStream(const Transcoding& transcoding, const QString& trackAuthorization)
{
    Endpoint<ProtectedStream> endpoint = get<ProtectedStream>(transcodingUrl(transcoding, trackAuthorization),
                                                              parse::protectedStream, std::chrono::seconds(0));
    endpoint.request.cache = net::CacheMode::Bypass;  // signed and short-lived: never stored
    return endpoint;
}

QUrl widevineLicense()
{
    return QUrl(QStringLiteral("https://license.media-streaming.soundcloud.cloud/playback/widevine"));
}

}  // namespace endpoints

}  // namespace noctara::api
