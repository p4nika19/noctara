#include "ui/SmoothScroll.hpp"

#include <QEvent>
#include <QInputDevice>
#include <QMetaObject>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace noctara::ui {

namespace {

// Exponential decay constant (1/s): instant initial response at t = 0 with a silky asymptotic glide (~420–650 ms).
constexpr double kDecayRate = 9.5;
// Base pixels scrolled per standard 120-unit wheel detent (at scale = 1.0).
constexpr double kDefaultStepPx = 108.0;
// Streak decay time constant (s) for rapid wheel-spin momentum boost.
constexpr double kStreakDecaySec = 0.14;
constexpr double kStreakBoostPerDetent = 0.22;
constexpr double kMaxStreakBoost = 1.4;
constexpr double kMaxStreak = 8.0;
constexpr double kSnapEpsilonPx = 0.35;
constexpr double kExternalChangeTolerancePx = 1.5;

QMetaProperty lookupProperty(const QMetaObject* meta, const char* name)
{
    if (meta == nullptr) {
        return {};
    }
    const int idx = meta->indexOfProperty(name);
    return idx >= 0 ? meta->property(idx) : QMetaProperty{};
}

double readReal(const QQuickItem* target, const QMetaProperty& prop)
{
    return prop.isValid() ? prop.read(target).toDouble() : 0.0;
}

}  // namespace

class SmoothScrollAttached::Driver final : public QAbstractAnimation {
public:
    explicit Driver(SmoothScrollAttached& owner)
        : QAbstractAnimation(nullptr)
        , m_owner(owner)
    {
    }

    [[nodiscard]] int duration() const override { return -1; }

protected:
    void updateCurrentTime(int currentTime) override { m_owner.advance(currentTime); }

private:
    SmoothScrollAttached& m_owner;
};

SmoothScrollAttached::SmoothScrollAttached(QObject* attachee)
    : QObject(attachee)
    , m_target(qobject_cast<QQuickItem*>(attachee))
    , m_driver(std::make_unique<Driver>(*this))
{
    cacheProperties();
}

SmoothScrollAttached::~SmoothScrollAttached()
{
    stopAnimation();
    if (m_filterInstalled && m_target) {
        m_target->removeEventFilter(this);
        m_filterInstalled = false;
    }
}

void SmoothScrollAttached::cacheProperties()
{
    if (!m_target) {
        return;
    }
    const QMetaObject* meta = m_target->metaObject();
    m_propContentX = lookupProperty(meta, "contentX");
    m_propContentY = lookupProperty(meta, "contentY");
    m_propContentWidth = lookupProperty(meta, "contentWidth");
    m_propContentHeight = lookupProperty(meta, "contentHeight");
    m_propOriginX = lookupProperty(meta, "originX");
    m_propOriginY = lookupProperty(meta, "originY");
    m_propLeftMargin = lookupProperty(meta, "leftMargin");
    m_propRightMargin = lookupProperty(meta, "rightMargin");
    m_propTopMargin = lookupProperty(meta, "topMargin");
    m_propBottomMargin = lookupProperty(meta, "bottomMargin");
    m_propDragging = lookupProperty(meta, "dragging");
    m_propFlicking = lookupProperty(meta, "flicking");
}

void SmoothScrollAttached::setEnabled(bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    updateFilter();
    if (!m_enabled) {
        stopAnimation();
    }
    Q_EMIT enabledChanged();
}

void SmoothScrollAttached::setOrientation(Qt::Orientation orientation)
{
    if (m_orientation == orientation) {
        return;
    }
    stopAnimation();
    m_orientation = orientation;
    Q_EMIT orientationChanged();
}

void SmoothScrollAttached::setScale(qreal scale)
{
    const qreal clamped = std::max<qreal>(0.25, scale);
    if (qFuzzyCompare(m_scale, clamped)) {
        return;
    }
    m_scale = clamped;
    Q_EMIT scaleChanged();
}

void SmoothScrollAttached::setAnimated(bool animated)
{
    if (m_animated == animated) {
        return;
    }
    m_animated = animated;
    if (!m_animated && m_active) {
        const Bounds bounds = readBounds();
        writePosition(std::clamp(m_targetPos, bounds.minPos, bounds.maxPos));
        stopAnimation();
    }
    Q_EMIT animatedChanged();
}

void SmoothScrollAttached::setStep(qreal step)
{
    const qreal clamped = std::max<qreal>(0.0, step);
    if (qFuzzyCompare(m_step, clamped)) {
        return;
    }
    m_step = clamped;
    Q_EMIT stepChanged();
}

void SmoothScrollAttached::stop()
{
    stopAnimation();
    m_streak = 0.0;
    m_lastDirection = 0;
}

