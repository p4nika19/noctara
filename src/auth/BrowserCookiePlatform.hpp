#pragma once

#include "auth/BrowserCookieSource.hpp"

#include <QSet>
#include <QString>
#include <QVector>

#include <memory>

namespace noctara::auth::detail {

struct BrowserRoot {
    QString path;
    BrowserInstall install = BrowserInstall::Native;
};

struct ChromiumBrowserSpec {
    const char* key;
    const char* name;
    const char* keyringName;
};

struct FirefoxBrowserSpec {
    const char* key;
    const char* name;
};

// Shared profile scanning helpers implemented in BrowserCookieSource.cpp.
void addChromiumRoot(QVector<BrowserProfile>& profiles, QSet<QString>& seen, const ChromiumBrowserSpec& browser,
                     const BrowserRoot& root);
void addFirefoxRoot(QVector<BrowserProfile>& profiles, QSet<QString>& seen, const FirefoxBrowserSpec& browser,
                    const BrowserRoot& root);

// Platform-specific hooks implemented in BrowserCookieSource_{linux,macos}.*
[[nodiscard]] std::shared_ptr<BrowserCookieSource::CancelState> makeCancelState();
void triggerCancelState(BrowserCookieSource::CancelState& state) noexcept;
[[nodiscard]] QVector<BrowserProfile> discoverPlatformProfiles(const QString& home, const QString& configDirectory);
[[nodiscard]] Result<std::optional<QByteArray>>
platformSafeStoragePassword(const BrowserProfile& profile, const BrowserCookieSource::CancelState* cancel);
#ifdef Q_OS_WIN
// Attempts legacy raw Windows DPAPI decryption (pre-v10 Chromium and some forks that omit the v10/v11 prefix).
[[nodiscard]] std::optional<QByteArray> decryptLegacyPlatformCookie(QByteArrayView encrypted);
#endif

}  // namespace noctara::auth::detail
