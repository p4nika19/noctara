#include "net/DnsUpstream.hpp"

#include "core/Log.hpp"

#include <QRandomGenerator>
#include <QSocketNotifier>
#include <QTimer>

#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace noctara::net {

namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

void ensureWinsock() noexcept
{
    static const bool initialized = [] {
        WSADATA wsa{};
        return ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)initialized;
}

int lastSocketError() noexcept
{
    return ::WSAGetLastError();
}

bool isWouldBlock(int err) noexcept
{
    return err == WSAEWOULDBLOCK;
}

bool isInProgress(int err) noexcept
{
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

bool isConnRefused(int err) noexcept
{
    return err == WSAECONNREFUSED;
}

std::string socketErrorMessage(int err)
{
    return std::system_category().message(err);
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

int lastSocketError() noexcept
{
    return errno;
}

bool isWouldBlock(int err) noexcept
{
    return err == EAGAIN || err == EWOULDBLOCK;
}

bool isInProgress(int err) noexcept
{
    return err == EINPROGRESS;
}

bool isConnRefused(int err) noexcept
{
    return err == ECONNREFUSED;
}

std::string socketErrorMessage(int err)
{
    return std::generic_category().message(err);
}
#endif

class UniqueSocket {
public:
    UniqueSocket() noexcept = default;
    explicit UniqueSocket(NativeSocket s) noexcept
        : m_socket(s)
    {
    }
    ~UniqueSocket() { reset(); }
    UniqueSocket(UniqueSocket&& other) noexcept
        : m_socket(std::exchange(other.m_socket, kInvalidSocket))
    {
    }
    UniqueSocket& operator=(UniqueSocket&& other) noexcept
    {
        if (this != &other) {
            reset(std::exchange(other.m_socket, kInvalidSocket));
        }
        return *this;
    }
    UniqueSocket(const UniqueSocket&) = delete;
    UniqueSocket& operator=(const UniqueSocket&) = delete;

    [[nodiscard]] NativeSocket get() const noexcept { return m_socket; }
    explicit operator bool() const noexcept { return m_socket != kInvalidSocket; }

    void reset(NativeSocket s = kInvalidSocket) noexcept
    {
        if (m_socket != kInvalidSocket) {
#ifdef _WIN32
            ::closesocket(m_socket);
#else
            ::close(m_socket);
#endif
        }
        m_socket = s;
    }

private:
    NativeSocket m_socket = kInvalidSocket;
};

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

UniqueSocket openNonBlockingSocket(int family, int sockType)
{
#ifdef _WIN32
    ensureWinsock();
    UniqueSocket sock(::socket(family, sockType, 0));
    if (!sock) {
        return sock;
    }
    u_long nonBlocking = 1;
    if (::ioctlsocket(sock.get(), static_cast<long>(FIONBIO), &nonBlocking) != 0) {
        return {};
    }
    return sock;
#elif defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    const auto flags =
        static_cast<unsigned>(sockType) | static_cast<unsigned>(SOCK_NONBLOCK) | static_cast<unsigned>(SOCK_CLOEXEC);
    return UniqueSocket(::socket(family, static_cast<int>(flags), 0));
#else
    UniqueSocket fd(::socket(family, sockType, 0));
    if (!fd) {
        return fd;
    }
    (void)::fcntl(fd.get(), F_SETFD, FD_CLOEXEC);
    const int current = ::fcntl(fd.get(), F_GETFL, 0);
    if (current < 0 || ::fcntl(fd.get(), F_SETFL, current | O_NONBLOCK) != 0) {
        return {};
    }
#ifdef SO_NOSIGPIPE
    const int one = 1;
    (void)::setsockopt(fd.get(), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return fd;
#endif
}

struct SocketAddress {
    sockaddr_storage storage{};
    socklen_t length = 0;
};

SocketAddress toSocketAddress(const Endpoint& endpoint)
{
    SocketAddress out;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast): sockaddr_storage is designed to be reinterpreted
    if (endpoint.address.family() == AddressFamily::V4) {
        auto* in = reinterpret_cast<sockaddr_in*>(&out.storage);
        in->sin_family = AF_INET;
        in->sin_port = htons(endpoint.port);
        std::memcpy(&in->sin_addr, endpoint.address.bytes().data(), 4);
        out.length = sizeof(sockaddr_in);
    } else {
        auto* in6 = reinterpret_cast<sockaddr_in6*>(&out.storage);
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(endpoint.port);
        std::memcpy(&in6->sin6_addr, endpoint.address.bytes().data(), 16);
        out.length = sizeof(sockaddr_in6);
    }
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    return out;
}

std::uint16_t messageId(QByteArrayView message)
{
    return static_cast<std::uint16_t>((static_cast<unsigned>(static_cast<std::uint8_t>(message[0])) << 8U) |
                                      static_cast<std::uint8_t>(message[1]));
}

// One request/response with one server over UDP or TCP. Deletes itself after reporting exactly once.
class Exchange : public QObject {
public:
    using Done = std::function<void(Result<QByteArray>)>;

    Exchange(const Endpoint& server, bool tcp, QByteArray query, std::chrono::milliseconds timeout, QObject* parent,
             Done done)
        : QObject(parent)
        , m_tcp(tcp)
        , m_query(std::move(query))
        , m_id(messageId(m_query))
        , m_done(std::move(done))
    {
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, [this] { finish(fail(ErrorCode::Timeout, "no answer")); });
        m_timer.start(timeout);
        // Start from the event loop so a synchronous failure is still reported asynchronously.
        QMetaObject::invokeMethod(this, [this, server] { start(server); }, Qt::QueuedConnection);
    }

private:
    void start(const Endpoint& server)
    {
        if (!m_done) {
            return;
        }
        const SocketAddress address = toSocketAddress(server);
        const int family = server.address.family() == AddressFamily::V4 ? AF_INET : AF_INET6;
        m_fd = openNonBlockingSocket(family, m_tcp ? SOCK_STREAM : SOCK_DGRAM);
        if (!m_fd) {
            finish(socketError("socket", lastSocketError()));
            return;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX/Winsock socket API
        const int rc = ::connect(m_fd.get(), reinterpret_cast<const sockaddr*>(&address.storage), address.length);
        if (rc != 0 && !isInProgress(lastSocketError())) {
            finish(socketError("connect", lastSocketError()));
            return;
        }
        m_read = std::make_unique<QSocketNotifier>(static_cast<qintptr>(m_fd.get()), QSocketNotifier::Read);
        connect(m_read.get(), &QSocketNotifier::activated, this, [this] { onReadable(); });
        if (m_tcp) {
            QByteArray framed;
            const auto size = static_cast<std::uint16_t>(m_query.size());
            framed.append(static_cast<char>(size >> 8U));
            framed.append(static_cast<char>(size & 0xffU));
            m_pending = framed + m_query;
            m_write = std::make_unique<QSocketNotifier>(static_cast<qintptr>(m_fd.get()), QSocketNotifier::Write);
            connect(m_write.get(), &QSocketNotifier::activated, this, [this] { onWritable(); });
#ifdef _WIN32
            // Winsock reports failed non-blocking connect() on the exception set rather than write.
            m_except = std::make_unique<QSocketNotifier>(static_cast<qintptr>(m_fd.get()), QSocketNotifier::Exception);
            connect(m_except.get(), &QSocketNotifier::activated, this, [this] { onWritable(); });
#endif
        } else if (::send(m_fd.get(), m_query.constData(),
#ifdef _WIN32
                          static_cast<int>(m_query.size()),
#else
                          static_cast<std::size_t>(m_query.size()),
#endif
                          0) < 0) {
            finish(socketError("send", lastSocketError()));
        }
    }

    void onWritable()
    {
        int error = 0;
        socklen_t length = sizeof(error);
#ifdef _WIN32
        const int ok = ::getsockopt(m_fd.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length);
#else
        const int ok = ::getsockopt(m_fd.get(), SOL_SOCKET, SO_ERROR, &error, &length);
#endif
        if (ok != 0 || error != 0) {
            finish(socketError("connect", error != 0 ? error : lastSocketError()));
            return;
        }
        const auto sent = ::send(m_fd.get(), m_pending.constData(),
#ifdef _WIN32
                                 static_cast<int>(m_pending.size()),
#else
                                 static_cast<std::size_t>(m_pending.size()),
#endif
                                 kSendFlags);
        if (sent < 0) {
            const int err = lastSocketError();
            if (!isWouldBlock(err)) {
                finish(socketError("send", err));
            }
            return;
        }
        m_pending.remove(0, static_cast<qsizetype>(sent));
        if (m_pending.isEmpty()) {
            m_write->setEnabled(false);
#ifdef _WIN32
            if (m_except) {
                m_except->setEnabled(false);
            }
#endif
        }
    }

    void onReadable()
    {
        std::array<char, 4096> buffer{};
        const auto received = ::recv(m_fd.get(), buffer.data(),
#ifdef _WIN32
                                     static_cast<int>(buffer.size()),
#else
                                     buffer.size(),
#endif
                                     0);
        if (received < 0) {
            const int err = lastSocketError();
            if (!isWouldBlock(err)) {
                finish(socketError("recv", err));
            }
            return;
        }
        if (!m_tcp) {
            // Ignore anything that is not a response to this query (the socket is connected, so it came from
            // the server's address; the random id guards against blind spoofing).
            const QByteArrayView message(buffer.data(), static_cast<qsizetype>(received));
            if (message.size() >= 12 && messageId(message) == m_id &&
                (static_cast<std::uint8_t>(message[2]) & 0x80U) != 0) {
                finish(message.toByteArray());
            }
            return;
        }
        if (received == 0) {
            finish(fail(ErrorCode::ConnectionFailed, "TCP connection closed early"));
            return;
        }
        m_received.append(buffer.data(), static_cast<qsizetype>(received));
        if (m_received.size() >= 2) {
            const auto length = messageId(m_received);  // same big-endian 16-bit layout
            if (m_received.size() >= 2 + static_cast<qsizetype>(length)) {
                const QByteArray message = m_received.mid(2, length);
                if (message.size() < 12 || messageId(message) != m_id) {
                    finish(fail(ErrorCode::ParseError, "DNS: TCP answer id does not match the query"));
                    return;
                }
                finish(message);
            }
        }
    }

    [[nodiscard]] static std::unexpected<Error> socketError(const char* call, int err)
    {
        return fail(isConnRefused(err) ? ErrorCode::ConnectionRefused : ErrorCode::ConnectionFailed,
                    std::format("{}: {}", call, socketErrorMessage(err)));
    }

    void finish(Result<QByteArray> result)
    {
        if (!m_done) {
            return;
        }
        // Only disable: this may run inside a notifier's own signal, and `done` may release the upstream
        // that parents this exchange. Everything is torn down later through deleteLater.
        m_timer.stop();
        for (QSocketNotifier* notifier : {
                 m_read.get(),
                 m_write.get(),
#ifdef _WIN32
                 m_except.get(),
#endif
             }) {
            if (notifier != nullptr) {
                notifier->setEnabled(false);
            }
        }
        const Done done = std::exchange(m_done, nullptr);
        deleteLater();
        done(std::move(result));
    }

    bool m_tcp;
    QByteArray m_query;
    std::uint16_t m_id;
    Done m_done;
    UniqueSocket m_fd;
    std::unique_ptr<QSocketNotifier> m_read;
    std::unique_ptr<QSocketNotifier> m_write;
#ifdef _WIN32
    std::unique_ptr<QSocketNotifier> m_except;
#endif
    QTimer m_timer;
    QByteArray m_pending;
    QByteArray m_received;
};

std::uint16_t randomId()
{
    return static_cast<std::uint16_t>(QRandomGenerator::system()->bounded(65536U));
}

}  // namespace

ServerUpstream::ServerUpstream(std::vector<Endpoint> servers, std::chrono::milliseconds timeout, QObject* parent)
    : QObject(parent)
    , m_servers(std::move(servers))
    , m_timeout(timeout)
{
}

void ServerUpstream::query(const QByteArray& name, dns::RecordType type, UpstreamCallback callback)
{
    if (m_servers.empty()) {
        QMetaObject::invokeMethod(
            this, [callback] { callback(fail(ErrorCode::DnsServerUnreachable, "no DNS servers configured")); },
            Qt::QueuedConnection);
        return;
    }
    attempt(0, false, name, type, callback);
}

void ServerUpstream::attempt(std::size_t serverIndex, bool tcp, const QByteArray& name, dns::RecordType type,
                             const UpstreamCallback& callback)
{
    if (serverIndex >= m_servers.size()) {
        callback(fail(ErrorCode::DnsServerUnreachable, "no DNS server answered"));
        return;
    }
    const Endpoint server = m_servers[serverIndex];
    auto query = dns::encodeQuery(name, type, randomId(), false);
    if (!query) {
        QMetaObject::invokeMethod(
            this, [callback, error = query.error()] { callback(std::unexpected(error)); }, Qt::QueuedConnection);
        return;
    }
    auto onDone = [this, serverIndex, tcp, name, type, server, callback](Result<QByteArray> raw) {
        const QString serverName = server.toString(53);
        if (raw) {
            auto response = dns::decodeResponse(*raw, name, type);
            if (response && response->truncated && !tcp) {
                attempt(serverIndex, true, name, type, callback);
                return;
            }
            const bool usableRcode =
                response && (response->rcode == dns::Rcode::NoError || response->rcode == dns::Rcode::NxDomain);
            if (usableRcode && !response->truncated) {
                callback(UpstreamAnswer{std::move(*response), serverName});
                return;
            }
            qCInfo(lcNet).noquote() << "DNS server" << serverName << "gave no usable answer"
                                    << (response ? QString() : QString::fromStdString(response.error().describe()));
        } else {
            qCInfo(lcNet).noquote() << "DNS server" << serverName
                                    << "failed:" << QString::fromStdString(raw.error().describe());
        }
        attempt(serverIndex + 1, false, name, type, callback);
    };
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): parented to this, deletes itself when done
    new Exchange(server, tcp, std::move(*query), m_timeout, this, std::move(onDone));
}

