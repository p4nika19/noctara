#include "net/ProxyRouter.hpp"

#include <QProcessEnvironment>

namespace noctara::net {

ProxyRouter::ProxyRouter(QHash<QString, QString> environment, IDesktopProxy* desktop, QObject* parent)
    : QObject(parent)
    , m_hasEnvProxy(hasEnvironmentProxy(environment))
    , m_desktop(desktop)
{
    if (m_hasEnvProxy) {
        QString noProxy = environment.value(QStringLiteral("no_proxy")).trimmed();
        if (noProxy.isEmpty()) {
            noProxy = environment.value(QStringLiteral("NO_PROXY")).trimmed();
        }
        m_envNoProxy = BypassList::fromNoProxy(noProxy);
        // Pre-parse http and https proxy entries once (stripping NO_PROXY so we evaluate bypass per target host).
        environment.remove(QStringLiteral("no_proxy"));
        environment.remove(QStringLiteral("NO_PROXY"));
        m_envHttp = environmentProxy(environment, QUrl(QStringLiteral("http://example.invalid/")));
        m_envHttps = environmentProxy(environment, QUrl(QStringLiteral("https://example.invalid/")));
    }
}

void ProxyRouter::setConfig(const ProxyConfig& config)
{
    m_config = config;
    m_bypass = BypassList(config.bypass, config.bypassLocal);
}

void ProxyRouter::route(const QUrl& url, std::function<void(Result<ProxyRoute>)> callback)
{
    const auto later = [this, callback](Result<ProxyRoute> result) {
        QMetaObject::invokeMethod(this, [callback, result] { callback(result); }, Qt::QueuedConnection);
    };
    switch (m_config.mode) {
    case ProxyMode::None: later(ProxyRoute{}); return;
    case ProxyMode::Manual:
        if (!m_config.manual.valid()) {
            later(fail(ErrorCode::ProxyNotConfigured, "manual proxy without host"));
        } else if (m_bypass.matches(url.host())) {
            later(ProxyRoute{std::nullopt, ProxySource::Manual, {}});
        } else {
            later(ProxyRoute{m_config.manual, ProxySource::Manual, {}});
        }
        return;
    case ProxyMode::System: break;
    }
    if (m_hasEnvProxy) {
        const EnvironmentProxy& env = url.scheme() == u"https" ? m_envHttps : m_envHttp;
        if (env.variable.isEmpty()) {
            later(ProxyRoute{std::nullopt, ProxySource::Environment, {}});
        } else if (m_envNoProxy.matches(url.host())) {
            later(ProxyRoute{std::nullopt, ProxySource::Environment, env.variable});
        } else {
            later(ProxyRoute{env.server, ProxySource::Environment, env.variable});
        }
        return;
    }
    if (m_desktop == nullptr) {
        later(ProxyRoute{});
        return;
    }
    const QString backend = m_desktop->backendName();
    m_desktop->query(url, [callback, backend](std::optional<ProxyServer> server) {
        callback(ProxyRoute{std::move(server), ProxySource::Desktop, backend});
    });
}

QHash<QString, QString> processEnvironment()
{
    QHash<QString, QString> out;
    const QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    for (const QString& key : environment.keys()) {
        out.insert(key, environment.value(key));
    }
    return out;
}

}  // namespace noctara::net
