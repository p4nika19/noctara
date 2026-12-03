#include "net/NetworkMonitor.hpp"

#include <QMetaObject>
#include <QPointer>

#include <Network/Network.h>
#include <dispatch/dispatch.h>

namespace noctara::net {

struct NetworkMonitor::Impl {
    nw_path_monitor_t monitor = nullptr;
    dispatch_queue_t queue = nullptr;
    dispatch_semaphore_t cancelled = nullptr;
};

NetworkMonitor::NetworkMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->monitor = nw_path_monitor_create();
    if (m_impl->monitor == nullptr) {
        return;
    }
    m_impl->queue = dispatch_queue_create("app.noctara.network-monitor", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t cancelled = dispatch_semaphore_create(0);
    m_impl->cancelled = cancelled;
    QPointer<NetworkMonitor> self(this);
    nw_path_monitor_set_update_handler(m_impl->monitor, ^(nw_path_t path) {
      const nw_path_status_t status = nw_path_get_status(path);
      Connectivity connectivity = Connectivity::Unknown;
      switch (status) {
      case nw_path_status_satisfied:
      case nw_path_status_satisfiable: connectivity = Connectivity::Full; break;
      case nw_path_status_unsatisfied: connectivity = Connectivity::None; break;
      case nw_path_status_invalid: connectivity = Connectivity::Unknown; break;
      }
      const bool metered = nw_path_is_expensive(path) || nw_path_is_constrained(path);
      QMetaObject::invokeMethod(
          self,
          [self, connectivity, metered] {
              if (!self.isNull()) {
                  self->updateState(connectivity, metered);
              }
          },
          Qt::QueuedConnection);
    });
    nw_path_monitor_set_cancel_handler(m_impl->monitor, ^{
      dispatch_semaphore_signal(cancelled);
    });
    nw_path_monitor_set_queue(m_impl->monitor, m_impl->queue);
    nw_path_monitor_start(m_impl->monitor);
}

NetworkMonitor::~NetworkMonitor()
{
    if (m_impl && m_impl->monitor != nullptr) {
        nw_path_monitor_cancel(m_impl->monitor);
        if (m_impl->cancelled != nullptr) {
            (void)dispatch_semaphore_wait(m_impl->cancelled,
                                          dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(NSEC_PER_SEC) * 2));
        }
        m_impl->monitor = nullptr;
    }
}

void NetworkMonitor::onPropertiesChanged(const QString& /*interface*/, const QVariantMap& /*changed*/,
                                         const QStringList& /*invalidated*/)
{
}

void NetworkMonitor::apply(const QVariantMap& /*properties*/) {}

void NetworkMonitor::updateState(Connectivity connectivity, bool metered)
{
    if (connectivity != m_connectivity || metered != m_metered) {
        m_connectivity = connectivity;
        m_metered = metered;
        Q_EMIT changed();
    }
}

}  // namespace noctara::net
