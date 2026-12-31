#include "auth/BrowserCookiePlatform.hpp"
#include "auth/SecureBytes.hpp"
#include "auth/Token.hpp"
#include "core/FileIo.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFuture>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QSet>
#include <QTemporaryDir>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <openssl/evp.h>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#ifdef _WIN32
#include <io.h>
#else
#include <cerrno>
#include <unistd.h>
#endif

namespace noctara::auth {

namespace {

struct SqliteCloser {
    void operator()(sqlite3* database) const { sqlite3_close_v2(database); }
};
struct StatementCloser {
    void operator()(sqlite3_stmt* statement) const { sqlite3_finalize(statement); }
};
struct CipherContextCloser {
    void operator()(EVP_CIPHER_CTX* context) const { EVP_CIPHER_CTX_free(context); }
};
using Database = std::unique_ptr<sqlite3, SqliteCloser>;
using Statement = std::unique_ptr<sqlite3_stmt, StatementCloser>;
using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, CipherContextCloser>;

// Chromium's os_crypt: PBKDF2-HMAC-SHA1 with salt "saltysalt", then AES-128-CBC with an IV of 16 spaces.
// Linux uses 1 iteration ("v10" = "peanuts", "v11" = keyring Safe Storage password).
// macOS uses 1003 iterations ("v10" = Keychain Safe Storage password, falling back to "peanuts" / empty).
#ifdef Q_OS_MACOS
constexpr int kChromiumPbkdf2Iterations = 1003;
#else
constexpr int kChromiumPbkdf2Iterations = 1;
#endif
constexpr QByteArrayView kChromiumV10Password("peanuts");
// Since cookie database version 24 (Chromium 130) the plaintext starts with SHA-256(host_key), binding each value
// to its domain.
constexpr int kChromiumDomainHashVersion = 24;
constexpr qsizetype kDomainHashSize = 32;
constexpr qsizetype kAesBlockSize = 16;
constexpr qsizetype kVersionPrefixSize = 3;

QString absolutePath(const QString& path)
{
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

QString chromiumDatabase(const QString& profileDirectory)
{
    const QString network = profileDirectory + QStringLiteral("/Network/Cookies");
    return QFileInfo::exists(network) ? network : profileDirectory + QStringLiteral("/Cookies");
}

// profiles.ini as Firefox's own INI parser reads it: [section] headers and key=value lines split at the first '='.
// QSettings is not used because it turns unquoted values with commas (Path=abcd.Work, Home) into lists and applies
// quote and escape rules Firefox does not write.
QHash<QString, QHash<QString, QString>> readProfilesIni(const QString& path)
{
    QHash<QString, QHash<QString, QString>> sections;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return sections;
    }
    QString section;
    for (const QByteArray& rawLine : file.readAll().split('\n')) {
        const QString line = QString::fromUtf8(rawLine).trimmed();
        if (line.isEmpty() || line.startsWith(u';') || line.startsWith(u'#')) {
            continue;
        }
        if (line.startsWith(u'[')) {
            const qsizetype end = line.indexOf(u']');
            section = end > 0 ? line.mid(1, end - 1).trimmed() : QString();
            continue;
        }
        const qsizetype equals = line.indexOf(u'=');
        if (section.isEmpty() || equals <= 0) {
            continue;
        }
        sections[section].insert(line.left(equals).trimmed(), line.mid(equals + 1).trimmed());
    }
    return sections;
}

// Copies a live browser database file using delete-sharing on Windows so an open browser (e.g. Firefox SQLite WAL)
// does not block snapshot creation with ERROR_SHARING_VIOLATION.
Result<void> copyFileShared(const QString& source, const QString& target)
{
    const UniqueFd in = openFileReadOnly(source);
    if (!in) {
        const int err = errno;
#ifdef _WIN32
        if (err == EBUSY) {
            return fail(ErrorCode::BrowserFileLocked,
                        "Browser holds an exclusive lock on its cookie database while running");
        }
#endif
        return fail(errorCodeFromErrno(err),
                    std::format("Could not open browser cookie file: {}", std::generic_category().message(err)));
    }
    QFile out(target);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return fail(ErrorCode::IoError,
                    std::format("Could not create cookie snapshot file: {}", out.errorString().toStdString()));
    }
    (void)out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    std::array<char, 65536> buffer{};
    while (true) {
#ifdef _WIN32
        const int got = ::_read(in.get(), buffer.data(), static_cast<unsigned int>(buffer.size()));
        if (got < 0) {
            const int err = errno;
            out.close();
            QFile::remove(target);
            return fail(errorCodeFromErrno(err),
                        std::format("Could not read browser cookie file: {}", std::generic_category().message(err)));
        }
#else
        const ssize_t got = ::read(in.get(), buffer.data(), buffer.size());
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            out.close();
            QFile::remove(target);
            return fail(errorCodeFromErrno(err),
                        std::format("Could not read browser cookie file: {}", std::generic_category().message(err)));
        }
#endif
        if (got == 0) {
            break;
        }
        if (out.write(buffer.data(), static_cast<qint64>(got)) != static_cast<qint64>(got)) {
            const std::string detail = out.errorString().toStdString();
            out.close();
            QFile::remove(target);
            return fail(ErrorCode::IoError, "Could not write cookie snapshot file: " + detail);
        }
    }
    if (!out.flush()) {
        const std::string detail = out.errorString().toStdString();
        out.close();
        QFile::remove(target);
        return fail(ErrorCode::IoError, "Could not flush cookie snapshot file: " + detail);
    }
    return {};
}

