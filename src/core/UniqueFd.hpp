#pragma once

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include <utility>

namespace noctara {

// Owning file descriptor (POSIX fd, or CRT fd wrapping a Win32 HANDLE on Windows).
class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept
        : m_fd(fd)
    {
    }
    ~UniqueFd() { reset(); }

    UniqueFd(UniqueFd&& other) noexcept
        : m_fd(std::exchange(other.m_fd, -1))
    {
    }
    UniqueFd& operator=(UniqueFd&& other) noexcept
    {
        if (this != &other) {
            reset(std::exchange(other.m_fd, -1));
        }
        return *this;
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    [[nodiscard]] int get() const noexcept { return m_fd; }
    [[nodiscard]] bool valid() const noexcept { return m_fd >= 0; }
    explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] int release() noexcept { return std::exchange(m_fd, -1); }

    void reset(int fd = -1) noexcept
    {
        if (m_fd >= 0) {
#ifdef _WIN32
            ::_close(m_fd);
#else
            ::close(m_fd);
#endif
        }
        m_fd = fd;
    }

private:
    int m_fd = -1;
};

}  // namespace noctara
