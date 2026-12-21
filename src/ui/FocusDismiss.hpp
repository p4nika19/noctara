#pragma once

#include <QObject>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>

namespace noctara::ui {

// Releases keyboard focus from `target` whenever a mouse press lands outside `target`'s bounds in its window.
// Never consumes the press, so clicks on buttons, rows and other controls take effect immediately.
class FocusDismiss : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickItem* target READ target WRITE setTarget NOTIFY targetChanged)
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)

public:
    explicit FocusDismiss(QObject* parent = nullptr);
    ~FocusDismiss() override;
    FocusDismiss(const FocusDismiss&) = delete;
    FocusDismiss& operator=(const FocusDismiss&) = delete;
    FocusDismiss(FocusDismiss&&) = delete;
    FocusDismiss& operator=(FocusDismiss&&) = delete;

    [[nodiscard]] QQuickItem* target() const noexcept { return m_target; }
    void setTarget(QQuickItem* target);

    [[nodiscard]] bool active() const noexcept { return m_active; }
    void setActive(bool active);

Q_SIGNALS:
    void targetChanged();
    void activeChanged();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void updateFilter();

    QPointer<QQuickItem> m_target;
    QPointer<QQuickWindow> m_window;
    bool m_active = false;
};

}  // namespace noctara::ui
