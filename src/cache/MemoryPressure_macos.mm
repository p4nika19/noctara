#include "cache/MemoryPressure.hpp"
#include "core/Log.hpp"

#include <QMetaObject>
#include <QPointer>

#include <dispatch/dispatch.h>

namespace noctara::cache {

namespace {

constexpr qint64 kMinIntervalMs = 5000;

}  // namespace

struct MemoryPressureMonitor::Impl {
    dispatch_source_t source = nullptr;
};

MemoryPressureMonitor::MemoryPressureMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    m_impl->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                            DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, queue);
    if (m_impl->source == nullptr) {
        return;
    }
    QPointer<MemoryPressureMonitor> self(this);
    dispatch_source_set_event_handler(m_impl->source, ^{
      if (self.isNull()) {
          return;
      }
      QMetaObject::invokeMethod(
          self,
          [self] {
              if (!self.isNull()) {
                  self->notifyPressure();
              }
          },
          Qt::QueuedConnection);
    });
    dispatch_resume(m_impl->source);
}

MemoryPressureMonitor::~MemoryPressureMonitor()
{
    if (m_impl && m_impl->source != nullptr) {
        dispatch_source_cancel(m_impl->source);
        m_impl->source = nullptr;
    }
}

void MemoryPressureMonitor::notifyPressure()
{
    if (!m_last.isValid() || m_last.elapsed() >= kMinIntervalMs) {
        m_last.start();
        qCInfo(lcCache) << "memory pressure: trimming the RAM caches";
        Q_EMIT pressure();
    }
}

}  // namespace noctara::cache