class CookieSnapshot {
public:
    explicit CookieSnapshot(const QString& source)
    {
        if (!QFileInfo::exists(source)) {
            m_result = fail(ErrorCode::NotFound, "Browser cookie database does not exist");
            return;
        }
        if (!m_directory.isValid()) {
            m_result = fail(ErrorCode::IoError, "Could not create a private cookie snapshot directory");
            return;
        }
        m_path = m_directory.filePath(QStringLiteral("cookies.sqlite"));
        if (Result<void> copied = copyFileShared(source, m_path); !copied) {
            m_result = std::unexpected(blockedByOs(copied.error()));
            return;
        }
        // Copy only persistent WAL / rollback journals (never -shm, which holds live process-local mmap state and is
        // rebuilt cleanly by SQLite when opening our private temporary copy).
        for (const char* suffix : {"-wal", "-journal"}) {
            const QString sidecar = source + QString::fromLatin1(suffix);
            if (!QFileInfo::exists(sidecar)) {
                continue;
            }
            if (Result<void> copied = copyFileShared(sidecar, m_path + QString::fromLatin1(suffix)); !copied) {
                if (copied.error().code == ErrorCode::NotFound || !QFileInfo::exists(sidecar)) {
                    continue;  // transient journal checkpointed and removed by the running browser
                }
                m_result = std::unexpected(blockedByOs(copied.error()));
                return;
            }
        }
    }

    [[nodiscard]] const Result<void>& result() const { return m_result; }
    [[nodiscard]] const QString& path() const { return m_path; }

private:
    // Reading another app's files fails with EPERM/EACCES when the OS privacy layer blocks it (on macOS, Chrome's
    // profile needs Full Disk Access). Report that separately: it is not the keyring/Keychain step failing.
    static Error blockedByOs(Error error)
    {
        if (error.code == ErrorCode::PermissionDenied) {
            error.code = ErrorCode::BrowserDataBlocked;
        }
        return error;
    }

    // The copy holds every site's cookies: keep it on the per-user tmpfs ($XDG_RUNTIME_DIR, mode 0700) when there
    // is one, so it never reaches a disk.
    static QString snapshotTemplate()
    {
        const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
        const QString base = !runtime.isEmpty() && QFileInfo(runtime).isDir() ? runtime : QDir::tempPath();
        return base + QStringLiteral("/noctara-cookies-XXXXXX");
    }

    QTemporaryDir m_directory{snapshotTemplate()};
    QString m_path;
    Result<void> m_result;
};

