#pragma once

#include "cache/AudioCache.hpp"
#include "core/Error.hpp"

#include <QHostAddress>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

namespace noctara::cast {

// Result of publishing a track on the local LAN media bridge.
struct PublishedMedia {
    QUrl url;
    QString contentType;
    bool rangeSeekable = true;  // false for transcoded HLS/WAV streams (seek reloads with ?start=<ms>)
};

// Embedded cross-platform LAN HTTP/1.1 media server for Google Cast.
// Serves:
//  - Local audio files (from LocalSourceStore) with full Range/206 support (or on-the-fly WAV for exotic formats)
//  - Regular SoundCloud tracks from AudioCache (progressive with Range/206; HLS decoded via StreamSource+Decoder
//    into a streaming 16-bit PCM WAV, preserving Noctara's proxy/DoH/cache and never letting FFmpeg open URLs)
//  - Local cover art files so custom/YouTube tracks show artwork on Chromecast / Android TV
// Only the active random-token URLs are exposed; old tokens are revoked on every track change or disconnect.
class CastMediaServer : public QObject {
    Q_OBJECT

public:
    explicit CastMediaServer(QObject* parent = nullptr);
    ~CastMediaServer() override;
    CastMediaServer(const CastMediaServer&) = delete;
    CastMediaServer& operator=(const CastMediaServer&) = delete;
    CastMediaServer(CastMediaServer&&) = delete;
    CastMediaServer& operator=(CastMediaServer&&) = delete;

    // Starts listening on AnyIPv4:`port` (0 = ephemeral free port). Restarting with a new port closes the old server.
    [[nodiscard]] Result<std::uint16_t> start(std::uint16_t port = 0);
    void stop();
    [[nodiscard]] bool running() const noexcept { return m_server && m_server->isListening(); }
    [[nodiscard]] std::uint16_t listenPort() const noexcept;

    // Resolves the local LAN IPv4 address routed toward `peer` (avoids VPN/Docker/WSL virtual interfaces).
    [[nodiscard]] static QHostAddress localAddressFor(const QHostAddress& peer);

    // Publishes a local audio file (or transcodes it to WAV if its container is not Cast-native).
    [[nodiscard]] Result<PublishedMedia> publishLocalFile(const QString& filePath, const QHostAddress& peer);
    // Publishes an opened AudioCache reader (progressive or HLS).
    [[nodiscard]] Result<PublishedMedia> publishCacheReader(cache::AudioReaderPtr reader, const QHostAddress& peer,
                                                            std::int64_t startMs = 0);
    // Publishes a local cover image file; returns an empty URL if the file cannot be read.
    [[nodiscard]] QUrl publishCoverFile(const QString& coverPath, const QHostAddress& peer);

    // Revokes active tokens and stops any in-flight stream worker threads.
    void clearMedia();

    // Pure helper exposed for unit testing: MIME type for Cast-native extensions, empty if transcoding is needed.
    [[nodiscard]] static QString castNativeMimeType(const QString& filePath);
    // Pure helper exposed for unit testing: builds a valid streaming 44-byte RIFF/WAVE header (16-bit stereo PCM).
    [[nodiscard]] static QByteArray buildWavHeader(int sampleRate, int channels);

private:
    struct MediaEntry {
        QString token;
        QString localPath;
        cache::AudioReaderPtr reader;
        QString contentType;
        bool transcodeToWav = false;
        std::int64_t defaultStartMs = 0;
    };

    struct CoverEntry {
        QString token;
        QString filePath;
        QString contentType;
    };

    struct StreamState {
        std::stop_source stop;
        std::atomic<bool> alive{true};
        std::atomic<bool> finished{false};
        std::atomic<qint64> queuedBytes{0};
        std::atomic<qint64> socketBytes{0};
        CastMediaServer* server = nullptr;
        QPointer<QTcpSocket> socket;
    };

    struct ActiveStream {
        std::shared_ptr<StreamState> state;
        std::jthread worker;
    };

    void onNewConnection();
    void handleRequest(QTcpSocket* socket, const QByteArray& rawHeader);
    void serveLocalFile(QTcpSocket* socket, const QString& path, const QString& contentType, bool headOnly,
                        const QString& rangeHeader);
    void serveProgressiveReader(QTcpSocket* socket, cache::AudioReaderPtr reader, const QString& contentType,
                                bool headOnly, const QString& rangeHeader);
    void serveWavTranscode(QTcpSocket* socket, const MediaEntry& entry, bool headOnly, std::int64_t startMs);
    void sendSimpleResponse(QTcpSocket* socket, int status, const QByteArray& reason, const QByteArray& body = {});
    void reapFinishedStreams();
    void stopAllStreams();
    [[nodiscard]] QUrl makeUrl(const QHostAddress& peer, const QString& path, const QString& query = {}) const;
    [[nodiscard]] static QString randomToken();

    std::unique_ptr<QTcpServer> m_server;
    std::uint16_t m_requestedPort = 0;
    std::optional<MediaEntry> m_media;
    std::optional<CoverEntry> m_cover;
    std::vector<ActiveStream> m_streams;
};

}  // namespace noctara::cast
