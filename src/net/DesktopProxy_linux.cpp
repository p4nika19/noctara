#include "net/ProxyRouter.hpp"

#include <QHash>
#include <QMetaObject>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <chrono>
#include <proxy.h>
#include <vector>

namespace noctara::net {

namespace {

constexpr std::chrono::seconds kDesktopCacheLifetime{60};

pxProxyFactory* factoryOf(const std::shared_ptr<void>& holder)
{
    return static_cast<pxProxyFactory*>(holder.get());
}

// libproxy answers with a list such as {"http://proxy:3128", "direct://"}; the first usable entry wins.
std::optional<ProxyServer> askLibproxy(pxProxyFactory* factory, const QByteArray& url)
{
    char** proxies = px_proxy_factory_get_proxies(factory, url.constData());
    if (proxies == nullptr) {
        return std::nullopt;
    }
    std::optional<ProxyServer> chosen;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): NULL-terminated C array from libproxy
    for (char* const* entry = proxies; *entry != nullptr; ++entry) {
        const QString value = QString::fromUtf8(*entry);
        if (value.startsWith(u"direct://")) {
            break;
        }
        if (auto server = ProxyServer::fromUrl(value)) {
            chosen = std::move(server);
            break;
        }
    }
    px_proxy_factory_free_proxies(proxies);
    return chosen;
}

// libproxy on a private worker thread (its lookups may block on PAC scripts). Answers are cached per scheme
// and host for a minute. PAC/WPAD evaluation inside libproxy uses the system resolver: a documented limit of
// strict DNS mode with the System proxy mode.
class LibproxyDesktopProxy final : public QObject, public IDesktopProxy {
public:
    explicit LibproxyDesktopProxy(QObject* parent = nullptr)
        : QObject(parent)
    {
        m_pool.setMaxThreadCount(1);
        m_pool.setExpiryTimeout(-1);  // keep the worker (and libproxy's per-factory state) alive
    }

    ~LibproxyDesktopProxy() override
    {
        m_pool.clear();
        m_pool.waitForDone();
        if (m_factory) {
            // Freed on the worker that created it.
            QtConcurrent::run(&m_pool, [factory = std::move(m_factory)] mutable { factory.reset(); }).waitForFinished();
        }
    }

    LibproxyDesktopProxy(const LibproxyDesktopProxy&) = delete;
    LibproxyDesktopProxy& operator=(const LibproxyDesktopProxy&) = delete;
    LibproxyDesktopProxy(LibproxyDesktopProxy&&) = delete;
    LibproxyDesktopProxy& operator=(LibproxyDesktopProxy&&) = delete;

    void query(const QUrl& url, std::function<void(std::optional<ProxyServer>)> callback) override
    {
        const QString rawHost = url.host(QUrl::FullyEncoded);
        const QString hostPart = rawHost.contains(u':') ? u'[' + rawHost + u']' : rawHost;
        const QString portPart = url.port() > 0 ? u':' + QString::number(url.port()) : QString();
        const QString key = url.scheme() + u"://" + hostPart + portPart;
        const auto now = std::chrono::steady_clock::now();
        if (const auto it = m_cache.constFind(key); it != m_cache.constEnd() && it->expires > now) {
            QMetaObject::invokeMethod(
                this, [callback, server = it->server] { callback(server); }, Qt::QueuedConnection);
            return;
        }
        // Coalesce concurrent lookups for the same origin so cache expiry never causes a libproxy/PAC burst.
        auto& waiters = m_inFlight[key];
        waiters.push_back(std::move(callback));
        if (waiters.size() > 1) {
            return;
        }
        // Query with scheme, host and port only: libproxy may hand the URL to a PAC script, which needs no path or
        // query.
        const QByteArray target = key.toUtf8() + '/';
        QtConcurrent::run(&m_pool, [this, target] -> std::optional<ProxyServer> {
            if (!m_factory) {
                m_factory.reset(px_proxy_factory_new(),
                                [](void* f) { px_proxy_factory_free(static_cast<pxProxyFactory*>(f)); });
            }
            if (!m_factory) {
                return std::nullopt;
            }
            return askLibproxy(factoryOf(m_factory), target);
        }).then(this, [this, key](const std::optional<ProxyServer>& server) {
            const auto updatedNow = std::chrono::steady_clock::now();
            if (m_cache.size() >= 256) {
                m_cache.removeIf([updatedNow](const auto& item) { return item.value().expires <= updatedNow; });
                if (m_cache.size() >= 256) {
                    m_cache.clear();
                }
            }
            m_cache.insert(key, {server, updatedNow + kDesktopCacheLifetime});
            const auto pending = m_inFlight.take(key);
            for (const auto& cb : pending) {
                cb(server);
            }
        });
    }

    void clearCache() override { m_cache.clear(); }
    [[nodiscard]] QString backendName() const override { return QStringLiteral("libproxy"); }

private:
    struct Cached {
        std::optional<ProxyServer> server;
        std::chrono::steady_clock::time_point expires;
    };

    QThreadPool m_pool;
    std::shared_ptr<void> m_factory;  // pxProxyFactory*, created and used on the pool's single thread
    QHash<QString, Cached> m_cache;
    QHash<QString, std::vector<std::function<void(std::optional<ProxyServer>)>>> m_inFlight;
};

}  // namespace

std::unique_ptr<IDesktopProxy> makeDesktopProxy(QObject* parent)
{
    return std::make_unique<LibproxyDesktopProxy>(parent);
}

}  // namespace noctara::net
