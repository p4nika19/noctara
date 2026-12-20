#include "cache/MemoryPressure.hpp"
#include "core/Log.hpp"

#include <QMetaObject>
#include <QPointer>

#include <array>
#include <thread>
#include <windows.h>

namespace noctara::cache {

namespace {

constexpr qint64 kMinIntervalMs = 5000;

}  // namespace

struct MemoryPressureMonitor::Impl {
    HANDLE lowMemory = nullptr;
    HANDLE stopEvent = nullptr;
    std::jthread watcher;
};

MemoryPressureMonitor::MemoryPressureMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->lowMemory = ::CreateMemoryResourceNotification(LowMemoryResourceNotification);
    m_impl->stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (m_impl->lowMemory == nullptr || m_impl->stopEvent == nullptr) {
        return;
    }
    const QPointer<MemoryPressureMonitor> self(this);
    HANDLE lowMem = m_impl->lowMemory;
    HANDLE stopEv = m_impl->stopEvent;
    m_impl->watcher = std::jthread([self, lowMem, stopEv] {
        const std::array<HANDLE, 2> handles{stopEv, lowMem};
        while (true) {
            const DWORD wait =
                ::WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0 + 1U) {
                return;  // stopEvent signaled or wait failed
            }
            if (!self.isNull()) {
                QMetaObject::invokeMethod(
                    self,
                    [self] {
                        if (!self.isNull()) {
                            self->notifyPressure();
                        }
                    },
                    Qt::QueuedConnection);
            }
            // Wait before re-arming so sustained low memory does not spin the thread.
            if (::WaitForSingleObject(stopEv, static_cast<DWORD>(kMinIntervalMs)) != WAIT_TIMEOUT) {
                return;
            }
        }
    });
}

MemoryPressureMonitor::~MemoryPressureMonitor()
{
    if (m_impl) {
        if (m_impl->stopEvent != nullptr) {
            ::SetEvent(m_impl->stopEvent);
        }
        if (m_impl->watcher.joinable()) {
            m_impl->watcher.join();
        }
        if (m_impl->lowMemory != nullptr) {
            ::CloseHandle(m_impl->lowMemory);
            m_impl->lowMemory = nullptr;
        }
        if (m_impl->stopEvent != nullptr) {
            ::CloseHandle(m_impl->stopEvent);
            m_impl->stopEvent = nullptr;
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