bool dohUrlAllowed(const QUrl& url, const std::vector<IpAddress>& bootstrap, bool allowInsecure)
{
    if (url.scheme() == u"https") {
        return true;
    }
    if (url.scheme() != u"http" || !allowInsecure) {
        return false;
    }
    if (const auto literal = IpAddress::parse(url.host())) {
        return literal->isLocal();
    }
    if (!bootstrap.empty()) {
        return std::ranges::all_of(bootstrap, &IpAddress::isLocal);
    }
    return url.host().compare(u"localhost", Qt::CaseInsensitive) == 0;
}

DohUpstream::DohUpstream(QUrl url, std::vector<IpAddress> addresses, DohSender sender, QObject* parent)
    : QObject(parent)
    , m_url(std::move(url))
    , m_addresses(std::move(addresses))
    , m_sender(std::move(sender))
{
}

void DohUpstream::query(const QByteArray& name, dns::RecordType type, UpstreamCallback callback)
{
    // RFC 8484 §4.1: the id should be 0 so identical queries are cacheable; padding hides the name's length.
    auto query = dns::encodeQuery(name, type, 0, true);
    if (!query) {
        QMetaObject::invokeMethod(
            this, [callback, error = query.error()] { callback(std::unexpected(error)); }, Qt::QueuedConnection);
        return;
    }
    m_sender(
        m_url, m_addresses, std::move(*query), [name, type, server = m_url.host(), callback](Result<QByteArray> raw) {
            if (!raw) {
                callback(std::unexpected(raw.error()));
                return;
            }
            auto response = dns::decodeResponse(*raw, name, type);
            if (!response || response->truncated) {
                callback(fail(ErrorCode::DohInvalidResponse, response ? "truncated" : response.error().describe()));
                return;
            }
            if (response->rcode != dns::Rcode::NoError && response->rcode != dns::Rcode::NxDomain) {
                callback(fail(ErrorCode::DohUnreachable,
                              std::format("DNS rcode {}", static_cast<unsigned>(response->rcode))));
                return;
            }
            callback(UpstreamAnswer{std::move(*response), server});
        });
}

}  // namespace noctara::net
