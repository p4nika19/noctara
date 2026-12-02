#include "cache/MemoryPressure.hpp"
#include "core/Log.hpp"
#include "core/UniqueFd.hpp"

#include <QSocketNotifier>

#include <fcntl.h>
#include <unistd.h>

namespace noctara::cache {

namespace {

// 150 ms of partial stall within a 2 s window (unprivileged triggers need a window that is a multiple of 2 s).
constexpr char kTrigger[] = "some 150000 2000000";
constexpr qint64 kMinIntervalMs = 5000;

}  // namespace

struct MemoryPressureMonitor::Impl {
    UniqueFd fd;
    std::unique_ptr<QSocketNotifier> notifier;
};

MemoryPressureMonitor::MemoryPressureMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->fd.reset(::open("/proc/pressure/memory", O_RDWR | O_NONBLOCK | O_CLOEXEC));
    if (!m_impl->fd) {
        return;
    }
    if (::write(m_impl->fd.get(), kTrigger, sizeof(kTrigger)) < 0) {
        qCDebug(lcCache) << "memory pressure trigger unavailable";
        m_impl->fd.reset();
        return;
    }
    m_impl->notifier = std::make_unique<QSocketNotifier>(m_impl->fd.get(), QSocketNotifier::Exception);
    connect(m_impl->notifier.get(), &QSocketNotifier::activated, this, [this] { notifyPressure(); });
}

MemoryPressureMonitor::~MemoryPressureMonitor() = default;

void MemoryPressureMonitor::notifyPressure()
{
    if (!m_last.isValid() || m_last.elapsed() >= kMinIntervalMs) {
        m_last.start();
        qCInfo(lcCache) << "memory pressure: trimming the RAM caches";
        Q_EMIT pressure();
    }
}

}  // namespace noctara::cache
