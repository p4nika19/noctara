#include "cast/CastMediaServer.hpp"

#include "core/Handoff.hpp"
#include "core/Log.hpp"
#include "media/Decoder.hpp"
#include "media/StreamSource.hpp"

#include <QFile>
#include <QFileInfo>
#include <QNetworkInterface>
#include <QRandomGenerator>
#include <QUdpSocket>
#include <QUrlQuery>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace noctara::cast {

namespace {

constexpr int kMaxHeaderBytes = 16 * 1024;
constexpr qint64 kMaxRequestBodyBytes = 256LL * 1024LL;
constexpr qint64 kMaxRemoteCoverBytes = 4LL * 1024LL * 1024LL;
constexpr std::size_t kMaxDrmSegments = 4096;
constexpr std::size_t kMaxDrmSubPlaylists = 64;
constexpr qint64 kMaxSocketBufferBytes = 512LL * 1024LL;
constexpr int kChunkBytes = 64 * 1024;
constexpr int kWavSampleRate = 48000;
constexpr int kWavChannels = 2;

QByteArray httpReasonPhrase(int status)
{
    switch (status) {
    case 200: return QByteArrayLiteral("OK");
    case 204: return QByteArrayLiteral("No Content");
    case 206: return QByteArrayLiteral("Partial Content");
    case 400: return QByteArrayLiteral("Bad Request");
    case 403: return QByteArrayLiteral("Forbidden");
    case 404: return QByteArrayLiteral("Not Found");
    case 405: return QByteArrayLiteral("Method Not Allowed");
    case 411: return QByteArrayLiteral("Length Required");
    case 413: return QByteArrayLiteral("Payload Too Large");
    case 416: return QByteArrayLiteral("Range Not Satisfiable");
    case 502: return QByteArrayLiteral("Bad Gateway");
    case 504: return QByteArrayLiteral("Gateway Timeout");
    default: return (status >= 200 && status < 300) ? QByteArrayLiteral("OK") : QByteArrayLiteral("Error");
    }
}

QByteArray sanitizeHeaderValue(QByteArrayView value)
{
    QByteArray out;
    out.reserve(value.size());
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte >= 0x20U && byte != 0x7FU) {
            out.append(ch);
        }
    }
    return out.trimmed();
}

const QByteArray& corsCommonHeaders()
{
    static const QByteArray kHeaders =
        QByteArrayLiteral("Access-Control-Allow-Origin: *\r\n"
                          "Access-Control-Allow-Private-Network: true\r\n"
                          "Access-Control-Expose-Headers: Content-Length, Content-Range, Content-Type\r\n");
    return kHeaders;
}

std::optional<net::ByteRange> parseOpenRangeHeader(const QString& header)
{
    const QString trimmed = header.trimmed();
    if (!trimmed.startsWith(u"bytes=", Qt::CaseInsensitive)) {
        return std::nullopt;
    }
    const QString spec = trimmed.mid(6).section(u',', 0, 0).trimmed();
    const qsizetype dash = spec.indexOf(u'-');
    if (dash <= 0) {
        return std::nullopt;
    }
    bool okFirst = false;
    const std::int64_t first = spec.left(dash).trimmed().toLongLong(&okFirst);
    if (!okFirst || first < 0) {
        return std::nullopt;
    }
    const QString right = spec.mid(dash + 1).trimmed();
    if (right.isEmpty()) {
        return net::ByteRange{.first = first, .last = -1};
    }
    bool okLast = false;
    const std::int64_t last = right.toLongLong(&okLast);
    if (!okLast || last < first) {
        return std::nullopt;
    }
    return net::ByteRange{.first = first, .last = last};
}

bool isAllowedDrmUpstreamUrl(const QUrl& candidate, const QUrl& playlistUrl)
{
    if (!candidate.isValid() || candidate.host().isEmpty()) {
        return false;
    }
    const QString scheme = candidate.scheme().toLower();
    const bool playlistHttps = playlistUrl.scheme().compare(u"https", Qt::CaseInsensitive) == 0;
    if (playlistHttps) {
        if (scheme != u"https") {
            return false;
        }
    } else if (scheme != u"http" && scheme != u"https") {
        return false;
    }
    const QString host = candidate.host().toLower();
    const QString baseHost = playlistUrl.host().toLower();
    return host == baseHost || host.endsWith(u".media-streaming.soundcloud.cloud") || host.endsWith(u".sndcdn.com") ||
           host.endsWith(u".soundcloud.com");
}

Result<QString>
rewriteQuotedUriAttribute(const QString& line, const QUrl& baseUrl, bool isSubPlaylist, bool skipNonHttp,
                          const std::function<Result<QUrl>(const QUrl& upstream, bool isSubPlaylist)>& mapUrl)
{
    const qsizetype colon = line.indexOf(u':');
    if (colon < 0) {
        return line;
    }
    qsizetype pos = colon + 1;
    while (pos < line.size()) {
        while (pos < line.size() && (line.at(pos) == u' ' || line.at(pos) == u'\t')) {
            ++pos;
        }
        if (QStringView(line).mid(pos).startsWith(u"URI=\"", Qt::CaseInsensitive)) {
            const qsizetype valStart = pos + 5;
            const qsizetype valEnd = line.indexOf(u'"', valStart);
            if (valEnd < 0) {
                return fail(ErrorCode::InvalidResponse, "unterminated URI attribute in HLS playlist");
            }
            const QString rawUri = line.mid(valStart, valEnd - valStart);
            const QUrl parsedRaw(rawUri);
            const QString rawScheme = parsedRaw.scheme().toLower();
            if (skipNonHttp && !rawScheme.isEmpty() && rawScheme != u"http" && rawScheme != u"https") {
                return line;
            }
            const QUrl resolved = baseUrl.resolved(parsedRaw);
            Result<QUrl> mapped = mapUrl(resolved, isSubPlaylist);
            if (!mapped) {
                return std::unexpected(mapped.error());
            }
            QString rewritten = line.left(valStart);
            rewritten += mapped->toString(QUrl::FullyEncoded);
            rewritten += line.mid(valEnd);
            return rewritten;
        }
        bool inQuotes = false;
        while (pos < line.size()) {
            const QChar ch = line.at(pos++);
            if (ch == u'"') {
                inQuotes = !inQuotes;
            } else if (ch == u',' && !inQuotes) {
                break;
            }
        }
    }
    return line;
}

void appendLe16(QByteArray& out, std::uint16_t v)
{
    const auto wide = static_cast<std::uint32_t>(v);
    out.append(static_cast<char>(wide & 0xFFU));
    out.append(static_cast<char>((wide >> 8U) & 0xFFU));
}

void appendLe32(QByteArray& out, std::uint32_t v)
{
    out.append(static_cast<char>(v & 0xFFU));
    out.append(static_cast<char>((v >> 8U) & 0xFFU));
    out.append(static_cast<char>((v >> 16U) & 0xFFU));
    out.append(static_cast<char>((v >> 24U) & 0xFFU));
}

struct ByteRange {
    std::int64_t start = 0;
    std::int64_t end = -1;  // inclusive
    bool valid = false;
    bool satisfiable = true;
};

ByteRange parseRangeHeader(const QString& header, std::int64_t totalSize)
{
    ByteRange range;
    if (header.isEmpty() || totalSize <= 0) {
        return range;
    }
    const QString trimmed = header.trimmed();
    if (!trimmed.startsWith(u"bytes=", Qt::CaseInsensitive)) {
        return range;
    }
    const QString spec = trimmed.mid(6).section(u',', 0, 0).trimmed();
    const qsizetype dash = spec.indexOf(u'-');
    if (dash < 0) {
        return range;
    }
    const QString left = spec.left(dash).trimmed();
    const QString right = spec.mid(dash + 1).trimmed();

    if (left.isEmpty()) {
        bool ok = false;
        const std::int64_t suffix = right.toLongLong(&ok);
        if (!ok || suffix <= 0) {
            range.valid = true;
            range.satisfiable = false;
            return range;
        }
        range.start = std::max<std::int64_t>(0, totalSize - suffix);
        range.end = totalSize - 1;
        range.valid = true;
        return range;
    }

    bool okStart = false;
    const std::int64_t start = left.toLongLong(&okStart);
    if (!okStart || start < 0) {
        return range;
    }
    if (start >= totalSize) {
        range.valid = true;
        range.satisfiable = false;
        return range;
    }
    std::int64_t end = totalSize - 1;
    if (!right.isEmpty()) {
        bool okEnd = false;
        const std::int64_t parsedEnd = right.toLongLong(&okEnd);
        if (!okEnd || parsedEnd < start) {
            range.valid = true;
            range.satisfiable = false;
            return range;
        }
        end = std::min(parsedEnd, totalSize - 1);
    }
    range.start = start;
    range.end = end;
    range.valid = true;
    return range;
}