// Opens our private temporary copy (never the browser's live file) read-write so SQLite can cleanly recover a hot
// rollback -journal or rebuild the -shm index for a copied -wal from a running browser (SQLITE_OPEN_READONLY fails
// with SQLITE_READONLY on hot journals or missing -shm files).
Result<Database> openSnapshot(const QString& path)
{
    sqlite3* rawDatabase = nullptr;
#ifdef _WIN32
    // SQLite always interprets filenames as UTF-8 on Windows; QFile::encodeName() uses the system ANSI code page
    // (e.g. CP1251), which corrupts non-ASCII Windows user profile paths (C:\Users\<Cyrillic>\...).
    const QByteArray native = path.toUtf8();
#else
    const QByteArray native = QFile::encodeName(path);
#endif
    int rc = sqlite3_open_v2(native.constData(), &rawDatabase, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        if (rawDatabase != nullptr) {
            sqlite3_close_v2(rawDatabase);
            rawDatabase = nullptr;
        }
        rc = sqlite3_open_v2(native.constData(), &rawDatabase, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr);
    }
    if (rc != SQLITE_OK) {
        const std::string detail = rawDatabase != nullptr ? sqlite3_errmsg(rawDatabase) : "sqlite open failed";
        if (rawDatabase != nullptr) {
            sqlite3_close_v2(rawDatabase);
        }
        return fail(ErrorCode::Corrupt, "Could not open copied cookie database: " + detail);
    }
    return Database(rawDatabase);
}

Result<Statement> prepare(sqlite3* database, const char* sql)
{
    sqlite3_stmt* rawStatement = nullptr;
    if (sqlite3_prepare_v2(database, sql, -1, &rawStatement, nullptr) != SQLITE_OK) {
        return fail(ErrorCode::ParseError,
                    std::string("Could not query copied cookie database: ") + sqlite3_errmsg(database));
    }
    return Statement(rawStatement);
}

QByteArray columnBytes(sqlite3_stmt* statement, int column)
{
    const auto* value = static_cast<const char*>(sqlite3_column_blob(statement, column));
    return {value, sqlite3_column_bytes(statement, column)};
}

// A query that stops with anything but SQLITE_DONE (a torn snapshot, a damaged page, an I/O error) did not see every
// row, so "no cookie found" would be a guess.
std::unexpected<Error> stepFailure(sqlite3* database)
{
    return fail(ErrorCode::Corrupt, std::string("Could not read copied cookie database: ") + sqlite3_errmsg(database));
}

Result<QByteArray> readFirefox(const QString& path)
{
    const CookieSnapshot snapshot(path);
    if (!snapshot.result()) {
        return std::unexpected(snapshot.result().error());
    }
    auto database = openSnapshot(snapshot.path());
    if (!database) {
        return std::unexpected(database.error());
    }
    auto selected =
        prepare(database->get(), "SELECT value, expiry FROM moz_cookies WHERE name='oauth_token' AND "
                                 "(host='soundcloud.com' OR host='.soundcloud.com' OR host LIKE '%.soundcloud.com') "
                                 "ORDER BY lastAccessed DESC");
    if (!selected) {
        return std::unexpected(selected.error());
    }
    // moz_cookies.expiry is in seconds; recent Firefox versions store milliseconds. No date in seconds reaches
    // 1e11 (the year 5138), so larger values are milliseconds.
    constexpr qint64 millisecondsThreshold = 100'000'000'000LL;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(selected->get())) == SQLITE_ROW) {
        qint64 expiry = sqlite3_column_int64(selected->get(), 1);
        if (expiry > millisecondsThreshold) {
            expiry /= 1000;
        }
        if (expiry > 0 && expiry <= now) {
            continue;
        }
        QByteArray token = columnBytes(selected->get(), 0);
        if (isPlausibleToken(token)) {
            return token;
        }
        wipe(token);
    }
    if (step != SQLITE_DONE) {
        return stepFailure(database->get());
    }
    return fail(ErrorCode::NotFound, "No usable SoundCloud OAuth cookie was found");
}

struct ChromiumKey {
    std::array<unsigned char, 16> bytes{};

    ChromiumKey() = default;
    ChromiumKey(const ChromiumKey&) = default;
    ChromiumKey(ChromiumKey&&) noexcept = default;
    ChromiumKey& operator=(const ChromiumKey&) = default;
    ChromiumKey& operator=(ChromiumKey&&) noexcept = default;
    ~ChromiumKey() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

std::optional<ChromiumKey> deriveChromiumKey(QByteArrayView password)
{
    if (password.size() > std::numeric_limits<int>::max()) {
        return std::nullopt;
    }
    ChromiumKey key;
    constexpr std::array<unsigned char, 9> salt{'s', 'a', 'l', 't', 'y', 's', 'a', 'l', 't'};
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), salt.data(),
                          static_cast<int>(salt.size()), kChromiumPbkdf2Iterations, EVP_sha1(),
                          static_cast<int>(key.bytes.size()), key.bytes.data()) != 1) {
        return std::nullopt;
    }
    return key;
}

