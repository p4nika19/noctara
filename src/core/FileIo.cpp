#include "core/FileIo.hpp"

#include "core/UniqueFd.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <format>
#include <sys/stat.h>
#include <system_error>

#ifdef _WIN32
#include <chrono>
#include <io.h>
#include <thread>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace noctara {

namespace {

#ifdef _WIN32

ErrorCode errorCodeFromWin32(DWORD err) noexcept
{
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return ErrorCode::NotFound;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return ErrorCode::AlreadyExists;
    case ERROR_ACCESS_DENIED:
    case ERROR_WRITE_PROTECT:
    case ERROR_SHARING_VIOLATION: return ErrorCode::PermissionDenied;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: return ErrorCode::NoSpace;
    default: return ErrorCode::IoError;
    }
}

std::string win32Detail(std::string_view what, const QString& path, DWORD err)
{
    return std::format("{} '{}': {}", what, path.toStdString(), std::system_category().message(static_cast<int>(err)));
}

int win32ToErrno(DWORD err) noexcept
{
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return ENOENT;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return EEXIST;
    case ERROR_ACCESS_DENIED:
    case ERROR_WRITE_PROTECT: return EACCES;
    case ERROR_SHARING_VIOLATION: return EBUSY;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    default: return EIO;
    }
}

std::wstring toNativeWide(const QString& path)
{
    return QDir::toNativeSeparators(path).toStdWString();
}

// Retries a Win32 file rename/publish operation briefly when Windows Defender or another real-time scanner holds a
// transient scan handle on a freshly closed temp file (ERROR_SHARING_VIOLATION / ERROR_ACCESS_DENIED).
template <class Fn> DWORD retryWin32Move(Fn&& fn)
{
    constexpr int kMaxAttempts = 6;
    DWORD err = ERROR_SUCCESS;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (fn()) {
            return ERROR_SUCCESS;
        }
        err = ::GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) {
            return err;
        }
        if (attempt + 1 < kMaxAttempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds((attempt + 1) * 10));
        }
    }
    return err;
}

// Move `from` over `to`, preserving POSIX replacement semantics when `to` is open for reading
// (with FILE_SHARE_DELETE): MoveFileExW fails with ERROR_ACCESS_DENIED on an open target, so
// rename the old file aside first, move the new file into place, and mark the old file delete-on-close.
DWORD moveReplaceWin32(const QString& from, const QString& to, DWORD flags)
{
    const std::wstring wideFrom = toNativeWide(from);
    const std::wstring wideTo = toNativeWide(to);
    const DWORD firstErr = retryWin32Move([&] { return ::MoveFileExW(wideFrom.c_str(), wideTo.c_str(), flags) != 0; });
    if (firstErr == ERROR_SUCCESS) {
        return ERROR_SUCCESS;
    }
    if ((firstErr != ERROR_ACCESS_DENIED && firstErr != ERROR_SHARING_VIOLATION) ||
        ::GetFileAttributesW(wideTo.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return firstErr;
    }
    const QFileInfo targetInfo(to);
    const QString retired = QStringLiteral("%1/.%2.%3.replaced")
                                .arg(targetInfo.absolutePath(), targetInfo.fileName(),
                                     QString::number(QRandomGenerator::system()->generate64(), 16));
    const std::wstring wideRetired = toNativeWide(retired);
    if (retryWin32Move([&] { return ::MoveFileExW(wideTo.c_str(), wideRetired.c_str(), 0) != 0; }) != ERROR_SUCCESS) {
        return firstErr;
    }
    if (const DWORD err = retryWin32Move([&] { return ::MoveFileExW(wideFrom.c_str(), wideTo.c_str(), flags) != 0; });
        err != ERROR_SUCCESS) {
        (void)::MoveFileExW(wideRetired.c_str(), wideTo.c_str(), 0);
        return err;
    }
    (void)::DeleteFileW(wideRetired.c_str());
    return ERROR_SUCCESS;
}

#else

std::string errnoDetail(std::string_view what, const QString& path, int err)
{
    return std::format("{} '{}': {}", what, path.toStdString(), std::generic_category().message(err));
}

Result<void> writeAll(int fd, QByteArrayView data, const QString& path)
{
    const char* cursor = data.data();
    auto remaining = static_cast<std::size_t>(data.size());
    while (remaining > 0) {
        const ssize_t written = ::write(fd, cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            return fail(errorCodeFromErrno(err), errnoDetail("write", path, err));
        }
        cursor += written;
        remaining -= static_cast<std::size_t>(written);
    }
    return {};
}

#endif

}  // namespace

ErrorCode errorCodeFromErrno(int err) noexcept
{
    switch (err) {
    case ENOENT: return ErrorCode::NotFound;
    case EEXIST: return ErrorCode::AlreadyExists;
    case EACCES:
    case EPERM:
    case EROFS: return ErrorCode::PermissionDenied;
    case ENOSPC:
#ifdef EDQUOT
    case EDQUOT:
#endif
        return ErrorCode::NoSpace;
    default: return ErrorCode::IoError;
    }
}