void SmoothScrollAttached::updateFilter()
{
    if (!m_target) {
        return;
    }
    const bool want = m_enabled && m_propContentY.isValid() && m_propContentX.isValid();
    if (want == m_filterInstalled) {
        return;
    }
    if (want) {
        m_target->installEventFilter(this);
    } else {
        m_target->removeEventFilter(this);
    }
    m_filterInstalled = want;
}

void SmoothScrollAttached::setActive(bool active)
{
    if (m_active == active) {
        return;
    }
    m_active = active;
    if (m_target) {
        for (QQuickItem* child : m_target->childItems()) {
            if (child != nullptr && child->property("smoothScrollActive").isValid()) {
                child->setProperty("smoothScrollActive", m_active);
            }
        }
    }
    Q_EMIT activeChanged();
}

void SmoothScrollAttached::startAnimation()
{
    setActive(true);
    if (m_driver->state() != QAbstractAnimation::Running) {
        m_lastAnimMs = 0;
        m_driver->start();
    }
}

void SmoothScrollAttached::stopAnimation()
{
    if (m_driver && m_driver->state() != QAbstractAnimation::Stopped) {
        m_driver->stop();
    }
    setActive(false);
}

SmoothScrollAttached::Bounds SmoothScrollAttached::readBounds() const
{
    if (!m_target) {
        return {};
    }
    if (m_orientation == Qt::Vertical) {
        const double origin = readReal(m_target, m_propOriginY);
        const double topMargin = readReal(m_target, m_propTopMargin);
        const double bottomMargin = readReal(m_target, m_propBottomMargin);
        const double content = readReal(m_target, m_propContentHeight);
        const double minPos = origin - topMargin;
        const double maxPos = std::max(minPos, origin + content + bottomMargin - m_target->height());
        return {.minPos = minPos, .maxPos = maxPos, .origin = origin};
    }
    const double origin = readReal(m_target, m_propOriginX);
    const double leftMargin = readReal(m_target, m_propLeftMargin);
    const double rightMargin = readReal(m_target, m_propRightMargin);
    const double content = readReal(m_target, m_propContentWidth);
    const double minPos = origin - leftMargin;
    const double maxPos = std::max(minPos, origin + content + rightMargin - m_target->width());
    return {.minPos = minPos, .maxPos = maxPos, .origin = origin};
}

double SmoothScrollAttached::readPosition() const
{
    if (!m_target) {
        return 0.0;
    }
    return readReal(m_target, m_orientation == Qt::Vertical ? m_propContentY : m_propContentX);
}

void SmoothScrollAttached::writePosition(double value)
{
    if (!m_target) {
        return;
    }
    const QMetaProperty& prop = m_orientation == Qt::Vertical ? m_propContentY : m_propContentX;
    if (prop.isValid()) {
        prop.write(m_target, value);
        m_lastWrittenPos = value;
    }
}

bool SmoothScrollAttached::isUserInteracting() const
{
    if (!m_target) {
        return false;
    }
    return (m_propDragging.isValid() && m_propDragging.read(m_target).toBool()) ||
           (m_propFlicking.isValid() && m_propFlicking.read(m_target).toBool());
}

