#include "auth/BrowserCookiePlatform.hpp"
#include "auth/SecureBytes.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

#include <array>
#include <atomic>
#include <cstring>
// clang-format off
#include <windows.h>
#include <wincrypt.h>
// clang-format on

namespace noctara::auth {

struct BrowserCookieSource::CancelState {
    std::atomic<bool> cancelled{false};

    void cancel() noexcept { cancelled.store(true, std::memory_order_release); }
    [[nodiscard]] bool isCancelled() const noexcept { return cancelled.load(std::memory_order_acquire); }
};

namespace {

struct WinChromiumBrowser {
    const char* key;
    const char* name;
    const char* relPath;
    bool roaming;
};

constexpr std::array kChromiumBrowsers{
    WinChromiumBrowser{"chrome", "Google Chrome", "Google/Chrome/User Data", false},
    WinChromiumBrowser{"chrome-beta", "Google Chrome Beta", "Google/Chrome Beta/User Data", false},
    WinChromiumBrowser{"chromium", "Chromium", "Chromium/User Data", false},
    WinChromiumBrowser{"edge", "Microsoft Edge", "Microsoft/Edge/User Data", false},
    WinChromiumBrowser{"brave", "Brave", "BraveSoftware/Brave-Browser/User Data", false},
    WinChromiumBrowser{"vivaldi", "Vivaldi", "Vivaldi/User Data", false},
    WinChromiumBrowser{"yandex", "Yandex Browser", "Yandex/YandexBrowser/User Data", false},
    WinChromiumBrowser{"opera", "Opera", "Opera Software/Opera Stable", true},
    WinChromiumBrowser{"opera-gx", "Opera GX", "Opera Software/Opera GX Stable", true},
    WinChromiumBrowser{"arc", "Arc", "Packages/TheBrowserCompany.Arc_ttt1ap7aakyb4/LocalCache/Local/Arc/User Data",
                       false},
};

struct WinFirefoxBrowser {
    const char* key;
    const char* name;
    const char* relPath;
    bool local = false;
};

constexpr std::array kFirefoxBrowsers{
    WinFirefoxBrowser{"firefox", "Firefox", "Mozilla/Firefox", false},
    WinFirefoxBrowser{"firefox-msix", "Firefox",
                      "Packages/Mozilla.Firefox_n80bbvh6b1yt2/LocalCache/Roaming/Mozilla/Firefox", true},
    WinFirefoxBrowser{"librewolf", "LibreWolf", "LibreWolf", false},
    WinFirefoxBrowser{"zen", "Zen", "zen", false},
    WinFirefoxBrowser{"floorp", "Floorp", "Floorp", false},
    WinFirefoxBrowser{"waterfox", "Waterfox", "Waterfox", false},
};

QString localAppData(const QString& home)
{
    if (QDir::cleanPath(home) == QDir::cleanPath(QDir::homePath())) {
        if (const QString env = qEnvironmentVariable("LOCALAPPDATA"); !env.isEmpty()) {
            return QDir::fromNativeSeparators(env);
        }
    }
    return home + QStringLiteral("/AppData/Local");
}

QString roamingAppData(const QString& home)
{
    if (QDir::cleanPath(home) == QDir::cleanPath(QDir::homePath())) {
        if (const QString env = qEnvironmentVariable("APPDATA"); !env.isEmpty()) {
            return QDir::fromNativeSeparators(env);
        }
    }
    return home + QStringLiteral("/AppData/Roaming");
}

QString findLocalState(const QString& startDirectory)
{
    QDir dir(startDirectory);
    for (int depth = 0; depth < 4; ++depth) {
        const QString candidate = dir.filePath(QStringLiteral("Local State"));
        if (QFileInfo::exists(candidate)) {
            return candidate;
        }
        if (!dir.cdUp()) {
            break;
        }
    }
    return {};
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

QVector<BrowserProfile> discoverPlatformProfiles(const QString& home, const QString& /*configDirectory*/)
{
    QVector<BrowserProfile> profiles;
    QSet<QString> seen;
    const QString local = localAppData(home);
    const QString roaming = roamingAppData(home);
    for (const auto& browser : kChromiumBrowsers) {
        const ChromiumBrowserSpec spec{browser.key, browser.name, browser.name};
        const QString base = browser.roaming ? roaming : local;
        const BrowserRoot root{base + u'/' + QString::fromLatin1(browser.relPath), BrowserInstall::Native};
        addChromiumRoot(profiles, seen, spec, root);
    }
    for (const auto& browser : kFirefoxBrowsers) {
        const FirefoxBrowserSpec spec{browser.key, browser.name};
        const QString base = browser.local ? local : roaming;
        const BrowserRoot root{base + u'/' + QString::fromLatin1(browser.relPath), BrowserInstall::Native};
        addFirefoxRoot(profiles, seen, spec, root);
    }
    return profiles;
}

// On Windows, Chromium stores its AES-256-GCM cookie key in Local State (`os_crypt.encrypted_key`),
// prefixed with "DPAPI" and encrypted with the current user's Windows DPAPI credentials.
Result<std::optional<QByteArray>> platformSafeStoragePassword(const BrowserProfile& profile,
                                                              const BrowserCookieSource::CancelState* cancel)
{
    if (cancel != nullptr && cancel->isCancelled()) {
        return fail(ErrorCode::Cancelled, "Browser cookie import cancelled");
    }
    const QString localStatePath = findLocalState(QFileInfo(profile.databasePath).absolutePath());
    if (localStatePath.isEmpty()) {
        return std::nullopt;
    }
    QFile file(localStatePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return fail(ErrorCode::PermissionDenied, "Could not read browser Local State");
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    const QJsonObject osCrypt = root.value(u"os_crypt").toObject();
    const QString encoded = osCrypt.value(u"encrypted_key").toString();
    if (encoded.isEmpty()) {
        if (!osCrypt.value(u"app_bound_encrypted_key").toString().isEmpty()) {
            return fail(ErrorCode::BrowserAppBoundEncrypted,
                        "Browser uses Windows App-Bound Encryption (v20) without a DPAPI encrypted_key");
        }
        return std::nullopt;
    }
    QByteArray decoded = QByteArray::fromBase64(encoded.toLatin1());
    constexpr QByteArrayView kDpapiPrefix("DPAPI");
    if (!decoded.startsWith(kDpapiPrefix)) {
        wipe(decoded);
        return fail(ErrorCode::Unsupported, "Unsupported Windows Chromium key prefix");
    }
    QByteArray payload = decoded.mid(kDpapiPrefix.size());
    wipe(decoded);

    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(payload.data());
    inBlob.cbData = static_cast<DWORD>(payload.size());
    DATA_BLOB outBlob{};
    if (::CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob) == 0) {
        wipe(payload);
        return fail(ErrorCode::PermissionDenied, "Windows DPAPI could not decrypt the browser cookie key");
    }
    wipe(payload);
    QByteArray key(reinterpret_cast<const char*>(outBlob.pbData), static_cast<qsizetype>(outBlob.cbData));
    ::SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    ::LocalFree(outBlob.pbData);
    return key;
}

std::optional<QByteArray> decryptLegacyPlatformCookie(QByteArrayView encrypted)
{
    // Windows DPAPI blobs start with version 1 (01 00 00 00) followed by the standard DPAPI provider GUID prefix.
    constexpr std::array<unsigned char, 8> kDpapiHeader{0x01, 0x00, 0x00, 0x00, 0xD0, 0x8C, 0x9D, 0xDF};
    if (encrypted.size() <= static_cast<qsizetype>(kDpapiHeader.size()) ||
        std::memcmp(encrypted.data(), kDpapiHeader.data(), kDpapiHeader.size()) != 0) {
        return std::nullopt;
    }
    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(encrypted.data()));
    inBlob.cbData = static_cast<DWORD>(encrypted.size());
    DATA_BLOB outBlob{};
    if (::CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob) == 0) {
        return std::nullopt;
    }
    QByteArray plain(reinterpret_cast<const char*>(outBlob.pbData), static_cast<qsizetype>(outBlob.cbData));
    ::SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    ::LocalFree(outBlob.pbData);
    return plain;
}

}  // namespace detail

}  // namespace noctara::auth
