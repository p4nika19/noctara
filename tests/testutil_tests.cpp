// The test helpers themselves.
#include "TestUtil.hpp"

#include <QElapsedTimer>

#include <chrono>
#include <ctime>

using namespace noctara;

namespace {

// CPU time (user + system) the calling thread has used so far.
std::chrono::microseconds threadCpuTime()
{
    timespec ts{};
    (void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return std::chrono::seconds(ts.tv_sec) + std::chrono::microseconds(ts.tv_nsec / 1000);
}

}  // namespace

TEST_SUITE("test.util")
{
    TEST_CASE("waitUntil sleeps while nothing happens instead of spinning")
    {
        QElapsedTimer wall;
        wall.start();
        const std::chrono::microseconds before = threadCpuTime();
        CHECK_FALSE(test::waitUntil([] { return false; }, 300));
        const auto cpu = std::chrono::duration_cast<std::chrono::milliseconds>(threadCpuTime() - before);
        const qint64 elapsed = wall.elapsed();
        INFO("cpu ", cpu.count(), " ms over ", elapsed, " ms");
        CHECK(elapsed >= 300);
        CHECK(cpu.count() * 4 < elapsed);
    }

    TEST_CASE("waitUntil still notices a condition that changes without an event")
    {
        QElapsedTimer wall;
        wall.start();
        CHECK(test::waitUntil([&] { return wall.elapsed() >= 50; }, 1000));
        CHECK(wall.elapsed() < 500);
    }
}
