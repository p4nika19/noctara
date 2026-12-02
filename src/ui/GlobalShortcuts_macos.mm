#include "ui/GlobalShortcuts.hpp"

#include <QHash>
#include <QMetaObject>
#include <QPointer>

#include <Carbon/Carbon.h>
#include <cstdint>
#include <vector>

namespace noctara::ui {

namespace {

constexpr OSType kHotKeySignature = 0x4E4F4354U;  // 'NOCT'

struct DefaultBinding {
    const char* actionId;
    std::uint32_t keyCode;
    std::uint32_t modifiers;
};

constexpr DefaultBinding kDefaultBindings[] = {
    {"play_pause", kVK_ANSI_P, controlKey | optionKey | cmdKey},
    {"next", kVK_RightArrow, controlKey | optionKey | cmdKey},
    {"previous", kVK_LeftArrow, controlKey | optionKey | cmdKey},
    {"show", kVK_ANSI_N, controlKey | optionKey | cmdKey},
};

}  // namespace

struct GlobalShortcuts::Impl {
    EventHandlerRef handler = nullptr;
    std::vector<EventHotKeyRef> hotKeys;
    QHash<std::uint32_t, QString> idToAction;
    QPointer<GlobalShortcuts> owner;

    void unregisterAll()
    {
        for (EventHotKeyRef ref : hotKeys) {
            if (ref != nullptr) {
                (void)UnregisterEventHotKey(ref);
            }
        }
        hotKeys.clear();
        idToAction.clear();
        if (handler != nullptr) {
            (void)RemoveEventHandler(handler);
            handler = nullptr;
        }
    }

    static OSStatus onHotKey(EventHandlerCallRef /*next*/, EventRef event, void* userData)
    {
        auto* impl = static_cast<Impl*>(userData);
        if (impl == nullptr || impl->owner.isNull()) {
            return noErr;
        }
        EventHotKeyID hotKeyId{};
        if (GetEventParameter(event, kEventParamDirectObject, typeEventHotKeyID, nullptr, sizeof(hotKeyId), nullptr,
                              &hotKeyId) != noErr ||
            hotKeyId.signature != kHotKeySignature) {
            return eventNotHandledErr;
        }
        const QString action = impl->idToAction.value(hotKeyId.id);
        if (action.isEmpty()) {
            return eventNotHandledErr;
        }
        QPointer<GlobalShortcuts> owner = impl->owner;
        QMetaObject::invokeMethod(
            owner,
            [owner, action] {
                if (!owner.isNull()) {
                    Q_EMIT owner->activated(action);
                }
            },
            Qt::QueuedConnection);
        return noErr;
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
    EventTypeSpec spec{};
    spec.eventClass = kEventClassKeyboard;
    spec.eventKind = kEventHotKeyPressed;
    if (InstallEventHandler(GetApplicationEventTarget(), &Impl::onHotKey, 1, &spec, m_impl.get(), &m_impl->handler) !=
        noErr) {
        return;
    }
    std::uint32_t nextId = 1;
    for (const Action& action : actions) {
        for (const DefaultBinding& binding : kDefaultBindings) {
            if (action.id == QLatin1StringView(binding.actionId)) {
                EventHotKeyID hotKeyId{kHotKeySignature, nextId};
                EventHotKeyRef ref = nullptr;
                if (RegisterEventHotKey(binding.keyCode, binding.modifiers, hotKeyId, GetApplicationEventTarget(), 0,
                                        &ref) == noErr &&
                    ref != nullptr) {
                    m_impl->hotKeys.push_back(ref);
                    m_impl->idToAction.insert(nextId, action.id);
                    ++nextId;
                }
                break;
            }
        }
    }
}

}  // namespace noctara::ui
