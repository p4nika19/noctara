#pragma once

#ifdef NOCTARA_OS_LINUX
#include <QDBusObjectPath>
#endif
#include <QObject>
#include <QString>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <vector>

namespace noctara::ui {

#ifdef NOCTARA_OS_LINUX
// One shortcut as the portal sees it: an id and its properties ("description", "preferred_trigger").
struct PortalShortcut {
    QString id;
    QVariantMap properties;
};
#endif

// Global shortcuts:
// - Linux: XDG desktop portal (org.freedesktop.portal.GlobalShortcuts)
// - macOS: Carbon RegisterEventHotKey (works without Accessibility permission)
class GlobalShortcuts : public QObject {
    Q_OBJECT

public:
    struct Action {
        QString id;
        QString description;  // translated
        bool operator==(const Action&) const = default;
    };

    explicit GlobalShortcuts(QObject* parent = nullptr);
    ~GlobalShortcuts() override;
    GlobalShortcuts(const GlobalShortcuts&) = delete;
    GlobalShortcuts& operator=(const GlobalShortcuts&) = delete;
    GlobalShortcuts(GlobalShortcuts&&) = delete;
    GlobalShortcuts& operator=(GlobalShortcuts&&) = delete;

    // Enables and binds `actions`; false unbinds / closes the session.
    void setEnabled(bool enabled, std::vector<Action> actions);
    [[nodiscard]] static bool available();

Q_SIGNALS:
    void activated(const QString& id);

#ifdef NOCTARA_OS_LINUX
private Q_SLOTS:
    void onSessionCreated(uint response, const QVariantMap& results);
    void onBound(uint response, const QVariantMap& results);
    void onActivated(const QDBusObjectPath& session, const QString& id, qulonglong timestamp,
                     const QVariantMap& options);

private:
    friend struct GlobalShortcutsTestAccess;

    [[nodiscard]] QString requestPath(const QString& token) const;
    void bindShortcuts();
    void closeSession();

    std::vector<Action> m_actions;
    QString m_session;  // object path of the open session
    QString m_pending;  // request path we wait on
    bool m_enabled = false;
    bool m_bindDirty = false;
    int m_counter = 0;
#else
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
#endif
};

}  // namespace noctara::ui

#ifdef NOCTARA_OS_LINUX
Q_DECLARE_METATYPE(noctara::ui::PortalShortcut)
#endif
