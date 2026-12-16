#include "gfx/PowerMonitor.hpp"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>

#include <windows.h>

namespace noctara::gfx {

namespace {

struct PowerSnapshot {
    bool reachable = false;
    bool onBattery = false;
    bool batteryPresent = false;
};

PowerSnapshot readPowerStatus()
{
    PowerSnapshot out;
    SYSTEM_POWER_STATUS status{};
    if (::GetSystemPowerStatus(&status) == 0) {
        return out;
    }
    out.reachable = true;
    const bool noBattery = (status.BatteryFlag & 128U) != 0 || status.BatteryFlag == 255U;
    out.batteryPresent = !noBattery;
    out.onBattery = out.batteryPresent && status.ACLineStatus == 0;
    return out;
}

class PowerEventFilter final : public QAbstractNativeEventFilter {
public:
    explicit PowerEventFilter(PowerMonitor* owner)
        : m_owner(owner)
    {
    }

    bool nativeEventFilter(const QByteArray& eventType, void* message, qintptr* /*result*/) override
    {
        if (eventType != "windows_generic_MSG" && eventType != "windows_dispatcher_MSG") {
            return false;
        }
        const auto* msg = static_cast<const MSG*>(message);
        if (msg == nullptr || msg->message != WM_POWERBROADCAST || msg->wParam != PBT_APMPOWERSTATUSCHANGE) {
            return false;
        }
        if (const QPointer<PowerMonitor> owner = m_owner; !owner.isNull()) {
            const PowerSnapshot snap = readPowerStatus();
            QMetaObject::invokeMethod(
                owner,
                [owner, snap] {
                    if (!owner.isNull()) {
                        owner->update(snap.reachable, snap.onBattery, snap.batteryPresent);
                    }
                },
                Qt::QueuedConnection);
        }
        return false;
    }

private:
    QPointer<PowerMonitor> m_owner;
};

}  // namespace

struct PowerMonitor::Impl {
    std::unique_ptr<PowerEventFilter> filter;
};

PowerMonitor::PowerMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    const PowerSnapshot initial = readPowerStatus();
    update(initial.reachable, initial.onBattery, initial.batteryPresent);

    if (auto* app = QCoreApplication::instance()) {
        m_impl->filter = std::make_unique<PowerEventFilter>(this);
        app->installNativeEventFilter(m_impl->filter.get());
    }
}

PowerMonitor::~PowerMonitor()
{
    if (m_impl && m_impl->filter) {
        if (auto* app = QCoreApplication::instance()) {
            app->removeNativeEventFilter(m_impl->filter.get());
        }
        m_impl->filter.reset();
    }
}

void PowerMonitor::query(const QString& /*path*/, const QString& /*interface*/, const QString& /*property*/) {}

void PowerMonitor::onDaemonPropertiesChanged(const QString& /*interface*/, const QVariantMap& /*changed*/,
                                             const QStringList& /*invalidated*/)
{
}

void PowerMonitor::onBatteryPropertiesChanged(const QString& /*interface*/, const QVariantMap& /*changed*/,
                                              const QStringList& /*invalidated*/)
{
}

}  // namespace noctara::gfx