QByteArray makeChunkedFrame(QByteArrayView payload)
{
    if (payload.isEmpty()) {
        return QByteArrayLiteral("0\r\n\r\n");
    }
    const QByteArray header = QByteArray::number(payload.size(), 16) + QByteArrayLiteral("\r\n");
    QByteArray out(header.size() + payload.size() + 2, Qt::Uninitialized);
    std::memcpy(out.data(), header.constData(), static_cast<std::size_t>(header.size()));
    std::memcpy(out.data() + header.size(), payload.data(), static_cast<std::size_t>(payload.size()));
    out[header.size() + payload.size()] = '\r';
    out[header.size() + payload.size() + 1] = '\n';
    return out;
}

QString progressiveMimeFromInfo(const cache::TrackInfo& info)
{
    if (info.mimeType.startsWith(u"audio/", Qt::CaseInsensitive)) {
        return info.mimeType.section(u';', 0, 0).trimmed();
    }
    if (info.key.preset.contains(u"mp3", Qt::CaseInsensitive) || info.codec == u"mp3") {
        return QStringLiteral("audio/mpeg");
    }
    if (info.key.preset.contains(u"aac", Qt::CaseInsensitive) || info.codec == u"aac") {
        return QStringLiteral("audio/mp4");
    }
    if (info.key.preset.contains(u"opus", Qt::CaseInsensitive) || info.codec == u"opus") {
        return QStringLiteral("audio/ogg");
    }
    return QStringLiteral("audio/mpeg");
}

QString coverMimeForFile(const QString& path)
{
    const QString ext = QFileInfo(path).suffix().toLower();
    if (ext == u"png") {
        return QStringLiteral("image/png");
    }
    if (ext == u"webp") {
        return QStringLiteral("image/webp");
    }
    return QStringLiteral("image/jpeg");
}

// Posts data to the server's owning thread without blocking the worker on the GUI thread (deadlock-free during
// stopAllStreams()), tracking both event-queue in-flight bytes and QTcpSocket's send buffer for backpressure.
template <class StreamState>
bool writeToSocket(const std::shared_ptr<StreamState>& state, QByteArray data, const std::stop_token& stop)
{
    const auto hasRoom = [&] {
        return !state->alive.load(std::memory_order_acquire) ||
               (state->queuedBytes.load(std::memory_order_acquire) +
                state->socketBytes.load(std::memory_order_acquire)) < kMaxSocketBufferBytes;
    };
    {
        std::unique_lock lock(state->wakeMutex);
        if (!state->wakeCv.wait(lock, stop, hasRoom)) {
            return false;
        }
    }
    if (stop.stop_requested() || !state->alive.load(std::memory_order_acquire)) {
        return false;
    }
    const qint64 chunkSize = data.size();
    state->queuedBytes.fetch_add(chunkSize, std::memory_order_acq_rel);
    handoff::post(state->server, [state, chunkSize, data = std::move(data)] {
        const qint64 queuedAfter = state->queuedBytes.fetch_sub(chunkSize, std::memory_order_acq_rel) - chunkSize;
        QTcpSocket* sock = state->socket.data();
        if (sock == nullptr || sock->state() != QAbstractSocket::ConnectedState ||
            !state->alive.load(std::memory_order_acquire)) {
            {
                const std::scoped_lock lock(state->wakeMutex);
                state->alive.store(false, std::memory_order_release);
            }
            state->wakeCv.notify_all();
            return;
        }
        (void)sock->write(data);
        const qint64 buffered = sock->bytesToWrite();
        state->socketBytes.store(buffered, std::memory_order_release);
        if (queuedAfter + buffered < kMaxSocketBufferBytes / 2) {
            const std::scoped_lock lock(state->wakeMutex);
            state->wakeCv.notify_one();
        }
    });
    return true;
}

template <class StreamState> void finishSocket(const std::shared_ptr<StreamState>& state)
{
    handoff::post(state->server, [state] {
        QTcpSocket* sock = state->socket.data();
        if (sock != nullptr && sock->state() == QAbstractSocket::ConnectedState) {
            sock->disconnectFromHost();
        }
    });
}

template <class StreamState> struct FinishGuard {
    std::shared_ptr<StreamState> state;
    explicit FinishGuard(std::shared_ptr<StreamState> s)
        : state(std::move(s))
    {
    }
    FinishGuard(const FinishGuard&) = delete;
    FinishGuard& operator=(const FinishGuard&) = delete;
    FinishGuard(FinishGuard&&) = delete;
    FinishGuard& operator=(FinishGuard&&) = delete;
    ~FinishGuard() { state->finished.store(true, std::memory_order_release); }
};

QByteArray makeChunkedPcm16Frame(const std::vector<float>& samples)
{
    const qsizetype pcmBytes = static_cast<qsizetype>(samples.size()) * static_cast<qsizetype>(sizeof(std::int16_t));
    if (pcmBytes == 0) {
        return {};
    }
    const QByteArray header = QByteArray::number(pcmBytes, 16) + QByteArrayLiteral("\r\n");
    QByteArray out(header.size() + pcmBytes + 2, Qt::Uninitialized);
    std::memcpy(out.data(), header.constData(), static_cast<std::size_t>(header.size()));
    char* dst = out.data() + header.size();
    for (const float s : samples) {
        const float clamped = std::clamp(s, -1.0F, 1.0F);
        const auto sample = static_cast<std::int16_t>(std::lrintf(clamped * 32767.0F));
        std::memcpy(dst, &sample, sizeof(sample));
        dst += sizeof(sample);
    }
    dst[0] = '\r';
    dst[1] = '\n';
    return out;
}

}  // namespace

CastMediaServer::CastMediaServer(net::INetworkTransport* transport, QObject* parent)
    : QObject(parent)
    , m_transport(transport)
{
}

CastMediaServer::~CastMediaServer()
{
    stop();
}

Result<std::uint16_t> CastMediaServer::start(std::uint16_t port)
{
    if (m_server && m_server->isListening() && m_requestedPort == port) {
        return m_server->serverPort();
    }
    stop();
    auto server = std::make_unique<QTcpServer>(this);
    if (!server->listen(QHostAddress::AnyIPv4, port)) {
        return fail(ErrorCode::IoError, QStringLiteral("could not listen on Cast media port %1: %2")
                                            .arg(QString::number(port), server->errorString())
                                            .toStdString());
    }
    m_requestedPort = port;
    connect(server.get(), &QTcpServer::newConnection, this, &CastMediaServer::onNewConnection);
    const std::uint16_t bound = server->serverPort();
    m_server = std::move(server);
    qCInfo(lcCast) << "Cast LAN media bridge listening on port" << bound;
    return bound;
}

void CastMediaServer::stop()
{
    clearMedia();
    if (m_server) {
        m_server->close();
        m_server.reset();
    }
}

std::uint16_t CastMediaServer::listenPort() const noexcept
{
    return (m_server && m_server->isListening()) ? m_server->serverPort() : 0;
}

QHostAddress CastMediaServer::localAddressFor(const QHostAddress& peer)
{
    if (peer.isLoopback()) {
        return {QHostAddress::LocalHost};
    }

    struct RouteCacheEntry {
        QHostAddress peer;
        QHostAddress local;
        std::chrono::steady_clock::time_point expires;
    };
    constexpr std::chrono::seconds kRouteCacheTtl{15};
    constexpr std::size_t kMaxRouteCacheEntries = 8;
    static std::mutex cacheMutex;
    static std::vector<RouteCacheEntry> routeCache;

    const auto now = std::chrono::steady_clock::now();
    if (!peer.isNull()) {
        const std::scoped_lock lock(cacheMutex);
        for (const RouteCacheEntry& entry : routeCache) {
            if (entry.peer == peer && now < entry.expires) {
                return entry.local;
            }
        }
    }

    QHostAddress resolved(QHostAddress::LocalHost);
    bool found = false;
    // Ask the OS routing table which local IPv4 address reaches `peer` (no UDP packet is transmitted).
    if (!peer.isNull() && peer.protocol() == QAbstractSocket::IPv4Protocol) {
        QUdpSocket probe;
        probe.connectToHost(peer, 8009);
        if (probe.waitForConnected(200)) {
            const QHostAddress local = probe.localAddress();
            if (!local.isNull() && local.protocol() == QAbstractSocket::IPv4Protocol && !local.isLoopback()) {
                resolved = local;
                found = true;
            }
        }
    }
    if (!found) {
        // Fallback: first active non-loopback IPv4 interface address.
        for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
            const auto flags = iface.flags();
            if (!flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning) ||
                flags.testFlag(QNetworkInterface::IsLoopBack)) {
                continue;
            }
            for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
                const QHostAddress addr = entry.ip();
                if (addr.protocol() == QAbstractSocket::IPv4Protocol && !addr.isLoopback()) {
                    resolved = addr;
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
        }
    }
    if (!peer.isNull() && found) {
        const std::scoped_lock lock(cacheMutex);
        const auto expires = std::chrono::steady_clock::now() + kRouteCacheTtl;
        std::erase_if(routeCache, [&](const RouteCacheEntry& e) { return e.peer == peer || e.expires <= now; });
        if (routeCache.size() >= kMaxRouteCacheEntries) {
            routeCache.erase(routeCache.begin());
        }
        routeCache.push_back({.peer = peer, .local = resolved, .expires = expires});
    }
    return resolved;
}