std::optional<QByteArray> decryptAesCbc(QByteArrayView ciphertext, const ChromiumKey& key)
{
    if (ciphertext.isEmpty() || ciphertext.size() % kAesBlockSize != 0 ||
        ciphertext.size() > std::numeric_limits<int>::max() - EVP_MAX_BLOCK_LENGTH) {
        return std::nullopt;
    }
    const CipherContext context(EVP_CIPHER_CTX_new());
    if (!context) {
        return std::nullopt;
    }
    std::array<unsigned char, 16> iv{};
    iv.fill(' ');
    QByteArray output(ciphertext.size() + EVP_MAX_BLOCK_LENGTH, Qt::Uninitialized);
    int firstSize = 0;
    int finalSize = 0;
    const bool ok = EVP_DecryptInit_ex(context.get(), EVP_aes_128_cbc(), nullptr, key.bytes.data(), iv.data()) == 1 &&
                    EVP_DecryptUpdate(context.get(), reinterpret_cast<unsigned char*>(output.data()), &firstSize,
                                      reinterpret_cast<const unsigned char*>(ciphertext.data()),
                                      static_cast<int>(ciphertext.size())) == 1 &&
                    EVP_DecryptFinal_ex(context.get(), reinterpret_cast<unsigned char*>(output.data()) + firstSize,
                                        &finalSize) == 1;
    if (!ok) {
        wipe(output);
        return std::nullopt;
    }
    output.truncate(firstSize + finalSize);
    return output;
}

#ifdef Q_OS_WIN
struct ChromiumGcmKey {
    std::array<unsigned char, 32> bytes{};

    ChromiumGcmKey() = default;
    ChromiumGcmKey(const ChromiumGcmKey&) = default;
    ChromiumGcmKey(ChromiumGcmKey&&) noexcept = default;
    ChromiumGcmKey& operator=(const ChromiumGcmKey&) = default;
    ChromiumGcmKey& operator=(ChromiumGcmKey&&) noexcept = default;
    ~ChromiumGcmKey() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

std::optional<QByteArray> decryptAesGcm(QByteArrayView payload, const ChromiumGcmKey& key)
{
    constexpr qsizetype kNonceSize = 12;
    constexpr qsizetype kTagSize = 16;
    if (payload.size() <= kNonceSize + kTagSize ||
        payload.size() > std::numeric_limits<int>::max() - EVP_MAX_BLOCK_LENGTH) {
        return std::nullopt;
    }
    const CipherContext context(EVP_CIPHER_CTX_new());
    if (!context) {
        return std::nullopt;
    }
    const auto* nonce = reinterpret_cast<const unsigned char*>(payload.data());
    const qsizetype bodySize = payload.size() - kNonceSize - kTagSize;
    const auto* body = reinterpret_cast<const unsigned char*>(payload.data() + kNonceSize);
    std::array<unsigned char, kTagSize> tag{};
    std::memcpy(tag.data(), payload.data() + kNonceSize + bodySize, kTagSize);

    QByteArray output(bodySize, Qt::Uninitialized);
    int firstSize = 0;
    int finalSize = 0;
    const bool ok =
        EVP_DecryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kNonceSize), nullptr) == 1 &&
        EVP_DecryptInit_ex(context.get(), nullptr, nullptr, key.bytes.data(), nonce) == 1 &&
        EVP_DecryptUpdate(context.get(), reinterpret_cast<unsigned char*>(output.data()), &firstSize, body,
                          static_cast<int>(bodySize)) == 1 &&
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(kTagSize), tag.data()) == 1 &&
        EVP_DecryptFinal_ex(context.get(), reinterpret_cast<unsigned char*>(output.data()) + firstSize, &finalSize) ==
            1;
    if (!ok) {
        wipe(output);
        return std::nullopt;
    }
    output.truncate(firstSize + finalSize);
    return output;
}
#endif

