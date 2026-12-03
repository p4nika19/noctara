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
    dispatch_queue_t queue = nullptr;
    dispatch_source_t source = nullptr;
    dispatch_semaphore_t cancelled = nullptr;
};

MemoryPressureMonitor::MemoryPressureMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->queue = dispatch_queue_create("app.noctara.memory-pressure", DISPATCH_QUEUE_SERIAL);
    m_impl->source =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                               DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, m_impl->queue);
    if (m_impl->source == nullptr) {
        return;
    }
    dispatch_semaphore_t cancelled = dispatch_semaphore_create(0);
    m_impl->cancelled = cancelled;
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
    dispatch_source_set_cancel_handler(m_impl->source, ^{
      dispatch_semaphore_signal(cancelled);
    });
    dispatch_resume(m_impl->source);
}

MemoryPressureMonitor::~MemoryPressureMonitor()
{
    if (m_impl && m_impl->source != nullptr) {
        dispatch_source_cancel(m_impl->source);
        if (m_impl->cancelled != nullptr) {
            (void)dispatch_semaphore_wait(m_impl->cancelled,
                                          dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(NSEC_PER_SEC) * 2));
        }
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
