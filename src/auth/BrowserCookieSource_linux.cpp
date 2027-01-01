#include "auth/BrowserCookiePlatform.hpp"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QEventLoop>
#include <QMetaObject>
#include <QPointer>
#include <QSet>

#include <array>
#include <atomic>
#include <libsecret/secret.h>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace noctara::auth {

struct BrowserCookieSource::CancelState {
    std::atomic<bool> cancelled{false};
    GCancellable* cancellable = g_cancellable_new();
    mutable std::mutex loopMutex;
    mutable QPointer<QEventLoop> activeLoop;

    CancelState() = default;
    ~CancelState()
    {
        if (cancellable != nullptr) {
            g_object_unref(cancellable);
        }
    }
    CancelState(const CancelState&) = delete;
    CancelState& operator=(const CancelState&) = delete;
    CancelState(CancelState&&) = delete;
    CancelState& operator=(CancelState&&) = delete;

    void setLoop(QEventLoop* loop) const
    {
        const std::scoped_lock lock(loopMutex);
        activeLoop = loop;
    }

    void cancel() noexcept
    {
        cancelled.store(true, std::memory_order_release);
        if (cancellable != nullptr) {
            g_cancellable_cancel(cancellable);
        }
        QPointer<QEventLoop> loop;
        {
            const std::scoped_lock lock(loopMutex);
            loop = activeLoop;
        }
        if (loop) {
            QMetaObject::invokeMethod(loop, &QEventLoop::quit, Qt::QueuedConnection);
        }
    }
    [[nodiscard]] bool isCancelled() const noexcept { return cancelled.load(std::memory_order_acquire); }
};