std::optional<QByteArray> extractChromiumToken(QByteArray& plaintext, QByteArrayView host, int databaseVersion,
                                               bool authenticatedCipher = false)
{
    const WipeOnExit wipePlaintext(plaintext);
    QByteArrayView value(plaintext);
    if (databaseVersion >= kChromiumDomainHashVersion) {
        const QByteArray expected = QCryptographicHash::hash(host, QCryptographicHash::Sha256);
        if (value.size() >= kDomainHashSize && value.first(kDomainHashSize) == expected) {
            value = value.sliced(kDomainHashSize);
        } else if (!authenticatedCipher) {
            return std::nullopt;
        }
    }
    QByteArray token = value.toByteArray();
    if (!isPlausibleToken(token)) {
        wipe(token);
        return std::nullopt;
    }
    return token;
}

// The token in one encrypted value, or std::nullopt when `key` does not decrypt it. A wrong AES-CBC key still
// passes the padding check about once in 256 tries; the domain hash and the token check catch that.
std::optional<QByteArray> chromiumToken(QByteArrayView ciphertext, const ChromiumKey& key, QByteArrayView host,
                                        int databaseVersion)
{
    std::optional<QByteArray> plaintext = decryptAesCbc(ciphertext, key);
    if (!plaintext) {
        return std::nullopt;
    }
    return extractChromiumToken(*plaintext, host, databaseVersion);
}

#ifdef Q_OS_WIN
std::optional<QByteArray> chromiumGcmToken(QByteArrayView payload, const ChromiumGcmKey& key, QByteArrayView host,
                                           int databaseVersion)
{
    std::optional<QByteArray> plaintext = decryptAesGcm(payload, key);
    if (!plaintext) {
        return std::nullopt;
    }
    return extractChromiumToken(*plaintext, host, databaseVersion, /*authenticatedCipher=*/true);
}
#endif

int chromiumDatabaseVersion(sqlite3* database)
{
    sqlite3_stmt* rawStatement = nullptr;
    if (sqlite3_prepare_v2(database, "SELECT value FROM meta WHERE key='version'", -1, &rawStatement, nullptr) !=
        SQLITE_OK) {
        return 0;  // very old databases have no meta table
    }
    const Statement statement(rawStatement);
    return sqlite3_step(rawStatement) == SQLITE_ROW ? sqlite3_column_int(rawStatement, 0) : 0;
}

