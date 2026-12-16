// SecretServiceStore's tiers (keyring → encrypted file → memory) against a fake keyring: fallback, recovery in a
// later session, removal from every tier, and a sign-out racing a slow keyring write.
#include "TestUtil.hpp"

#include "auth/EncryptedFileSecretStore.hpp"
#include "auth/SecretStore.hpp"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QTemporaryDir>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#ifndef _WIN32
#include <unistd.h>
#endif

using namespace noctara;

namespace {

// Shared between the test (main thread) and the store's worker thread.
struct KeyringState {
    std::mutex mutex;
    std::condition_variable released;
    QHash<QString, QByteArray> entries;
    bool failLookup = false;
    bool failStore = false;
    bool failClear = false;
    bool holdStores = false;    // store() waits until the test releases it
    bool holdUnlocks = false;   // unlock() waits until the test releases it
    bool locked = false;        // the collection is locked: lookups answer "not found", writes are refused
    bool refuseUnlock = false;  // the user dismissed the desktop's unlock prompt
    int lookups = 0;
    int unlocks = 0;
    int clears = 0;

    void release()
    {
        const std::scoped_lock lock(mutex);
        holdStores = false;
        holdUnlocks = false;
        released.notify_all();
    }
    std::optional<QByteArray> entry(const QString& key)
    {
        const std::scoped_lock lock(mutex);
        return entries.contains(key) ? std::optional(entries.value(key)) : std::nullopt;
    }
};

class FakeKeyring final : public auth::IKeyring {
public:
    explicit FakeKeyring(std::shared_ptr<KeyringState> state)
        : m_state(std::move(state))
    {
    }

    Result<std::optional<QByteArray>> lookup(const QString& key) override
    {
        const std::scoped_lock lock(m_state->mutex);
        ++m_state->lookups;
        if (m_state->failLookup) {
            return fail(ErrorCode::Unsupported, "fake keyring: unavailable");
        }
        // A locked collection hides its items: libsecret answers "no such secret", not an error.
        if (m_state->locked) {
            return std::nullopt;
        }
        return m_state->entries.contains(key) ? std::optional(m_state->entries.value(key)) : std::nullopt;
    }

    [[nodiscard]] bool locked() override
    {
        const std::scoped_lock lock(m_state->mutex);
        return m_state->locked;
    }

    [[nodiscard]] bool unlock() override
    {
        std::unique_lock lock(m_state->mutex);
        ++m_state->unlocks;
        m_state->released.wait(lock, [&] { return !m_state->holdUnlocks; });
        if (m_state->refuseUnlock) {
            return false;
        }
        m_state->locked = false;
        return true;
    }

    Result<void> store(const QString& key, const QString& /*label*/, const QByteArray& secret) override
    {
        std::unique_lock lock(m_state->mutex);
        m_state->released.wait(lock, [&] { return !m_state->holdStores; });
        if (m_state->failStore) {
            return fail(ErrorCode::Unsupported, "fake keyring: store refused");
        }
        m_state->entries.insert(key, secret);
        return {};
    }

    Result<void> clear(const QString& key) override
    {
        const std::scoped_lock lock(m_state->mutex);
        ++m_state->clears;
        if (m_state->failClear) {
            return fail(ErrorCode::Unsupported, "fake keyring: clear refused");
        }
        m_state->entries.remove(key);
        return {};
    }

private:
    std::shared_ptr<KeyringState> m_state;
};

const QString kKey = QStringLiteral("soundcloud.oauth_token");

template <class Store> void write(Store& store, const QByteArray& value)
{
    QObject context;
    auto done = std::make_shared<bool>(false);
    store.write(kKey, QStringLiteral("Fixture"), value, &context, [done](const Result<void>&) { *done = true; });
    REQUIRE(test::waitUntil([&] { return *done; }));
}

template <class Store> std::optional<QByteArray> read(Store& store)
{
    QObject context;
    auto out = std::make_shared<std::optional<std::optional<QByteArray>>>();
    store.read(kKey, &context,
               [out](Result<std::optional<QByteArray>> value) { out->emplace(value ? *value : std::nullopt); });
    REQUIRE(test::waitUntil([&] { return out->has_value(); }));
    return **out;
}

template <class Store> void remove(Store& store)
{
    QObject context;
    auto done = std::make_shared<bool>(false);
    store.remove(kKey, &context, [done](const Result<void>&) { *done = true; });
    REQUIRE(test::waitUntil([&] { return *done; }));
}

// Waits for the store's queued clean-ups (removals from lower tiers) to settle.
void settle()
{
    test::waitUntil([] { return false; }, 100);
}

}  // namespace

