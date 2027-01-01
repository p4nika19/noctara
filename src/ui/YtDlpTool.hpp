#pragma once

#include "core/Error.hpp"
#include "net/NetworkConfig.hpp"
#include "net/Transport.hpp"

#include <QObject>
#include <QProcess>
#include <QString>
#include <QUrl>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

class QFile;

namespace noctara::ui {

struct YouTubeMetadata {
    QUrl url;
    QString rawTitle;
    QString title;
    QString artist;
    QString album;
    std::int64_t durationMs = 0;
    QString codec;
    int bitrateKbps = 0;
    QUrl thumbnailUrl;
    QString thumbnailFile;  // local thumbnail downloaded by yt-dlp during probe (caller owns and deletes)
};

// Cross-platform yt-dlp helper (Linux, macOS, Windows): finds either Noctara's managed binary under
// <dataDir>/tools/yt-dlp[.exe] or a system yt-dlp on PATH (plus Homebrew prefixes on macOS), can download/update the
// official standalone release binary from GitHub verified against SHA2-256SUMS, probes YouTube metadata without
// downloading, and downloads audio with live progress while honouring Noctara's proxy settings. GUI thread.
class YtDlpTool : public QObject {
    Q_OBJECT

public:
    YtDlpTool(net::INetworkTransport& transport, QString dataDir, std::function<net::ProxyConfig()> proxyProvider = {},
              QObject* parent = nullptr);
    ~YtDlpTool() override;
    YtDlpTool(const YtDlpTool&) = delete;
    YtDlpTool& operator=(const YtDlpTool&) = delete;
    YtDlpTool(YtDlpTool&&) = delete;
    YtDlpTool& operator=(YtDlpTool&&) = delete;

    // Validates that `input` is an http(s) URL on a YouTube host (youtube.com, music.youtube.com, youtu.be, etc.).
    [[nodiscard]] static Result<QUrl> validateYouTubeUrl(const QString& input);
    // Splits typical YouTube titles ("Artist - Track (Official Audio)") into {artist, title}, cleaning uploader
    // suffixes such as " - Topic".
    [[nodiscard]] static std::pair<QString, QString> splitYouTubeTitle(const QString& rawTitle,
                                                                       const QString& uploader);
    // Platform-specific official GitHub release asset name (Linux / macOS / Windows).
    [[nodiscard]] static QString releaseAssetName();
    // Checks whether `browser` is an allowlisted yt-dlp --cookies-from-browser target.
    [[nodiscard]] static bool isSupportedCookieBrowser(const QString& browser);
    // Returns available JavaScript runtimes formatted as yt-dlp `--js-runtimes` specs (`deno:<path>`, `node:<path>`,
    // `quickjs:<path>`, `bun:<path>`) so YouTube format extraction works even when Deno is not installed.
    [[nodiscard]] static QStringList detectedJsRuntimeSpecs();

    // Optional explicit user-chosen YouTube cookie source ("firefox", "chrome", ..., or "file" + cookies.txt path).
    void setCookies(const QString& browser, const QString& file);

    // Currently active binary path (managed preferred over system), or empty if not installed.
    [[nodiscard]] QString executablePath() const;
    [[nodiscard]] bool available() const { return !executablePath().isEmpty(); }
    [[nodiscard]] bool managedInstalled() const;
    [[nodiscard]] QString managedPath() const;
    void invalidatePathCache() const noexcept;
    [[nodiscard]] bool installing() const noexcept { return m_installing; }
    [[nodiscard]] bool busy() const noexcept { return m_process != nullptr; }

    // Downloads/updates the official standalone yt-dlp release binary verified against SHA2-256SUMS.
    void installManaged(bool direct = false);
    // Runs `yt-dlp --dump-single-json --skip-download` for `url`. When `thumbnailDir` is non-empty, also asks yt-dlp
    // to save the video thumbnail into `thumbnailDir` so preview and saving work through the exact same proxy/cookies.
    void probe(const QUrl& url, const std::function<void(Result<YouTubeMetadata>)>& done,
               const QString& thumbnailDir = {});
    // Downloads the best audio stream of `url` into `tempDir`/`stem`.<ext>, delivering the saved file path.
    void downloadAudio(const QUrl& url, const QString& tempDir, const QString& stem,
                       const std::function<void(Result<QString>)>& done);
    void cancel();

Q_SIGNALS:
    void availabilityChanged();
    void installProgress(qint64 received, qint64 total);
    void installFinished(bool ok, const QString& errorMessage, bool suggestDirect);
    void downloadProgress(double fraction, qint64 received, qint64 total);

private:
    struct ProxyArgs {
        QStringList args;
        QString tempConfigFile;  // 0600 file holding authenticated proxy option; removed when process exits
    };

    [[nodiscard]] Result<ProxyArgs> buildProxyArgs(const QString& tempDir) const;
    [[nodiscard]] QStringList buildCookieArgs() const;
    [[nodiscard]] static QStringList buildJsRuntimeArgs();
    void cleanupProcess();
    void finishInstall(bool ok, const QString& errorMessage, bool suggestDirect = false);
    void downloadBinaryWithHash(const QString& expectedSha256, bool direct);

    net::INetworkTransport& m_transport;
    QString m_toolsDir;
    std::function<net::ProxyConfig()> m_proxyProvider;
    QString m_cookiesBrowser;
    QString m_cookiesFile;
    mutable bool m_pathCached = false;
    mutable bool m_managedCached = false;
    mutable QString m_executableCached;

    // Active managed installer state.
    bool m_installing = false;
    net::RequestHandle m_installRequest;
    std::unique_ptr<QFile> m_installFile;
    QString m_installPartPath;

    // Active yt-dlp subprocess state (one probe or download at a time).
    QProcess* m_process = nullptr;
    QString m_proxyTempFile;
    QString m_probeThumbDir;
    QString m_probeThumbStem;
    QByteArray m_stdoutBuf;
    QByteArray m_stderrBuf;
    QByteArray m_stdoutProgressBuf;
    QByteArray m_stderrProgressBuf;
};

}  // namespace noctara::ui