Result<QByteArray> readChromium(const BrowserProfile& profile, const ChromiumPasswordProvider& passwords)
{
    const CookieSnapshot snapshot(profile.databasePath);
    if (!snapshot.result()) {
        return std::unexpected(snapshot.result().error());
    }
    auto database = openSnapshot(snapshot.path());
    if (!database) {
        return std::unexpected(database.error());
    }
    const int version = chromiumDatabaseVersion(database->get());
    auto selected =
        prepare(database->get(), "SELECT host_key, value, encrypted_value, expires_utc FROM cookies WHERE "
                                 "name='oauth_token' AND (host_key='soundcloud.com' OR host_key='.soundcloud.com' OR "
                                 "host_key LIKE '%.soundcloud.com') ORDER BY last_access_utc DESC");
    if (!selected) {
        return std::unexpected(selected.error());
    }

    // A v10 value may also have been written with an empty password (Chromium falls back to one when its
    // secret store misbehaves), so the empty-password key is tried after the expected one.
    const std::optional<ChromiumKey> peanutsKey = deriveChromiumKey(kChromiumV10Password);
    const std::optional<ChromiumKey> emptyKey = deriveChromiumKey(QByteArrayView(""));
    std::optional<ChromiumKey> safeStorageKey;
#ifdef Q_OS_WIN
    std::optional<ChromiumGcmKey> safeStorageGcmKey;
#endif
    bool askedForSafeStorage = false;
    std::optional<Error> keyError;
    bool undecryptable = false;
    bool appBound = false;
    bool unsupported = false;

    const auto fetchSafeStorageKey = [&] -> const ChromiumKey* {
        if (!askedForSafeStorage) {
            askedForSafeStorage = true;
            Result<std::optional<QByteArray>> password =
                passwords ? passwords(profile) : Result<std::optional<QByteArray>>(std::nullopt);
            if (!password) {
                keyError = password.error();
            } else if (*password) {
#ifdef Q_OS_WIN
                if ((*password)->size() == 32) {
                    ChromiumGcmKey gcm;
                    std::memcpy(gcm.bytes.data(), (*password)->constData(), gcm.bytes.size());
                    safeStorageGcmKey = gcm;
                }
#endif
                safeStorageKey = deriveChromiumKey(**password);
                wipe(**password);
            }
        }
        return safeStorageKey ? &*safeStorageKey : nullptr;
    };

    constexpr qint64 chromeEpochOffset = 11644473600LL;
    const qint64 now = (QDateTime::currentSecsSinceEpoch() + chromeEpochOffset) * 1000000LL;
    sqlite3_stmt* statement = selected->get();
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(statement)) == SQLITE_ROW) {
        const qint64 expiry = sqlite3_column_int64(statement, 3);
        if (expiry > 0 && expiry <= now) {
            continue;
        }
        const QByteArray host = columnBytes(statement, 0);
        QByteArray encrypted = columnBytes(statement, 2);
        const WipeOnExit wipeEncrypted(encrypted);
        if (encrypted.isEmpty()) {
            // Values from before cookie encryption (or written with encryption disabled) are plain text.
            QByteArray plain = columnBytes(statement, 1);
            if (isPlausibleToken(plain)) {
                return plain;
            }
            wipe(plain);
            continue;
        }
        std::array<const ChromiumKey*, 3> candidates{nullptr, nullptr, nullptr};
        if (encrypted.startsWith("v10")) {
#ifdef Q_OS_MACOS
            // On macOS, Chromium encrypts v10 cookies with the Keychain Safe Storage password (1003 iterations),
            // falling back to "peanuts" when running with --use-mock-keychain.
            candidates = {fetchSafeStorageKey(), peanutsKey ? &*peanutsKey : nullptr, emptyKey ? &*emptyKey : nullptr};
#else
            candidates = {peanutsKey ? &*peanutsKey : nullptr, emptyKey ? &*emptyKey : nullptr, nullptr};
#endif
        } else if (encrypted.startsWith("v11")) {
            candidates = {fetchSafeStorageKey(), emptyKey ? &*emptyKey : nullptr, nullptr};
        } else if (encrypted.startsWith("v20")) {
            // Windows Chromium 127+ App-Bound Encryption: bound by OS Elevation Service strictly to the browser binary.
            appBound = true;
            continue;
        } else {
#ifdef Q_OS_WIN
            if (std::optional<QByteArray> legacy = detail::decryptLegacyPlatformCookie(encrypted)) {
                if (std::optional<QByteArray> token =
                        extractChromiumToken(*legacy, host, version, /*authenticatedCipher=*/true)) {
                    return std::move(*token);
                }
            }
#endif
            unsupported = true;  // keep scanning: a later row may still hold a readable value
            continue;
        }
        const QByteArrayView ciphertext = QByteArrayView(encrypted).sliced(kVersionPrefixSize);
#ifdef Q_OS_WIN
        // On Windows, Chromium encrypts v10/v11 cookies with AES-256-GCM using the 32-byte DPAPI key from Local State.
        (void)fetchSafeStorageKey();
        if (safeStorageGcmKey) {
            if (std::optional<QByteArray> token = chromiumGcmToken(ciphertext, *safeStorageGcmKey, host, version)) {
                return std::move(*token);
            }
        }
#endif
        for (const ChromiumKey* key : candidates) {
            if (key == nullptr) {
                continue;
            }
            if (std::optional<QByteArray> token = chromiumToken(ciphertext, *key, host, version)) {
                return std::move(*token);
            }
        }
        undecryptable = true;
    }
    if (step != SQLITE_DONE) {
        return stepFailure(database->get());
    }
    if (appBound) {
        return fail(ErrorCode::BrowserAppBoundEncrypted,
                    "Chromium v20 App-Bound Encryption blocks third-party cookie access on Windows");
    }
    if (undecryptable) {
        if (keyError) {
            return std::unexpected(*keyError);
        }
        return fail(ErrorCode::PermissionDenied, "Chromium cookie decryption failed; the browser key is unavailable");
    }
    if (unsupported) {
        return fail(ErrorCode::Unsupported, "This Chromium cookie encryption version is not supported");
    }
    return fail(ErrorCode::NotFound, "No usable SoundCloud OAuth cookie was found");
}

