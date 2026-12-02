#pragma once

#include "core/Error.hpp"
#include "net/NetworkConfig.hpp"
#include "net/ProxyRules.hpp"

#include <QHash>
#include <QObject>
#include <QUrl>

#include <functional>
#include <memory>
#include <optional>

namespace noctara::net {

struct ProxyRoute {
    std::optional<ProxyServer> proxy;  // nullopt: connect directly
    ProxySource source = ProxySource::None;
    QString detail;  // environment variable or "libproxy", for the UI
};

// Decides per URL whether and through which proxy to connect.
class IProxyRouter {
public:
    IProxyRouter() = default;
    virtual ~IProxyRouter() = default;
    IProxyRouter(const IProxyRouter&) = delete;
    IProxyRouter& operator=(const IProxyRouter&) = delete;
    IProxyRouter(IProxyRouter&&) = delete;
    IProxyRouter& operator=(IProxyRouter&&) = delete;

    virtual void route(const QUrl& url, std::function<void(Result<ProxyRoute>)> callback) = 0;
};

// The desktop's proxy settings (Linux: libproxy / GNOME / KDE / PAC; macOS: CFNetwork System Proxies),
// asked when no proxy variable is set.
class IDesktopProxy {
public:
    IDesktopProxy() = default;
    virtual ~IDesktopProxy() = default;
    IDesktopProxy(const IDesktopProxy&) = delete;
    IDesktopProxy& operator=(const IDesktopProxy&) = delete;
    IDesktopProxy(IDesktopProxy&&) = delete;
    IDesktopProxy& operator=(IDesktopProxy&&) = delete;

    virtual void query(const QUrl& url, std::function<void(std::optional<ProxyServer>)> callback) = 0;
    virtual void clearCache() {}
    [[nodiscard]] virtual QString backendName() const { return QStringLiteral("libproxy"); }
};

[[nodiscard]] std::unique_ptr<IDesktopProxy> makeDesktopProxy(QObject* parent = nullptr);

// None: always direct. Manual: the configured server unless the host is bypassed. System: the proxy
// environment variables when any is set, otherwise the desktop settings.
class ProxyRouter : public QObject, public IProxyRouter {
    Q_OBJECT

public:
    ProxyRouter(QHash<QString, QString> environment, IDesktopProxy* desktop, QObject* parent = nullptr);

    void setConfig(const ProxyConfig& config);

    void route(const QUrl& url, std::function<void(Result<ProxyRoute>)> callback) override;

private:
    bool m_hasEnvProxy = false;
    BypassList m_envNoProxy;
    EnvironmentProxy m_envHttp;
    EnvironmentProxy m_envHttps;
    IDesktopProxy* m_desktop;
    ProxyConfig m_config;
    BypassList m_bypass;
};

[[nodiscard]] QHash<QString, QString> processEnvironment();

}  // namespace noctara::net
