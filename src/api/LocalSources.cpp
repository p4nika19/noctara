#include "api/LocalSources.hpp"

#include "core/FileIo.hpp"
#include "core/Log.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>

#include <algorithm>
#include <cmath>

namespace noctara::api {

namespace {

constexpr double kWaveformScale = 1000.0;

QJsonObject sourceToJson(const LocalSource& s)
{
    QJsonArray peaks;
    for (const float p : s.waveform) {
        peaks.append(static_cast<int>(std::lround(static_cast<double>(std::clamp(p, 0.0F, 1.0F)) * kWaveformScale)));
    }
    return QJsonObject{
        {QStringLiteral("trackId"), static_cast<qint64>(s.trackId)},
        {QStringLiteral("audioFile"), s.audioFile},
        {QStringLiteral("coverFile"), s.coverFile},
        {QStringLiteral("title"), s.title},
        {QStringLiteral("artist"), s.artist},
        {QStringLiteral("album"), s.album},
        {QStringLiteral("durationMs"), static_cast<qint64>(s.durationMs)},
        {QStringLiteral("fileBytes"), static_cast<qint64>(s.fileBytes)},
        {QStringLiteral("codec"), s.codec},
        {QStringLiteral("bitrateKbps"), s.bitrateKbps},
        {QStringLiteral("origin"), s.origin},
        {QStringLiteral("sourceUrl"), s.sourceUrl},
        {QStringLiteral("sourceTitle"), s.sourceTitle},
        {QStringLiteral("addedAt"), s.addedAt.toUTC().toString(Qt::ISODateWithMs)},
        {QStringLiteral("waveform"), peaks},
    };
}

std::optional<LocalSource> sourceFromJson(const QJsonObject& obj)
{
    LocalSource s;
    s.trackId = obj.value(QStringLiteral("trackId")).toInteger(0);
    s.audioFile = obj.value(QStringLiteral("audioFile")).toString();
    if (s.trackId == 0 || s.audioFile.isEmpty()) {
        return std::nullopt;
    }
    s.coverFile = obj.value(QStringLiteral("coverFile")).toString();
    s.title = obj.value(QStringLiteral("title")).toString();
    s.artist = obj.value(QStringLiteral("artist")).toString();
    s.album = obj.value(QStringLiteral("album")).toString();
    s.durationMs = std::max<std::int64_t>(0, obj.value(QStringLiteral("durationMs")).toInteger(0));
    s.fileBytes = std::max<std::int64_t>(0, obj.value(QStringLiteral("fileBytes")).toInteger(0));
    s.codec = obj.value(QStringLiteral("codec")).toString();
    s.bitrateKbps = std::max(0, obj.value(QStringLiteral("bitrateKbps")).toInt(0));
    s.origin = obj.value(QStringLiteral("origin")).toString();
    s.sourceUrl = obj.value(QStringLiteral("sourceUrl")).toString();
    s.sourceTitle = obj.value(QStringLiteral("sourceTitle")).toString();
    s.addedAt = QDateTime::fromString(obj.value(QStringLiteral("addedAt")).toString(), Qt::ISODateWithMs);
    if (!s.addedAt.isValid()) {
        s.addedAt = QDateTime::currentDateTimeUtc();
    }
    const QJsonArray peaks = obj.value(QStringLiteral("waveform")).toArray();
    s.waveform.reserve(static_cast<std::size_t>(peaks.size()));
    for (const QJsonValue value : peaks) {
        const double v = value.toDouble(0.0) / kWaveformScale;
        s.waveform.push_back(static_cast<float>(std::clamp(v, 0.0, 1.0)));
    }
    return s;
}

}  // namespace

LocalSourceStore::LocalSourceStore(QString root, QObject* parent)
    : QObject(parent)
    , m_root(std::move(root))
{
    m_io.setMaxThreadCount(1);
    m_io.setExpiryTimeout(15'000);
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setTimerType(Qt::CoarseTimer);
    m_saveTimer.setInterval(400);
    connect(&m_saveTimer, &QTimer::timeout, this, &LocalSourceStore::flushAsyncSave);
    load();
}

LocalSourceStore::~LocalSourceStore()
{
    m_saveTimer.stop();
    if (m_dirty) {
        if (const auto saved = save(); !saved) {
            qCWarning(lcApi).noquote() << "local sources not saved on shutdown:"
                                       << QString::fromStdString(saved.error().describe());
        }
    } else {
        m_io.waitForDone();
    }
}

QString LocalSourceStore::filesDir() const
{
    return m_root.isEmpty() ? QString() : m_root + QStringLiteral("/files");
}

QString LocalSourceStore::coversDir() const
{
    return m_root.isEmpty() ? QString() : m_root + QStringLiteral("/covers");
}

QString LocalSourceStore::tmpDir() const
{
    return m_root.isEmpty() ? QString() : m_root + QStringLiteral("/tmp");
}

QString LocalSourceStore::indexPath() const
{
    return m_root.isEmpty() ? QString() : m_root + QStringLiteral("/index.json");
}

bool LocalSourceStore::isSafeFileName(const QString& name)
{
    return !name.isEmpty() && !name.contains(u'/') && !name.contains(u'\\') && name != u"." && name != u".." &&
           !name.contains(QStringLiteral(".."));
}

bool LocalSourceStore::hasSource(Id trackId) const
{
    return m_sources.contains(trackId);
}

std::optional<LocalSource> LocalSourceStore::find(Id trackId) const
{
    const auto it = m_sources.constFind(trackId);
    return it == m_sources.cend() ? std::nullopt : std::optional<LocalSource>(*it);
}

QString LocalSourceStore::audioPath(Id trackId) const
{
    const auto it = m_sources.constFind(trackId);
    if (it == m_sources.cend() || m_root.isEmpty() || !isSafeFileName(it->audioFile)) {
        return {};
    }
    return filesDir() + u'/' + it->audioFile;
}

QString LocalSourceStore::coverPath(Id trackId) const
{
    const auto it = m_sources.constFind(trackId);
    if (it == m_sources.cend() || m_root.isEmpty() || !isSafeFileName(it->coverFile)) {
        return {};
    }
    return coversDir() + u'/' + it->coverFile;
}

QString LocalSourceStore::coverUrl(Id trackId) const
{
    if (!m_hasCover.value(trackId, false)) {
        return {};
    }
    const QString path = coverPath(trackId);
    if (path.isEmpty()) {
        return {};
    }
    return QUrl::fromLocalFile(path).toString();
}

bool LocalSourceStore::ownsCoverFile(const QString& localPath) const
{
    if (m_root.isEmpty() || localPath.isEmpty()) {
        return false;
    }
    const QString base = QFileInfo(coversDir()).canonicalFilePath();
    const QString target = QFileInfo(localPath).canonicalFilePath();
    if (base.isEmpty() || target.isEmpty()) {
        return false;
    }
    return target.startsWith(base + u'/');
}

std::vector<LocalSource> LocalSourceStore::allSources() const
{
    std::vector<LocalSource> out;
    out.reserve(static_cast<std::size_t>(m_sources.size()));
    for (const LocalSource& s : m_sources) {
        out.push_back(s);
    }
    std::ranges::stable_sort(out, [](const LocalSource& a, const LocalSource& b) {
        if (a.addedAt != b.addedAt) {
            return a.addedAt > b.addedAt;
        }
        return a.trackId < b.trackId;
    });
    return out;
}

std::vector<LocalSource> LocalSourceStore::standaloneSources() const
{
    std::vector<LocalSource> out;
    for (const LocalSource& s : m_sources) {
        if (s.trackId < 0) {
            out.push_back(s);
        }
    }
    std::ranges::stable_sort(out, [](const LocalSource& a, const LocalSource& b) {
        if (a.addedAt != b.addedAt) {
            return a.addedAt > b.addedAt;
        }
        return a.trackId < b.trackId;
    });
    return out;
}

std::int64_t LocalSourceStore::totalBytes() const noexcept
{
    std::int64_t total = 0;
    for (const LocalSource& s : m_sources) {
        total += std::max<std::int64_t>(0, s.fileBytes);
    }
    return total;
}

std::int64_t LocalSourceStore::totalDurationMs() const noexcept
{
    std::int64_t total = 0;
    for (const LocalSource& s : m_sources) {
        total += std::max<std::int64_t>(0, s.durationMs);
    }
    return total;
}

Track LocalSourceStore::toTrack(const LocalSource& source) const
{
    Track track;
    track.id = source.trackId;
    track.title = source.title;
    track.user.username = source.artist;
    track.publisherArtist = source.artist;
    track.publisherAlbum = source.album;
    track.durationMs = source.durationMs;
    track.fullDurationMs = source.durationMs;
    track.createdAt = source.addedAt;
    track.releasedAt = source.addedAt;
    track.artworkUrl = coverUrl(source.trackId);
    track.streamable = true;
    track.policy = Policy::Allow;
    track.localSource = source.trackId > 0;
    return track;
}

bool LocalSourceStore::applyOverride(Track& track) const
{
    const auto it = m_sources.constFind(track.id);
    if (it == m_sources.cend()) {
        if (track.localSource) {
            track.localSource = false;
            return true;
        }
        return false;
    }
    const LocalSource& s = *it;
    if (track.id < 0) {
        track.title = s.title;
        track.user.username = s.artist;
        track.publisherArtist = s.artist;
        track.publisherAlbum = s.album;
        track.durationMs = s.durationMs;
        track.fullDurationMs = s.durationMs;
        track.artworkUrl = coverUrl(s.trackId);
        track.streamable = true;
        track.policy = Policy::Allow;
        track.localSource = false;
        return true;
    }
    track.localSource = true;
    if (s.durationMs > 0) {
        track.durationMs = s.durationMs;
        track.fullDurationMs = s.durationMs;
    }
    if (track.title.isEmpty() && !s.title.isEmpty()) {
        track.title = s.title;
    }
    if (track.artist().isEmpty() && !s.artist.isEmpty()) {
        track.publisherArtist = s.artist;
    }
    if (track.artworkUrl.isEmpty()) {
        track.artworkUrl = coverUrl(s.trackId);
    }
    return true;
}

Id LocalSourceStore::allocateLocalId()
{
    while (m_sources.contains(m_nextLocalId) || m_nextLocalId >= 0) {
        --m_nextLocalId;
    }
    return m_nextLocalId--;
}

Result<void> LocalSourceStore::upsert(LocalSource source)
{
    if (source.trackId == 0 || !isSafeFileName(source.audioFile)) {
        return fail(ErrorCode::InvalidArgument, "invalid local source record");
    }
    if (!source.coverFile.isEmpty() && !isSafeFileName(source.coverFile)) {
        return fail(ErrorCode::InvalidArgument, "invalid local cover name");
    }
    if (!source.addedAt.isValid()) {
        source.addedAt = QDateTime::currentDateTimeUtc();
    }
    if (source.fileBytes <= 0 && !m_root.isEmpty()) {
        source.fileBytes = QFileInfo(filesDir() + u'/' + source.audioFile).size();
    }
    const Id previousNextId = m_nextLocalId;
    if (source.trackId < 0 && source.trackId <= m_nextLocalId) {
        m_nextLocalId = source.trackId - 1;
    }
    // Remove replaced files if an existing entry changed filenames.
    QString oldAudio;
    QString oldCover;
    std::optional<LocalSource> previous;
    if (const auto existing = m_sources.constFind(source.trackId); existing != m_sources.cend()) {
        previous = *existing;
        if (!m_root.isEmpty()) {
            if (existing->audioFile != source.audioFile && isSafeFileName(existing->audioFile)) {
                oldAudio = filesDir() + u'/' + existing->audioFile;
            }
            if (existing->coverFile != source.coverFile && isSafeFileName(existing->coverFile)) {
                oldCover = coversDir() + u'/' + existing->coverFile;
            }
        }
    }
    const Id id = source.trackId;
    const bool previousHasCover = m_hasCover.value(id, false);
    const bool hasCover =
        !source.coverFile.isEmpty() && !m_root.isEmpty() && QFileInfo::exists(coversDir() + u'/' + source.coverFile);
    m_sources.insert(id, std::move(source));
    m_hasCover.insert(id, hasCover);
    if (auto saved = save(); !saved) {
        m_nextLocalId = previousNextId;
        if (previous) {
            m_sources.insert(id, std::move(*previous));
            m_hasCover.insert(id, previousHasCover);
        } else {
            m_sources.remove(id);
            m_hasCover.remove(id);
        }
        return saved;
    }
    if (!oldAudio.isEmpty()) {
        QFile::remove(oldAudio);
    }
    if (!oldCover.isEmpty()) {
        QFile::remove(oldCover);
    }
    Q_EMIT sourceChanged(id, true);
    Q_EMIT changed();
    return {};
}

Result<void> LocalSourceStore::updateMetadata(Id trackId, const QString& title, const QString& artist,
                                              const QString& album, const std::optional<QString>& newCoverFile)
{
    const auto it = m_sources.find(trackId);
    if (it == m_sources.end()) {
        return fail(ErrorCode::NotFound, "local source not found");
    }
    if (newCoverFile && !newCoverFile->isEmpty() && !isSafeFileName(*newCoverFile)) {
        return fail(ErrorCode::InvalidArgument, "invalid local cover name");
    }
    LocalSource previous = *it;
    const bool previousHasCover = m_hasCover.value(trackId, false);
    QString oldCover;
    if (newCoverFile && *newCoverFile != it->coverFile) {
        if (!m_root.isEmpty() && isSafeFileName(it->coverFile)) {
            oldCover = coversDir() + u'/' + it->coverFile;
        }
        it->coverFile = *newCoverFile;
        m_hasCover.insert(trackId, !it->coverFile.isEmpty() && !m_root.isEmpty() &&
                                       QFileInfo::exists(coversDir() + u'/' + it->coverFile));
    }
    it->title = title.trimmed();
    it->artist = artist.trimmed();
    it->album = album.trimmed();
    if (auto saved = save(); !saved) {
        *it = std::move(previous);
        m_hasCover.insert(trackId, previousHasCover);
        return saved;
    }
    if (!oldCover.isEmpty()) {
        QFile::remove(oldCover);
    }
    Q_EMIT sourceChanged(trackId, false);
    Q_EMIT changed();
    return {};
}

Result<void> LocalSourceStore::remove(Id trackId)
{
    const auto it = m_sources.find(trackId);
    if (it == m_sources.end()) {
        return {};
    }
    const QString audio = audioPath(trackId);
    const QString cover = coverPath(trackId);
    LocalSource previousSource = *it;
    const bool previousHasCover = m_hasCover.value(trackId, false);
    auto previousLikes = m_likedLocals;
    auto previousPlaylists = m_playlistLocals;
    m_sources.erase(it);
    m_hasCover.remove(trackId);

    bool likesTouched = false;
    for (QList<LikedLocal>& likedList : m_likedLocals) {
        if (likedList.removeIf([trackId](const LikedLocal& item) { return item.trackId == trackId; }) > 0) {
            likesTouched = true;
        }
    }
    QList<Id> touchedPlaylists;
    for (auto pit = m_playlistLocals.begin(); pit != m_playlistLocals.end(); ++pit) {
        if (pit->removeAll(trackId) > 0) {
            touchedPlaylists.append(pit.key());
        }
    }
    if (auto saved = save(); !saved) {
        m_sources.insert(trackId, std::move(previousSource));
        m_hasCover.insert(trackId, previousHasCover);
        m_likedLocals = std::move(previousLikes);
        m_playlistLocals = std::move(previousPlaylists);
        return saved;
    }
    if (!audio.isEmpty()) {
        QFile::remove(audio);
    }
    if (!cover.isEmpty()) {
        QFile::remove(cover);
    }
    Q_EMIT sourceChanged(trackId, true);
    if (likesTouched) {
        Q_EMIT likesChanged();
    }
    for (const Id playlistId : touchedPlaylists) {
        Q_EMIT playlistChanged(playlistId);
    }
    Q_EMIT changed();
    return {};
}

bool LocalSourceStore::isLocalLiked(Id accountId, Id localTrackId) const
{
    if (localTrackId >= 0) {
        return false;
    }
    const auto it = m_likedLocals.constFind(accountId);
    if (it == m_likedLocals.cend()) {
        return false;
    }
    return std::ranges::any_of(*it, [localTrackId](const LikedLocal& item) { return item.trackId == localTrackId; });
}

bool LocalSourceStore::toggleLocalLike(Id accountId, Id localTrackId)
{
    if (localTrackId >= 0 || !m_sources.contains(localTrackId)) {
        return false;
    }
    QList<LikedLocal>& list = m_likedLocals[accountId];
    const auto it =
        std::ranges::find_if(list, [localTrackId](const LikedLocal& item) { return item.trackId == localTrackId; });
    bool liked = false;
    if (it != list.end()) {
        list.erase(it);
    } else {
        list.prepend(LikedLocal{.trackId = localTrackId, .likedAt = QDateTime::currentDateTimeUtc()});
        liked = true;
    }
    scheduleSave();
    Q_EMIT likesChanged();
    return liked;
}

std::vector<Entry> LocalSourceStore::likedLocalEntries(Id accountId) const
{
    std::vector<Entry> out;
    const auto it = m_likedLocals.constFind(accountId);
    if (it == m_likedLocals.cend()) {
        return out;
    }
    out.reserve(static_cast<std::size_t>(it->size()));
    for (const LikedLocal& liked : *it) {
        if (const auto src = m_sources.constFind(liked.trackId); src != m_sources.cend()) {
            out.push_back({.item = toTrack(*src), .at = liked.likedAt, .repostedBy = std::nullopt});
        }
    }
    return out;
}

bool LocalSourceStore::playlistContainsLocal(Id playlistId, Id localTrackId) const
{
    if (localTrackId >= 0) {
        return false;
    }
    const auto it = m_playlistLocals.constFind(playlistId);
    return it != m_playlistLocals.cend() && it->contains(localTrackId);
}

bool LocalSourceStore::addLocalToPlaylist(Id playlistId, Id localTrackId)
{
    if (playlistId <= 0 || localTrackId >= 0 || !m_sources.contains(localTrackId)) {
        return false;
    }
    QList<Id>& list = m_playlistLocals[playlistId];
    if (list.contains(localTrackId)) {
        return false;
    }
    list.append(localTrackId);
    scheduleSave();
    Q_EMIT playlistChanged(playlistId);
    return true;
}

bool LocalSourceStore::removeLocalFromPlaylist(Id playlistId, Id localTrackId)
{
    const auto it = m_playlistLocals.find(playlistId);
    if (it == m_playlistLocals.end() || it->removeAll(localTrackId) == 0) {
        return false;
    }
    if (it->isEmpty()) {
        m_playlistLocals.erase(it);
    }
    scheduleSave();
    Q_EMIT playlistChanged(playlistId);
    return true;
}

std::vector<Entry> LocalSourceStore::playlistLocalEntries(Id playlistId) const
{
    std::vector<Entry> out;
    const auto it = m_playlistLocals.constFind(playlistId);
    if (it == m_playlistLocals.cend()) {
        return out;
    }
    out.reserve(static_cast<std::size_t>(it->size()));
    for (const Id localId : *it) {
        if (const auto src = m_sources.constFind(localId); src != m_sources.cend()) {
            out.push_back({.item = toTrack(*src), .at = src->addedAt, .repostedBy = std::nullopt});
        }
    }
    return out;
}

std::vector<Id> LocalSourceStore::playlistLocalIds(Id playlistId) const
{
    std::vector<Id> out;
    const auto it = m_playlistLocals.constFind(playlistId);
    if (it == m_playlistLocals.cend()) {
        return out;
    }
    out.reserve(static_cast<std::size_t>(it->size()));
    for (const Id localId : *it) {
        if (m_sources.contains(localId)) {
            out.push_back(localId);
        }
    }
    return out;
}

std::int64_t LocalSourceStore::playlistLocalDurationMs(Id playlistId) const noexcept
{
    std::int64_t total = 0;
    const auto it = m_playlistLocals.constFind(playlistId);
    if (it == m_playlistLocals.cend()) {
        return 0;
    }
    for (const Id localId : *it) {
        if (const auto src = m_sources.constFind(localId); src != m_sources.cend() && src->durationMs > 0) {
            total += src->durationMs;
        }
    }
    return total;
}

void LocalSourceStore::setYtDlpCookies(const QString& browser, const QString& file)
{
    if (browser == m_ytDlpCookiesBrowser && file == m_ytDlpCookiesFile) {
        return;
    }
    m_ytDlpCookiesBrowser = browser;
    m_ytDlpCookiesFile = file;
    scheduleSave();
}

void LocalSourceStore::load()
{
    m_sources.clear();
    m_hasCover.clear();
    m_likedLocals.clear();
    m_playlistLocals.clear();
    m_nextLocalId = -1;
    m_ytDlpCookiesBrowser.clear();
    m_ytDlpCookiesFile.clear();
    if (m_root.isEmpty()) {
        return;
    }
    const Result<QByteArray> raw = readWholeFile(indexPath());
    if (!raw) {
        if (raw.error().code != ErrorCode::NotFound) {
            qCWarning(lcApi).noquote() << "cannot read local sources index:"
                                       << QString::fromStdString(raw.error().describe());
        }
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(*raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qCWarning(lcApi).noquote() << "ignoring corrupt local sources index:" << err.errorString();
        return;
    }
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("version")).toInt(0) != kSchemaVersion) {
        return;
    }
    m_nextLocalId = std::min<Id>(-1, root.value(QStringLiteral("nextLocalId")).toInteger(-1));
    m_ytDlpCookiesBrowser = root.value(QStringLiteral("ytDlpCookiesBrowser")).toString();
    m_ytDlpCookiesFile = root.value(QStringLiteral("ytDlpCookiesFile")).toString();
    const QJsonArray sourcesArr = root.value(QStringLiteral("sources")).toArray();
    for (const QJsonValue val : sourcesArr) {
        if (std::optional<LocalSource> s = sourceFromJson(val.toObject()); s && isSafeFileName(s->audioFile)) {
            const QString file = filesDir() + u'/' + s->audioFile;
            if (!QFileInfo::exists(file)) {
                continue;  // audio file was deleted externally
            }
            if (s->fileBytes <= 0) {
                s->fileBytes = QFileInfo(file).size();
            }
            if (!s->coverFile.isEmpty() &&
                (!isSafeFileName(s->coverFile) || !QFileInfo::exists(coversDir() + u'/' + s->coverFile))) {
                s->coverFile.clear();
            }
            const bool hasCover = !s->coverFile.isEmpty();
            if (s->trackId < 0 && s->trackId <= m_nextLocalId) {
                m_nextLocalId = s->trackId - 1;
            }
            const Id id = s->trackId;
            m_sources.insert(id, std::move(*s));
            if (hasCover) {
                m_hasCover.insert(id, true);
            }
        }
    }
    const QJsonObject likedObj = root.value(QStringLiteral("likedLocals")).toObject();
    for (auto it = likedObj.begin(); it != likedObj.end(); ++it) {
        bool ok = false;
        const Id accountId = it.key().toLongLong(&ok);
        if (!ok) {
            continue;
        }
        QList<LikedLocal> list;
        const QJsonArray likedArr = it.value().toArray();
        for (const QJsonValue entryVal : likedArr) {
            const QJsonObject o = entryVal.toObject();
            const Id id = o.value(QStringLiteral("trackId")).toInteger(0);
            if (id >= 0 || !m_sources.contains(id)) {
                continue;
            }
            QDateTime at = QDateTime::fromString(o.value(QStringLiteral("likedAt")).toString(), Qt::ISODateWithMs);
            if (!at.isValid()) {
                at = QDateTime::currentDateTimeUtc();
            }
            list.append(LikedLocal{.trackId = id, .likedAt = at});
        }
        if (!list.isEmpty()) {
            m_likedLocals.insert(accountId, std::move(list));
        }
    }
    const QJsonObject playlistsObj = root.value(QStringLiteral("playlistLocals")).toObject();
    for (auto it = playlistsObj.begin(); it != playlistsObj.end(); ++it) {
        bool ok = false;
        const Id playlistId = it.key().toLongLong(&ok);
        if (!ok || playlistId <= 0) {
            continue;
        }
        QList<Id> list;
        const QJsonArray idsArr = it.value().toArray();
        for (const QJsonValue idVal : idsArr) {
            const Id id = idVal.toInteger(0);
            if (id < 0 && m_sources.contains(id) && !list.contains(id)) {
                list.append(id);
            }
        }
        if (!list.isEmpty()) {
            m_playlistLocals.insert(playlistId, std::move(list));
        }
    }
}

QByteArray LocalSourceStore::serializeIndex() const
{
    QJsonArray sourcesArr;
    for (const LocalSource& s : allSources()) {
        sourcesArr.append(sourceToJson(s));
    }
    QJsonObject likedObj;
    for (auto it = m_likedLocals.cbegin(); it != m_likedLocals.cend(); ++it) {
        if (it->isEmpty()) {
            continue;
        }
        QJsonArray arr;
        for (const LikedLocal& item : *it) {
            arr.append(QJsonObject{
                {QStringLiteral("trackId"), static_cast<qint64>(item.trackId)},
                {QStringLiteral("likedAt"), item.likedAt.toUTC().toString(Qt::ISODateWithMs)},
            });
        }
        likedObj.insert(QString::number(it.key()), arr);
    }
    QJsonObject playlistsObj;
    for (auto it = m_playlistLocals.cbegin(); it != m_playlistLocals.cend(); ++it) {
        if (it->isEmpty()) {
            continue;
        }
        QJsonArray arr;
        for (const Id id : *it) {
            arr.append(static_cast<qint64>(id));
        }
        playlistsObj.insert(QString::number(it.key()), arr);
    }
    const QJsonObject root{
        {QStringLiteral("version"), kSchemaVersion},
        {QStringLiteral("nextLocalId"), static_cast<qint64>(m_nextLocalId)},
        {QStringLiteral("sources"), sourcesArr},
        {QStringLiteral("likedLocals"), likedObj},
        {QStringLiteral("playlistLocals"), playlistsObj},
        {QStringLiteral("ytDlpCookiesBrowser"), m_ytDlpCookiesBrowser},
        {QStringLiteral("ytDlpCookiesFile"), m_ytDlpCookiesFile},
    };
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

void LocalSourceStore::scheduleSave()
{
    if (m_root.isEmpty()) {
        return;
    }
    m_dirty = true;
    m_saveTimer.start();
}

void LocalSourceStore::flushAsyncSave()
{
    if (!m_dirty || m_root.isEmpty()) {
        return;
    }
    m_dirty = false;
    const QString root = m_root;
    const QString path = indexPath();
    QByteArray payload = serializeIndex();
    m_io.start([root, path, payload = std::move(payload)] {
        if (auto created = ensureDirectory(root); !created) {
            qCWarning(lcApi).noquote() << "local sources directory not created:"
                                       << QString::fromStdString(created.error().describe());
            return;
        }
        if (auto written = writeFileAtomic(path, payload); !written) {
            qCWarning(lcApi).noquote() << "local sources not saved:"
                                       << QString::fromStdString(written.error().describe());
        }
    });
}

Result<void> LocalSourceStore::save()
{
    m_saveTimer.stop();
    m_io.waitForDone();
    if (m_root.isEmpty()) {
        m_dirty = false;
        return {};
    }
    if (auto created = ensureDirectory(m_root); !created) {
        return created;
    }
    Result<void> written = writeFileAtomic(indexPath(), serializeIndex());
    if (written) {
        m_dirty = false;
    }
    return written;
}

}  // namespace noctara::api
