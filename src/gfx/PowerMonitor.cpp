#include "gfx/PowerMonitor.hpp"

#include "core/Log.hpp"

namespace noctara::gfx {

bool energySavingActive(const QString& mode, PowerState state) noexcept
{
    if (mode == u"always") {
        return true;
    }
    if (mode == u"off") {
        return false;
    }
    return state == PowerState::OnBattery;
}

PowerState PowerMonitor::state() const noexcept
{
    if (!m_reachable) {
        return PowerState::Unknown;
    }
    if (m_onBattery) {
        return PowerState::OnBattery;
    }
    return m_batteryPresent ? PowerState::OnMains : PowerState::NoBattery;
}

void PowerMonitor::update(bool reachable, std::optional<bool> onBattery, std::optional<bool> batteryPresent)
{
    const PowerState before = state();
    m_reachable = m_reachable || reachable;
    m_onBattery = onBattery.value_or(m_onBattery);
    m_batteryPresent = batteryPresent.value_or(m_batteryPresent);
    if (state() != before) {
        qCInfo(lcGfx) << "power state changed:" << static_cast<int>(state());
        Q_EMIT stateChanged();
    }
}

}  // namespace noctara::gfx