bool SmoothScrollAttached::eventFilter(QObject* watched, QEvent* event)
{
    if (watched != m_target || !m_enabled || event->type() != QEvent::Wheel || !m_target || !m_target->isVisible() ||
        !m_target->isEnabled()) {
        return false;
    }

    const auto* wheel = static_cast<const QWheelEvent*>(event);

    // Let precision touchpads and OS kinetic momentum streams pass straight to Qt Quick's 1:1 pixel scrolling.
    const bool isTouchpad = wheel->deviceType() == QInputDevice::DeviceType::TouchPad ||
                            wheel->phase() != Qt::NoScrollPhase ||
                            (!wheel->pixelDelta().isNull() && wheel->angleDelta().isNull());
    if (isTouchpad) {
        stop();
        return false;
    }

    const QPoint angle = wheel->angleDelta();
    int rawDelta = 0;
    if (m_orientation == Qt::Vertical) {
        if (angle.y() == 0) {
            return false;
        }
        rawDelta = angle.y();
    } else {
        if (angle.x() != 0) {
            rawDelta = angle.x();
        } else if (angle.y() != 0 && wheel->modifiers().testFlag(Qt::ShiftModifier)) {
            rawDelta = angle.y();
        } else {
            return false;
        }
    }

    // Consume matching-axis wheel events even at bounds or when empty, matching QQuickFlickable so overlays (such as
    // the full-screen player's queue) never leak wheel events to background handlers.
    event->accept();

    const Bounds bounds = readBounds();
    if (bounds.maxPos <= bounds.minPos + 0.5) {
        stopAnimation();
        return true;
    }

    if (m_propFlicking.isValid() && m_propFlicking.read(m_target).toBool()) {
        QMetaObject::invokeMethod(m_target, "cancelFlick");
    }

    const double currentPos = readPosition();
    if (!m_active) {
        m_targetPos = currentPos;
        m_lastWrittenPos = currentPos;
        m_lastOrigin = bounds.origin;
    } else {
        const double originShift = bounds.origin - m_lastOrigin;
        if (std::abs(originShift) > 1e-3) {
            m_targetPos += originShift;
            m_lastWrittenPos += originShift;
            m_lastOrigin = bounds.origin;
        }
        if (std::abs(currentPos - m_lastWrittenPos) > kExternalChangeTolerancePx) {
            m_targetPos = currentPos;
            m_lastWrittenPos = currentPos;
        }
    }

    const double detents = -static_cast<double>(rawDelta) / 120.0;
    const int direction = detents > 0.0 ? 1 : -1;

    const auto now = std::chrono::steady_clock::now();
    if (m_lastWheelTime != std::chrono::steady_clock::time_point{}) {
        const double elapsedSec = std::chrono::duration<double>(now - m_lastWheelTime).count();
        m_streak *= std::exp(-std::max(0.0, elapsedSec) / kStreakDecaySec);
    }
    m_lastWheelTime = now;

    // Instant crisp reversal: cancel remaining momentum in the opposite direction immediately.
    const bool reversing = (m_lastDirection != 0 && direction != m_lastDirection) ||
                           (direction > 0 && m_targetPos < currentPos - 0.5) ||
                           (direction < 0 && m_targetPos > currentPos + 0.5);
    if (reversing) {
        m_streak = 0.0;
        m_targetPos = currentPos;
    }
    m_lastDirection = direction;

    const double boost = 1.0 + std::min(kMaxStreakBoost, m_streak * kStreakBoostPerDetent);
    m_streak = std::min(kMaxStreak, m_streak + std::abs(detents));

    const double baseStep =
        m_step > 0.0 ? static_cast<double>(m_step) : (kDefaultStepPx * static_cast<double>(m_scale));
    m_targetPos = std::clamp(m_targetPos + detents * baseStep * boost, bounds.minPos, bounds.maxPos);

    if (!m_animated || std::abs(m_targetPos - currentPos) < kSnapEpsilonPx) {
        stopAnimation();
        writePosition(m_targetPos);
        return true;
    }

    startAnimation();
    return true;
}

void SmoothScrollAttached::advance(int currentTimeMs)
{
    if (!m_active || !m_enabled || !m_target || !m_target->isVisible() || isUserInteracting()) {
        stopAnimation();
        return;
    }

    const int dtMs = currentTimeMs - m_lastAnimMs;
    m_lastAnimMs = currentTimeMs;
    if (dtMs <= 0) {
        return;
    }

    const Bounds bounds = readBounds();
    const double originShift = bounds.origin - m_lastOrigin;
    if (std::abs(originShift) > 1e-3) {
        m_targetPos += originShift;
        m_lastWrittenPos += originShift;
        m_lastOrigin = bounds.origin;
    }

    const double currentPos = readPosition();
    // Abort immediately if the scrollbar, keyboard navigation, drag autoscroll or scrollToStart() moved the view.
    if (std::abs(currentPos - m_lastWrittenPos) > kExternalChangeTolerancePx) {
        stopAnimation();
        return;
    }

    m_targetPos = std::clamp(m_targetPos, bounds.minPos, bounds.maxPos);
    const double remaining = m_targetPos - currentPos;
    if (std::abs(remaining) < kSnapEpsilonPx) {
        writePosition(m_targetPos);
        stopAnimation();
        return;
    }

    const double dtSec = std::clamp(static_cast<double>(dtMs) / 1000.0, 0.001, 0.05);
    const double alpha = 1.0 - std::exp(-kDecayRate * dtSec);
    const double nextPos = std::clamp(currentPos + remaining * alpha, bounds.minPos, bounds.maxPos);
    writePosition(nextPos);

    if (std::abs(m_targetPos - nextPos) < kSnapEpsilonPx) {
        writePosition(m_targetPos);
        stopAnimation();
    }
}

SmoothScrollAttached* SmoothScroll::qmlAttachedProperties(QObject* object)
{
    return new SmoothScrollAttached(object);  // NOLINT(cppcoreguidelines-owning-memory): owned by QML attachee
}

}  // namespace noctara::ui