template <class T, class Callback> void deliver(QFuture<T> future, QObject* context, Callback callback)
{
    future.then(context, [callback = std::move(callback)](T result) mutable { callback(std::move(result)); });
}

}  // namespace

namespace detail {

void addChromiumRoot(QVector<BrowserProfile>& profiles, QSet<QString>& seen, const ChromiumBrowserSpec& browser,
                     const BrowserRoot& root)
{
    if (!QFileInfo::exists(root.path)) {
        return;
    }
    QJsonObject information;
    QFile localState(root.path + QStringLiteral("/Local State"));
    if (localState.open(QIODevice::ReadOnly)) {
        information = QJsonDocument::fromJson(localState.readAll())
                          .object()
                          .value(QStringLiteral("profile"))
                          .toObject()
                          .value(QStringLiteral("info_cache"))
                          .toObject();
    }

    const auto add = [&](const QString& profileDirectory, QString name) {
        const QString database = absolutePath(chromiumDatabase(profileDirectory));
        if (seen.contains(database)) {
            return;
        }
        seen.insert(database);
        profiles.append({QString::fromLatin1(browser.key) + u':' + profileDirectory, QString::fromLatin1(browser.name),
                         std::move(name), BrowserFamily::Chromium, root.install, database,
                         QString::fromLatin1(browser.keyringName)});
    };

    QStringList directories;
    if (!information.isEmpty()) {
        directories = information.keys();
    } else {
        directories.append(QStringLiteral("Default"));
        directories.append(QDir(root.path).entryList({QStringLiteral("Profile *")}, QDir::Dirs | QDir::NoDotAndDotDot));
    }
    std::ranges::sort(directories);
    for (const QString& directory : directories) {
        const QString profileDirectory = root.path + u'/' + directory;
        if (!QFileInfo::exists(profileDirectory)) {
            continue;
        }
        const QString name = information.value(directory).toObject().value(QStringLiteral("name")).toString();
        add(profileDirectory, name.isEmpty() ? directory : name);
    }
    // Opera keeps its single profile in the user-data directory itself, with no Default/ below it.
    if (QFileInfo::exists(root.path + QStringLiteral("/Cookies")) ||
        QFileInfo::exists(root.path + QStringLiteral("/Network/Cookies"))) {
        add(root.path, {});
    }
}

void addFirefoxRoot(QVector<BrowserProfile>& profiles, QSet<QString>& seen, const FirefoxBrowserSpec& browser,
                    const BrowserRoot& root)
{
    const auto sections = readProfilesIni(root.path + QStringLiteral("/profiles.ini"));
    QStringList profileGroups;
    for (const QString& group : sections.keys()) {
        if (group.startsWith(QStringLiteral("Profile"))) {
            profileGroups.append(group);
        }
    }
    // Prefer the default profile (Default=1) and profiles that actually have a cookies.sqlite file, then keep
    // numeric ProfileN order ([Profile2] before [Profile10]). On Windows Firefox frequently creates an empty
    // "default" profile alongside the active "default-release" (Default=1) profile.
    struct FirefoxCandidate {
        QString directory;
        QString database;
        QString name;
        bool isDefault = false;
        bool hasCookies = false;
        int index = 0;
    };
    QVector<FirefoxCandidate> candidates;
    for (const QString& group : profileGroups) {
        const QHash<QString, QString> values = sections.value(group);
        QString directory = values.value(QStringLiteral("Path"));
        const bool relative = values.value(QStringLiteral("IsRelative"), QStringLiteral("1")).toInt() != 0;
        const QString name = values.value(QStringLiteral("Name"));
        if (directory.isEmpty()) {
            continue;
        }
        if (relative) {
            directory = root.path + u'/' + directory;
        }
        const QString database = absolutePath(directory + QStringLiteral("/cookies.sqlite"));
        if (seen.contains(database) || !QFileInfo::exists(QFileInfo(database).absolutePath())) {
            continue;
        }
        candidates.append({directory, database, name.isEmpty() ? QFileInfo(directory).fileName() : name,
                           values.value(QStringLiteral("Default")).toInt() != 0, QFileInfo::exists(database),
                           group.mid(7).toInt()});
    }
    std::ranges::stable_sort(candidates, [](const FirefoxCandidate& a, const FirefoxCandidate& b) {
        if (a.hasCookies != b.hasCookies) {
            return a.hasCookies;
        }
        if (a.isDefault != b.isDefault) {
            return a.isDefault;
        }
        return a.index < b.index;
    });
    const auto add = [&](const QString& directory, const QString& database, QString name) {
        seen.insert(database);
        profiles.append({QString::fromLatin1(browser.key) + u':' + directory,
                         QString::fromLatin1(browser.name),
                         std::move(name),
                         BrowserFamily::Firefox,
                         root.install,
                         database,
                         {}});
    };
    bool found = false;
    for (FirefoxCandidate& entry : candidates) {
        if (seen.contains(entry.database)) {
            continue;
        }
        add(entry.directory, entry.database, std::move(entry.name));
        found = true;
    }
    if (found || !QFileInfo::exists(root.path)) {
        return;
    }

    // A missing profiles.ini should not hide a standalone portable profile.
    const QString database = absolutePath(root.path + QStringLiteral("/cookies.sqlite"));
    if (QFileInfo::exists(database) && !seen.contains(database)) {
        add(root.path, database, {});
    }
}

}  // namespace detail

