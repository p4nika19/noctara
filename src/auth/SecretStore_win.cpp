#include "auth/SecretStore.hpp"

#include <cstring>
#include <format>
#include <string>
// clang-format off
#include <windows.h>
#include <wincred.h>
// clang-format on

namespace noctara::auth {

namespace {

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

class WinCredKeyring final : public IKeyring {
public:
    Result<std::optional<QByteArray>> lookup(const QString& key) override
    {
        const std::wstring target = targetNameFor(key);
        PCREDENTIALW cred = nullptr;
        if (::CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &cred) == 0) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_NOT_FOUND) {
                return std::nullopt;
            }
            return std::unexpected(credError(err));
        }
        std::optional<QByteArray> out;
        if (cred != nullptr) {
            if (cred->CredentialBlob != nullptr && cred->CredentialBlobSize > 0) {
                out = QByteArray(reinterpret_cast<const char*>(cred->CredentialBlob),
                                 static_cast<qsizetype>(cred->CredentialBlobSize));
            }
            ::CredFree(cred);
        }
        return out;
    }

    Result<void> store(const QString& key, const QString& label, const QByteArray& secret) override
    {
        if (secret.size() > static_cast<qsizetype>(CRED_MAX_CREDENTIAL_BLOB_SIZE)) {
            return fail(ErrorCode::Unsupported, "credential manager: secret exceeds Windows blob size limit");
        }
        std::wstring target = targetNameFor(key);
        std::wstring comment = label.isEmpty() ? target : label.toStdWString();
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

        if (::CredWriteW(&cred, 0) == 0) {
            return std::unexpected(credError(::GetLastError()));
        }
        return {};
    }

    Result<void> clear(const QString& key) override
    {
        const std::wstring target = targetNameFor(key);
        if (::CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0) == 0) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_NOT_FOUND) {
                return std::unexpected(credError(err));
            }
        }
        return {};
    }
};

}  // namespace

std::unique_ptr<IKeyring> makeSecretServiceKeyring()
{
    return std::make_unique<WinCredKeyring>();
}

}  // namespace noctara::auth