namespace {

struct GObjectCloser {
    void operator()(void* object) const
    {
        if (object != nullptr) {
            g_object_unref(object);
        }
    }
};
template <class T> using GObjectPtr = std::unique_ptr<T, GObjectCloser>;

// KWallet may ask for the wallet password when it is opened; give the user time to type it.
constexpr int kDBusTimeoutMs = 5000;
constexpr int kWalletOpenTimeoutMs = 120000;

struct ChromiumBrowser {
    const char* key;
    const char* name;
    const char* nativePath;
    const char* flatpakId;
    const char* flatpakPath;
    const char* snapPath;
    // On Linux only Chrome, Chromium and Brave use their own name; Edge and Opera reuse Chromium's, Vivaldi
    // Chrome's (the browser-specific names are the macOS Keychain entries).
    const char* keyringName;
};

// Snap confines an application's $HOME to ~/snap/<name>/current, except Chromium, which keeps its profile in
// the revision-independent common/ directory.
constexpr std::array kChromiumBrowsers{
    ChromiumBrowser{"chrome", "Google Chrome", ".config/google-chrome", "com.google.Chrome", "config/google-chrome", "",
                    "Chrome"},
    ChromiumBrowser{"chromium", "Chromium", ".config/chromium", "org.chromium.Chromium", "config/chromium",
                    "chromium/common/chromium", "Chromium"},
    ChromiumBrowser{"brave", "Brave", ".config/BraveSoftware/Brave-Browser", "com.brave.Browser",
                    "config/BraveSoftware/Brave-Browser", "brave/current/.config/BraveSoftware/Brave-Browser", "Brave"},
    ChromiumBrowser{"edge", "Microsoft Edge", ".config/microsoft-edge", "com.microsoft.Edge", "config/microsoft-edge",
                    "", "Chromium"},
    ChromiumBrowser{"vivaldi", "Vivaldi", ".config/vivaldi", "com.vivaldi.Vivaldi", "config/vivaldi",
                    "vivaldi/current/.config/vivaldi", "Chrome"},
    ChromiumBrowser{"opera", "Opera", ".config/opera", "com.opera.Opera", "config/opera", "opera/current/.config/opera",
                    "Chromium"},
};

struct FirefoxBrowser {
    const char* key;
    const char* name;
    const char* nativePath;
    const char* xdgPath;
    const char* flatpakId;
    const char* flatpakPath;
    const char* snapPath;
};

constexpr std::array kFirefoxBrowsers{
    FirefoxBrowser{"firefox", "Firefox", ".mozilla/firefox", "mozilla/firefox", "org.mozilla.firefox",
                   ".mozilla/firefox", "firefox/common/.mozilla/firefox"},
    FirefoxBrowser{"librewolf", "LibreWolf", ".librewolf", "librewolf", "io.gitlab.librewolf-community", ".librewolf",
                   ""},
};

template <class Browser> QVector<detail::BrowserRoot> rootsOf(const Browser& browser, const QString& home)
{
    QVector<detail::BrowserRoot> roots{{home + u'/' + QString::fromLatin1(browser.nativePath), BrowserInstall::Native}};
    if (*browser.flatpakId != '\0') {
        roots.append({home + QStringLiteral("/.var/app/") + QString::fromLatin1(browser.flatpakId) + u'/' +
                          QString::fromLatin1(browser.flatpakPath),
                      BrowserInstall::Flatpak});
    }
    if (*browser.snapPath != '\0') {
        roots.append({home + QStringLiteral("/snap/") + QString::fromLatin1(browser.snapPath), BrowserInstall::Snap});
    }
    return roots;
}

void clearError(GError*& error) noexcept
{
    if (error != nullptr) {
        g_error_free(error);
        error = nullptr;
    }
}

Result<std::optional<QByteArray>> loadItemSecret(SecretService* service, SecretItem* item, GCancellable* cancellable)
{
    GError* error = nullptr;
    if (secret_item_get_locked(item) != FALSE) {
        // Shows the desktop's own unlock prompt; the user has just asked for this import.
        GList* objects = g_list_append(nullptr, item);
        const gint unlocked = secret_service_unlock_sync(service, objects, cancellable, nullptr, &error);
        g_list_free(objects);
        clearError(error);
        if (unlocked < 1) {
            return fail(ErrorCode::PermissionDenied,
                        "The keyring holding the browser's Safe Storage password is locked");
        }
    }
    if (secret_item_load_secret_sync(item, cancellable, &error) == FALSE) {
        clearError(error);
        return fail(ErrorCode::PermissionDenied, "Could not read the browser's Safe Storage password from the keyring");
    }
    SecretValue* value = secret_item_get_secret(item);
    if (value == nullptr) {
        return fail(ErrorCode::PermissionDenied, "The keyring returned no Safe Storage password");
    }
    std::optional<QByteArray> password;
    gsize length = 0;
    const gchar* data = secret_value_get(value, &length);
    if (data != nullptr && length > 0) {
        password = QByteArray(data, static_cast<qsizetype>(length));
    }
    secret_value_unref(value);  // libsecret keeps the value in non-pageable memory and wipes it
    return password;
}

// Chromium stores the password with a schema whose name and attributes differ between browsers and versions, but
// always labels it "<name> Safe Storage" (the label yt-dlp and browser_cookie3 match too). libsecret cannot look
// an item up by label, so the default collection is scanned.
Result<std::optional<QByteArray>> secretServicePassword(const QString& keyringName, GCancellable* cancellable)
{
    if (cancellable != nullptr && g_cancellable_is_cancelled(cancellable) != FALSE) {
        return fail(ErrorCode::Cancelled, "Browser cookie import cancelled");
    }
    const QByteArray label = (keyringName + QStringLiteral(" Safe Storage")).toUtf8();
    GError* error = nullptr;
    const GObjectPtr<SecretService> service(secret_service_get_sync(SECRET_SERVICE_OPEN_SESSION, cancellable, &error));
    clearError(error);
    if (!service) {
        return std::nullopt;  // no Secret Service on this desktop
    }
    const GObjectPtr<SecretCollection> collection(secret_collection_for_alias_sync(
        service.get(), SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_LOAD_ITEMS, cancellable, &error));
    clearError(error);
    if (!collection) {
        return std::nullopt;
    }
    if (secret_collection_get_locked(collection.get()) != FALSE) {
        // A locked collection hides its item labels (gnome-keyring keeps them encrypted, KeePassXC lists no items),
        // so unlock it first with the desktop's own prompt; the user has just asked for this import.
        GList* objects = g_list_append(nullptr, collection.get());
        const gint unlocked = secret_service_unlock_sync(service.get(), objects, cancellable, nullptr, &error);
        g_list_free(objects);
        clearError(error);
        if (unlocked < 1) {
            return fail(ErrorCode::PermissionDenied,
                        "The keyring holding the browser's Safe Storage password is locked");
        }
        if (secret_collection_load_items_sync(collection.get(), cancellable, &error) == FALSE) {
            clearError(error);
            return fail(ErrorCode::PermissionDenied, "Could not list the items of the unlocked keyring");
        }
    }
    Result<std::optional<QByteArray>> password = std::nullopt;
    GList* items = secret_collection_get_items(collection.get());
    for (const GList* node = items; node != nullptr; node = node->next) {
        auto* item = static_cast<SecretItem*>(node->data);
        gchar* itemLabel = secret_item_get_label(item);
        const bool matches = itemLabel != nullptr && label == itemLabel;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"  // glib's g_free_sized
        g_free(itemLabel);
#pragma clang diagnostic pop
        if (matches) {
            password = loadItemSecret(service.get(), item, cancellable);
            break;
        }
    }
    g_list_free_full(items, g_object_unref);
    return password;
}

// KWallet's own D-Bus API (org.kde.KWallet), which Chromium uses on KDE Plasma (--password-store=kwallet5/6):
// the entry "<name> Safe Storage" in the folder "<name> Keys" of the network wallet. Read-only: unlike Chromium,
// a missing entry is never created.
Result<std::optional<QByteArray>> kwalletPassword(const QString& keyringName,
                                                  const BrowserCookieSource::CancelState* cancel)
{
    if (cancel != nullptr && cancel->isCancelled()) {
        return fail(ErrorCode::Cancelled, "Browser cookie import cancelled");
    }
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || bus.interface() == nullptr) {
        return std::nullopt;
    }
    const QDBusConnectionInterface* daemon = bus.interface();
    const QStringList activatable = daemon->activatableServiceNames().value();
    for (const auto& [service, path] :
         {std::pair{"org.kde.kwalletd6", "/modules/kwalletd6"}, std::pair{"org.kde.kwalletd5", "/modules/kwalletd5"}}) {
        if (cancel != nullptr && cancel->isCancelled()) {
            return fail(ErrorCode::Cancelled, "Browser cookie import cancelled");
        }
        const QString serviceName = QString::fromLatin1(service);
        if (!daemon->isServiceRegistered(serviceName).value() && !activatable.contains(serviceName)) {
            continue;
        }
        const QString application = QStringLiteral("Noctara");
        const auto call = [&](const char* method, const QVariantList& arguments, int timeout = kDBusTimeoutMs) {
            QDBusMessage message = QDBusMessage::createMethodCall(
                serviceName, QString::fromLatin1(path), QStringLiteral("org.kde.KWallet"), QString::fromLatin1(method));
            message.setArguments(arguments);
            if (cancel == nullptr) {
                const QDBusMessage reply = bus.call(message, QDBus::Block, timeout);
                return reply.type() == QDBusMessage::ReplyMessage ? reply.arguments().value(0) : QVariant();
            }
            const QDBusPendingCall pending = bus.asyncCall(message, timeout);
            if (!pending.isFinished()) {
                QEventLoop loop;
                const QDBusPendingCallWatcher watcher(pending);
                QObject::connect(&watcher, &QDBusPendingCallWatcher::finished, &loop, &QEventLoop::quit);
                cancel->setLoop(&loop);
                if (!cancel->isCancelled() && !pending.isFinished()) {
                    loop.exec(QEventLoop::ExcludeUserInputEvents);
                }
                cancel->setLoop(nullptr);
            }
            if (cancel->isCancelled()) {
                return QVariant();
            }
            const QDBusMessage reply = pending.reply();
            return reply.type() == QDBusMessage::ReplyMessage ? reply.arguments().value(0) : QVariant();
        };
        if (!call("isEnabled", {}).toBool()) {
            continue;
        }
        const QString wallet = call("networkWallet", {}).toString();
        const QVariant opened = call("open", {wallet, qlonglong{0}, application}, kWalletOpenTimeoutMs);
        if (cancel != nullptr && cancel->isCancelled()) {
            return fail(ErrorCode::Cancelled, "Browser cookie import cancelled");
        }
        if (!opened.isValid() || opened.toInt() < 0) {
            return fail(ErrorCode::PermissionDenied,
                        "KWallet did not open the wallet holding the Safe Storage password");
        }
        const int handle = opened.toInt();
        const QString folder = keyringName + QStringLiteral(" Keys");
        const QString entry = keyringName + QStringLiteral(" Safe Storage");
        std::optional<QByteArray> password;
        if (call("hasEntry", {handle, folder, entry, application}).toBool()) {
            const QString value = call("readPassword", {handle, folder, entry, application}).toString();
            if (!value.isEmpty()) {
                password = value.toUtf8();
            }
        }
        QDBusMessage close = QDBusMessage::createMethodCall(serviceName, QString::fromLatin1(path),
                                                            QStringLiteral("org.kde.KWallet"), QStringLiteral("close"));
        close.setArguments({handle, false, application});
        bus.send(close);
        return password;
    }
    return std::nullopt;
}

}  // namespace