Result<std::optional<QByteArray>> chromiumSafeStoragePassword(const BrowserProfile& profile)
{
    return detail::platformSafeStoragePassword(profile, nullptr);
}

BrowserCookieSource::BrowserCookieSource(QObject* parent)
    : QObject(parent)
    , m_homeDirectory(QDir::homePath())
    , m_configDirectory(m_homeDirectory + QStringLiteral("/.config"))
    , m_cancel(detail::makeCancelState())
    , m_passwords([cancel = m_cancel](const BrowserProfile& profile) {
        return detail::platformSafeStoragePassword(profile, cancel.get());
    })
{
    m_pool.setMaxThreadCount(1);
    const QString xdgConfig = QProcessEnvironment::systemEnvironment().value(QStringLiteral("XDG_CONFIG_HOME"));
    if (!xdgConfig.isEmpty()) {
        m_configDirectory = xdgConfig;
    }
}

BrowserCookieSource::BrowserCookieSource(QString homeDirectory, ChromiumPasswordProvider passwords, QObject* parent)
    : QObject(parent)
    , m_homeDirectory(std::move(homeDirectory))
    , m_configDirectory(m_homeDirectory + QStringLiteral("/.config"))
    , m_cancel(detail::makeCancelState())
    , m_passwords(std::move(passwords))
{
    m_pool.setMaxThreadCount(1);
}

BrowserCookieSource::~BrowserCookieSource()
{
    if (m_cancel) {
        detail::triggerCancelState(*m_cancel);
    }
    m_pool.waitForDone();
}

void BrowserCookieSource::discover(QObject* context, DiscoverCallback callback)
{
    deliver(QtConcurrent::run(&m_pool,
                              [home = m_homeDirectory, config = m_configDirectory] {
                                  return detail::discoverPlatformProfiles(home, config);
                              }),
            context, std::move(callback));
}

void BrowserCookieSource::importToken(const BrowserProfile& profile, QObject* context, ImportCallback callback)
{
    deliver(QtConcurrent::run(&m_pool,
                              [profile, passwords = m_passwords] -> Result<QByteArray> {
                                  const auto attempt = [&] -> Result<QByteArray> {
                                      if (profile.family == BrowserFamily::Firefox) {
                                          return readFirefox(profile.databasePath);
                                      }
                                      return readChromium(profile, passwords);
                                  };
                                  Result<QByteArray> first = attempt();
                                  if (!first && (first.error().code == ErrorCode::IoError ||
                                                 first.error().code == ErrorCode::Corrupt ||
                                                 first.error().code == ErrorCode::ParseError ||
                                                 first.error().code == ErrorCode::BrowserFileLocked)) {
                                      // A running browser may have been mid-checkpoint while snapshotting: retry once.
                                      std::this_thread::sleep_for(std::chrono::milliseconds(60));
                                      return attempt();
                                  }
                                  return first;
                              }),
            context, std::move(callback));
}

}  // namespace noctara::auth
