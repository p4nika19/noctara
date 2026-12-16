#include "ui/GlobalShortcuts.hpp"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QHash>
#include <QMetaObject>
#include <QPointer>

#include <array>
#include <cstdint>
#include <vector>
#include <windows.h>

namespace noctara::ui {

namespace {

struct DefaultBinding {
    const char* actionId;
    UINT vk;
    UINT modifiers;
};

constexpr std::array kDefaultBindings{
    DefaultBinding{"play_pause", 'P', MOD_CONTROL | MOD_ALT | MOD_NOREPEAT},
    DefaultBinding{"next", VK_RIGHT, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT},
    DefaultBinding{"previous", VK_LEFT, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT},
    DefaultBinding{"show", 'N', MOD_CONTROL | MOD_ALT | MOD_NOREPEAT},
};

}  // namespace

struct GlobalShortcuts::Impl final : public QAbstractNativeEventFilter {
    std::vector<int> registeredIds;
    QHash<int, QString> idToAction;
    QPointer<GlobalShortcuts> owner;
    bool installed = false;

    void unregisterAll()
    {
        for (const int id : registeredIds) {
            (void)::UnregisterHotKey(nullptr, id);
        }
        registeredIds.clear();
        idToAction.clear();
        if (installed) {
            if (auto* app = QCoreApplication::instance()) {
                app->removeNativeEventFilter(this);
            }
            installed = false;
        }
    }

    bool nativeEventFilter(const QByteArray& eventType, void* message, qintptr* /*result*/) override
    {
        if (eventType != "windows_generic_MSG" && eventType != "windows_dispatcher_MSG") {
            return false;
        }
        const auto* msg = static_cast<const MSG*>(message);
        if (msg == nullptr || msg->message != WM_HOTKEY) {
            return false;
        }
        const QString action = idToAction.value(static_cast<int>(msg->wParam));
        if (action.isEmpty() || owner.isNull()) {
            return false;
        }
        const QPointer<GlobalShortcuts> target = owner;
        QMetaObject::invokeMethod(
            target,
            [target, action] {
                if (!target.isNull()) {
                    Q_EMIT target->activated(action);
                }
            },
            Qt::QueuedConnection);
        return true;
    }
};

GlobalShortcuts::GlobalShortcuts(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->owner = this;
}

GlobalShortcuts::~GlobalShortcuts()
{
    if (m_impl) {
        m_impl->unregisterAll();
    }
}

bool GlobalShortcuts::available()
{
    return true;
}

void GlobalShortcuts::setEnabled(bool enabled, std::vector<Action> actions)
{
    m_impl->unregisterAll();
    if (!enabled) {
        return;
    }
    auto* app = QCoreApplication::instance();
    if (app == nullptr) {
        return;
    }
    int nextId = 0x4E43;  // 'NC'
    for (const Action& action : actions) {
        for (const DefaultBinding& binding : kDefaultBindings) {
            if (action.id == QLatin1StringView(binding.actionId)) {
                if (::RegisterHotKey(nullptr, nextId, binding.modifiers, binding.vk) != 0) {
                    m_impl->registeredIds.push_back(nextId);
                    m_impl->idToAction.insert(nextId, action.id);
                    ++nextId;
                }
                break;
            }
        }
    }
    if (!m_impl->registeredIds.empty()) {
        app->installNativeEventFilter(m_impl.get());
        m_impl->installed = true;
    }
}

}  // namespace noctara::ui
