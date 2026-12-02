#pragma once

#include <QObject>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>
#include <memory>

namespace noctara::net {

enum class Connectivity : std::uint8_t { Unknown, None, Portal, Limited, Full };

// System view of the current network connection: connectivity and whether the connection is metered.
// - Linux: NetworkManager on the system D-Bus
// - macOS: NWPathMonitor (Network.framework)
// Event-driven; both values stay Unknown / false when the OS service is unavailable.
class NetworkMonitor : public QObject {
    Q_OBJECT

public:
    explicit NetworkMonitor(QObject* parent = nullptr);
    ~NetworkMonitor() override;
    NetworkMonitor(const NetworkMonitor&) = delete;
    NetworkMonitor& operator=(const NetworkMonitor&) = delete;
    NetworkMonitor(NetworkMonitor&&) = delete;
    NetworkMonitor& operator=(NetworkMonitor&&) = delete;

    [[nodiscard]] Connectivity connectivity() const noexcept { return m_connectivity; }
    [[nodiscard]] bool metered() const noexcept { return m_metered; }

Q_SIGNALS:
    void changed();

private Q_SLOTS:
    void onPropertiesChanged(const QString& interface, const QVariantMap& changed, const QStringList& invalidated);

private:
    void apply(const QVariantMap& properties);
    void updateState(Connectivity connectivity, bool metered);

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    Connectivity m_connectivity = Connectivity::Unknown;
    bool m_metered = false;
};

}  // namespace noctara::net