QString CastMediaServer::castNativeMimeType(const QString& filePath)
{
    const QString ext = QFileInfo(filePath).suffix().toLower();
    if (ext == u"mp3") {
        return QStringLiteral("audio/mpeg");
    }
    if (ext == u"m4a" || ext == u"mp4") {
        return QStringLiteral("audio/mp4");
    }
    if (ext == u"aac") {
        return QStringLiteral("audio/aac");
    }
    if (ext == u"flac") {
        return QStringLiteral("audio/flac");
    }
    if (ext == u"wav") {
        return QStringLiteral("audio/wav");
    }
    if (ext == u"ogg" || ext == u"oga" || ext == u"opus") {
        return QStringLiteral("audio/ogg");
    }
    if (ext == u"webm") {
        return QStringLiteral("audio/webm");
    }
    return {};
}

QByteArray CastMediaServer::buildWavHeader(int sampleRate, int channels)
{
    // Standard 44-byte RIFF/WAVE header for streaming 16-bit signed PCM (data length set to streaming max).
    constexpr std::uint32_t kDataSize = 0x7FFFFF00U;
    constexpr std::uint32_t kRiffSize = kDataSize + 36U;
    const auto numChannels = static_cast<std::uint16_t>(std::max(1, channels));
    const auto rate = static_cast<std::uint32_t>(std::max(8000, sampleRate));
    const auto blockAlign = static_cast<std::uint16_t>(numChannels * 2U);
    const std::uint32_t byteRate = rate * blockAlign;

    QByteArray hdr;
    hdr.reserve(44);
    hdr.append(QByteArrayLiteral("RIFF"));
    appendLe32(hdr, kRiffSize);
    hdr.append(QByteArrayLiteral("WAVE"));
    hdr.append(QByteArrayLiteral("fmt "));
    appendLe32(hdr, 16U);          // PCM fmt chunk size
    appendLe16(hdr, 1U);           // PCM format
    appendLe16(hdr, numChannels);  // channels
    appendLe32(hdr, rate);         // sample rate
    appendLe32(hdr, byteRate);     // byte rate
    appendLe16(hdr, blockAlign);   // block align
    appendLe16(hdr, 16U);          // bits per sample
    hdr.append(QByteArrayLiteral("data"));
    appendLe32(hdr, kDataSize);
    return hdr;
}

Result<QByteArray>
CastMediaServer::rewriteHlsPlaylist(QByteArrayView playlist, const QUrl& baseUrl,
                                    const std::function<Result<QUrl>(const QUrl& upstream, bool isSubPlaylist)>& mapUrl)
{
    if (!baseUrl.isValid() || !mapUrl) {
        return fail(ErrorCode::InvalidArgument, "invalid HLS rewrite arguments");
    }
    const QString text = QString::fromUtf8(playlist.data(), playlist.size());
    const QStringList lines = text.split(u'\n');
    QString out;
    out.reserve(text.size() + 256);

    bool nextUriIsSubPlaylist = false;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        QString line = lines.at(i);
        if (line.endsWith(u'\r')) {
            line.chop(1);
        }
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty()) {
            if (i + 1 < lines.size()) {
                out += u'\n';
            }
            continue;
        }
        if (trimmed.startsWith(u"#EXT-X-STREAM-INF:")) {
            nextUriIsSubPlaylist = true;
            out += trimmed + u'\n';
            continue;
        }
        if (trimmed.startsWith(u"#EXT-X-MAP:")) {
            Result<QString> rewritten = rewriteQuotedUriAttribute(trimmed, baseUrl, false, false, mapUrl);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
            out += *rewritten + u'\n';
            continue;
        }
        if (trimmed.startsWith(u"#EXT-X-MEDIA:") || trimmed.startsWith(u"#EXT-X-I-FRAME-STREAM-INF:")) {
            Result<QString> rewritten = rewriteQuotedUriAttribute(trimmed, baseUrl, true, false, mapUrl);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
            out += *rewritten + u'\n';
            continue;
        }
        if (trimmed.startsWith(u"#EXT-X-KEY:") || trimmed.startsWith(u"#EXT-X-SESSION-KEY:")) {
            Result<QString> rewritten = rewriteQuotedUriAttribute(trimmed, baseUrl, false, true, mapUrl);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
            out += *rewritten + u'\n';
            continue;
        }
        if (trimmed.startsWith(u'#')) {
            out += trimmed + u'\n';
            continue;
        }
        const bool isSub = std::exchange(nextUriIsSubPlaylist, false);
        const QUrl resolved = baseUrl.resolved(QUrl(trimmed));
        Result<QUrl> mapped = mapUrl(resolved, isSub);
        if (!mapped) {
            return std::unexpected(mapped.error());
        }
        out += mapped->toString(QUrl::FullyEncoded) + u'\n';
    }
    return out.toUtf8();
}

Result<PublishedMedia> CastMediaServer::publishLocalFile(const QString& filePath, const QHostAddress& peer)
{
    if (!running()) {
        return fail(ErrorCode::IoError, "Cast media server is not running");
    }
    if (!QFileInfo::exists(filePath)) {
        return fail(ErrorCode::NotFound, "local audio file does not exist");
    }
    m_drmRelay.reset();
    cancelAllRelayRequests();
    stopAllStreams();
    const QString nativeMime = castNativeMimeType(filePath);
    const bool transcode = nativeMime.isEmpty();

    MediaEntry entry;
    entry.token = randomToken();
    entry.localPath = filePath;
    entry.contentType = transcode ? QStringLiteral("audio/wav") : nativeMime;
    entry.transcodeToWav = transcode;
    m_media = entry;

    PublishedMedia out;
    out.url = makeUrl(peer, QStringLiteral("/audio/") + entry.token);
    out.contentType = entry.contentType;
    out.rangeSeekable = !transcode;
    return out;
}

Result<PublishedMedia> CastMediaServer::publishCacheReader(cache::AudioReaderPtr reader, const QHostAddress& peer,
                                                           std::int64_t startMs)
{
    if (!running()) {
        return fail(ErrorCode::IoError, "Cast media server is not running");
    }
    if (!reader) {
        return fail(ErrorCode::InvalidArgument, "null audio reader");
    }
    m_drmRelay.reset();
    cancelAllRelayRequests();
    stopAllStreams();

    const bool isHls = reader->protocol() == cache::StreamProtocol::Hls;
    const cache::TrackInfo info = reader->info();

    MediaEntry entry;
    entry.token = randomToken();
    entry.reader = std::move(reader);
    entry.transcodeToWav = isHls;
    entry.contentType = isHls ? QStringLiteral("audio/wav") : progressiveMimeFromInfo(info);
    entry.defaultStartMs = std::max<std::int64_t>(0, startMs);
    m_media = entry;

    const QString path = QStringLiteral("/audio/") + entry.token;
    const QString query = (isHls && entry.defaultStartMs > 0)
                              ? (QStringLiteral("start=") + QString::number(entry.defaultStartMs))
                              : QString();

    PublishedMedia out;
    out.url = makeUrl(peer, path, query);
    out.contentType = entry.contentType;
    out.rangeSeekable = !isHls;
    return out;
}

Result<PublishedDrmMedia> CastMediaServer::publishDrmRelay(const QUrl& upstreamPlaylistUrl,
                                                           const QUrl& upstreamLicenseUrl, const QHostAddress& peer)
{
    if (!running()) {
        return fail(ErrorCode::IoError, "Cast media server is not running");
    }
    if (m_transport == nullptr) {
        return fail(ErrorCode::InvalidArgument, "Cast DRM relay requires a network transport");
    }
    const QString plScheme = upstreamPlaylistUrl.scheme().toLower();
    const QString licScheme = upstreamLicenseUrl.scheme().toLower();
    if (!upstreamPlaylistUrl.isValid() || upstreamPlaylistUrl.host().isEmpty() ||
        (plScheme != u"https" && plScheme != u"http") || !upstreamLicenseUrl.isValid() ||
        upstreamLicenseUrl.host().isEmpty() || (licScheme != u"https" && licScheme != u"http")) {
        return fail(ErrorCode::InvalidArgument, "invalid upstream DRM URLs");
    }

    m_media.reset();
    m_drmRelay.reset();
    cancelAllRelayRequests();
    stopAllStreams();

    const auto entry = std::make_shared<DrmRelayEntry>();
    entry->token = randomToken();
    entry->upstreamPlaylistUrl = upstreamPlaylistUrl;
    entry->upstreamLicenseUrl = upstreamLicenseUrl;
    entry->peer = peer;
    m_drmRelay = entry;

    PublishedDrmMedia out;
    out.playlistUrl = makeUrl(peer, QStringLiteral("/drm/%1/playlist.m3u8").arg(entry->token));
    out.licenseUrl = makeUrl(peer, QStringLiteral("/drm/%1/license").arg(entry->token));
    return out;
}

