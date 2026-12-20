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
constexpr qint64 kMaxSocketBufferBytes = 512LL * 1024LL;
constexpr int kChunkBytes = 64 * 1024;
constexpr int kWavSampleRate = 48000;
constexpr int kWavChannels = 2;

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
    while (!stop.stop_requested() && state->alive.load(std::memory_order_acquire)) {
        const qint64 inFlight =
            state->queuedBytes.load(std::memory_order_acquire) + state->socketBytes.load(std::memory_order_acquire);
        if (inFlight < kMaxSocketBufferBytes) {
            const qint64 chunkSize = data.size();
            state->queuedBytes.fetch_add(chunkSize, std::memory_order_acq_rel);
            handoff::post(state->server, [state, chunkSize, data = std::move(data)] {
                state->queuedBytes.fetch_sub(chunkSize, std::memory_order_acq_rel);
                QTcpSocket* sock = state->socket.data();
                if (sock == nullptr || sock->state() != QAbstractSocket::ConnectedState ||
                    !state->alive.load(std::memory_order_acquire)) {
                    return;
                }
                (void)sock->write(data);
                state->socketBytes.store(sock->bytesToWrite(), std::memory_order_release);
            });
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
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

CastMediaServer::CastMediaServer(QObject* parent)
    : QObject(parent)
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

Result<PublishedMedia> CastMediaServer::publishLocalFile(const QString& filePath, const QHostAddress& peer)
{
    if (!running()) {
        return fail(ErrorCode::IoError, "Cast media server is not running");
    }
    if (!QFileInfo::exists(filePath)) {
        return fail(ErrorCode::NotFound, "local audio file does not exist");
    }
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

void CastMediaServer::clearMedia()
{
    m_media.reset();
    m_cover.reset();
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
        const auto buf = std::make_shared<QByteArray>();
        const auto handled = std::make_shared<bool>(false);
        connect(socket, &QAbstractSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QIODevice::readyRead, this, [this, socket, buf, handled] {
            if (*handled) {
                (void)socket->readAll();
                return;
            }
            buf->append(socket->readAll());
            if (buf->size() > kMaxHeaderBytes) {
                *handled = true;
                sendSimpleResponse(socket, 413, QByteArrayLiteral("Payload Too Large"));
                return;
            }
            const qsizetype end = buf->indexOf("\r\n\r\n");
            if (end < 0) {
                return;
            }
            *handled = true;
            handleRequest(socket, buf->left(end));
        });
    }
}

void CastMediaServer::handleRequest(QTcpSocket* socket, const QByteArray& rawHeader)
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
    const QByteArray method = parts.at(0).toUpper();
    if (method == "OPTIONS") {
        const QByteArray resp = QByteArrayLiteral("HTTP/1.1 204 No Content\r\n"
                                                  "Access-Control-Allow-Origin: *\r\n"
                                                  "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
                                                  "Access-Control-Allow-Headers: Range, Content-Type\r\n"
                                                  "Connection: close\r\n\r\n");
        (void)socket->write(resp);
        socket->disconnectFromHost();
        return;
    }
    const bool headOnly = method == "HEAD";
    if (method != "GET" && !headOnly) {
        sendSimpleResponse(socket, 405, QByteArrayLiteral("Method Not Allowed"));
        return;
    }

    QString rangeHeader;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const qsizetype colon = line.indexOf(':');
        if (colon > 0 && line.left(colon).trimmed().compare("range", Qt::CaseInsensitive) == 0) {
            rangeHeader = QString::fromLatin1(line.mid(colon + 1).trimmed());
            break;
        }
    }

    const QUrl target = QUrl::fromEncoded(parts.at(1));
    const QString path = target.path();

    if (m_cover && path == QStringLiteral("/cover/") + m_cover->token) {
        serveLocalFile(socket, m_cover->filePath, m_cover->contentType, headOnly, rangeHeader);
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
        state->alive.store(false, std::memory_order_release);
        state->stop.request_stop();
    });
    connect(socket, &QIODevice::bytesWritten, this,
            [state, socket](qint64) { state->socketBytes.store(socket->bytesToWrite(), std::memory_order_release); });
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
        state->alive.store(false, std::memory_order_release);
        state->stop.request_stop();
    });
    connect(socket, &QIODevice::bytesWritten, this,
            [state, socket](qint64) { state->socketBytes.store(socket->bytesToWrite(), std::memory_order_release); });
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
        state->alive.store(false, std::memory_order_release);
        state->stop.request_stop();
    });
    connect(socket, &QIODevice::bytesWritten, this,
            [state, socket](qint64) { state->socketBytes.store(socket->bytesToWrite(), std::memory_order_release); });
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

            std::vector<float> samples;
            samples.reserve(static_cast<std::size_t>(fmt.sampleRate) * static_cast<std::size_t>(fmt.channels) / 4);
            while (!stop.stop_requested()) {
                samples.clear();
                Result<bool> more = (*decoder)->decode(samples);
                if (!more) {
                    qCWarning(lcCast) << "Cast WAV transcode decode failed:"
                                      << QString::fromStdString(more.error().describe());
                    break;
                }
                if (!samples.empty() && !writeToSocket(state, makeChunkedPcm16Frame(samples), stop)) {
                    return;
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

void CastMediaServer::sendSimpleResponse(QTcpSocket* socket, int status, const QByteArray& reason,
                                         const QByteArray& body)
{
    const QByteArray resp = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) + ' ' + reason +
                            QByteArrayLiteral("\r\nContent-Length: ") + QByteArray::number(body.size()) +
                            QByteArrayLiteral("\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n") + body;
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