Result<QByteArray> readWholeFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        const auto code =
            file.error() == QFileDevice::OpenError && !file.exists() ? ErrorCode::NotFound : ErrorCode::IoError;
        return fail(code, std::format("open '{}': {}", path.toStdString(), file.errorString().toStdString()));
    }
    QByteArray data = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        return fail(ErrorCode::IoError,
                    std::format("read '{}': {}", path.toStdString(), file.errorString().toStdString()));
    }
    return data;
}

Result<void> ensureDirectory(const QString& path, mode_t mode)
{
#ifdef _WIN32
    (void)mode;
    const QString cleaned = QDir::cleanPath(path);
    if (cleaned.isEmpty()) {
        return {};
    }
    QDir dir;
    if (!dir.mkpath(cleaned)) {
        const DWORD err = ::GetLastError();
        return fail(err != 0 ? errorCodeFromWin32(err) : ErrorCode::IoError,
                    err != 0 ? win32Detail("mkdir", path, err) : std::format("mkdir '{}': failed", path.toStdString()));
    }
    return {};
#else
    const QByteArray native = QFile::encodeName(QDir::cleanPath(path));
    if (native.isEmpty() || native == "/") {
        return {};
    }
    // Fast path: when the target directory already exists (the 99% cache/state case), avoid walking every ancestor.
    if (::mkdir(native.constData(), mode) == 0 || errno == EEXIST) {
        return {};
    }
    if (errno != ENOENT) {
        const int err = errno;
        return fail(errorCodeFromErrno(err), errnoDetail("mkdir", path, err));
    }
    QByteArray partial;
    partial.reserve(native.size());
    const auto components = native.split('/');
    for (qsizetype i = 0; i < components.size(); ++i) {
        if (i > 0) {
            partial += '/';
        }
        partial += components[i];
        if (partial.isEmpty() || partial == "/") {
            continue;
        }
        if (::mkdir(partial.constData(), mode) != 0 && errno != EEXIST) {
            const int err = errno;
            return fail(errorCodeFromErrno(err), errnoDetail("mkdir", path, err));
        }
    }
    return {};
#endif
}

UniqueFd openFileReadOnly(const QString& path)
{
#ifdef _WIN32
    const std::wstring wide = toNativeWide(path);
    HANDLE h = ::CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errno = win32ToErrno(::GetLastError());
        return {};
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        ::CloseHandle(h);
        return {};
    }
    return UniqueFd(fd);
#else
    return UniqueFd(::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC));
#endif
}

UniqueFd openFileReadWrite(const QString& path, bool create, bool truncate, mode_t mode)
{
#ifdef _WIN32
    (void)mode;
    const std::wstring wide = toNativeWide(path);
    DWORD disposition = OPEN_EXISTING;
    if (create) {
        disposition = truncate ? CREATE_ALWAYS : OPEN_ALWAYS;
    } else if (truncate) {
        disposition = TRUNCATE_EXISTING;
    }
    HANDLE h = ::CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disposition,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errno = win32ToErrno(::GetLastError());
        return {};
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDWR | _O_BINARY);
    if (fd < 0) {
        ::CloseHandle(h);
        return {};
    }
    return UniqueFd(fd);
#else
    unsigned flags = static_cast<unsigned>(O_RDWR) | static_cast<unsigned>(O_CLOEXEC);
    if (create) {
        flags |= static_cast<unsigned>(O_CREAT);
    }
    if (truncate) {
        flags |= static_cast<unsigned>(O_TRUNC);
    }
    return UniqueFd(::open(QFile::encodeName(path).constData(), static_cast<int>(flags), mode));
#endif
}

bool replaceFileAtomic(const QString& from, const QString& to)
{
#ifdef _WIN32
    return moveReplaceWin32(from, to, MOVEFILE_REPLACE_EXISTING) == ERROR_SUCCESS;
#else
    return ::rename(QFile::encodeName(from).constData(), QFile::encodeName(to).constData()) == 0;
#endif
}