TEST_SUITE("auth.secret-chain")
{
    TEST_CASE("a working keyring holds the secret and nothing is left in the fallbacks")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        write(store, "token-1");
        settle();
        CHECK(keyring->entry(kKey) == QByteArray("token-1"));
        CHECK(read(store) == QByteArray("token-1"));
        CHECK(store.keyringBacked());
        auth::EncryptedFileSecretStore file(directory.path());
        CHECK_FALSE(read(file).has_value());
    }

    TEST_CASE("a secret saved while the keyring failed is found once the keyring works again")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        {
            keyring->failStore = true;
            auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
            write(store, "file-token");
            CHECK_FALSE(store.keyringBacked());
            CHECK(store.persistent());
        }
        keyring->failStore = false;
        auth::SecretServiceStore nextSession(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK(read(nextSession) == QByteArray("file-token"));  // keyring miss falls through to the file
        CHECK(nextSession.keyringBacked());

        // The next save goes to the keyring and removes the file copy, which can no longer shadow it.
        write(nextSession, "keyring-token");
        settle();
        CHECK(keyring->entry(kKey) == QByteArray("keyring-token"));
        auth::EncryptedFileSecretStore file(directory.path());
        CHECK_FALSE(read(file).has_value());
    }

    TEST_CASE("remove clears every tier, the keyring included after it failed this session")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "from-an-earlier-session");
        keyring->failLookup = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK_FALSE(read(store).has_value());
        REQUIRE_FALSE(store.keyringBacked());
        write(store, "file-token");  // goes to the file now

        remove(store);
        settle();
        CHECK(keyring->clears == 1);
        CHECK_FALSE(keyring->entry(kKey).has_value());
        auth::EncryptedFileSecretStore file(directory.path());
        CHECK_FALSE(read(file).has_value());
        CHECK_FALSE(read(store).has_value());
    }

    TEST_CASE("remove reports a keyring failure after an earlier lookup failed")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "from-an-earlier-session");
        keyring->failLookup = true;
        keyring->failClear = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK_FALSE(read(store).has_value());
        REQUIRE_FALSE(store.keyringBacked());

        QObject context;
        std::optional<Result<void>> removed;
        store.remove(kKey, &context, [&](const Result<void>& result) { removed = result; });
        REQUIRE(test::waitUntil([&] { return removed.has_value(); }));
        REQUIRE_FALSE(*removed);
        CHECK(removed->error().code == ErrorCode::Unsupported);
        CHECK(keyring->entry(kKey) == QByteArray("from-an-earlier-session"));
    }

    TEST_CASE("a removal while a keyring write is pending is not undone by its fallback")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->holdStores = true;
        keyring->failStore = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());

        QObject context;
        auto written = std::make_shared<bool>(false);
        store.write(kKey, QStringLiteral("Fixture"), "late-token", &context,
                    [written](const Result<void>&) { *written = true; });
        auto removed = std::make_shared<bool>(false);
        store.remove(kKey, &context, [removed](const Result<void>&) { *removed = true; });
        keyring->release();  // the keyring now refuses the write; it must not land in the file
        REQUIRE(test::waitUntil([&] { return *written && *removed; }));
        settle();

        CHECK_FALSE(read(store).has_value());
        auth::EncryptedFileSecretStore file(directory.path());
        CHECK_FALSE(read(file).has_value());
    }

    TEST_CASE("a newer secret kept in memory after a failed file write is not shadowed by the older file")
    {
#ifdef _WIN32
        MESSAGE("POSIX chmod directory permissions do not apply on Windows; skipped");
        return;
#else
        if (::geteuid() == 0) {
            MESSAGE("permissions do not apply to root; skipped");
            return;
        }
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->failStore = true;
        keyring->failLookup = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        write(store, "old-token");  // goes to the file
        settle();

        const auto writable = QFile::permissions(directory.path());
        REQUIRE(QFile::setPermissions(directory.path(), QFile::ReadOwner | QFile::ExeOwner));
        write(store, "new-token");  // the file write fails: kept in memory
        settle();
        CHECK(read(store) == QByteArray("new-token"));
        REQUIRE(QFile::setPermissions(directory.path(), writable));
#endif
    }

    TEST_CASE("a failed file write removes the older file copy so it does not come back next session")
    {
#ifdef _WIN32
        MESSAGE("POSIX chmod file permissions do not apply on Windows; skipped");
        return;
#else
        if (::geteuid() == 0) {
            MESSAGE("permissions do not apply to root; skipped");
            return;
        }
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->failStore = true;
        keyring->failLookup = true;
        {
            auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
            write(store, "old-token");  // goes to the file
            settle();

            // An unreadable master key makes the next file write fail while the old file can still be unlinked.
            const QString masterKey = directory.path() + QStringLiteral("/master.key");
            const auto readable = QFile::permissions(masterKey);
            REQUIRE(QFile::setPermissions(masterKey, QFileDevice::Permissions{}));
            write(store, "new-token");
            settle();
            CHECK_FALSE(store.persistent());
            CHECK(read(store) == QByteArray("new-token"));
            REQUIRE(QFile::setPermissions(masterKey, readable));
        }
        auth::SecretServiceStore nextSession(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK_FALSE(read(nextSession).has_value());  // forgotten, as the user was told; never the replaced one
#endif
    }

    TEST_CASE("without any persistent tier the secret lives in memory only")
    {
        auto keyring = std::make_shared<KeyringState>();
        keyring->failStore = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), QString{});
        write(store, "memory-token");
        CHECK_FALSE(store.persistent());
        CHECK(read(store) == QByteArray("memory-token"));
    }

    // Reported by the owner and a friend on GNOME: after a reboot the session and the proxy credentials are gone.
    // A desktop keyring starts locked on a new session, and a locked collection answers a lookup with "no such
    // secret" rather than an error. The store used to take that answer at face value, so a saved session looked
    // like one that was never saved, and the next write demoted every secret to the local file.
    TEST_CASE("a locked keyring is reported as locked, not as a missing secret")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "saved-token");

        // The next launch: the keyring is there and holds the token, but it is locked.
        keyring->locked = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK_FALSE(read(store).has_value());  // nothing readable yet: no encrypted copy exists either
        CHECK(store.keyringBacked());          // still the keyring's secret, not a promotion to the file
        CHECK(store.keyringLocked());
        CHECK(store.persistent());
    }

    TEST_CASE("unlocking the keyring makes the saved secret readable again")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "saved-token");
        keyring->locked = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK_FALSE(read(store).has_value());
        REQUIRE(store.keyringLocked());

        QObject context;
        std::optional<bool> unlocked;
        store.unlock(&context, [&unlocked](const bool result) { unlocked = result; });
        REQUIRE(test::waitUntil([&] { return unlocked.has_value(); }));
        CHECK(*unlocked);
        CHECK_FALSE(store.keyringLocked());
        CHECK(read(store) == QByteArray("saved-token"));  // the session is back without signing in again
    }

    TEST_CASE("a newer secret from the encrypted file replaces the keyring's older copy")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->failStore = true;
        keyring->failLookup = true;
        {
            auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
            write(store, "new-token");  // the keyring was down: this one goes to the encrypted file
        }

        // A later session: the keyring is back, but it still holds the older value.
        keyring->failStore = false;
        keyring->failLookup = false;
        keyring->entries.insert(kKey, "old-token");
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK(read(store) == QByteArray("new-token"));
        settle();
        CHECK(keyring->entry(kKey) == QByteArray("new-token"));
        CHECK(QDir(directory.path()).entryList({QStringLiteral("*.secret")}).isEmpty());  // moved back, no shadow copy
    }

    // Reported: on GNOME the token and proxy credentials were lost after a reboot even though the unlock prompt
    // was answered. The startup read now unlocks once and reads again, so signing in again is not needed.
    TEST_CASE("a startup read unlocks the keyring and returns the saved secret")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "saved-token");
        keyring->locked = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());

        QObject context;
        std::optional<Result<std::optional<QByteArray>>> result;
        std::optional<bool> refused;
        store.readAtStartup(kKey, &context, [&](Result<std::optional<QByteArray>> secret, bool unlockRefused) {
            result = std::move(secret);
            refused = unlockRefused;
        });
        REQUIRE(test::waitUntil([&] { return result.has_value() && refused.has_value(); }));
        CHECK_FALSE(*refused);
        REQUIRE(*result);
        CHECK(**result == QByteArray("saved-token"));
        CHECK_FALSE(store.keyringLocked());
    }

    TEST_CASE("a dismissed unlock prompt is reported so the navigation badge stays")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "saved-token");
        keyring->locked = true;
        keyring->refuseUnlock = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());

        QObject context;
        std::optional<bool> refused;
        store.readAtStartup(kKey, &context,
                            [&](Result<std::optional<QByteArray>>, bool unlockRefused) { refused = unlockRefused; });
        REQUIRE(test::waitUntil([&] { return refused.has_value(); }));
        CHECK(*refused);
        CHECK(store.keyringLocked());
    }

    TEST_CASE("a save while the keyring is locked goes to the local store instead of blocking on a prompt")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->locked = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());

        // Writing to a locked collection would raise an unlock prompt and wait for it forever on a headless session.
        write(store, "new-token");
        settle();
        CHECK(read(store) == QByteArray("new-token"));
        CHECK_FALSE(keyring->entry(kKey).has_value());
        CHECK(store.keyringBacked());  // locked, not absent: unlocking must restore keyring use
        CHECK(store.keyringLocked());
        CHECK(store.persistent());  // the encrypted file holds it, so it survives a quit
    }

    TEST_CASE("readAtStartup does not re-read an already unlocked keyring")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "saved-token");
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());

        QObject context;
        std::optional<Result<std::optional<QByteArray>>> result;
        store.readAtStartup(kKey, &context,
                            [&](Result<std::optional<QByteArray>> secret, bool) { result = std::move(secret); });
        REQUIRE(test::waitUntil([&] { return result.has_value(); }));
        REQUIRE(*result);
        CHECK(**result == QByteArray("saved-token"));
        CHECK(keyring->lookups == 1);
    }

    TEST_CASE("destroying the first startup caller mid-unlock still wakes concurrent readers and notifies listeners")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "saved-token");
        keyring->entries.insert(QStringLiteral("second.key"), "second-token");
        keyring->locked = true;
        keyring->holdUnlocks = true;
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());

        QObject listenerContext;
        std::vector<bool> lockEvents;
        store.onLockStateChanged(&listenerContext, [&](bool locked) { lockEvents.push_back(locked); });

        auto first = std::make_unique<QObject>();
        QObject second;
        std::optional<Result<std::optional<QByteArray>>> secondResult;
        store.readAtStartup(kKey, first.get(), [](Result<std::optional<QByteArray>>, bool) {});
        store.readAtStartup(QStringLiteral("second.key"), &second,
                            [&](Result<std::optional<QByteArray>> secret, bool) { secondResult = std::move(secret); });
        REQUIRE(test::waitUntil([&] {
            const std::scoped_lock lock(keyring->mutex);
            return keyring->unlocks == 1;
        }));
        first.reset();  // destroyed while the unlock prompt is still up
        keyring->release();
        REQUIRE(test::waitUntil([&] { return secondResult.has_value(); }));
        REQUIRE(*secondResult);
        CHECK(**secondResult == QByteArray("second-token"));
        CHECK_FALSE(store.keyringLocked());
        CHECK(keyring->unlocks == 1);
        REQUIRE_FALSE(lockEvents.empty());
        CHECK_FALSE(lockEvents.back());
    }

    TEST_CASE("a keyring that is not locked is not reported as locked")
    {
        QTemporaryDir directory;
        auto keyring = std::make_shared<KeyringState>();
        keyring->entries.insert(kKey, "saved-token");
        auth::SecretServiceStore store(std::make_unique<FakeKeyring>(keyring), directory.path());
        CHECK(read(store) == QByteArray("saved-token"));
        CHECK_FALSE(store.keyringLocked());
    }
}
