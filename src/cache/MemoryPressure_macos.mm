#include "cache/MemoryPressure.hpp"
#include "core/Handoff.hpp"
#include "core/Log.hpp"

#include <QPointer>

#include <dispatch/dispatch.h>
#include <memory>
#include <mutex>

namespace noctara::cache {

namespace {

constexpr qint64 kMinIntervalMs = 5000;

}  // namespace

struct MemoryPressureMonitor::Impl {
    struct Target {
        std::mutex mutex;
        MemoryPressureMonitor* owner = nullptr;
        QPointer<MemoryPressureMonitor> guard;
    };

    dispatch_queue_t queue = nullptr;
    dispatch_source_t source = nullptr;
    dispatch_semaphore_t cancelled = nullptr;
    std::shared_ptr<Target> target = std::make_shared<Target>();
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
    m_impl->target->owner = this;
    m_impl->target->guard = this;
    std::shared_ptr<Impl::Target> target = m_impl->target;
    dispatch_source_set_event_handler(m_impl->source, ^{
      const std::scoped_lock lock(target->mutex);
      if (target->owner == nullptr) {
          return;
      }
      const QPointer<MemoryPressureMonitor> guard = target->guard;
      handoff::post(target->owner, [guard] {
          if (!guard.isNull()) {
              guard->notifyPressure();
          }
      });
    });
    dispatch_source_set_cancel_handler(m_impl->source, ^{
      dispatch_semaphore_signal(cancelled);
    });
    dispatch_resume(m_impl->source);
}

MemoryPressureMonitor::~MemoryPressureMonitor()
{
    if (m_impl) {
        if (m_impl->target) {
            const std::scoped_lock lock(m_impl->target->mutex);
            m_impl->target->owner = nullptr;
        }
        if (m_impl->source != nullptr) {
            dispatch_source_cancel(m_impl->source);
            if (m_impl->cancelled != nullptr) {
                (void)dispatch_semaphore_wait(m_impl->cancelled,
                                              dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(NSEC_PER_SEC) * 2));
            }
            m_impl->source = nullptr;
        }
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