QUrl CastMediaServer::publishCoverFile(const QString& coverPath, const QHostAddress& peer)
{
    if (!running() || coverPath.isEmpty() || !QFileInfo::exists(coverPath)) {
        return {};
    }
    CoverEntry entry;
    entry.token = randomToken();
    entry.filePath = coverPath;
    entry.contentType = coverMimeForFile(coverPath);
    m_cover = entry;
    return makeUrl(peer, QStringLiteral("/cover/") + entry.token);
}

QUrl CastMediaServer::publishRemoteCover(const QUrl& remoteUrl, const QHostAddress& peer)
{
    if (!running() || m_transport == nullptr || !remoteUrl.isValid() || remoteUrl.host().isEmpty()) {
        return {};
    }
    const QString scheme = remoteUrl.scheme().toLower();
    if (scheme != u"https" && scheme != u"http") {
        return {};
    }
    CoverEntry entry;
    entry.token = randomToken();
    entry.remoteUrl = remoteUrl;
    entry.contentType = QStringLiteral("image/jpeg");
    m_cover = entry;
    return makeUrl(peer, QStringLiteral("/cover/") + entry.token);
}

void CastMediaServer::clearMedia()
{
    m_media.reset();
    m_drmRelay.reset();
    m_cover.reset();
    cancelAllRelayRequests();
    stopAllStreams();
}

void CastMediaServer::onNewConnection()
{
    reapFinishedStreams();
    while (m_server && m_server->hasPendingConnections()) {
        QTcpSocket* socket = m_server->nextPendingConnection();
        if (socket == nullptr) {
            continue;
        }
        struct PendingRequest {
            QByteArray buffer;
            bool headersParsed = false;
            qsizetype headerEnd = -1;
            qint64 contentLength = 0;
            bool handled = false;
        };
        const auto req = std::make_shared<PendingRequest>();
        connect(socket, &QAbstractSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QIODevice::readyRead, this, [this, socket, req] {
            if (req->handled) {
                (void)socket->readAll();
                return;
            }
            req->buffer.append(socket->readAll());
            if (!req->headersParsed) {
                const qsizetype end = req->buffer.indexOf("\r\n\r\n");
                if (end < 0) {
                    if (req->buffer.size() > kMaxHeaderBytes) {
                        req->handled = true;
                        sendSimpleResponse(socket, 413, QByteArrayLiteral("Payload Too Large"));
                    }
                    return;
                }
                if (end > kMaxHeaderBytes) {
                    req->handled = true;
                    sendSimpleResponse(socket, 413, QByteArrayLiteral("Payload Too Large"));
                    return;
                }
                const QByteArray rawHeader = req->buffer.left(end);
                const QList<QByteArray> lines = rawHeader.split('\n');
                bool chunkedBody = false;
                bool expectContinue = false;
                qint64 contentLength = 0;
                for (qsizetype i = 1; i < lines.size(); ++i) {
                    const QByteArray line = lines.at(i).trimmed();
                    const qsizetype colon = line.indexOf(':');
                    if (colon <= 0) {
                        continue;
                    }
                    const QByteArray name = line.left(colon).trimmed();
                    const QByteArray val = line.mid(colon + 1).trimmed();
                    if (name.compare("content-length", Qt::CaseInsensitive) == 0) {
                        bool ok = false;
                        const qint64 parsed = val.toLongLong(&ok);
                        if (!ok || parsed < 0) {
                            req->handled = true;
                            sendSimpleResponse(socket, 400, QByteArrayLiteral("Bad Request"));
                            return;
                        }
                        if (parsed > kMaxRequestBodyBytes) {
                            req->handled = true;
                            sendSimpleResponse(socket, 413, QByteArrayLiteral("Payload Too Large"));
                            return;
                        }
                        contentLength = parsed;
                    } else if (name.compare("transfer-encoding", Qt::CaseInsensitive) == 0 &&
                               val.toLower().contains("chunked")) {
                        chunkedBody = true;
                    } else if (name.compare("expect", Qt::CaseInsensitive) == 0 &&
                               val.toLower().contains("100-continue")) {
                        expectContinue = true;
                    }
                }
                if (chunkedBody) {
                    req->handled = true;
                    sendSimpleResponse(socket, 411, QByteArrayLiteral("Length Required"));
                    return;
                }
                req->headersParsed = true;
                req->headerEnd = end;
                req->contentLength = contentLength;
                if (expectContinue && contentLength > 0) {
                    (void)socket->write(QByteArrayLiteral("HTTP/1.1 100 Continue\r\n\r\n"));
                }
            }
            const qsizetype bodyOffset = req->headerEnd + 4;
            if (req->buffer.size() - bodyOffset < req->contentLength) {
                if (req->buffer.size() > bodyOffset + kMaxRequestBodyBytes) {
                    req->handled = true;
                    sendSimpleResponse(socket, 413, QByteArrayLiteral("Payload Too Large"));
                }
                return;
            }
            req->handled = true;
            const QByteArray rawHeader = req->buffer.left(req->headerEnd);
            const QByteArray body = req->contentLength > 0
                                        ? req->buffer.mid(bodyOffset, static_cast<qsizetype>(req->contentLength))
                                        : QByteArray();
            req->buffer.clear();
            handleRequest(socket, rawHeader, body);
        });
    }
}

void CastMediaServer::handleRequest(QTcpSocket* socket, const QByteArray& rawHeader, const QByteArray& body)
{
    const QList<QByteArray> lines = rawHeader.split('\n');
    if (lines.isEmpty()) {
        sendSimpleResponse(socket, 400, QByteArrayLiteral("Bad Request"));
        return;
    }
    const QList<QByteArray> parts = lines.first().trimmed().split(' ');
    if (parts.size() < 2) {
        sendSimpleResponse(socket, 400, QByteArrayLiteral("Bad Request"));
        return;
    }

    QString rangeHeader;
    QByteArray contentTypeHeader;
    QByteArray requestedCorsHeaders;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const qsizetype colon = line.indexOf(':');
        if (colon <= 0) {
            continue;
        }
        const QByteArray name = line.left(colon).trimmed();
        const QByteArray val = line.mid(colon + 1).trimmed();
        if (name.compare("range", Qt::CaseInsensitive) == 0) {
            rangeHeader = QString::fromLatin1(val);
        } else if (name.compare("content-type", Qt::CaseInsensitive) == 0) {
            contentTypeHeader = sanitizeHeaderValue(val);
        } else if (name.compare("access-control-request-headers", Qt::CaseInsensitive) == 0) {
            requestedCorsHeaders = sanitizeHeaderValue(val);
        }
    }

    const QByteArray method = parts.at(0).toUpper();
    if (method == "OPTIONS") {
        const QByteArray allowHeaders =
            requestedCorsHeaders.isEmpty() ? QByteArrayLiteral("Range, Content-Type") : requestedCorsHeaders;
        const QByteArray resp = QByteArrayLiteral("HTTP/1.1 204 No Content\r\n") + corsCommonHeaders() +
                                QByteArrayLiteral("Access-Control-Allow-Methods: GET, POST, HEAD, OPTIONS\r\n"
                                                  "Access-Control-Allow-Headers: ") +
                                allowHeaders +
                                QByteArrayLiteral("\r\nAccess-Control-Max-Age: 600\r\n"
                                                  "Content-Length: 0\r\n"
                                                  "Connection: close\r\n\r\n");
        (void)socket->write(resp);
        socket->disconnectFromHost();
        return;
    }

    const QUrl target = QUrl::fromEncoded(parts.at(1));
    const QString path = target.path();

    if (m_drmRelay) {
        const QString drmPrefix = QStringLiteral("/drm/%1/").arg(m_drmRelay->token);
        if (path.startsWith(drmPrefix)) {
            const QString rest = path.mid(drmPrefix.size());
            if (rest == u"license") {
                if (method != "POST") {
                    sendSimpleResponse(socket, 405, QByteArrayLiteral("Method Not Allowed"));
                    return;
                }
                serveDrmLicense(socket, m_drmRelay->upstreamLicenseUrl, body, contentTypeHeader);
                return;
            }
            const bool headOnly = method == "HEAD";
            if (method != "GET" && !headOnly) {
                sendSimpleResponse(socket, 405, QByteArrayLiteral("Method Not Allowed"));
                return;
            }
            if (rest == u"playlist.m3u8") {
                serveDrmPlaylist(socket, m_drmRelay, m_drmRelay->upstreamPlaylistUrl, headOnly);
                return;
            }
            if (rest.startsWith(u"s/")) {
                bool ok = false;
                const int idx = rest.mid(2).toInt(&ok);
                if (ok && idx >= 0 && static_cast<std::size_t>(idx) < m_drmRelay->segmentUrls.size()) {
                    serveDrmSegment(socket, m_drmRelay->segmentUrls[static_cast<std::size_t>(idx)], headOnly,
                                    rangeHeader);
                    return;
                }
            } else if (rest.startsWith(u"p/") && rest.endsWith(u".m3u8")) {
                bool ok = false;
                const int idx = rest.mid(2, rest.size() - 7).toInt(&ok);
                if (ok && idx >= 0 && static_cast<std::size_t>(idx) < m_drmRelay->subPlaylistUrls.size()) {
                    serveDrmPlaylist(socket, m_drmRelay, m_drmRelay->subPlaylistUrls[static_cast<std::size_t>(idx)],
                                     headOnly);
                    return;
                }
            }
            sendSimpleResponse(socket, 404, QByteArrayLiteral("Not Found"));
            return;
        }
    }

    const bool headOnly = method == "HEAD";
    if (method != "GET" && !headOnly) {
        sendSimpleResponse(socket, 405, QByteArrayLiteral("Method Not Allowed"));
        return;
    }

    if (m_cover && path == QStringLiteral("/cover/") + m_cover->token) {
        if (!m_cover->filePath.isEmpty()) {
            serveLocalFile(socket, m_cover->filePath, m_cover->contentType, headOnly, rangeHeader);
        } else if (m_cover->remoteUrl.isValid()) {
            serveRemoteCover(socket, m_cover->remoteUrl, headOnly);
        } else {
            sendSimpleResponse(socket, 404, QByteArrayLiteral("Not Found"));
        }
        return;
    }

    if (m_media && path == QStringLiteral("/audio/") + m_media->token) {
        const QUrlQuery query(target);
        std::int64_t startMs = m_media->defaultStartMs;
        if (query.hasQueryItem(QStringLiteral("start"))) {
            bool ok = false;
            const std::int64_t parsed = query.queryItemValue(QStringLiteral("start")).toLongLong(&ok);
            if (ok && parsed >= 0) {
                startMs = parsed;
            }
        }
        if (m_media->transcodeToWav) {
            serveWavTranscode(socket, *m_media, headOnly, startMs);
        } else if (!m_media->localPath.isEmpty()) {
            serveLocalFile(socket, m_media->localPath, m_media->contentType, headOnly, rangeHeader);
        } else if (m_media->reader) {
            serveProgressiveReader(socket, m_media->reader, m_media->contentType, headOnly, rangeHeader);
        } else {
            sendSimpleResponse(socket, 404, QByteArrayLiteral("Not Found"));
        }
        return;
    }

    sendSimpleResponse(socket, 404, QByteArrayLiteral("Not Found"));
}

