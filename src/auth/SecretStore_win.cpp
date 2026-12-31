#include "auth/SecretStore.hpp"
#include "core/FileIo.hpp"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <cstring>
#include <format>
#include <string>
// clang-format off
#include <windows.h>
#include <wincrypt.h>
#include <wincred.h>
// clang-format on

namespace noctara::auth {

namespace {

constexpr QByteArrayView kDpapiMagic("NOCTDP1\0", 8);

std::wstring targetNameFor(const QString& key)
{
    const QString full = QStringLiteral("Noctara/") + key;
    return full.toStdWString();
}

Error credError(DWORD err)
{
    const ErrorCode code = (err == ERROR_ACCESS_DENIED || err == ERROR_LOGON_FAILURE) ? ErrorCode::PermissionDenied
                                                                                      : ErrorCode::Unsupported;
    return Error{code, std::format("credential manager: Win32 error {}", static_cast<unsigned long>(err))};
}

Error dpapiError(DWORD err)
{
    const ErrorCode code = (err == ERROR_ACCESS_DENIED || err == ERROR_LOGON_FAILURE) ? ErrorCode::PermissionDenied
                                                                                      : ErrorCode::Unsupported;
    return Error{code, std::format("Windows DPAPI: Win32 error {}", static_cast<unsigned long>(err))};
}

QString dpapiPathFor(const QString& dir, const QString& key)
{
    return dir + u'/' +
           QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex()) +
           QStringLiteral(".dpapi");
}

Result<QByteArray> dpapiProtect(const QString& key, const QString& label, const QByteArray& secret)
{
    DATA_BLOB inBlob{};
    inBlob.pbData = secret.isEmpty() ? nullptr : reinterpret_cast<BYTE*>(const_cast<char*>(secret.constData()));
    inBlob.cbData = static_cast<DWORD>(secret.size());
    const QByteArray entropyBytes = QByteArrayLiteral("Noctara/") + key.toUtf8();
    DATA_BLOB entropy{};
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(entropyBytes.constData()));
    entropy.cbData = static_cast<DWORD>(entropyBytes.size());
    const std::wstring desc = label.isEmpty() ? targetNameFor(key) : label.toStdWString();
    DATA_BLOB outBlob{};
    if (::CryptProtectData(&inBlob, desc.c_str(), &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob) ==
        0) {
        return std::unexpected(dpapiError(::GetLastError()));
    }
    QByteArray encoded(kDpapiMagic);
    encoded.append(reinterpret_cast<const char*>(outBlob.pbData), static_cast<qsizetype>(outBlob.cbData));
    ::LocalFree(outBlob.pbData);
    return encoded;
}

Result<QByteArray> dpapiUnprotect(const QString& key, const QByteArray& encoded)
{
    if (!encoded.startsWith(kDpapiMagic) || encoded.size() <= kDpapiMagic.size()) {
        return fail(ErrorCode::Corrupt, "Windows DPAPI secret has an invalid header");
    }
    const QByteArray payload = encoded.mid(kDpapiMagic.size());
    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(payload.constData()));
    inBlob.cbData = static_cast<DWORD>(payload.size());
    const QByteArray entropyBytes = QByteArrayLiteral("Noctara/") + key.toUtf8();
    DATA_BLOB entropy{};
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(entropyBytes.constData()));
    entropy.cbData = static_cast<DWORD>(entropyBytes.size());
    DATA_BLOB outBlob{};
    if (::CryptUnprotectData(&inBlob, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob) == 0) {
        return std::unexpected(dpapiError(::GetLastError()));
    }
    QByteArray secret(reinterpret_cast<const char*>(outBlob.pbData), static_cast<qsizetype>(outBlob.cbData));
    ::SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    ::LocalFree(outBlob.pbData);
    return secret;
}

// Windows Credential Manager with automatic fallback to Windows DPAPI-protected files when VaultSvc is disabled,
// unavailable (e.g. stripped Windows builds, certain Windows Hello/RDP sessions) or a secret exceeds the 2560-byte
// Credential Manager blob limit. Both tiers encrypt under the Windows user's OS logon credentials.
class WinCredKeyring final : public IKeyring {
public:
    explicit WinCredKeyring(const QString& fallbackDirectory)
        : m_dpapiDir(fallbackDirectory.isEmpty() ? QString() : fallbackDirectory + QStringLiteral("/dpapi"))
    {
    }

    Result<std::optional<QByteArray>> lookup(const QString& key) override
    {
        const std::wstring target = targetNameFor(key);
        PCREDENTIALW cred = nullptr;
        if (::CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &cred) != 0) {
            std::optional<QByteArray> out;
            if (cred != nullptr) {
                if (cred->CredentialBlob != nullptr && cred->CredentialBlobSize > 0) {
                    out = QByteArray(reinterpret_cast<const char*>(cred->CredentialBlob),
                                     static_cast<qsizetype>(cred->CredentialBlobSize));
                    ::SecureZeroMemory(cred->CredentialBlob, cred->CredentialBlobSize);
                }
                ::CredFree(cred);
            }
            // If a newer secret was written to the DPAPI tier while Credential Manager was unavailable, prefer it
            // (every successful CredWriteW deletes the DPAPI copy).
            if (auto dpapi = lookupDpapi(key); dpapi && *dpapi) {
                return dpapi;
            }
            return out;
        }

