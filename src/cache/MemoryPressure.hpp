#pragma once

#include <QElapsedTimer>
#include <QObject>

#include <memory>

namespace noctara::cache {

// Event-driven memory-pressure signal from the OS:
// - Linux: kernel PSI (/proc/pressure/memory)
// - macOS: GCD DISPATCH_SOURCE_TYPE_MEMORYPRESSURE
// Without OS support pressure() simply never fires.
class MemoryPressureMonitor : public QObject {
    Q_OBJECT

public:
    explicit MemoryPressureMonitor(QObject* parent = nullptr);
    ~MemoryPressureMonitor() override;
    MemoryPressureMonitor(const MemoryPressureMonitor&) = delete;
    MemoryPressureMonitor& operator=(const MemoryPressureMonitor&) = delete;
    MemoryPressureMonitor(MemoryPressureMonitor&&) = delete;
    MemoryPressureMonitor& operator=(MemoryPressureMonitor&&) = delete;

Q_SIGNALS:
    void pressure();  // at most every few seconds

private:
    void notifyPressure();

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    QElapsedTimer m_last;
};

}  // namespace noctara::cache
