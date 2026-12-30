// HangWatchdog: a stalled watched thread gets its stack logged to
// crash_log.txt with what the app's other threads were doing, followed by a
// "recovered" line once heartbeats resume.

#include <gtest/gtest.h>

#include "CrashHandler.h"
#include "HangWatchdog.h"
#include "threading/WorkerThread.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

using namespace rt;

#if defined(_WIN32) && defined(_M_X64)

TEST(HangWatchdog, LogsStalledThreadStackAndRecovery)
{
    WorkerThread idle;
    idle.start("idle-worker", [](std::stop_token stop) {
        std::mutex mutex;
        std::condition_variable_any work;
        std::unique_lock lock(mutex);
        work.wait(lock, stop, [] { return false; });
    });
    WorkerThread busy;
    busy.start("busy-worker", [](std::stop_token stop) {
        while (!stop.stop_requested()) std::this_thread::sleep_for(std::chrono::seconds(1));
    });

    const auto dir = std::filesystem::temp_directory_path() / "rt_hang_watchdog_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    CrashHandler::install(dir);

    HangWatchdog::start();          // watches this thread
    HangWatchdog::heartbeat();      // arm

    // Stall past the 5 s threshold without heartbeating.
    std::this_thread::sleep_for(std::chrono::milliseconds(6500));

    HangWatchdog::heartbeat();      // recover
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    HangWatchdog::stop();

    std::ifstream in(dir / "crash_log.txt");
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string log = ss.str();

    EXPECT_NE(log.find("UI HANG: main thread unresponsive"), std::string::npos) << log;
    EXPECT_NE(log.find("UI HANG: main thread recovered after"), std::string::npos) << log;
    // The sampled stack must show the thread parked in the sleep syscall —
    // proves the unwind walked the watched thread, not the watchdog's own.
    // Nt* and Zw* are two exported names for the same ntdll stub; which one
    // the symbol engine reports depends on the Windows build.
    EXPECT_NE(log.find("DelayExecution"), std::string::npos) << log;

    // One line for a worker without work, the stack of one that is busy.
    EXPECT_NE(log.find("'idle-worker' waits in test_hang_watchdog.exe"), std::string::npos) << log;
    const size_t busyStack = log.find("'busy-worker' (");
    ASSERT_NE(busyStack, std::string::npos) << log;
    EXPECT_NE(log.find("DelayExecution", busyStack), std::string::npos) << log;
}

#endif
