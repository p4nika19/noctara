#include "auth/SecretStore.hpp"

#include <libsecret/secret.h>

namespace noctara::auth {

namespace {

const SecretSchema* schema()
{
    static const SecretSchema instance = [] {
        SecretSchema value{};
        value.name = "io.noctara.Secret";
        value.flags = SECRET_SCHEMA_NONE;
        value.attributes[0] = {"key", SECRET_SCHEMA_ATTRIBUTE_STRING};
        return value;
    }();
    return &instance;
}

// Takes ownership of a GError and turns it into an error code; nullopt when there was none.
std::optional<Error> takeError(GError* error)
{
    if (error == nullptr) {
        return std::nullopt;
    }
    Error out{ErrorCode::Unsupported, std::string("secret service: ") + error->message};
    g_error_free(error);
    return out;
}

class SecretServiceKeyring final : public IKeyring {
public:
    SecretServiceKeyring() = default;
    ~SecretServiceKeyring() override
    {
        if (m_cancellable != nullptr) {
            g_object_unref(m_cancellable);
            m_cancellable = nullptr;
        }
    }
    SecretServiceKeyring(const SecretServiceKeyring&) = delete;
    SecretServiceKeyring& operator=(const SecretServiceKeyring&) = delete;
    SecretServiceKeyring(SecretServiceKeyring&&) = delete;
    SecretServiceKeyring& operator=(SecretServiceKeyring&&) = delete;

    Result<std::optional<QByteArray>> lookup(const QString& key) override
    {
        const QByteArray id = key.toUtf8();
        GError* error = nullptr;
        GCancellable* cancel = cancellable();
        gchar* value = secret_password_lookup_sync(schema(), cancel, &error, "key", id.constData(), nullptr);
        if (auto failure = takeError(error)) {
            return std::unexpected(*failure);
        }
        if (value == nullptr) {
            return std::nullopt;
        }
        QByteArray secret(value);
        secret_password_free(value);  // wipes the memory
        return secret;
    }

    Result<void> store(const QString& key, const QString& label, const QByteArray& secret) override
    {
        const QByteArray id = key.toUtf8();
        const QByteArray title = label.toUtf8();
        GError* error = nullptr;
        secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, title.constData(), secret.constData(),
                                   cancellable(), &error, "key", id.constData(), nullptr);
        if (auto failure = takeError(error)) {
            return std::unexpected(*failure);
        }
        return {};
    }

    Result<void> clear(const QString& key) override
    {
        const QByteArray id = key.toUtf8();
        GError* error = nullptr;
        secret_password_clear_sync(schema(), cancellable(), &error, "key", id.constData(), nullptr);
        if (auto failure = takeError(error)) {
            return std::unexpected(*failure);
        }
        return {};
    }

    // A locked collection makes a lookup answer "no such secret" instead of failing, which is indistinguishable from
    // an account that never saved a session. Asking the collection costs a cheap local property read and needs no
    // prompt, so the answer can be told apart. Deliberately does not unlock: only an explicit user request may
    // raise a password dialog, and this runs while the app is still starting.
    [[nodiscard]] bool locked() override
    {
        GError* error = nullptr;
        SecretService* service = secret_service_get_sync(SECRET_SERVICE_NONE, cancellable(), &error);
        if (takeError(error) || service == nullptr) {
            return false;  // no Secret Service: the store reports that separately
        }
        SecretCollection* collection = secret_collection_for_alias_sync(service, SECRET_COLLECTION_DEFAULT,
                                                                        SecretCollectionFlags{}, cancellable(), &error);
        const bool isLocked = !takeError(error) && collection != nullptr && secret_collection_get_locked(collection);
        if (collection != nullptr) {
            g_object_unref(collection);
        }
        g_object_unref(service);
        return isLocked;
    }

    void cancel() override { g_cancellable_cancel(m_cancellable); }

    // Shows the desktop's unlock prompt (gcr-prompter under GNOME, the wallet dialog on Plasma). Only an explicit
    // user request may reach this: it blocks until the user answers or dismisses the dialog.
    [[nodiscard]] bool unlock() override
    {
        GError* error = nullptr;
        SecretService* service = secret_service_get_sync(SECRET_SERVICE_OPEN_SESSION, cancellable(), &error);
        if (takeError(error) || service == nullptr) {
            return false;
        }
        SecretCollection* collection = secret_collection_for_alias_sync(service, SECRET_COLLECTION_DEFAULT,
                                                                        SecretCollectionFlags{}, cancellable(), &error);
        bool unlocked = false;
        if (takeError(error) == std::nullopt && collection != nullptr) {
            GList* objects = g_list_append(nullptr, collection);
            GList* done = nullptr;
            const gint count = secret_service_unlock_sync(service, objects, cancellable(), &done, &error);
            (void)takeError(error);
            unlocked = count > 0 && secret_collection_get_locked(collection) == FALSE;
            if (done != nullptr) {
                g_list_free_full(done, g_object_unref);
            }
            g_list_free(objects);  // not owned: the collection is released below
            g_object_unref(collection);
        }
        g_object_unref(service);
        return unlocked;
    }

private:
    // Always pass m_cancellable — even once cancelled, so queued calls return G_IO_ERROR_CANCELLED immediately
    // instead of running uncancellable during shutdown.
    GCancellable* cancellable() const { return m_cancellable; }

    // Created with the keyring and never reset: a cancelled lookup answers Cancelled instead of blocking, which is
    // what lets Noctara quit while the desktop waits for an unlock prompt nobody will answer.
    GCancellable* m_cancellable = g_cancellable_new();
};

}  // namespace

std::unique_ptr<IKeyring> makeSecretServiceKeyring(const QString& /*fallbackDirectory*/)
{
    return std::make_unique<SecretServiceKeyring>();
}

}  // namespace noctara::auth
