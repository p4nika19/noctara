#pragma once

#include <QAbstractAnimation>
#include <QMetaProperty>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QQuickItem>

#include <chrono>
#include <memory>

namespace noctara::ui {

// Frame-synced exponential wheel inertia attached to any Qt Quick Flickable / ListView / GridView.
// Intercepts mouse-wheel events (while leaving precision touchpads and OS momentum streams untouched for Qt's native
// 1:1 pixel scrolling), accumulates velocity-boosted scroll distance, and glides smoothly at the display refresh rate.
class SmoothScrollAttached : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY enabledChanged)
    Q_PROPERTY(Qt::Orientation orientation READ orientation WRITE setOrientation NOTIFY orientationChanged)
    Q_PROPERTY(qreal scale READ scale WRITE setScale NOTIFY scaleChanged)
    Q_PROPERTY(bool animated READ animated WRITE setAnimated NOTIFY animatedChanged)
    Q_PROPERTY(qreal step READ step WRITE setStep NOTIFY stepChanged)
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)

public:
    explicit SmoothScrollAttached(QObject* attachee);
    ~SmoothScrollAttached() override;
    SmoothScrollAttached(const SmoothScrollAttached&) = delete;
    SmoothScrollAttached& operator=(const SmoothScrollAttached&) = delete;
    SmoothScrollAttached(SmoothScrollAttached&&) = delete;
    SmoothScrollAttached& operator=(SmoothScrollAttached&&) = delete;

    [[nodiscard]] bool enabled() const noexcept { return m_enabled; }
    void setEnabled(bool enabled);

    [[nodiscard]] Qt::Orientation orientation() const noexcept { return m_orientation; }
    void setOrientation(Qt::Orientation orientation);

    [[nodiscard]] qreal scale() const noexcept { return m_scale; }
    void setScale(qreal scale);

    [[nodiscard]] bool animated() const noexcept { return m_animated; }
    void setAnimated(bool animated);

    [[nodiscard]] qreal step() const noexcept { return m_step; }
    void setStep(qreal step);

    [[nodiscard]] bool active() const noexcept { return m_active; }

    // Stops any running glide cleanly (e.g. if a caller resets the list position).
    Q_INVOKABLE void stop();

Q_SIGNALS:
    void enabledChanged();
    void orientationChanged();
    void scaleChanged();
    void animatedChanged();
    void stepChanged();
    void activeChanged();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    class Driver;
    struct Bounds {
        double minPos = 0.0;
        double maxPos = 0.0;
        double origin = 0.0;
    };

    void cacheProperties();
    void updateFilter();
    void setActive(bool active);
    void startAnimation();
    void stopAnimation();
    void advance(int currentTimeMs);
    [[nodiscard]] Bounds readBounds() const;
    [[nodiscard]] double readPosition() const;
    void writePosition(double value);
    [[nodiscard]] bool isUserInteracting() const;

    QPointer<QQuickItem> m_target;
    QMetaProperty m_propContentX;
    QMetaProperty m_propContentY;
    QMetaProperty m_propContentWidth;
    QMetaProperty m_propContentHeight;
    QMetaProperty m_propOriginX;
    QMetaProperty m_propOriginY;
    QMetaProperty m_propLeftMargin;
    QMetaProperty m_propRightMargin;
    QMetaProperty m_propTopMargin;
    QMetaProperty m_propBottomMargin;
    QMetaProperty m_propDragging;
    QMetaProperty m_propFlicking;

    bool m_enabled = false;
    bool m_filterInstalled = false;
    Qt::Orientation m_orientation = Qt::Vertical;
    qreal m_scale = 1.0;
    bool m_animated = true;
    qreal m_step = 0.0;
    bool m_active = false;

    double m_targetPos = 0.0;
    double m_lastWrittenPos = 0.0;
    double m_lastOrigin = 0.0;
    double m_streak = 0.0;
    int m_lastDirection = 0;
    int m_lastAnimMs = 0;
    std::chrono::steady_clock::time_point m_lastWheelTime{};
    std::unique_ptr<Driver> m_driver;
};

class SmoothScroll : public QObject {
    Q_OBJECT

public:
    explicit SmoothScroll(QObject* parent = nullptr)
        : QObject(parent)
    {
    }

    static SmoothScrollAttached* qmlAttachedProperties(QObject* object);
};

}  // namespace noctara::ui

QML_DECLARE_TYPEINFO(noctara::ui::SmoothScroll, QML_HAS_ATTACHED_PROPERTIES)