namespace detail {

std::shared_ptr<BrowserCookieSource::CancelState> makeCancelState()
{
    return std::make_shared<BrowserCookieSource::CancelState>();
}

void triggerCancelState(BrowserCookieSource::CancelState& state) noexcept
{
    state.cancel();
}

QVector<BrowserProfile> discoverPlatformProfiles(const QString& home, const QString& configDirectory)
{
    QVector<BrowserProfile> profiles;
    QSet<QString> seen;
    for (const auto& browser : kChromiumBrowsers) {
        const ChromiumBrowserSpec spec{browser.key, browser.name, browser.keyringName};
        for (const BrowserRoot& root : rootsOf(browser, home)) {
            addChromiumRoot(profiles, seen, spec, root);
        }
    }
    for (const auto& browser : kFirefoxBrowsers) {
        const FirefoxBrowserSpec spec{browser.key, browser.name};
        QVector<BrowserRoot> roots = rootsOf(browser, home);
        roots.insert(1, {configDirectory + u'/' + QString::fromLatin1(browser.xdgPath), BrowserInstall::Native});
        for (const BrowserRoot& root : roots) {
            addFirefoxRoot(profiles, seen, spec, root);
        }
    }
    return profiles;
}

Result<std::optional<QByteArray>> platformSafeStoragePassword(const BrowserProfile& profile,
                                                              const BrowserCookieSource::CancelState* cancel)
{
    if (profile.keyringName.isEmpty()) {
        return std::nullopt;
    }
    // Chromium picks KWallet on KDE Plasma and the Secret Service elsewhere; ask the likely store first.
    const bool kde = qEnvironmentVariable("XDG_CURRENT_DESKTOP").contains(QStringLiteral("KDE"), Qt::CaseInsensitive);
    std::optional<Error> failure;
    GCancellable* cancellable = cancel != nullptr ? cancel->cancellable : nullptr;
    for (const bool useKWallet : {kde, !kde}) {
        if (cancel != nullptr && cancel->isCancelled()) {
            return fail(ErrorCode::Cancelled, "Browser cookie import cancelled");
        }
        Result<std::optional<QByteArray>> password = useKWallet
                                                         ? kwalletPassword(profile.keyringName, cancel)
                                                         : secretServicePassword(profile.keyringName, cancellable);
        if (!password) {
            failure = password.error();
            continue;
        }
        if (*password) {
            return password;
        }
    }
    if (failure) {
        return std::unexpected(*failure);
    }
    return std::nullopt;
}

}  // namespace detail

}  // namespace noctara::auth
