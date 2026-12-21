#include "auth/BrowserCookiePlatform.hpp"

#include <QSet>

#include <Foundation/Foundation.h>
#include <Security/Security.h>
#include <array>
#include <atomic>
#include <format>

namespace noctara::auth {

struct BrowserCookieSource::CancelState {
    std::atomic<bool> cancelled{false};

    void cancel() noexcept { cancelled.store(true, std::memory_order_release); }
    [[nodiscard]] bool isCancelled() const noexcept { return cancelled.load(std::memory_order_acquire); }
};

namespace {

struct MacChromiumBrowser {
    const char* key;
    const char* name;
    const char* appSupportPath;
    const char* keyringName;
};

constexpr std::array kChromiumBrowsers{
    MacChromiumBrowser{"chrome", "Google Chrome", "Library/Application Support/Google/Chrome", "Chrome"},
    MacChromiumBrowser{"chromium", "Chromium", "Library/Application Support/Chromium", "Chromium"},
    MacChromiumBrowser{"brave", "Brave", "Library/Application Support/BraveSoftware/Brave-Browser", "Brave"},
    MacChromiumBrowser{"edge", "Microsoft Edge", "Library/Application Support/Microsoft Edge", "Microsoft Edge"},
    MacChromiumBrowser{"vivaldi", "Vivaldi", "Library/Application Support/Vivaldi", "Vivaldi"},
    MacChromiumBrowser{"arc", "Arc", "Library/Application Support/Arc/User Data", "Arc"},
    MacChromiumBrowser{"opera", "Opera", "Library/Application Support/com.operasoftware.Opera", "Opera"},
};

struct MacFirefoxBrowser {
    const char* key;
    const char* name;
    const char* appSupportPath;
};

constexpr std::array kFirefoxBrowsers{
    MacFirefoxBrowser{"firefox", "Firefox", "Library/Application Support/Firefox"},
    MacFirefoxBrowser{"librewolf", "LibreWolf", "Library/Application Support/librewolf"},
    MacFirefoxBrowser{"zen", "Zen", "Library/Application Support/zen"},
};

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

QVector<BrowserProfile> discoverPlatformProfiles(const QString& home, const QString& /*configDirectory*/)
{
    QVector<BrowserProfile> profiles;
    QSet<QString> seen;
    for (const auto& browser : kChromiumBrowsers) {
        const ChromiumBrowserSpec spec{browser.key, browser.name, browser.keyringName};
        const BrowserRoot root{home + u'/' + QString::fromLatin1(browser.appSupportPath), BrowserInstall::Native};
        addChromiumRoot(profiles, seen, spec, root);
    }
    for (const auto& browser : kFirefoxBrowsers) {
        const FirefoxBrowserSpec spec{browser.key, browser.name};
        const BrowserRoot root{home + u'/' + QString::fromLatin1(browser.appSupportPath), BrowserInstall::Native};
        addFirefoxRoot(profiles, seen, spec, root);
    }
    return profiles;
}

Result<std::optional<QByteArray>> platformSafeStoragePassword(const BrowserProfile& profile,
                                                              const BrowserCookieSource::CancelState* cancel)
{
    if (cancel != nullptr && cancel->isCancelled()) {
        return fail(ErrorCode::Cancelled, "Browser cookie import cancelled");
    }
    if (profile.keyringName.isEmpty()) {
        return std::nullopt;
    }
    @autoreleasepool {
        const QString service = profile.keyringName + QStringLiteral(" Safe Storage");
        NSDictionary* query = @{
            (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
            (__bridge id)kSecAttrService : service.toNSString(),
            (__bridge id)kSecReturnData : @YES,
            (__bridge id)kSecMatchLimit : (__bridge id)kSecMatchLimitOne,
        };
        CFTypeRef result = nullptr;
        const OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &result);
        if (status == errSecItemNotFound) {
            return std::nullopt;
        }
        if (status == errSecAuthFailed || status == errSecInteractionNotAllowed || status == errSecUserCanceled) {
            return fail(ErrorCode::PermissionDenied,
                        std::format("Keychain denied access to Safe Storage (OSStatus {})", static_cast<int>(status)));
        }
        if (status != errSecSuccess) {
            std::string detail =
                std::format("Could not read Safe Storage from Keychain (OSStatus {})", static_cast<int>(status));
            if (CFStringRef cfMsg = SecCopyErrorMessageString(status, nullptr)) {
                NSString* nsMsg = (__bridge_transfer NSString*)cfMsg;
                if (nsMsg.UTF8String != nullptr) {
                    detail = std::format("Could not read Safe Storage from Keychain: {} (OSStatus {})",
                                         nsMsg.UTF8String, static_cast<int>(status));
                }
            }
            return fail(ErrorCode::PermissionDenied, std::move(detail));
        }
        NSData* data = (__bridge_transfer NSData*)result;
        if (data == nullptr || data.length == 0) {
            return std::nullopt;
        }
        return QByteArray(static_cast<const char*>(data.bytes), static_cast<qsizetype>(data.length));
    }
}

}  // namespace detail

}  // namespace noctara::auth
