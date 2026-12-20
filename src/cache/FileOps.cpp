#include "cache/FileOps.hpp"

#include "core/FileIo.hpp"
#include "core/UniqueFd.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <limits>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

namespace noctara::cache {

namespace {

Result<void> errnoFailure(std::string_view what, int err)
{
    return fail(errorCodeFromErrno(err), std::format("{}: {}", what, std::generic_category().message(err)));
}

#ifdef _WIN32
Result<void> win32Failure(std::string_view what, DWORD err)
{
    ErrorCode code = ErrorCode::IoError;
    if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL) {
        code = ErrorCode::NoSpace;
    } else if (err == ERROR_ACCESS_DENIED || err == ERROR_WRITE_PROTECT) {
        code = ErrorCode::PermissionDenied;
    } else if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
        code = ErrorCode::NotFound;
    }
    return fail(code, std::format("{}: {}", what, std::system_category().message(static_cast<int>(err))));
}
#endif

}  // namespace

Result<void> FileOps::writeAt(int fd, QByteArrayView data, std::int64_t offset)
{
#ifdef _WIN32
    if (fd < 0) {
        return errnoFailure("pwrite", EBADF);
    }
    HANDLE handle = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
    if (handle == INVALID_HANDLE_VALUE) {
        return errnoFailure("pwrite", EBADF);
    }
    const char* cursor = data.data();
    auto remaining = static_cast<std::size_t>(data.size());
    auto position = static_cast<std::uint64_t>(offset);
    while (remaining > 0) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(position & 0xffffffffULL);
        ov.OffsetHigh = static_cast<DWORD>(position >> 32U);
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 0x40000000U));
        DWORD written = 0;
        if (::WriteFile(handle, cursor, chunk, &written, &ov) == 0) {
            return win32Failure("pwrite", ::GetLastError());
        }
        cursor += written;
        remaining -= written;
        position += written;
    }
    return {};
#else
    const char* cursor = data.data();
    auto remaining = static_cast<std::size_t>(data.size());
    auto position = static_cast<off_t>(offset);
    while (remaining > 0) {
        const ssize_t written = ::pwrite(fd, cursor, remaining, position);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errnoFailure("pwrite", errno);
        }
        cursor += written;
        remaining -= static_cast<std::size_t>(written);
        position += written;
    }
    return {};
#endif
}

Result<void> FileOps::writeFile(const QString& path, QByteArrayView data)
{
    return writeFileAtomic(path, data, 0600, Durability::Atomic);
}

Result<void> FileOps::copyFile(const QString& from, const QString& to)
{
    const UniqueFd in = openFileReadOnly(from);
    if (!in) {
        return errnoFailure("open", errno);
    }
    const UniqueFd out = openFileReadWrite(to, true, true, 0600);
    if (!out) {
        return errnoFailure("create", errno);
    }
    constexpr std::int64_t kChunk = std::int64_t{64} * 1024;
    std::int64_t offset = 0;
    while (true) {
        const Result<QByteArray> got = readAt(in.get(), offset, kChunk);
        if (!got) {
            return std::unexpected(got.error());
        }
        if (got->isEmpty()) {
            return {};
        }
        if (auto written = writeAt(out.get(), *got, offset); !written) {
            return written;
        }
        offset += got->size();
    }
}

FileOps& FileOps::posix()
{
    static FileOps instance;
    return instance;
}

Result<QByteArray> readAt(int fd, std::int64_t offset, std::int64_t size)
{
    if (offset < 0 || size < 0) {
        return fail(ErrorCode::InvalidArgument, "negative read offset or size");
    }
    if (size == 0) {
        return QByteArray{};
    }
    QByteArray data(static_cast<qsizetype>(size), Qt::Uninitialized);
    qsizetype done = 0;
#ifdef _WIN32
    if (fd < 0) {
        return std::unexpected(errnoFailure("pread", EBADF).error());
    }
    HANDLE handle = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
    if (handle == INVALID_HANDLE_VALUE) {
        return std::unexpected(errnoFailure("pread", EBADF).error());
    }
    while (done < data.size()) {
        const auto pos = static_cast<std::uint64_t>(offset + done);
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(pos & 0xffffffffULL);
        ov.OffsetHigh = static_cast<DWORD>(pos >> 32U);
        const auto chunk = static_cast<DWORD>(std::min<qsizetype>(data.size() - done, 0x40000000));
        DWORD got = 0;
        if (::ReadFile(handle, data.data() + done, chunk, &got, &ov) == 0) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_HANDLE_EOF) {
                break;
            }
            return std::unexpected(win32Failure("pread", err).error());
        }
        if (got == 0) {
            break;
        }
        done += static_cast<qsizetype>(got);
    }
#else
    while (done < data.size()) {
        const ssize_t got = ::pread(fd, data.data() + done, static_cast<std::size_t>(data.size() - done),
                                    static_cast<off_t>(offset + done));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(errnoFailure("pread", errno).error());
        }
        if (got == 0) {
            break;
        }
        done += got;
    }
#endif
    data.truncate(done);
    return data;
}

std::int64_t freeDiskSpace(const QString& path)
{
#ifdef _WIN32
    ULARGE_INTEGER available{};
    const std::wstring wide = QDir::toNativeSeparators(path).toStdWString();
    if (::GetDiskFreeSpaceExW(wide.c_str(), &available, nullptr, nullptr) == 0) {
        return -1;
    }
    if (available.QuadPart > static_cast<ULONGLONG>(std::numeric_limits<std::int64_t>::max())) {
        return std::numeric_limits<std::int64_t>::max();
    }
    return static_cast<std::int64_t>(available.QuadPart);
#else
    struct statvfs info{};
    if (::statvfs(QFile::encodeName(path).constData(), &info) != 0) {
        return -1;
    }
    if (info.f_frsize == 0 || info.f_bavail == 0) {
        return 0;
    }
    const auto maxBlocks =
        static_cast<fsblkcnt_t>(std::numeric_limits<std::int64_t>::max()) / static_cast<fsblkcnt_t>(info.f_frsize);
    if (info.f_bavail > maxBlocks) {
        return std::numeric_limits<std::int64_t>::max();
    }
    return static_cast<std::int64_t>(info.f_bavail) * static_cast<std::int64_t>(info.f_frsize);
#endif
}

std::int64_t directorySize(const QString& path)
{
    std::int64_t total = 0;
    QDirIterator it(path, QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString file = it.next();
        const QString name = it.fileName();
        if (name.endsWith(u".replaced") || name.endsWith(u".tmp")) {
            continue;  // transient atomic-write or Windows delete-pending replaced file
        }
#ifdef _WIN32
        DWORD high = 0;
        const std::wstring wide = QDir::toNativeSeparators(file).toStdWString();
        const DWORD low = ::GetCompressedFileSizeW(wide.c_str(), &high);
        if (low != INVALID_FILE_SIZE || ::GetLastError() == 0U) {
            total += static_cast<std::int64_t>((static_cast<std::uint64_t>(high) << 32U) | low);
        } else {
            total += QFileInfo(file).size();
        }
#else
        // Allocated blocks, not the apparent size: partial audio entries are sparse files.
        struct stat info{};
        if (::lstat(QFile::encodeName(file).constData(), &info) == 0) {
            total += static_cast<std::int64_t>(info.st_blocks) * 512;
        }
#endif
    }
    return total;
}

bool removeTree(const QString& path)
{
    return QDir(path).removeRecursively();
}

}  // namespace noctara::cache
