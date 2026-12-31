#include "auth/SecretStore.hpp"

#include <Foundation/Foundation.h>
#include <Security/Security.h>
#include <format>

namespace noctara::auth {

namespace {

NSString* const kKeychainService = @"io.noctara.Secret";

Error keychainError(OSStatus status)
{
    @autoreleasepool {
        std::string message = std::format("keychain: OSStatus {}", static_cast<int>(status));
        if (CFStringRef cfMsg = SecCopyErrorMessageString(status, nullptr)) {
            NSString* nsMsg = (__bridge_transfer NSString*)cfMsg;
            message = std::format("keychain: {} ({})", nsMsg.UTF8String, static_cast<int>(status));
        }
        const ErrorCode code =
            (status == errSecAuthFailed || status == errSecInteractionNotAllowed || status == errSecUserCanceled)
                ? ErrorCode::PermissionDenied
                : ErrorCode::Unsupported;
        return Error{code, std::move(message)};
    }
}

class KeychainKeyring final : public IKeyring {
public:
    Result<std::optional<QByteArray>> lookup(const QString& key) override
    {
        @autoreleasepool {
            NSDictionary* query = @{
                (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
                (__bridge id)kSecAttrService : kKeychainService,
                (__bridge id)kSecAttrAccount : key.toNSString(),
                (__bridge id)kSecReturnData : @YES,
                (__bridge id)kSecMatchLimit : (__bridge id)kSecMatchLimitOne,
            };
            CFTypeRef result = nullptr;
            const OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &result);
            if (status == errSecItemNotFound) {
                return std::nullopt;
            }
            if (status != errSecSuccess) {
                return std::unexpected(keychainError(status));
            }
            NSData* data = (__bridge_transfer NSData*)result;
            if (data == nullptr || data.length == 0) {
                return std::nullopt;
            }
            return QByteArray(static_cast<const char*>(data.bytes), static_cast<qsizetype>(data.length));
        }
    }

    Result<void> store(const QString& key, const QString& label, const QByteArray& secret) override
    {
        @autoreleasepool {
            NSData* data = [NSData dataWithBytes:secret.constData() length:static_cast<NSUInteger>(secret.size())];
            NSString* account = key.toNSString();
            NSString* title = label.isEmpty() ? account : label.toNSString();

            NSDictionary* query = @{
                (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
                (__bridge id)kSecAttrService : kKeychainService,
                (__bridge id)kSecAttrAccount : account,
            };
            NSDictionary* update = @{
                (__bridge id)kSecValueData : data,
                (__bridge id)kSecAttrLabel : title,
            };
            OSStatus status = SecItemUpdate((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)update);
            if (status == errSecItemNotFound) {
                NSDictionary* item = @{
                    (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
                    (__bridge id)kSecAttrService : kKeychainService,
                    (__bridge id)kSecAttrAccount : account,
                    (__bridge id)kSecAttrLabel : title,
                    (__bridge id)kSecValueData : data,
                    (__bridge id)kSecAttrAccessible : (__bridge id)kSecAttrAccessibleAfterFirstUnlock,
                };
                status = SecItemAdd((__bridge CFDictionaryRef)item, nullptr);
            }
            if (status != errSecSuccess) {
                return std::unexpected(keychainError(status));
            }
            return {};
        }
    }

    Result<void> clear(const QString& key) override
    {
        @autoreleasepool {
            NSDictionary* query = @{
                (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
                (__bridge id)kSecAttrService : kKeychainService,
                (__bridge id)kSecAttrAccount : key.toNSString(),
            };
            const OSStatus status = SecItemDelete((__bridge CFDictionaryRef)query);
            if (status != errSecSuccess && status != errSecItemNotFound) {
                return std::unexpected(keychainError(status));
            }
            return {};
        }
    }
};

}  // namespace

std::unique_ptr<IKeyring> makeSecretServiceKeyring(const QString& /*fallbackDirectory*/)
{
    return std::make_unique<KeychainKeyring>();
}

}  // namespace noctara::auth