        const DWORD err = ::GetLastError();
        if (err == ERROR_NOT_FOUND) {
            if (auto dpapi = lookupDpapi(key); dpapi && *dpapi) {
                return dpapi;
            }
            return std::nullopt;
        }

        // Credential Manager failed (e.g. VaultSvc stopped/disabled): seamlessly serve from Windows DPAPI.
        if (auto dpapi = lookupDpapi(key)) {
            if (*dpapi || dpapiAvailable()) {
                return dpapi;
            }
        }
        return std::unexpected(credError(err));
    }

    Result<void> store(const QString& key, const QString& label, const QByteArray& secret) override
    {
        DWORD credErr = ERROR_SUCCESS;
        if (secret.size() <= static_cast<qsizetype>(CRED_MAX_CREDENTIAL_BLOB_SIZE)) {
            std::wstring target = targetNameFor(key);
            std::wstring comment = label.isEmpty() ? target : label.toStdWString();
            constexpr std::size_t kMaxCommentChars = 255;  // CRED_MAX_STRING_LENGTH - 1
            if (comment.size() > kMaxCommentChars) {
                comment.resize(kMaxCommentChars);
            }
            std::wstring userName = key.toStdWString();

            CREDENTIALW cred{};
            cred.Type = CRED_TYPE_GENERIC;
            cred.TargetName = target.data();
            cred.Comment = comment.data();
            cred.CredentialBlobSize = static_cast<DWORD>(secret.size());
            cred.CredentialBlob =
                secret.isEmpty() ? nullptr : reinterpret_cast<LPBYTE>(const_cast<char*>(secret.constData()));
            cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
            cred.UserName = userName.data();

            if (::CredWriteW(&cred, 0) != 0) {
                removeDpapi(key);
                return {};
            }
            credErr = ::GetLastError();
        } else {
            credErr = ERROR_INVALID_PARAMETER;
        }

        if (auto saved = storeDpapi(key, label, secret)) {
            return {};
        }
        return std::unexpected(credError(credErr));
    }

    Result<void> clear(const QString& key) override
    {
        const bool hadDpapi = removeDpapi(key);
        const std::wstring target = targetNameFor(key);
        if (::CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0) == 0) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_NOT_FOUND && !hadDpapi) {
                return std::unexpected(credError(err));
            }
        }
        return {};
    }

private:
    Result<std::optional<QByteArray>> lookupDpapi(const QString& key) const
    {
        if (m_dpapiDir.isEmpty()) {
            return std::nullopt;
        }
        const QString path = dpapiPathFor(m_dpapiDir, key);
        if (!QFileInfo::exists(path)) {
            return std::nullopt;
        }
        auto encoded = readWholeFile(path);
        if (!encoded) {
            return std::unexpected(encoded.error());
        }
        auto plain = dpapiUnprotect(key, *encoded);
        if (!plain) {
            return std::unexpected(plain.error());
        }
        return std::optional<QByteArray>(std::move(*plain));
    }

    Result<void> storeDpapi(const QString& key, const QString& label, const QByteArray& secret) const
    {
        if (m_dpapiDir.isEmpty()) {
            return fail(ErrorCode::Unsupported, "Windows DPAPI fallback directory is not configured");
        }
        auto encoded = dpapiProtect(key, label, secret);
        if (!encoded) {
            return std::unexpected(encoded.error());
        }
        return writeFileAtomic(dpapiPathFor(m_dpapiDir, key), *encoded);
    }

    bool removeDpapi(const QString& key) const
    {
        if (m_dpapiDir.isEmpty()) {
            return false;
        }
        const QString path = dpapiPathFor(m_dpapiDir, key);
        if (!QFileInfo::exists(path)) {
            return false;
        }
        return QFile::remove(path);
    }

    bool dpapiAvailable()
    {
        if (m_dpapiDir.isEmpty()) {
            return false;
        }
        if (m_dpapiChecked) {
            return m_dpapiUsable;
        }
        m_dpapiChecked = true;
        if (!ensureDirectory(m_dpapiDir)) {
            m_dpapiUsable = false;
            return false;
        }
        auto probe =
            dpapiProtect(QStringLiteral("probe"), QStringLiteral("Noctara DPAPI probe"), QByteArrayLiteral("1"));
        m_dpapiUsable = probe.has_value();
        return m_dpapiUsable;
    }

    QString m_dpapiDir;
    bool m_dpapiChecked = false;
    bool m_dpapiUsable = false;
};

}  // namespace

std::unique_ptr<IKeyring> makeSecretServiceKeyring(const QString& fallbackDirectory)
{
    return std::make_unique<WinCredKeyring>(fallbackDirectory);
}

}  // namespace noctara::auth