void CastMediaServer::serveLocalFile(QTcpSocket* socket, const QString& path, const QString& contentType, bool headOnly,
                                     const QString& rangeHeader)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        sendSimpleResponse(socket, 404, QByteArrayLiteral("Not Found"));
        return;
    }
    const std::int64_t totalSize = file.size();
    const ByteRange range = parseRangeHeader(rangeHeader, totalSize);
    if (range.valid && !range.satisfiable) {
        const QByteArray resp = QByteArrayLiteral("HTTP/1.1 416 Range Not Satisfiable\r\n"
                                                  "Content-Range: bytes */") +
                                QByteArray::number(static_cast<qlonglong>(totalSize)) +
                                QByteArrayLiteral("\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
        (void)socket->write(resp);
        socket->disconnectFromHost();
        return;
    }

    const std::int64_t start = range.valid ? range.start : 0;
    const std::int64_t end = range.valid ? range.end : (totalSize - 1);
    const std::int64_t length = totalSize > 0 ? (end - start + 1) : 0;

    QByteArray header;
    if (range.valid) {
        header = QByteArrayLiteral("HTTP/1.1 206 Partial Content\r\n"
                                   "Content-Range: bytes ") +
                 QByteArray::number(static_cast<qlonglong>(start)) + '-' +
                 QByteArray::number(static_cast<qlonglong>(end)) + '/' +
                 QByteArray::number(static_cast<qlonglong>(totalSize)) + QByteArrayLiteral("\r\n");
    } else {
        header = QByteArrayLiteral("HTTP/1.1 200 OK\r\n");
    }
    header += QByteArrayLiteral("Content-Type: ") + contentType.toUtf8() + QByteArrayLiteral("\r\nContent-Length: ") +
              QByteArray::number(static_cast<qlonglong>(length)) +
              QByteArrayLiteral("\r\nAccept-Ranges: bytes\r\n"
                                "Cache-Control: no-store\r\n"
                                "Access-Control-Allow-Origin: *\r\n"
                                "Connection: close\r\n\r\n");
    (void)socket->write(header);
    if (headOnly || length <= 0) {
        socket->disconnectFromHost();
        return;
    }

    file.close();
    const auto state = std::make_shared<StreamState>();
    state->server = this;
    state->socket = socket;
    connect(socket, &QAbstractSocket::disconnected, this, [state] {
        {
            const std::scoped_lock lock(state->wakeMutex);
            state->alive.store(false, std::memory_order_release);
        }
        state->stop.request_stop();
        state->wakeCv.notify_all();
    });
    connect(socket, &QIODevice::bytesWritten, this, [state, socket](qint64) {
        const qint64 buffered = socket->bytesToWrite();
        state->socketBytes.store(buffered, std::memory_order_release);
        if (state->queuedBytes.load(std::memory_order_acquire) + buffered < kMaxSocketBufferBytes / 2) {
            const std::scoped_lock lock(state->wakeMutex);
            state->wakeCv.notify_one();
        }
    });
    ActiveStream active;
    active.state = state;
    active.worker = std::jthread([path, start, length, state, stop = state->stop.get_token()] {
        const FinishGuard guard{state};
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly) || !f.seek(start)) {
            finishSocket(state);
            return;
        }
        std::int64_t remaining = length;
        while (remaining > 0 && !stop.stop_requested()) {
            const qint64 want = std::min<std::int64_t>(remaining, kChunkBytes);
            QByteArray chunk = f.read(want);
            if (chunk.isEmpty()) {
                break;
            }
            const qint64 chunkLen = chunk.size();
            if (!writeToSocket(state, std::move(chunk), stop)) {
                return;
            }
            remaining -= chunkLen;
        }
        finishSocket(state);
    });
    m_streams.push_back(std::move(active));
}

