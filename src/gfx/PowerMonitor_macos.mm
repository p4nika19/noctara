#include "gfx/PowerMonitor.hpp"

#include <QMetaObject>
#include <QPointer>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>

namespace noctara::gfx {

namespace {

struct PowerSnapshot {
    bool reachable = false;
    bool onBattery = false;
    bool batteryPresent = false;
};

PowerSnapshot readPowerSources()
{
    PowerSnapshot out;
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (info == nullptr) {
        return out;
    }
    out.reachable = true;
    CFArrayRef list = IOPSCopyPowerSourcesList(info);
    if (list != nullptr) {
        const CFIndex count = CFArrayGetCount(list);
        for (CFIndex i = 0; i < count; ++i) {
            CFDictionaryRef desc = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(list, i));
            if (desc == nullptr) {
                continue;
            }
            const auto* type = static_cast<CFStringRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSTypeKey)));
            if (type == nullptr || !CFEqual(type, CFSTR(kIOPSInternalBatteryType))) {
                continue;
            }
            out.batteryPresent = true;
            const auto* state = static_cast<CFStringRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSPowerSourceStateKey)));
            if (state != nullptr && CFEqual(state, CFSTR(kIOPSBatteryPowerValue))) {
                out.onBattery = true;
            }
        }
        CFRelease(list);
    }
    CFRelease(info);
    return out;
}

}  // namespace

struct PowerMonitor::Impl {
    CFRunLoopSourceRef source = nullptr;
    QPointer<PowerMonitor> owner;

    static void callback(void* context)
    {
        auto* impl = static_cast<Impl*>(context);
        if (impl == nullptr || impl->owner.isNull()) {
            return;
        }
        const PowerSnapshot snap = readPowerSources();
        QPointer<PowerMonitor> owner = impl->owner;
        QMetaObject::invokeMethod(
            owner,
            [owner, snap] {
                if (!owner.isNull()) {
                    owner->update(snap.reachable, snap.onBattery, snap.batteryPresent);
                }
            },
            Qt::QueuedConnection);
    }
};

PowerMonitor::PowerMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->owner = this;
    const PowerSnapshot initial = readPowerSources();
    update(initial.reachable, initial.onBattery, initial.batteryPresent);

    m_impl->source = IOPSNotificationCreateRunLoopSource(&Impl::callback, m_impl.get());
    if (m_impl->source != nullptr) {
        CFRunLoopAddSource(CFRunLoopGetMain(), m_impl->source, kCFRunLoopDefaultMode);
    }
}

PowerMonitor::~PowerMonitor()
{
    if (m_impl && m_impl->source != nullptr) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), m_impl->source, kCFRunLoopDefaultMode);
        CFRelease(m_impl->source);
        m_impl->source = nullptr;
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
