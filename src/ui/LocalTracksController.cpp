#include "ui/LocalTracksController.hpp"

#include "core/FileIo.hpp"
#include "core/Handoff.hpp"
#include "media/AudioProbe.hpp"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QUrl>
#include <QUuid>

#include <algorithm>

namespace noctara::ui {

namespace {

constexpr int kMaxCoverSide = 600;

QString safeExtension(const QString& path, const QString& fallbackCodec)
{
    QString ext = QFileInfo(path).suffix().toLower();
    static const QStringList kAllowed = {QStringLiteral("mp3"), QStringLiteral("m4a"),  QStringLiteral("opus"),
                                         QStringLiteral("ogg"), QStringLiteral("webm"), QStringLiteral("flac"),
                                         QStringLiteral("wav"), QStringLiteral("aac"),  QStringLiteral("mp4")};
    if (kAllowed.contains(ext)) {
        return ext;
    }
    if (fallbackCodec == u"opus") {
        return QStringLiteral("opus");
    }
    if (fallbackCodec == u"aac") {
        return QStringLiteral("m4a");
    }
    if (fallbackCodec == u"flac") {
        return QStringLiteral("flac");
    }
    return QStringLiteral("mp3");
}

}  // namespace

LocalTracksController::LocalTracksController(api::LocalSourceStore& store, net::INetworkTransport& transport,
                                             QString dataDir, std::function<net::ProxyConfig()> proxyProvider,
                                             QObject* parent)
    : QObject(parent)
    , m_store(store)
    , m_transport(transport)
    , m_ytDlp(transport, std::move(dataDir), std::move(proxyProvider), this)
{
    m_pool.setMaxThreadCount(2);
    if (const QString tmp = m_store.tmpDir(); !tmp.isEmpty() && QFileInfo(tmp).isDir()) {
        for (const QFileInfo& entry : QDir(tmp).entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
            QFile::remove(entry.filePath());
        }
    }
    m_ytDlp.setCookies(m_store.ytDlpCookiesBrowser(), m_store.ytDlpCookiesFile());
    connect(&m_ytDlp, &YtDlpTool::availabilityChanged, this, &LocalTracksController::toolChanged);
    connect(&m_ytDlp, &YtDlpTool::installProgress, this, [this](qint64 received, qint64 total) {
        m_installProgress =
            total > 0 ? std::clamp(static_cast<qreal>(received) / static_cast<qreal>(total), 0.0, 1.0) : 0.0;
        Q_EMIT toolChanged();
    });
    connect(&m_ytDlp, &YtDlpTool::installFinished, this, [this](bool ok, const QString& err, bool suggestDirect) {
        m_installProgress = ok ? 1.0 : 0.0;
        m_toolError = ok ? QString() : err;
        m_directInstallAvailable = !ok && suggestDirect;
        Q_EMIT toolChanged();
        if (ok) {
            Q_EMIT notice(QStringLiteral("success"), tr("yt-dlp installed."));
        }
    });
    connect(&m_ytDlp, &YtDlpTool::downloadProgress, this, [this](double frac, qint64, qint64) {
        if (!m_busy) {
            return;
        }
        // Downloading is 0..80%; FFmpeg verification & waveform generation is 80..100%.
        m_progress = std::clamp(frac, 0.0, 1.0) * 0.8;
        Q_EMIT stateChanged();
    });
}

LocalTracksController::~LocalTracksController()
{
    cancel();
    m_pool.waitForDone();
    cleanupStaged();
}

QString LocalTracksController::toLocalPath(const QString& urlOrPath)
{
    QString trimmed = urlOrPath.trimmed();
    if (trimmed.startsWith(u"file://")) {
        return QUrl(trimmed).toLocalFile();
    }
    return trimmed;
}

QByteArray LocalTracksController::normalizeCoverImage(const QByteArray& rawBytes)
{
    if (rawBytes.isEmpty()) {
        return {};
    }
    QImage img;
    if (!img.loadFromData(rawBytes) || img.isNull()) {
        return {};
    }
    // Center-crop rectangular thumbnails (such as 16:9 YouTube art) to a clean square cover.
    if (img.width() != img.height()) {
        const int side = std::min(img.width(), img.height());
        img = img.copy((img.width() - side) / 2, (img.height() - side) / 2, side, side);
    }
    if (img.width() > kMaxCoverSide) {
        img = img.scaled(kMaxCoverSide, kMaxCoverSide, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    if (!img.save(&buffer, "JPEG", 88)) {
        return {};
    }
    return jpeg;
}

QString LocalTracksController::saveCoverBytes(const QByteArray& jpegBytes, qint64 trackId) const
{
    if (jpegBytes.isEmpty() || m_store.coversDir().isEmpty()) {
        return {};
    }
    if (!ensureDirectory(m_store.coversDir(), 0700)) {
        return {};
    }
    const QString prefix = trackId < 0 ? QStringLiteral("local-") + QString::number(-trackId)
                                       : QStringLiteral("sc-") + QString::number(trackId);
    QString name = prefix + u'-' + QUuid::createUuid().toString(QUuid::Id128).first(8) + QStringLiteral(".jpg");
    if (!writeFileAtomic(m_store.coversDir() + u'/' + name, jpegBytes, 0600, Durability::Synced)) {
        return {};
    }
    return name;
}

void LocalTracksController::installYtDlp(bool direct)
{
    m_toolError.clear();
    m_directInstallAvailable = false;
    m_installProgress = 0.0;
    Q_EMIT toolChanged();
    m_ytDlp.installManaged(direct);
}

void LocalTracksController::refreshTool()
{
    m_ytDlp.invalidatePathCache();
    Q_EMIT toolChanged();
}

void LocalTracksController::setCookies(const QString& browser, const QString& fileUrlOrPath)
{
    const QString b = browser.trimmed().toLower();
    const QString f = b == u"file" ? toLocalPath(fileUrlOrPath) : QString();
    m_store.setYtDlpCookies(b, f);
    m_ytDlp.setCookies(b, f);
    Q_EMIT toolChanged();
}

void LocalTracksController::resetDialog()
{
    cancel();
    cleanupStaged();
    m_errorText.clear();
    m_authRequired = false;
    m_phaseText.clear();
    m_progress = 0.0;
    m_preview.clear();
    m_probedEmbeddedCover.clear();
    m_probedThumbnailUrl.clear();
    m_probedSourceTitle.clear();
    Q_EMIT stateChanged();
}

void LocalTracksController::cleanupStaged()
{
    if (!m_stagedPreviewCover.isEmpty()) {
        QFile::remove(m_stagedPreviewCover);
        m_stagedPreviewCover.clear();
    }
    if (!m_stagedAudioFile.isEmpty()) {
        QFile::remove(m_stagedAudioFile);
        m_stagedAudioFile.clear();
    }
}

void LocalTracksController::cancel()
{
    ++m_opSerial;
    m_stop.request_stop();
    m_stop = std::stop_source();
    m_thumbRequest.cancel();
    m_ytDlp.cancel();
    if (!m_stagedAudioFile.isEmpty()) {
        QFile::remove(m_stagedAudioFile);
        m_stagedAudioFile.clear();
    }
    if (m_probing || m_busy) {
        m_probing = false;
        m_busy = false;
        m_phaseText.clear();
        m_progress = 0.0;
        Q_EMIT stateChanged();
    }
}

void LocalTracksController::failOperation(const QString& message)
{
    m_probing = false;
    m_busy = false;
    m_phaseText.clear();
    m_progress = 0.0;
    m_errorText = message;
    Q_EMIT stateChanged();
}

void LocalTracksController::probeYouTube(const QString& urlText)
{
    cancel();
    cleanupStaged();
    m_errorText.clear();
    m_authRequired = false;
    m_preview.clear();
    m_probedEmbeddedCover.clear();
    m_probedThumbnailUrl.clear();
    m_probedSourceTitle.clear();

    const Result<QUrl> valid = YtDlpTool::validateYouTubeUrl(urlText);
    if (!valid) {
        failOperation(tr("Enter a valid YouTube link (youtube.com, music.youtube.com or youtu.be)."));
        return;
    }
    if (!m_ytDlp.available()) {
        failOperation(tr("yt-dlp is required to inspect and download YouTube links."));
        return;
    }

    m_probing = true;
    m_phaseText = tr("Fetching video information…");
    Q_EMIT stateChanged();

    const std::uint64_t serial = ++m_opSerial;
    m_ytDlp.probe(
        *valid,
        [this, serial](Result<YouTubeMetadata> result) {
            if (serial != m_opSerial) {
                if (result && !result->thumbnailFile.isEmpty()) {
                    QFile::remove(result->thumbnailFile);
                }
                return;
            }
            m_probing = false;
            m_phaseText.clear();
            if (!result) {
                if (result.error().code == ErrorCode::SignInRequired) {
                    m_authRequired = true;
                    failOperation(tr("YouTube requires sign-in on this connection (common with VPN/proxy). Pick your "
                                     "browser's cookies or a cookies.txt file below and try again."));
                    return;
                }
                if (result.error().code == ErrorCode::Unsupported && result.error().detail == "js-runtime-missing") {
                    failOperation(
                        tr("YouTube requires Node.js or Deno on this system so yt-dlp can load audio formats. "
                           "Install Node.js or Deno and try again."));
                    return;
                }
                const QString msg = QString::fromStdString(result.error().detail);
                failOperation(msg.isEmpty() ? tr("Could not inspect the YouTube link.") : msg);
                return;
            }
            m_probedThumbnailUrl = result->thumbnailUrl;
            m_probedSourceTitle = result->rawTitle;
            QString previewCoverUrl = result->thumbnailUrl.toString();
            if (!result->thumbnailFile.isEmpty()) {
                const Result<QByteArray> rawThumb = readWholeFile(result->thumbnailFile);
                QFile::remove(result->thumbnailFile);
                if (rawThumb) {
                    QByteArray coverJpeg = normalizeCoverImage(*rawThumb);
                    if (!coverJpeg.isEmpty()) {
                        m_probedEmbeddedCover = std::move(coverJpeg);
                        if (!m_store.tmpDir().isEmpty() && ensureDirectory(m_store.tmpDir(), 0700)) {
                            cleanupStaged();
                            m_stagedPreviewCover = m_store.tmpDir() + QStringLiteral("/preview-") +
                                                   QUuid::createUuid().toString(QUuid::Id128).first(8) +
                                                   QStringLiteral(".jpg");
                            if (writeFileAtomic(m_stagedPreviewCover, m_probedEmbeddedCover, 0600,
                                                Durability::Atomic)) {
                                previewCoverUrl = QUrl::fromLocalFile(m_stagedPreviewCover).toString();
                            } else {
                                m_stagedPreviewCover.clear();
                            }
                        }
                    }
                }
            }
            m_preview = QVariantMap{
                {QStringLiteral("ready"), true},
                {QStringLiteral("origin"), QStringLiteral("youtube")},
                {QStringLiteral("url"), result->url.toString()},
                {QStringLiteral("localPath"), QString()},
                {QStringLiteral("title"), result->title},
                {QStringLiteral("artist"), result->artist},
                {QStringLiteral("album"), result->album},
                {QStringLiteral("durationMs"), static_cast<qint64>(result->durationMs)},
                {QStringLiteral("codec"), result->codec},
                {QStringLiteral("bitrateKbps"), result->bitrateKbps},
                {QStringLiteral("thumbnailUrl"), result->thumbnailUrl.toString()},
                {QStringLiteral("coverPreviewUrl"), previewCoverUrl},
                {QStringLiteral("sourceTitle"), result->rawTitle},
            };
            Q_EMIT stateChanged();
        },
        m_store.tmpDir());
}

void LocalTracksController::probeLocalFile(const QString& fileUrlOrPath)
{
    cancel();
    cleanupStaged();
    m_errorText.clear();
    m_preview.clear();
    m_probedEmbeddedCover.clear();
    m_probedThumbnailUrl.clear();
    m_probedSourceTitle.clear();

    const QString path = toLocalPath(fileUrlOrPath);
    const QFileInfo info(path);
    if (path.isEmpty() || !info.isFile()) {
        failOperation(tr("The chosen audio file could not be opened."));
        return;
    }

    m_probing = true;
    m_phaseText = tr("Reading audio file…");
    Q_EMIT stateChanged();

    const std::uint64_t serial = ++m_opSerial;
    const std::stop_token stop = m_stop.get_token();
    m_pool.start([this, serial, path, fallbackName = info.completeBaseName(), stop] {
        Result<media::ProbedAudio> probed = media::probeAudioFile(path, false, stop);
        QByteArray coverJpeg;
        if (probed && !probed->cover.isEmpty()) {
            coverJpeg = normalizeCoverImage(probed->cover);
        }
        handoff::post(this, [this, serial, path, fallbackName, probed = std::move(probed),
                             coverJpeg = std::move(coverJpeg)] mutable {
            if (serial != m_opSerial) {
                return;
            }
            m_probing = false;
            m_phaseText.clear();
            if (!probed) {
                failOperation(tr("This file does not contain supported audio."));
                return;
            }
            QString previewCoverUrl;
            m_probedEmbeddedCover = std::move(coverJpeg);
            if (!m_probedEmbeddedCover.isEmpty() && !m_store.tmpDir().isEmpty() &&
                ensureDirectory(m_store.tmpDir(), 0700)) {
                m_stagedPreviewCover = m_store.tmpDir() + QStringLiteral("/preview-") +
                                       QUuid::createUuid().toString(QUuid::Id128).first(8) + QStringLiteral(".jpg");
                if (writeFileAtomic(m_stagedPreviewCover, m_probedEmbeddedCover, 0600, Durability::Atomic)) {
                    previewCoverUrl = QUrl::fromLocalFile(m_stagedPreviewCover).toString();
                } else {
                    m_stagedPreviewCover.clear();
                }
            }
            QString title = probed->title;
            QString artist = probed->artist;
            if (title.isEmpty()) {
                const auto [a, t] = YtDlpTool::splitYouTubeTitle(fallbackName, {});
                title = t;
                if (artist.isEmpty()) {
                    artist = a;
                }
            }
            m_probedSourceTitle = fallbackName;
            m_preview = QVariantMap{
                {QStringLiteral("ready"), true},
                {QStringLiteral("origin"), QStringLiteral("file")},
                {QStringLiteral("url"), QString()},
                {QStringLiteral("localPath"), path},
                {QStringLiteral("title"), title},
                {QStringLiteral("artist"), artist},
                {QStringLiteral("album"), probed->album},
                {QStringLiteral("durationMs"), static_cast<qint64>(probed->durationMs)},
                {QStringLiteral("codec"), probed->codec},
                {QStringLiteral("bitrateKbps"), probed->bitrateKbps},
                {QStringLiteral("thumbnailUrl"), QString()},
                {QStringLiteral("coverPreviewUrl"), previewCoverUrl},
                {QStringLiteral("sourceTitle"), fallbackName},
            };
            Q_EMIT stateChanged();
        });
    });
}

QString LocalTracksController::stageCoverPreview(const QString& fileUrlOrPath)
{
    const QString path = toLocalPath(fileUrlOrPath);
    const Result<QByteArray> raw = readWholeFile(path);
    if (!raw) {
        Q_EMIT notice(QStringLiteral("error"), tr("Could not read the chosen cover image."));
        return {};
    }
    const QByteArray jpeg = normalizeCoverImage(*raw);
    if (jpeg.isEmpty()) {
        Q_EMIT notice(QStringLiteral("error"), tr("The chosen file is not a supported image."));
        return {};
    }
    if (m_store.tmpDir().isEmpty() || !ensureDirectory(m_store.tmpDir(), 0700)) {
        return {};
    }
    cleanupStaged();
    m_stagedPreviewCover = m_store.tmpDir() + QStringLiteral("/cover-") +
                           QUuid::createUuid().toString(QUuid::Id128).first(8) + QStringLiteral(".jpg");
    if (!writeFileAtomic(m_stagedPreviewCover, jpeg, 0600, Durability::Atomic)) {
        m_stagedPreviewCover.clear();
        return {};
    }
    return QUrl::fromLocalFile(m_stagedPreviewCover).toString();
}

void LocalTracksController::commitYouTube(qint64 targetTrackId, const QString& urlText, const QString& title,
                                          const QString& artist, const QString& album, const QString& stagedCoverPath)
{
    cancel();
    const Result<QUrl> valid = YtDlpTool::validateYouTubeUrl(urlText);
    if (!valid) {
        failOperation(tr("Enter a valid YouTube link."));
        return;
    }
    if (!m_ytDlp.available()) {
        failOperation(tr("yt-dlp is not installed."));
        return;
    }
    m_errorText.clear();
    m_authRequired = false;
    m_busy = true;
    m_progress = 0.0;
    m_phaseText = tr("Downloading audio from YouTube…");
    Q_EMIT stateChanged();

    const std::uint64_t serial = ++m_opSerial;
    const QString stem = QStringLiteral("yt-") + QUuid::createUuid().toString(QUuid::Id128).first(12);
    const QUrl thumbUrl = m_probedThumbnailUrl;
    const QByteArray probedCover = m_probedEmbeddedCover;
    const QString sourceTitle = m_probedSourceTitle;

    m_ytDlp.downloadAudio(
        *valid, m_store.tmpDir(), stem,
        [this, serial, targetTrackId, urlStr = valid->toString(), title, artist, album, stagedCoverPath, thumbUrl,
         probedCover, sourceTitle](Result<QString> downloaded) {
            if (serial != m_opSerial) {
                if (downloaded) {
                    QFile::remove(*downloaded);
                }
                return;
            }
            if (!downloaded) {
                if (downloaded.error().code == ErrorCode::SignInRequired) {
                    m_authRequired = true;
                    failOperation(tr("YouTube requires sign-in on this connection (common with VPN/proxy). Pick your "
                                     "browser's cookies or a cookies.txt file below and try again."));
                    return;
                }
                if (downloaded.error().code == ErrorCode::Unsupported &&
                    downloaded.error().detail == "js-runtime-missing") {
                    failOperation(
                        tr("YouTube requires Node.js or Deno on this system so yt-dlp can load audio formats. "
                           "Install Node.js or Deno and try again."));
                    return;
                }
                const QString msg = QString::fromStdString(downloaded.error().detail);
                failOperation(msg.isEmpty() ? tr("Could not download audio from YouTube.") : msg);
                return;
            }
            // Prefer the thumbnail yt-dlp already fetched during probe; fall back to HTTP transport if none was saved.
            if (!stagedCoverPath.isEmpty() || !probedCover.isEmpty()) {
                finalizeImport(targetTrackId, *downloaded, true, QStringLiteral("youtube"), urlStr, sourceTitle, title,
                               artist, album, probedCover, stagedCoverPath);
                return;
            }
            const bool wantThumb = targetTrackId <= 0 && thumbUrl.isValid();
            if (!wantThumb) {
                finalizeImport(targetTrackId, *downloaded, true, QStringLiteral("youtube"), urlStr, sourceTitle, title,
                               artist, album, {}, stagedCoverPath);
                return;
            }
            m_phaseText = tr("Fetching cover art…");
            m_progress = 0.82;
            m_stagedAudioFile = *downloaded;
            Q_EMIT stateChanged();

            net::Request req;
            req.url = thumbUrl;
            req.cache = net::CacheMode::Default;
            net::Callbacks cb;
            cb.onFinished = [this, serial, targetTrackId, audioPath = *downloaded, urlStr, sourceTitle, title, artist,
                             album, stagedCoverPath](Result<net::Response> resp) {
                if (serial != m_opSerial) {
                    QFile::remove(audioPath);
                    return;
                }
                if (m_stagedAudioFile == audioPath) {
                    m_stagedAudioFile.clear();
                }
                QByteArray coverBytes;
                if (resp && resp->successful() && !resp->body.isEmpty()) {
                    coverBytes = resp->body;
                }
                finalizeImport(targetTrackId, audioPath, true, QStringLiteral("youtube"), urlStr, sourceTitle, title,
                               artist, album, coverBytes, stagedCoverPath);
            };
            m_thumbRequest = m_transport.send(std::move(req), this, std::move(cb));
        });
}

void LocalTracksController::commitLocalFile(qint64 targetTrackId, const QString& fileUrlOrPath, const QString& title,
                                            const QString& artist, const QString& album, const QString& stagedCoverPath)
{
    cancel();
    const QString path = toLocalPath(fileUrlOrPath);
    if (path.isEmpty() || !QFileInfo(path).isFile()) {
        failOperation(tr("The chosen audio file could not be opened."));
        return;
    }
    m_errorText.clear();
    m_busy = true;
    m_progress = 0.25;
    m_phaseText = tr("Importing audio and computing waveform…");
    Q_EMIT stateChanged();
    ++m_opSerial;
    finalizeImport(targetTrackId, path, false, QStringLiteral("file"), {}, m_probedSourceTitle, title, artist, album,
                   m_probedEmbeddedCover, stagedCoverPath);
}

void LocalTracksController::finalizeImport(qint64 targetTrackId, const QString& stagedAudioPath, bool moveAudio,
                                           const QString& origin, const QString& sourceUrl, const QString& sourceTitle,
                                           const QString& title, const QString& artist, const QString& album,
                                           const QByteArray& coverBytes, const QString& stagedCoverPath)
{
    m_phaseText = tr("Analyzing audio and waveform…");
    m_progress = 0.85;
    Q_EMIT stateChanged();

    const std::uint64_t serial = m_opSerial;
    const std::stop_token stop = m_stop.get_token();
    const QString filesDir = m_store.filesDir();
    const QString coversDir = m_store.coversDir();
    const api::Id id = targetTrackId != 0 ? targetTrackId : m_store.allocateLocalId();
    QString existingCover;
    if (const std::optional<api::LocalSource> existing = m_store.find(id)) {
        existingCover = existing->coverFile;
    }
    const QString coverLocalPath = stagedCoverPath.isEmpty() ? QString() : toLocalPath(stagedCoverPath);
    QByteArray preloadedCoverBytes;
    if (!coverLocalPath.isEmpty() && coverLocalPath == m_stagedPreviewCover) {
        if (const Result<QByteArray> raw = readWholeFile(coverLocalPath); raw) {
            preloadedCoverBytes = *raw;
        }
    }

    m_pool.start([this, serial, id, targetTrackId, stagedAudioPath, moveAudio, origin, sourceUrl, sourceTitle, title,
                  artist, album, coverBytes, preloadedCoverBytes, coverLocalPath, existingCover, filesDir, coversDir,
                  stop] {
        Result<media::ProbedAudio> probed = media::probeAudioFile(stagedAudioPath, true, stop);
        if (!probed) {
            if (moveAudio) {
                QFile::remove(stagedAudioPath);
            }
            handoff::post(this, [this, serial, msg = QString::fromStdString(probed.error().describe())] {
                if (serial == m_opSerial) {
                    failOperation(msg);
                }
            });
            return;
        }

        if (const auto created = ensureDirectory(filesDir, 0700); !created) {
            if (moveAudio) {
                QFile::remove(stagedAudioPath);
            }
            handoff::post(this, [this, serial] {
                if (serial == m_opSerial) {
                    failOperation(tr("Could not create the local tracks folder."));
                }
            });
            return;
        }

        const QString ext = safeExtension(stagedAudioPath, probed->codec);
        const QString prefix =
            id < 0 ? QStringLiteral("local-") + QString::number(-id) : QStringLiteral("sc-") + QString::number(id);
        const QString audioFileName = prefix + u'-' + QUuid::createUuid().toString(QUuid::Id128).first(8) + u'.' + ext;
        const QString destPath = filesDir + u'/' + audioFileName;

        bool stored = false;
        if (moveAudio) {
            stored = QFile::rename(stagedAudioPath, destPath);
            if (!stored) {
                stored = QFile::copy(stagedAudioPath, destPath);
                QFile::remove(stagedAudioPath);
            }
        } else {
            stored = QFile::copy(stagedAudioPath, destPath);
        }
        if (!stored) {
            handoff::post(this, [this, serial] {
                if (serial == m_opSerial) {
                    failOperation(tr("Could not save the audio file."));
                }
            });
            return;
        }

        QByteArray finalCover;
        if (!preloadedCoverBytes.isEmpty()) {
            finalCover = normalizeCoverImage(preloadedCoverBytes);
        } else if (!coverLocalPath.isEmpty()) {
            if (const Result<QByteArray> raw = readWholeFile(coverLocalPath); raw) {
                finalCover = normalizeCoverImage(*raw);
            }
        }
        if (finalCover.isEmpty() && !coverBytes.isEmpty()) {
            finalCover = normalizeCoverImage(coverBytes);
        }
        if (finalCover.isEmpty() && targetTrackId <= 0 && !probed->cover.isEmpty()) {
            finalCover = normalizeCoverImage(probed->cover);
        }

        QString newCoverFile;
        if (!finalCover.isEmpty() && !coversDir.isEmpty() && ensureDirectory(coversDir, 0700)) {
            const QString candidate =
                prefix + u'-' + QUuid::createUuid().toString(QUuid::Id128).first(8) + QStringLiteral(".jpg");
            if (writeFileAtomic(coversDir + u'/' + candidate, finalCover, 0600, Durability::Synced)) {
                newCoverFile = candidate;
            }
        }
        const qint64 fileBytes = QFileInfo(destPath).size();

        handoff::post(this, [this, serial, id, destPath, audioFileName, newCoverFile, existingCover, coversDir, origin,
                             sourceUrl, sourceTitle, title, artist, album, fileBytes,
                             probed = std::move(*probed)] mutable {
            if (serial != m_opSerial) {
                QFile::remove(destPath);
                if (!newCoverFile.isEmpty() && !coversDir.isEmpty()) {
                    QFile::remove(coversDir + u'/' + newCoverFile);
                }
                return;
            }

            api::LocalSource rec;
            rec.trackId = id;
            rec.audioFile = audioFileName;
            rec.coverFile = !newCoverFile.isEmpty() ? newCoverFile : existingCover;
            rec.title =
                !title.trimmed().isEmpty() ? title.trimmed() : (!probed.title.isEmpty() ? probed.title : sourceTitle);
            rec.artist = !artist.trimmed().isEmpty() ? artist.trimmed() : probed.artist;
            rec.album = !album.trimmed().isEmpty() ? album.trimmed() : probed.album;
            rec.durationMs = probed.durationMs;
            rec.fileBytes = fileBytes;
            rec.codec = probed.codec;
            rec.bitrateKbps = probed.bitrateKbps;
            rec.origin = origin;
            rec.sourceUrl = sourceUrl;
            rec.sourceTitle = sourceTitle;
            rec.addedAt = QDateTime::currentDateTimeUtc();
            rec.waveform = std::move(probed.waveform);

            if (const auto savedOk = m_store.upsert(std::move(rec)); !savedOk) {
                QFile::remove(destPath);
                if (!newCoverFile.isEmpty() && !coversDir.isEmpty()) {
                    QFile::remove(coversDir + u'/' + newCoverFile);
                }
                failOperation(tr("Could not save the local tracks index."));
                return;
            }

            m_busy = false;
            m_progress = 1.0;
            m_phaseText.clear();
            cleanupStaged();
            Q_EMIT stateChanged();
            Q_EMIT saved(id);
            Q_EMIT notice(QStringLiteral("success"),
                          id > 0 ? tr("Alternative audio source saved.") : tr("Track added to Custom."));
        });
    });
}

void LocalTracksController::updateMetadata(qint64 trackId, const QString& title, const QString& artist,
                                           const QString& album, const QString& stagedCoverPath)
{
    std::optional<QString> newCover;
    if (!stagedCoverPath.isEmpty()) {
        const Result<QByteArray> raw = readWholeFile(toLocalPath(stagedCoverPath));
        const QByteArray jpeg = raw ? normalizeCoverImage(*raw) : QByteArray{};
        const QString saved = !jpeg.isEmpty() ? saveCoverBytes(jpeg, trackId) : QString{};
        if (saved.isEmpty()) {
            failOperation(tr("Could not save the chosen cover image."));
            return;
        }
        newCover = saved;
    }
    if (const auto ok = m_store.updateMetadata(trackId, title, artist, album, newCover); !ok) {
        failOperation(tr("Could not update track metadata."));
        return;
    }
    cleanupStaged();
    Q_EMIT saved(trackId);
    Q_EMIT notice(QStringLiteral("success"), tr("Track details updated."));
}

void LocalTracksController::remove(qint64 trackId)
{
    const bool wasOverride = trackId > 0;
    if (const auto ok = m_store.remove(trackId); !ok) {
        Q_EMIT notice(QStringLiteral("error"), tr("Could not remove the local track."));
        return;
    }
    Q_EMIT notice(QStringLiteral("success"),
                  wasOverride ? tr("Alternative audio source removed.") : tr("Track removed."));
}

QVariantMap LocalTracksController::trackInfo(qint64 trackId) const
{
    const std::optional<api::LocalSource> s = m_store.find(trackId);
    if (!s) {
        return {};
    }
    return QVariantMap{
        {QStringLiteral("trackId"), static_cast<qint64>(s->trackId)},
        {QStringLiteral("title"), s->title},
        {QStringLiteral("artist"), s->artist},
        {QStringLiteral("album"), s->album},
        {QStringLiteral("durationMs"), static_cast<qint64>(s->durationMs)},
        {QStringLiteral("fileBytes"), static_cast<qint64>(s->fileBytes)},
        {QStringLiteral("codec"), s->codec},
        {QStringLiteral("bitrateKbps"), s->bitrateKbps},
        {QStringLiteral("origin"), s->origin},
        {QStringLiteral("sourceUrl"), s->sourceUrl},
        {QStringLiteral("sourceTitle"), s->sourceTitle},
        {QStringLiteral("coverUrl"), m_store.coverUrl(trackId)},
    };
}

QString LocalTracksController::sourceSummary(qint64 trackId) const
{
    const std::optional<api::LocalSource> s = m_store.find(trackId);
    if (!s) {
        return {};
    }
    QStringList parts;
    parts << (s->origin == u"youtube" ? QStringLiteral("YouTube") : tr("Local file"));
    if (!s->codec.isEmpty()) {
        parts << s->codec.toUpper();
    }
    if (s->bitrateKbps > 0) {
        parts << tr("%1 kbps").arg(s->bitrateKbps);
    }
    return parts.join(QStringLiteral(" · "));
}

}  // namespace noctara::ui