namespace {

enum class Publish : std::uint8_t { Replace, CreateOnly };

Result<void> writeViaTemp(const QString& path, QByteArrayView data, mode_t mode, Durability durability, Publish publish)
{
    const QFileInfo info(path);

    // One multi-arg pass: a chained arg() would replace a "%2" or the like inside the directory's name.
    const QString tempPath =
        QStringLiteral("%1/.%2.%3.tmp")
            .arg(info.absolutePath(), info.fileName(), QString::number(QRandomGenerator::system()->generate64(), 16));
#ifdef _WIN32
    (void)mode;
    const std::wstring wideTemp = toNativeWide(tempPath);
    const std::wstring wideTarget = toNativeWide(info.absoluteFilePath());
    HANDLE handle = ::CreateFileW(wideTemp.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_PATH_NOT_FOUND) {
        if (auto dir = ensureDirectory(info.absolutePath()); !dir) {
            return dir;
        }
        handle = ::CreateFileW(wideTemp.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        return fail(errorCodeFromWin32(err), win32Detail("create", tempPath, err));
    }
    const auto cleanup = [&wideTemp] {
        ::DeleteFileW(wideTemp.c_str());
    };
    const char* cursor = data.data();
    auto remaining = static_cast<std::size_t>(data.size());
    while (remaining > 0) {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 0x40000000U));
        DWORD written = 0;
        if (::WriteFile(handle, cursor, chunk, &written, nullptr) == 0) {
            const DWORD err = ::GetLastError();
            ::CloseHandle(handle);
            cleanup();
            return fail(errorCodeFromWin32(err), win32Detail("write", tempPath, err));
        }
        cursor += written;
        remaining -= written;
    }
    if (durability == Durability::Synced && ::FlushFileBuffers(handle) == 0) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(handle);
        cleanup();
        return fail(errorCodeFromWin32(err), win32Detail("fsync", tempPath, err));
    }
    if (::CloseHandle(handle) == 0) {
        const DWORD err = ::GetLastError();
        cleanup();
        return fail(errorCodeFromWin32(err), win32Detail("close", tempPath, err));
    }
    if (publish == Publish::Replace) {
        const DWORD flags = MOVEFILE_REPLACE_EXISTING | (durability == Durability::Synced ? MOVEFILE_WRITE_THROUGH : 0);
        if (const DWORD err = moveReplaceWin32(tempPath, info.absoluteFilePath(), flags); err != ERROR_SUCCESS) {
            cleanup();
            return fail(errorCodeFromWin32(err), win32Detail("rename", path, err));
        }
    } else {
        const DWORD err = retryWin32Move([&] { return ::MoveFileExW(wideTemp.c_str(), wideTarget.c_str(), 0) != 0; });
        if (err != ERROR_SUCCESS) {
            cleanup();
            return fail(errorCodeFromWin32(err), win32Detail("link", path, err));
        }
    }
    return {};
#else
    const QByteArray nativeTemp = QFile::encodeName(tempPath);
    const QByteArray nativeTarget = QFile::encodeName(info.absoluteFilePath());

    UniqueFd fd(::open(nativeTemp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode));
    if (!fd && errno == ENOENT) {
        if (auto dir = ensureDirectory(info.absolutePath()); !dir) {
            return dir;
        }
        fd = UniqueFd(::open(nativeTemp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode));
    }
    if (!fd) {
        const int err = errno;
        return fail(errorCodeFromErrno(err), errnoDetail("create", tempPath, err));
    }

    const auto cleanup = [&nativeTemp] {
        ::unlink(nativeTemp.constData());
    };

    if (auto written = writeAll(fd.get(), data, tempPath); !written) {
        cleanup();
        return written;
    }
    if (durability == Durability::Synced && ::fsync(fd.get()) != 0) {
        const int err = errno;
        cleanup();
        return fail(errorCodeFromErrno(err), errnoDetail("fsync", tempPath, err));
    }
    // Network and FUSE filesystems may report deferred write-back errors only here; not retried on EINTR.
    if (::close(fd.release()) != 0) {
        const int err = errno;
        cleanup();
        return fail(errorCodeFromErrno(err), errnoDetail("close", tempPath, err));
    }

    if (publish == Publish::Replace) {
        if (::rename(nativeTemp.constData(), nativeTarget.constData()) != 0) {
            const int err = errno;
            cleanup();
            return fail(errorCodeFromErrno(err), errnoDetail("rename", path, err));
        }
    } else {
        // link() never replaces an existing file, so of two concurrent creators exactly one wins.
        const int linked = ::link(nativeTemp.constData(), nativeTarget.constData());
        const int err = errno;
        cleanup();
        if (linked != 0) {
            return fail(err == EEXIST ? ErrorCode::AlreadyExists : errorCodeFromErrno(err),
                        errnoDetail("link", path, err));
        }
    }

    // Persist the rename itself; failure here is not fatal for correctness of the content.
    if (durability == Durability::Atomic) {
        return {};
    }
    if (const UniqueFd dirFd(
            ::open(QFile::encodeName(info.absolutePath()).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        dirFd) {
        ::fsync(dirFd.get());
    }
    return {};
#endif
}

}  // namespace

Result<void> writeFileAtomic(const QString& path, QByteArrayView data, mode_t mode, Durability durability)
{
    return writeViaTemp(path, data, mode, durability, Publish::Replace);
}

Result<void> createFileAtomic(const QString& path, QByteArrayView data, mode_t mode)
{
    return writeViaTemp(path, data, mode, Durability::Synced, Publish::CreateOnly);
}

}  // namespace noctara
