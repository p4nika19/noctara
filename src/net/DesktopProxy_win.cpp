#include "net/ProxyRouter.hpp"

#include <QHash>
#include <QMetaObject>
#include <QRegularExpression>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <chrono>
#include <vector>
// clang-format off
#include <windows.h>
#include <winhttp.h>
// clang-format on

namespace noctara::net {

namespace {

constexpr std::chrono::seconds kDesktopCacheLifetime{60};

struct WinHttpCloser {
    void operator()(HINTERNET handle) const noexcept
    {
        if (handle != nullptr) {
            (void)::WinHttpCloseHandle(handle);
        }
    }
};

bool matchesBypassList(const QString& host, const QString& bypassRaw)
{
    if (bypassRaw.isEmpty()) {
        return false;
    }
    const QString lowerHost = host.toLower();
    const bool isSimpleName = !lowerHost.contains(u'.') && !lowerHost.contains(u':');
    for (const QString& rawToken : bypassRaw.split(QRegularExpression(QStringLiteral("[;\\s]+")), Qt::SkipEmptyParts)) {
        const QString token = rawToken.trimmed().toLower();
        if (token == u"<local>") {
            if (isSimpleName || lowerHost == u"localhost" || lowerHost == u"127.0.0.1" || lowerHost == u"::1") {
                return true;
            }
            continue;
        }
        QString pattern = QRegularExpression::escape(token);
        pattern.replace(QStringLiteral("\\*"), QStringLiteral(".*"));
        pattern.replace(QStringLiteral("\\?"), QStringLiteral("."));
        const QRegularExpression re(u'^' + pattern + u'$');
        if (re.match(lowerHost).hasMatch()) {
            return true;
        }
    }
    return false;
}

std::optional<ProxyServer> parseProxyEntry(QString spec, ProxyType defaultType)
{
    spec = spec.trimmed();
    if (spec.isEmpty()) {
        return std::nullopt;
    }
    ProxyType type = defaultType;
    if (spec.startsWith(u"https://", Qt::CaseInsensitive)) {
        type = ProxyType::Https;
        spec = spec.mid(8);
    } else if (spec.startsWith(u"http://", Qt::CaseInsensitive)) {
        type = ProxyType::Http;
        spec = spec.mid(7);
    } else if (spec.startsWith(u"socks5h://", Qt::CaseInsensitive) ||
               spec.startsWith(u"socks5://", Qt::CaseInsensitive) ||
               spec.startsWith(u"socks://", Qt::CaseInsensitive)) {
        type = ProxyType::Socks5h;
        spec = spec.mid(spec.indexOf(u"://") + 3);
    }
    const qsizetype slash = spec.indexOf(u'/');
    if (slash >= 0) {
        spec = spec.left(slash);
    }

    QString host;
    int portVal = 0;
    if (spec.startsWith(u'[')) {
        const qsizetype close = spec.indexOf(u']');
        if (close < 0) {
            return std::nullopt;
        }
        host = spec.mid(1, close - 1);
        if (close + 1 < spec.size() && spec[close + 1] == u':') {
            portVal = spec.mid(close + 2).toInt();
        }
    } else {
        const qsizetype colon = spec.lastIndexOf(u':');
        if (colon > 0) {
            host = spec.left(colon);
            portVal = spec.mid(colon + 1).toInt();
        } else {
            host = spec;
        }
    }
    if (host.isEmpty()) {
        return std::nullopt;
    }
    if (portVal <= 0 || portVal > 65535) {
        portVal = type == ProxyType::Socks5h ? 1080 : 8080;
    }
    ProxyServer server;
    server.type = type;
    server.host = host;
    server.port = static_cast<std::uint16_t>(portVal);
    return server.valid() ? std::optional(server) : std::nullopt;
}

std::optional<ProxyServer> parseProxyList(const QString& list, const QString& scheme)
{
    if (list.isEmpty()) {
        return std::nullopt;
    }
    std::optional<ProxyServer> fallback;
    std::optional<ProxyServer> socks;
    const QString wantedScheme = scheme.toLower();
    for (const QString& entry : list.split(QRegularExpression(QStringLiteral("[;\\s]+")), Qt::SkipEmptyParts)) {
        const qsizetype eq = entry.indexOf(u'=');
        if (eq > 0) {
            const QString key = entry.left(eq).trimmed().toLower();
            const QString val = entry.mid(eq + 1).trimmed();
            if (key == wantedScheme) {
                if (auto parsed = parseProxyEntry(val, ProxyType::Http)) {
                    return parsed;
                }
            } else if (key == u"http" && !fallback) {
                fallback = parseProxyEntry(val, ProxyType::Http);
            } else if ((key == u"socks" || key == u"socks5") && !socks) {
                socks = parseProxyEntry(val, ProxyType::Socks5h);
            }
        } else if (!fallback) {
            fallback = parseProxyEntry(entry, ProxyType::Http);
        }
    }
    return fallback ? fallback : socks;
}

std::optional<ProxyServer> queryWinHttp(const QUrl& url)
{
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ieConfig{};
    if (::WinHttpGetIEProxyConfigForCurrentUser(&ieConfig) == 0) {
        return std::nullopt;
    }
    const auto freeIe = [&ieConfig] {
        if (ieConfig.lpszAutoConfigUrl != nullptr) {
            ::GlobalFree(ieConfig.lpszAutoConfigUrl);
        }
        if (ieConfig.lpszProxy != nullptr) {
            ::GlobalFree(ieConfig.lpszProxy);
        }
        if (ieConfig.lpszProxyBypass != nullptr) {
            ::GlobalFree(ieConfig.lpszProxyBypass);
        }
    };

    const bool autoDetect = ieConfig.fAutoDetect != 0;
    const QString pacUrl =
        ieConfig.lpszAutoConfigUrl != nullptr ? QString::fromWCharArray(ieConfig.lpszAutoConfigUrl) : QString();
    const QString manualProxy = ieConfig.lpszProxy != nullptr ? QString::fromWCharArray(ieConfig.lpszProxy) : QString();
    const QString manualBypass =
        ieConfig.lpszProxyBypass != nullptr ? QString::fromWCharArray(ieConfig.lpszProxyBypass) : QString();
    freeIe();

    if (autoDetect || !pacUrl.isEmpty()) {
        const std::unique_ptr<void, WinHttpCloser> session(
            ::WinHttpOpen(L"Noctara", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0));
        if (session) {
            WINHTTP_AUTOPROXY_OPTIONS opts{};
            std::wstring widePac;
            if (!pacUrl.isEmpty()) {
                widePac = pacUrl.toStdWString();
                opts.dwFlags = WINHTTP_AUTOPROXY_CONFIG_URL;
                opts.lpszAutoConfigUrl = widePac.c_str();
            } else {
                opts.dwFlags = WINHTTP_AUTOPROXY_AUTO_DETECT;
                opts.dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A;
            }
            opts.fAutoLogonIfChallenged = TRUE;
            WINHTTP_PROXY_INFO info{};
            const std::wstring wideUrl = url.toString().toStdWString();
            if (::WinHttpGetProxyForUrl(session.get(), wideUrl.c_str(), &opts, &info) != 0) {
                QString pacProxy;
                QString pacBypass;
                if (info.lpszProxy != nullptr) {
                    pacProxy = QString::fromWCharArray(info.lpszProxy);
                    ::GlobalFree(info.lpszProxy);
                }
                if (info.lpszProxyBypass != nullptr) {
                    pacBypass = QString::fromWCharArray(info.lpszProxyBypass);
                    ::GlobalFree(info.lpszProxyBypass);
                }
                if (info.dwAccessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && !matchesBypassList(url.host(), pacBypass)) {
                    if (auto parsed = parseProxyList(pacProxy, url.scheme())) {
                        return parsed;
                    }
                }
                return std::nullopt;
            }
        }
    }

    if (!manualProxy.isEmpty() && !matchesBypassList(url.host(), manualBypass)) {
        return parseProxyList(manualProxy, url.scheme());
    }
    return std::nullopt;
}

class WinDesktopProxy final : public QObject, public IDesktopProxy {
public:
    explicit WinDesktopProxy(QObject* parent = nullptr)
        : QObject(parent)
    {
        m_pool.setMaxThreadCount(1);
        m_pool.setExpiryTimeout(30'000);
    }

    ~WinDesktopProxy() override
    {
        m_pool.clear();
        m_pool.waitForDone();
    }

    WinDesktopProxy(const WinDesktopProxy&) = delete;
    WinDesktopProxy& operator=(const WinDesktopProxy&) = delete;
    WinDesktopProxy(WinDesktopProxy&&) = delete;
    WinDesktopProxy& operator=(WinDesktopProxy&&) = delete;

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
        QtConcurrent::run(&m_pool, [url] -> std::optional<ProxyServer> {
            return queryWinHttp(url);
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
    [[nodiscard]] QString backendName() const override { return QStringLiteral("WinHTTP"); }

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
    return std::make_unique<WinDesktopProxy>(parent);
}

}  // namespace noctara::net