void CastMediaServer::serveProgressiveReader(QTcpSocket* socket, cache::AudioReaderPtr reader,
                                             const QString& contentType, bool headOnly, const QString& rangeHeader)
{
    const auto state = std::make_shared<StreamState>();
    state->server = this;
    state->socket = socket;
    connect(socket, &QAbstractSocket::disconnected, this, [state] {
        {
            const std::scoped_lock lock(state->wakeMutex);
            state->alive.store(false, std::memory_order_release);
        }
        state->stop.request_stop();
        state->wakeCv.notify_all();
    });
    connect(socket, &QIODevice::bytesWritten, this, [state, socket](qint64) {
        const qint64 buffered = socket->bytesToWrite();
        state->socketBytes.store(buffered, std::memory_order_release);
        if (state->queuedBytes.load(std::memory_order_acquire) + buffered < kMaxSocketBufferBytes / 2) {
            const std::scoped_lock lock(state->wakeMutex);
            state->wakeCv.notify_one();
        }
    });
    ActiveStream active;
    active.state = state;
    active.worker = std::jthread([reader = std::move(reader), contentType, headOnly, rangeHeader, state,
                                  stop = state->stop.get_token()] {
        const FinishGuard guard{state};
        // Ensure piece 0 is fetched so contentLength() becomes known for exact Range/Content-Length headers.
        if (reader->contentLength() < 0) {
            if (const Result<QByteArray> first = reader->read(0, stop, media::StreamSource::kPieceTimeout); !first) {
                const QByteArray resp = QByteArrayLiteral(
                    "HTTP/1.1 502 Bad Gateway\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
                (void)writeToSocket(state, resp, stop);
                finishSocket(state);
                return;
            }
        }
        const std::int64_t totalSize = reader->contentLength();
        const bool knownSize = totalSize > 0;
        const ByteRange range = knownSize ? parseRangeHeader(rangeHeader, totalSize) : ByteRange{};
        if (range.valid && !range.satisfiable) {
            const QByteArray resp =
                QByteArrayLiteral("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */") +
                QByteArray::number(static_cast<qlonglong>(totalSize)) +
                QByteArrayLiteral("\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
            (void)writeToSocket(state, resp, stop);
            finishSocket(state);
            return;
        }

        const std::int64_t start = range.valid ? range.start : 0;
        const std::int64_t end = range.valid ? range.end : (totalSize - 1);
        const std::int64_t length = knownSize ? (end - start + 1) : -1;

        QByteArray header;
        if (range.valid) {
            header = QByteArrayLiteral("HTTP/1.1 206 Partial Content\r\nContent-Range: bytes ") +
                     QByteArray::number(static_cast<qlonglong>(start)) + '-' +
                     QByteArray::number(static_cast<qlonglong>(end)) + '/' +
                     QByteArray::number(static_cast<qlonglong>(totalSize)) + QByteArrayLiteral("\r\n");
        } else {
            header = QByteArrayLiteral("HTTP/1.1 200 OK\r\n");
        }
        header += QByteArrayLiteral("Content-Type: ") + contentType.toUtf8() + QByteArrayLiteral("\r\n");
        if (knownSize) {
            header += QByteArrayLiteral("Content-Length: ") + QByteArray::number(static_cast<qlonglong>(length)) +
                      QByteArrayLiteral("\r\nAccept-Ranges: bytes\r\n");
        } else {
            header += QByteArrayLiteral("Transfer-Encoding: chunked\r\n");
        }
        header += QByteArrayLiteral("Cache-Control: no-store\r\n"
                                    "Access-Control-Allow-Origin: *\r\n"
                                    "Connection: close\r\n\r\n");
        if (!writeToSocket(state, header, stop)) {
            return;
        }
        if (headOnly) {
            finishSocket(state);
            return;
        }

        std::int64_t pos = start;
        while (!stop.stop_requested()) {
            const std::int64_t want =
                knownSize ? std::min<std::int64_t>(end - pos + 1, kChunkBytes) : static_cast<std::int64_t>(kChunkBytes);
            if (want <= 0) {
                break;
            }
            Result<QByteArray> bytes = reader->readBytes(pos, want, stop, media::StreamSource::kPieceTimeout);
            if (!bytes) {
                qCWarning(lcCast) << "Cast bridge cache read failed:"
                                  << QString::fromStdString(bytes.error().describe());
                break;
            }
            if (bytes->isEmpty()) {
                break;
            }
            const qint64 bytesLen = bytes->size();
            QByteArray payload = knownSize ? std::move(*bytes) : makeChunkedFrame(*bytes);
            if (!writeToSocket(state, std::move(payload), stop)) {
                return;
            }
            pos += bytesLen;
        }
        if (!knownSize && !stop.stop_requested()) {
            (void)writeToSocket(state, makeChunkedFrame({}), stop);
        }
        finishSocket(state);
    });
    m_streams.push_back(std::move(active));
}

void CastMediaServer::serveWavTranscode(QTcpSocket* socket, const MediaEntry& entry, bool headOnly,
                                        std::int64_t startMs)
{
    static const QByteArray kWavOkHeader = QByteArrayLiteral("HTTP/1.1 200 OK\r\n"
                                                             "Content-Type: audio/wav\r\n"
                                                             "Transfer-Encoding: chunked\r\n"
                                                             "Cache-Control: no-store\r\n"
                                                             "Access-Control-Allow-Origin: *\r\n"
                                                             "Connection: close\r\n\r\n");
    if (headOnly) {
        (void)socket->write(kWavOkHeader);
        socket->disconnectFromHost();
        return;
    }

    const auto state = std::make_shared<StreamState>();
    state->server = this;
    state->socket = socket;
    connect(socket, &QAbstractSocket::disconnected, this, [state] {
        {
            const std::scoped_lock lock(state->wakeMutex);
            state->alive.store(false, std::memory_order_release);
        }
        state->stop.request_stop();
        state->wakeCv.notify_all();
    });
    connect(socket, &QIODevice::bytesWritten, this, [state, socket](qint64) {
        const qint64 buffered = socket->bytesToWrite();
        state->socketBytes.store(buffered, std::memory_order_release);
        if (state->queuedBytes.load(std::memory_order_acquire) + buffered < kMaxSocketBufferBytes / 2) {
            const std::scoped_lock lock(state->wakeMutex);
            state->wakeCv.notify_one();
        }
    });
    ActiveStream active;
    active.state = state;
    active.worker = std::jthread(
        [localPath = entry.localPath, reader = entry.reader, startMs, state, stop = state->stop.get_token()] {
            const FinishGuard guard{state};
            media::installFfmpegLogging();
            const media::AudioFormat fmt{.sampleRate = kWavSampleRate, .channels = kWavChannels};

            int firstSegment = 0;
            media::DecoderStart decStart{};
            if (reader && reader->protocol() == cache::StreamProtocol::Hls && startMs > 0) {
                // Ensure playlist is loaded before locating the target HLS segment.
                if (!reader->playlist()) {
                    if (const Result<QByteArray> first = reader->read(0, stop, media::StreamSource::kPieceTimeout);
                        !first) {
                        qCWarning(lcCast)
                            << "Cast HLS playlist fetch failed:" << QString::fromStdString(first.error().describe());
                    }
                }
                if (const std::optional<cache::HlsPlaylist> pl = reader->playlist()) {
                    double accumMs = 0.0;
                    const int segCount = static_cast<int>(pl->segments.size());
                    for (int i = 0; i < segCount; ++i) {
                        const double segMs = pl->segments[static_cast<std::size_t>(i)].duration * 1000.0;
                        if (accumMs + segMs > static_cast<double>(startMs)) {
                            firstSegment = i;
                            decStart.frame = static_cast<std::int64_t>(
                                std::llround((accumMs / 1000.0) * static_cast<double>(fmt.sampleRate)));
                            decStart.trimTo = static_cast<std::int64_t>(std::llround(
                                (static_cast<double>(startMs) / 1000.0) * static_cast<double>(fmt.sampleRate)));
                            break;
                        }
                        accumMs += segMs;
                    }
                }
            }

            std::unique_ptr<media::StreamSource> source =
                !localPath.isEmpty() ? std::make_unique<media::StreamSource>(localPath, stop)
                                     : std::make_unique<media::StreamSource>(reader, stop, firstSegment);
            Result<std::unique_ptr<media::Decoder>> decoder = media::Decoder::open(*source, fmt, decStart);
            if (!decoder) {
                qCWarning(lcCast) << "Cast WAV transcode open failed:"
                                  << QString::fromStdString(decoder.error().describe());
                const QByteArray resp = QByteArrayLiteral(
                    "HTTP/1.1 502 Bad Gateway\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
                (void)writeToSocket(state, resp, stop);
                finishSocket(state);
                return;
            }
            if (!localPath.isEmpty() && startMs > 0) {
                const auto targetFrame = static_cast<std::int64_t>(
                    std::llround((static_cast<double>(startMs) / 1000.0) * static_cast<double>(fmt.sampleRate)));
                if (const Result<void> sought = (*decoder)->seek(targetFrame); !sought) {
                    qCWarning(lcCast) << "Cast WAV seek failed:" << QString::fromStdString(sought.error().describe());
                }
            }

            const QByteArray wavHeader = buildWavHeader(fmt.sampleRate, fmt.channels);
            QByteArray initial = kWavOkHeader;
            initial.append(makeChunkedFrame(wavHeader));
            if (!writeToSocket(state, std::move(initial), stop)) {
                return;
            }

            // Batch decoded float samples to ~64 KiB of PCM16 (~170 ms at 48 kHz stereo) to avoid posting a GUI
            // event on every 4 KiB AAC packet.
            constexpr std::size_t kTargetBatchFloats = std::size_t{32} * 1024;
            std::vector<float> samples;
            samples.reserve(kTargetBatchFloats + 8192);
            while (!stop.stop_requested()) {
                Result<bool> more = (*decoder)->decode(samples);
                if (!more) {
                    qCWarning(lcCast) << "Cast WAV transcode decode failed:"
                                      << QString::fromStdString(more.error().describe());
                    break;
                }
                if (samples.size() >= kTargetBatchFloats || !*more) {
                    if (!samples.empty() && !writeToSocket(state, makeChunkedPcm16Frame(samples), stop)) {
                        return;
                    }
                    samples.clear();
                }
                if (!*more) {
                    break;
                }
            }
            if (!stop.stop_requested()) {
                (void)writeToSocket(state, makeChunkedFrame({}), stop);
            }
            finishSocket(state);
        });
    m_streams.push_back(std::move(active));
}

void CastMediaServer::serveRemoteCover(QTcpSocket* socket, const QUrl& remoteUrl, bool headOnly)
{
    if (m_transport == nullptr) {
        sendSimpleResponse(socket, 502, QByteArrayLiteral("Bad Gateway"));
        return;
    }
    net::Request req;
    req.method = headOnly ? net::Method::Head : net::Method::Get;
    req.url = remoteUrl;
    req.cache = net::CacheMode::Bypass;
    req.maxRedirects = 5;
    req.timeout = std::chrono::seconds(10);

    const std::uint64_t relayId = m_nextRelayId++;
    const QPointer<QTcpSocket> sock(socket);
    const net::RequestHandle handle = m_transport->send(
        std::move(req), this, net::whenFinished([this, sock, relayId, headOnly](Result<net::Response> result) {
            m_relayRequests.remove(relayId);
            if (!sock || sock->state() != QAbstractSocket::ConnectedState) {
                return;
            }
            if (!result) {
                qCWarning(lcCast) << "Cast cover relay failed:" << QString::fromStdString(result.error().describe());
                sendSimpleResponse(sock, 502, QByteArrayLiteral("Bad Gateway"));
                return;
            }
            if (!result->successful() || result->body.size() > kMaxRemoteCoverBytes) {
                const int status = result->successful() ? 502 : result->status;
                sendSimpleResponse(sock, status, httpReasonPhrase(status));
                return;
            }
            QByteArray contentType = sanitizeHeaderValue(result->header("content-type"));
            if (contentType.isEmpty()) {
                contentType = QByteArrayLiteral("image/jpeg");
            }
            QByteArray contentLength;
            if (headOnly) {
                contentLength = sanitizeHeaderValue(result->header("content-length"));
            } else {
                contentLength = QByteArray::number(result->body.size());
            }
            QByteArray resp =
                QByteArrayLiteral("HTTP/1.1 200 OK\r\nContent-Type: ") + contentType + QByteArrayLiteral("\r\n");
            if (!contentLength.isEmpty()) {
                resp += QByteArrayLiteral("Content-Length: ") + contentLength + QByteArrayLiteral("\r\n");
            }
            resp += QByteArrayLiteral("Cache-Control: no-store\r\n") + corsCommonHeaders() +
                    QByteArrayLiteral("Connection: close\r\n\r\n");
            if (!headOnly) {
                resp += result->body;
            }
            (void)sock->write(resp);
            sock->disconnectFromHost();
        }));
    m_relayRequests.insert(relayId, handle);
    connect(socket, &QAbstractSocket::disconnected, this, [this, relayId, handle] {
        handle.cancel();
        m_relayRequests.remove(relayId);
    });
}

void CastMediaServer::serveDrmPlaylist(QTcpSocket* socket, const std::shared_ptr<DrmRelayEntry>& entry,
                                       const QUrl& upstreamUrl, bool headOnly)
{
    if (m_transport == nullptr || !entry) {
        sendSimpleResponse(socket, 502, QByteArrayLiteral("Bad Gateway"));
        return;
    }
    net::Request req;
    req.method = net::Method::Get;
    req.url = upstreamUrl;
    req.cache = net::CacheMode::Bypass;
    req.retry = true;
    req.timeout = std::chrono::seconds(15);

    const std::uint64_t relayId = m_nextRelayId++;
    const QPointer<QTcpSocket> sock(socket);
    const net::RequestHandle handle = m_transport->send(
        std::move(req), this,
        net::whenFinished([this, sock, entry, upstreamUrl, relayId, headOnly](Result<net::Response> result) {
            m_relayRequests.remove(relayId);
            if (!sock || sock->state() != QAbstractSocket::ConnectedState) {
                return;
            }
            if (m_drmRelay != entry) {
                sendSimpleResponse(sock, 404, QByteArrayLiteral("Not Found"));
                return;
            }
            if (!result) {
                qCWarning(lcCast) << "Cast DRM playlist relay failed:"
                                  << QString::fromStdString(result.error().describe());
                sendSimpleResponse(sock, 502, QByteArrayLiteral("Bad Gateway"));
                return;
            }
            if (!result->successful()) {
                qCWarning(lcCast) << "Cast DRM playlist upstream returned HTTP" << result->status;
                sendSimpleResponse(sock, result->status, httpReasonPhrase(result->status));
                return;
            }
            const QUrl effectiveBase = result->url.isValid() ? result->url : upstreamUrl;
            Result<QByteArray> rewritten =
                rewriteHlsPlaylist(result->body, effectiveBase, [this, entry](const QUrl& upstream, bool isSub) {
                    return registerDrmUpstreamUrl(*entry, upstream, isSub);
                });
            if (!rewritten) {
                qCWarning(lcCast) << "Cast DRM playlist rewrite failed:"
                                  << QString::fromStdString(rewritten.error().describe());
                sendSimpleResponse(sock, 502, QByteArrayLiteral("Bad Gateway"));
                return;
            }
            QByteArray resp = QByteArrayLiteral("HTTP/1.1 200 OK\r\n"
                                                "Content-Type: application/vnd.apple.mpegurl\r\n"
                                                "Content-Length: ") +
                              QByteArray::number(rewritten->size()) +
                              QByteArrayLiteral("\r\nCache-Control: no-store\r\n") + corsCommonHeaders() +
                              QByteArrayLiteral("Connection: close\r\n\r\n");
            if (!headOnly) {
                resp += *rewritten;
            }
            (void)sock->write(resp);
            sock->disconnectFromHost();
        }));
    m_relayRequests.insert(relayId, handle);
    connect(socket, &QAbstractSocket::disconnected, this, [this, relayId, handle] {
        handle.cancel();
        m_relayRequests.remove(relayId);
    });
}

void CastMediaServer::serveDrmSegment(QTcpSocket* socket, const QUrl& upstreamUrl, bool headOnly,
                                      const QString& rangeHeader)
{
    if (m_transport == nullptr) {
        sendSimpleResponse(socket, 502, QByteArrayLiteral("Bad Gateway"));
        return;
    }
    net::Request req;
    req.method = headOnly ? net::Method::Head : net::Method::Get;
    req.url = upstreamUrl;
    req.range = parseOpenRangeHeader(rangeHeader);
    req.cache = net::CacheMode::Bypass;
    req.retry = true;
    req.timeout = std::chrono::seconds(30);

    const std::uint64_t relayId = m_nextRelayId++;
    const QPointer<QTcpSocket> sock(socket);

    if (headOnly) {
        const net::RequestHandle handle = m_transport->send(
            std::move(req), this, net::whenFinished([this, sock, relayId](Result<net::Response> result) {
                m_relayRequests.remove(relayId);
                if (!sock || sock->state() != QAbstractSocket::ConnectedState) {
                    return;
                }
                if (!result) {
                    sendSimpleResponse(sock, 502, QByteArrayLiteral("Bad Gateway"));
                    return;
                }
                QByteArray contentType = sanitizeHeaderValue(result->header("content-type"));
                if (contentType.isEmpty()) {
                    contentType = QByteArrayLiteral("audio/mp4");
                }
                const QByteArray contentRange = sanitizeHeaderValue(result->header("content-range"));
                const QByteArray contentLength = sanitizeHeaderValue(result->header("content-length"));
                QByteArray resp = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(result->status) + ' ' +
                                  httpReasonPhrase(result->status) + QByteArrayLiteral("\r\nContent-Type: ") +
                                  contentType + QByteArrayLiteral("\r\n");
                if (!contentRange.isEmpty()) {
                    resp += QByteArrayLiteral("Content-Range: ") + contentRange + QByteArrayLiteral("\r\n");
                }
                if (!contentLength.isEmpty()) {
                    resp += QByteArrayLiteral("Content-Length: ") + contentLength + QByteArrayLiteral("\r\n");
                }
                resp += QByteArrayLiteral("Accept-Ranges: bytes\r\nCache-Control: no-store\r\n") + corsCommonHeaders() +
                        QByteArrayLiteral("Connection: close\r\n\r\n");
                (void)sock->write(resp);
                sock->disconnectFromHost();
            }));
        m_relayRequests.insert(relayId, handle);
        connect(socket, &QAbstractSocket::disconnected, this, [this, relayId, handle] {
            handle.cancel();
            m_relayRequests.remove(relayId);
        });
        return;
    }

    struct RelayStreamState {
        bool headersSent = false;
        bool chunked = false;
        net::RequestHandle handle;
    };
    const auto streamState = std::make_shared<RelayStreamState>();

    net::Callbacks callbacks;
    callbacks.onResponse = [sock, streamState](const net::Response& res) {
        if (!sock || sock->state() != QAbstractSocket::ConnectedState) {
            streamState->handle.cancel();
            return;
        }
        if (!res.successful()) {
            return;
        }
        QByteArray contentType = sanitizeHeaderValue(res.header("content-type"));
        if (contentType.isEmpty()) {
            contentType = QByteArrayLiteral("audio/mp4");
        }
        const QByteArray contentRange = sanitizeHeaderValue(res.header("content-range"));
        const QByteArray contentEncoding = sanitizeHeaderValue(res.header("content-encoding"));
        const QByteArray rawLen = sanitizeHeaderValue(res.header("content-length"));
        bool hasLen = false;
        if (!rawLen.isEmpty() &&
            (contentEncoding.isEmpty() || contentEncoding.compare("identity", Qt::CaseInsensitive) == 0)) {
            bool ok = false;
            const qint64 parsed = rawLen.toLongLong(&ok);
            hasLen = ok && parsed >= 0;
        }

        QByteArray header = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(res.status) + ' ' +
                            httpReasonPhrase(res.status) + QByteArrayLiteral("\r\nContent-Type: ") + contentType +
                            QByteArrayLiteral("\r\n");
        if (!contentRange.isEmpty()) {
            header += QByteArrayLiteral("Content-Range: ") + contentRange + QByteArrayLiteral("\r\n");
        }
        if (hasLen) {
            header += QByteArrayLiteral("Content-Length: ") + rawLen + QByteArrayLiteral("\r\n");
            streamState->chunked = false;
        } else {
            header += QByteArrayLiteral("Transfer-Encoding: chunked\r\n");
            streamState->chunked = true;
        }
        header += QByteArrayLiteral("Accept-Ranges: bytes\r\nCache-Control: no-store\r\n") + corsCommonHeaders() +
                  QByteArrayLiteral("Connection: close\r\n\r\n");
        (void)sock->write(header);
        streamState->headersSent = true;
    };
    callbacks.onData = [sock, streamState](const QByteArray& chunk) {
        if (!sock || sock->state() != QAbstractSocket::ConnectedState) {
            streamState->handle.cancel();
            return;
        }
        if (chunk.isEmpty() || !streamState->headersSent) {
            return;
        }
        (void)sock->write(streamState->chunked ? makeChunkedFrame(chunk) : chunk);
    };
    callbacks.onFinished = [this, sock, relayId, streamState](Result<net::Response> result) {
        m_relayRequests.remove(relayId);
        if (!sock || sock->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        if (streamState->headersSent) {
            if (streamState->chunked && result && result->successful()) {
                (void)sock->write(makeChunkedFrame({}));
            }
            sock->disconnectFromHost();
            return;
        }
        if (!result) {
            qCWarning(lcCast) << "Cast DRM segment relay failed:" << QString::fromStdString(result.error().describe());
            sendSimpleResponse(sock, 502, QByteArrayLiteral("Bad Gateway"));
            return;
        }
        sendSimpleResponse(sock, result->status, httpReasonPhrase(result->status), result->body);
    };

    const net::RequestHandle handle = m_transport->send(std::move(req), this, std::move(callbacks));
    streamState->handle = handle;
    m_relayRequests.insert(relayId, handle);
    connect(socket, &QAbstractSocket::disconnected, this, [this, relayId, handle] {
        handle.cancel();
        m_relayRequests.remove(relayId);
    });
}

void CastMediaServer::serveDrmLicense(QTcpSocket* socket, const QUrl& upstreamLicenseUrl, const QByteArray& body,
                                      const QByteArray& contentType)
{
    if (m_transport == nullptr) {
        sendSimpleResponse(socket, 502, QByteArrayLiteral("Bad Gateway"));
        return;
    }
    net::Request req;
    req.method = net::Method::Post;
    req.url = upstreamLicenseUrl;
    req.body = body;
    req.headers = {
        {"content-type", contentType.isEmpty() ? QByteArrayLiteral("application/octet-stream") : contentType}};
    req.cache = net::CacheMode::Bypass;
    req.retry = false;
    req.timeout = std::chrono::seconds(20);

    const std::uint64_t relayId = m_nextRelayId++;
    const QPointer<QTcpSocket> sock(socket);
    const net::RequestHandle handle = m_transport->send(
        std::move(req), this, net::whenFinished([this, sock, relayId](Result<net::Response> result) {
            m_relayRequests.remove(relayId);
            if (!sock || sock->state() != QAbstractSocket::ConnectedState) {
                return;
            }
            if (!result) {
                qCWarning(lcCast) << "Cast DRM license relay failed:"
                                  << QString::fromStdString(result.error().describe());
                sendSimpleResponse(sock, 502, QByteArrayLiteral("Bad Gateway"));
                return;
            }
            QByteArray respType = sanitizeHeaderValue(result->header("content-type"));
            if (respType.isEmpty()) {
                respType = QByteArrayLiteral("application/octet-stream");
            }
            QByteArray resp = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(result->status) + ' ' +
                              httpReasonPhrase(result->status) + QByteArrayLiteral("\r\nContent-Type: ") + respType +
                              QByteArrayLiteral("\r\nContent-Length: ") + QByteArray::number(result->body.size()) +
                              QByteArrayLiteral("\r\nCache-Control: no-store\r\n") + corsCommonHeaders() +
                              QByteArrayLiteral("Connection: close\r\n\r\n");
            resp += result->body;
            (void)sock->write(resp);
            sock->disconnectFromHost();
        }));
    m_relayRequests.insert(relayId, handle);
    connect(socket, &QAbstractSocket::disconnected, this, [this, relayId, handle] {
        handle.cancel();
        m_relayRequests.remove(relayId);
    });
}

Result<QUrl> CastMediaServer::registerDrmUpstreamUrl(DrmRelayEntry& entry, const QUrl& upstream,
                                                     bool isSubPlaylist) const
{
    if (!isAllowedDrmUpstreamUrl(upstream, entry.upstreamPlaylistUrl)) {
        return fail(ErrorCode::InvalidResponse, "disallowed host or scheme in HLS playlist");
    }
    if (isSubPlaylist) {
        if (const auto it = entry.subPlaylistIndex.constFind(upstream); it != entry.subPlaylistIndex.constEnd()) {
            return makeUrl(entry.peer, QStringLiteral("/drm/%1/p/%2.m3u8").arg(entry.token, QString::number(*it)));
        }
        if (entry.subPlaylistUrls.size() >= kMaxDrmSubPlaylists) {
            return fail(ErrorCode::InvalidResponse, "too many sub-playlists in HLS manifest");
        }
        const int idx = static_cast<int>(entry.subPlaylistUrls.size());
        entry.subPlaylistUrls.push_back(upstream);
        entry.subPlaylistIndex.insert(upstream, idx);
        return makeUrl(entry.peer, QStringLiteral("/drm/%1/p/%2.m3u8").arg(entry.token, QString::number(idx)));
    }
    if (const auto it = entry.segmentIndex.constFind(upstream); it != entry.segmentIndex.constEnd()) {
        return makeUrl(entry.peer, QStringLiteral("/drm/%1/s/%2").arg(entry.token, QString::number(*it)));
    }
    if (entry.segmentUrls.size() >= kMaxDrmSegments) {
        return fail(ErrorCode::InvalidResponse, "too many segments in HLS playlist");
    }
    const int idx = static_cast<int>(entry.segmentUrls.size());
    entry.segmentUrls.push_back(upstream);
    entry.segmentIndex.insert(upstream, idx);
    return makeUrl(entry.peer, QStringLiteral("/drm/%1/s/%2").arg(entry.token, QString::number(idx)));
}

void CastMediaServer::sendSimpleResponse(QTcpSocket* socket, int status, const QByteArray& reason,
                                         const QByteArray& body)
{
    const QByteArray resp = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) + ' ' + reason +
                            QByteArrayLiteral("\r\nContent-Length: ") + QByteArray::number(body.size()) +
                            QByteArrayLiteral("\r\n") + corsCommonHeaders() +
                            QByteArrayLiteral("Connection: close\r\n\r\n") + body;
    (void)socket->write(resp);
    socket->disconnectFromHost();
}

void CastMediaServer::reapFinishedStreams()
{
    std::erase_if(m_streams,
                  [](const ActiveStream& s) { return !s.state || s.state->finished.load(std::memory_order_acquire); });
}

void CastMediaServer::stopAllStreams()
{
    const std::vector<ActiveStream> doomed = std::exchange(m_streams, {});
    for (const ActiveStream& s : doomed) {
        if (s.state) {
            s.state->alive.store(false, std::memory_order_release);
            s.state->stop.request_stop();
            if (s.state->socket) {
                s.state->socket->disconnectFromHost();
            }
        }
    }
    // `doomed` destroys and joins every worker jthread on the server's owning thread (never self-joining).
}

void CastMediaServer::cancelAllRelayRequests()
{
    const QHash<std::uint64_t, net::RequestHandle> doomed = std::exchange(m_relayRequests, {});
    for (const net::RequestHandle& handle : doomed) {
        handle.cancel();
    }
}

QUrl CastMediaServer::makeUrl(const QHostAddress& peer, const QString& path, const QString& query) const
{
    QUrl url;
    url.setScheme(QStringLiteral("http"));
    url.setHost(localAddressFor(peer).toString());
    url.setPort(static_cast<int>(listenPort()));
    url.setPath(path);
    if (!query.isEmpty()) {
        url.setQuery(query);
    }
    return url;
}

QString CastMediaServer::randomToken()
{
    const std::uint64_t a = QRandomGenerator::system()->generate64();
    const std::uint64_t b = QRandomGenerator::system()->generate64();
    return QStringLiteral("%1%2").arg(a, 16, 16, u'0').arg(b, 16, 16, u'0');
}

}  // namespace noctara::cast
