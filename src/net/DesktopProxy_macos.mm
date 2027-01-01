#include "net/ProxyRouter.hpp"

#include <QHash>
#include <QMetaObject>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <CFNetwork/CFNetwork.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Foundation/Foundation.h>
#include <chrono>
#include <vector>

namespace noctara::net {

namespace {

constexpr std::chrono::seconds kDesktopCacheLifetime{60};

std::optional<ProxyServer> queryCfNetwork(const QByteArray& targetUrl)
{
    @autoreleasepool {
        CFDictionaryRef settings = CFNetworkCopySystemProxySettings();
        if (settings == nullptr) {
            return std::nullopt;
        }
        CFURLRef url = CFURLCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(targetUrl.constData()),
                                            targetUrl.size(), kCFStringEncodingUTF8, nullptr);
        if (url == nullptr) {
            CFRelease(settings);
            return std::nullopt;
        }
        CFArrayRef proxies = CFNetworkCopyProxiesForURL(url, settings);
        CFRelease(url);
        CFRelease(settings);
        if (proxies == nullptr) {
            return std::nullopt;
        }

        std::optional<ProxyServer> chosen;
        const CFIndex count = CFArrayGetCount(proxies);
        for (CFIndex i = 0; i < count; ++i) {
            const auto* entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(proxies, i));
            if (entry == nullptr) {
                continue;
            }
            const auto* type = static_cast<CFStringRef>(CFDictionaryGetValue(entry, kCFProxyTypeKey));
            if (type == nullptr || CFEqual(type, kCFProxyTypeNone)) {
                break;
            }
            ProxyType mapped = ProxyType::Http;
            if (CFEqual(type, kCFProxyTypeHTTP)) {
                mapped = ProxyType::Http;
            } else if (CFEqual(type, kCFProxyTypeHTTPS)) {
                mapped = ProxyType::Https;
            } else if (CFEqual(type, kCFProxyTypeSOCKS)) {
                mapped = ProxyType::Socks5h;
            } else {
                continue;
            }

            const auto* hostRef = static_cast<CFStringRef>(CFDictionaryGetValue(entry, kCFProxyHostNameKey));
            const auto* portRef = static_cast<CFNumberRef>(CFDictionaryGetValue(entry, kCFProxyPortNumberKey));
            if (hostRef == nullptr) {
                continue;
            }
            NSString* hostNs = (__bridge NSString*)hostRef;
            int portVal = 0;
            if (portRef != nullptr) {
                CFNumberGetValue(portRef, kCFNumberIntType, &portVal);
            }
            if (portVal <= 0 || portVal > 65535) {
                portVal = mapped == ProxyType::Socks5h ? 1080 : 8080;
            }
            ProxyServer server;
            server.type = mapped;
            QString host = QString::fromNSString(hostNs).trimmed();
            if (host.size() >= 2 && host.front() == u'[' && host.back() == u']') {
                host = host.sliced(1, host.size() - 2);
            }
            server.host = std::move(host);
            server.port = static_cast<std::uint16_t>(portVal);
            if (const auto* userRef = static_cast<CFStringRef>(CFDictionaryGetValue(entry, kCFProxyUsernameKey))) {
                server.username = QString::fromNSString((__bridge NSString*)userRef);
            }
            if (const auto* passRef = static_cast<CFStringRef>(CFDictionaryGetValue(entry, kCFProxyPasswordKey))) {
                server.password = QString::fromNSString((__bridge NSString*)passRef);
            }
            if (server.valid()) {
                chosen = std::move(server);
                break;
            }
        }
        CFRelease(proxies);
        return chosen;
    }
}

class MacOsDesktopProxy final : public QObject, public IDesktopProxy {
public:
    explicit MacOsDesktopProxy(QObject* parent = nullptr)
        : QObject(parent)
    {
        m_pool.setMaxThreadCount(1);
        m_pool.setExpiryTimeout(30'000);
    }

    ~MacOsDesktopProxy() override
    {
        m_pool.clear();
        m_pool.waitForDone();
    }

    MacOsDesktopProxy(const MacOsDesktopProxy&) = delete;
    MacOsDesktopProxy& operator=(const MacOsDesktopProxy&) = delete;
    MacOsDesktopProxy(MacOsDesktopProxy&&) = delete;
    MacOsDesktopProxy& operator=(MacOsDesktopProxy&&) = delete;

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
        auto& waiters = m_inFlight[key];
        waiters.push_back(std::move(callback));
        if (waiters.size() > 1) {
            return;
        }
        const QByteArray target = key.toUtf8() + '/';
        QtConcurrent::run(&m_pool, [target] -> std::optional<ProxyServer> {
            return queryCfNetwork(target);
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
    [[nodiscard]] QString backendName() const override { return QStringLiteral("CFNetwork"); }

private:
    struct Cached {
        std::optional<ProxyServer> server;
        std::chrono::steady_clock::time_point expires;
    };

    QThreadPool m_pool;
    QHash<QString, Cached> m_cache;
    QHash<QString, std::vector<std::function<void(std::optional<ProxyServer>)>>> m_inFlight;
};

}  // namespace

std::unique_ptr<IDesktopProxy> makeDesktopProxy(QObject* parent)
{
    return std::make_unique<MacOsDesktopProxy>(parent);
}

}  // namespace noctara::net
