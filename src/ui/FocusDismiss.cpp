#include "ui/FocusDismiss.hpp"

#include <QEvent>
#include <QMouseEvent>

namespace noctara::ui {

FocusDismiss::FocusDismiss(QObject* parent)
    : QObject(parent)
{
}

FocusDismiss::~FocusDismiss()
{
    if (m_window) {
        m_window->removeEventFilter(this);
    }
}

void FocusDismiss::setTarget(QQuickItem* target)
{
    if (m_target == target) {
        return;
    }
    if (m_target) {
        disconnect(m_target, &QQuickItem::windowChanged, this, &FocusDismiss::updateFilter);
    }
    m_target = target;
    if (m_target) {
        connect(m_target, &QQuickItem::windowChanged, this, &FocusDismiss::updateFilter);
    }
    updateFilter();
    Q_EMIT targetChanged();
}

void FocusDismiss::setActive(bool active)
{
    if (m_active == active) {
        return;
    }
    m_active = active;
    updateFilter();
    Q_EMIT activeChanged();
}

void FocusDismiss::updateFilter()
{
    QQuickWindow* desired = (m_active && m_target) ? m_target->window() : nullptr;
    if (m_window == desired) {
        return;
    }
    if (m_window) {
        m_window->removeEventFilter(this);
    }
    m_window = desired;
    if (m_window) {
        m_window->installEventFilter(this);
    }
}

bool FocusDismiss::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_window && event->type() == QEvent::MouseButtonPress && m_active && m_target &&
        m_target->hasActiveFocus()) {
        const auto* mouse = static_cast<const QMouseEvent*>(event);
        const QPointF local = m_target->mapFromScene(mouse->scenePosition());
        if (!m_target->contains(local)) {
            m_target->setFocus(false);
        }
    }
    return false;
}

}  // namespace noctara::ui
