#pragma once

#include "api/LocalSources.hpp"

#include "net/NetworkConfig.hpp"
#include "net/Transport.hpp"
#include "ui/YtDlpTool.hpp"

#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QVariantMap>

#include <functional>
#include <stop_token>

namespace noctara::ui {

// QML "LocalTracks" singleton: drives the Add / Attach / Edit dialog for alternative YouTube/file sources on
// SoundCloud preview tracks and standalone custom tracks, plus 1-click yt-dlp installation/updates.
class LocalTracksController : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool ytDlpAvailable READ ytDlpAvailable NOTIFY toolChanged)
    Q_PROPERTY(bool ytDlpManaged READ ytDlpManaged NOTIFY toolChanged)
    Q_PROPERTY(QString ytDlpPath READ ytDlpPath NOTIFY toolChanged)
    Q_PROPERTY(bool installingTool READ installingTool NOTIFY toolChanged)
    Q_PROPERTY(qreal installProgress READ installProgress NOTIFY toolChanged)
    Q_PROPERTY(bool directInstallAvailable READ directInstallAvailable NOTIFY toolChanged)
    Q_PROPERTY(QString toolError READ toolError NOTIFY toolChanged)

    Q_PROPERTY(bool probing READ probing NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(qreal progress READ progress NOTIFY stateChanged)
    Q_PROPERTY(QString phaseText READ phaseText NOTIFY stateChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY stateChanged)
    Q_PROPERTY(bool authRequired READ authRequired NOTIFY stateChanged)
    Q_PROPERTY(QString cookiesBrowser READ cookiesBrowser NOTIFY toolChanged)
    Q_PROPERTY(QString cookiesFile READ cookiesFile NOTIFY toolChanged)
    Q_PROPERTY(QVariantMap preview READ preview NOTIFY stateChanged)

public:
    LocalTracksController(api::LocalSourceStore& store, net::INetworkTransport& transport, QString dataDir,
                          std::function<net::ProxyConfig()> proxyProvider = {}, QObject* parent = nullptr);
    ~LocalTracksController() override;
    LocalTracksController(const LocalTracksController&) = delete;
    LocalTracksController& operator=(const LocalTracksController&) = delete;
    LocalTracksController(LocalTracksController&&) = delete;
    LocalTracksController& operator=(LocalTracksController&&) = delete;

    [[nodiscard]] bool ytDlpAvailable() const { return m_ytDlp.available(); }
    [[nodiscard]] bool ytDlpManaged() const { return m_ytDlp.managedInstalled(); }
    [[nodiscard]] QString ytDlpPath() const { return m_ytDlp.executablePath(); }
    [[nodiscard]] bool installingTool() const noexcept { return m_ytDlp.installing(); }
    [[nodiscard]] qreal installProgress() const noexcept { return m_installProgress; }
    [[nodiscard]] bool directInstallAvailable() const noexcept { return m_directInstallAvailable; }
    [[nodiscard]] QString toolError() const noexcept { return m_toolError; }

    [[nodiscard]] bool probing() const noexcept { return m_probing; }
    [[nodiscard]] bool busy() const noexcept { return m_busy; }
    [[nodiscard]] qreal progress() const noexcept { return m_progress; }
    [[nodiscard]] const QString& phaseText() const noexcept { return m_phaseText; }
    [[nodiscard]] const QString& errorText() const noexcept { return m_errorText; }
    [[nodiscard]] bool authRequired() const noexcept { return m_authRequired; }
    [[nodiscard]] QString cookiesBrowser() const { return m_store.ytDlpCookiesBrowser(); }
    [[nodiscard]] QString cookiesFile() const { return m_store.ytDlpCookiesFile(); }
    [[nodiscard]] const QVariantMap& preview() const noexcept { return m_preview; }

    Q_INVOKABLE void installYtDlp(bool direct = false);
    Q_INVOKABLE void refreshTool();
    Q_INVOKABLE void setCookies(const QString& browser, const QString& fileUrlOrPath = {});
    Q_INVOKABLE void resetDialog();
    Q_INVOKABLE void probeYouTube(const QString& url);
    Q_INVOKABLE void probeLocalFile(const QString& fileUrlOrPath);
    // Crops and stages an image picked by the user, returning a local file:// URL for live preview (or "" on error).
    Q_INVOKABLE QString stageCoverPreview(const QString& fileUrlOrPath);

    // Commits a YouTube source: targetTrackId > 0 attaches as override to that SoundCloud track; <= 0 creates a new
    // standalone track (or replaces audio on an existing negative id when targetTrackId < 0).
    Q_INVOKABLE void commitYouTube(qint64 targetTrackId, const QString& url, const QString& title,
                                   const QString& artist, const QString& album, const QString& stagedCoverPath);
    Q_INVOKABLE void commitLocalFile(qint64 targetTrackId, const QString& fileUrlOrPath, const QString& title,
                                     const QString& artist, const QString& album, const QString& stagedCoverPath);
    Q_INVOKABLE void updateMetadata(qint64 trackId, const QString& title, const QString& artist, const QString& album,
                                    const QString& stagedCoverPath);
    Q_INVOKABLE void remove(qint64 trackId);
    Q_INVOKABLE void cancel();

    Q_INVOKABLE [[nodiscard]] bool hasSource(qint64 trackId) const { return m_store.hasSource(trackId); }
    Q_INVOKABLE [[nodiscard]] QVariantMap trackInfo(qint64 trackId) const;
    Q_INVOKABLE [[nodiscard]] QString sourceSummary(qint64 trackId) const;

Q_SIGNALS:
    void toolChanged();
    void stateChanged();
    void saved(qint64 trackId);
    void notice(const QString& kind, const QString& message);

private:
    static QString toLocalPath(const QString& urlOrPath);
    static QByteArray normalizeCoverImage(const QByteArray& rawBytes);
    QString saveCoverBytes(const QByteArray& jpegBytes, qint64 trackId) const;
    void finalizeImport(qint64 targetTrackId, const QString& stagedAudioPath, bool moveAudio, const QString& origin,
                        const QString& sourceUrl, const QString& sourceTitle, const QString& title,
                        const QString& artist, const QString& album, const QByteArray& coverBytes,
                        const QString& stagedCoverPath);
    void failOperation(const QString& message);
    void cleanupStaged();

    api::LocalSourceStore& m_store;
    net::INetworkTransport& m_transport;
    YtDlpTool m_ytDlp;

    qreal m_installProgress = 0.0;
    bool m_directInstallAvailable = false;
    QString m_toolError;

    bool m_probing = false;
    bool m_busy = false;
    qreal m_progress = 0.0;
    QString m_phaseText;
    QString m_errorText;
    bool m_authRequired = false;
    QVariantMap m_preview;
    QByteArray m_probedEmbeddedCover;
    QUrl m_probedThumbnailUrl;
    QString m_probedSourceTitle;
    QString m_stagedPreviewCover;
    QString m_stagedAudioFile;
    std::uint64_t m_opSerial = 0;
    std::stop_source m_stop;
    net::RequestHandle m_thumbRequest;
    QThreadPool m_pool;
};

}  // namespace noctara::ui
