/*
 * HangWatchdog implementation — see HangWatchdog.h.
 */

#include "HangWatchdog.h"
#include "CrashHandler.h"
#include "threading/ThreadRegistry.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32) && defined(_M_X64)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <DbgHelp.h>
#pragma comment(lib, "dbghelp.lib")
#define RT_HANG_WATCHDOG_ENABLED 1
#endif

namespace rt {

#ifdef RT_HANG_WATCHDOG_ENABLED

namespace {

constexpr uint64_t kStallThresholdMs  = 5000;
constexpr uint64_t kResampleIntervalMs = 10000;
constexpr int      kMaxSamples        = 4;
constexpr int      kMaxFrames         = 48;
constexpr auto     kPollInterval      = std::chrono::milliseconds(250);

// Interrupt time excluding system sleep, so a laptop waking from sleep
// doesn't read as a multi-hour UI stall.
uint64_t nowMs() noexcept
{
    ULONGLONG t100ns = 0;
    QueryUnbiasedInterruptTime(&t100ns);
    return static_cast<uint64_t>(t100ns / 10000);
}

std::atomic<uint64_t> g_lastBeatMs{0};   // 0 = not armed yet
DWORD                 g_uiThreadId{0};
std::jthread          g_thread;
std::mutex            g_lifecycleMutex;

// Suspend the thread, unwind its stack into `frames`, resume it.
// Only PODs here: __try cannot coexist with C++ unwinding in one function.
// No heap, no locks, no dbghelp while the thread is suspended — it may
// hold the heap or loader lock, and touching either would deadlock us.
int captureThreadStack(HANDLE thread, DWORD64* frames, int maxFrames) noexcept
{
    if (SuspendThread(thread) == static_cast<DWORD>(-1))
        return 0;

    int n = 0;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(thread, &ctx)) {
        __try {
            while (n < maxFrames && ctx.Rip != 0) {
                frames[n++] = ctx.Rip;
                DWORD64 imageBase = 0;
                PRUNTIME_FUNCTION fn =
                    RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
                if (!fn) {
                    // Leaf function: return address is at [rsp].
                    ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                    ctx.Rsp += 8;
                } else {
                    PVOID   handlerData = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn,
                                     &ctx, &handlerData, &establisher, nullptr);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // Unreadable stack memory — keep the frames gathered so far.
        }
    }

    ResumeThread(thread);
    return n;
}

// Innermost frame first; empty when the thread has ended.
std::vector<DWORD64> stackOf(DWORD threadId)
{
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT
                                   | THREAD_QUERY_INFORMATION,
                               FALSE, threadId);
    if (!thread) return {};
    DWORD64 frames[kMaxFrames] = {};
    const int n = captureThreadStack(thread, frames, kMaxFrames);
    CloseHandle(thread);
    return {frames, frames + n};
}

std::string moduleNameFor(DWORD64 addr, HMODULE* outModule)
{
    HMODULE mod = nullptr;
    *outModule = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(addr), &mod) || !mod)
        return "?";
    *outModule = mod;
    char path[MAX_PATH] = {};
    if (!GetModuleFileNameA(mod, path, MAX_PATH))
        return "?";
    const char* base = path;
    for (const char* p = path; *p; ++p)
        if (*p == '\\' || *p == '/') base = p + 1;
    return base;
}

// dbghelp is initialised lazily on the watchdog thread, with the exe's
// folder on the search path so roundtable.pdb is found beside the exe
// (the working directory is the app root, not build/bin/Release).
bool ensureSymbols()
{
    static bool attempted = false;
    static bool ok = false;
    if (attempted) return ok;
    attempted = true;

    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    const auto slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);

    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES
                  | SYMOPT_FAIL_CRITICAL_ERRORS);
    ok = SymInitializeW(GetCurrentProcess(), dir.c_str(), TRUE) != FALSE;
    return ok;
}

std::string symbolName(DWORD64 addr)
{
    if (!ensureSymbols()) return {};
    struct { SYMBOL_INFO info; char name[256]; } sym{};
    sym.info.SizeOfStruct = sizeof(SYMBOL_INFO);
    sym.info.MaxNameLen   = sizeof(sym.name);
    DWORD64 displacement  = 0;
    return SymFromAddr(GetCurrentProcess(), addr, &displacement, &sym.info)
               ? sym.info.Name : std::string{};
}

std::string describeAddress(DWORD64 addr)
{
    HMODULE mod = nullptr;
    const std::string modName = moduleNameFor(addr, &mod);

    const std::string symName = symbolName(addr);
    std::string lineInfo;
    if (ensureSymbols()) {
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisp = 0;
        if (SymGetLineFromAddr64(GetCurrentProcess(), addr, &lineDisp, &line)
            && line.FileName) {
            const char* file = line.FileName;
            for (const char* p = line.FileName; *p; ++p)
                if (*p == '\\' || *p == '/') file = p + 1;
            lineInfo = std::string(file) + ":" + std::to_string(line.LineNumber);
        }
    }

    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s+0x%llX", modName.c_str(),
                  static_cast<unsigned long long>(
                      mod ? addr - reinterpret_cast<DWORD64>(mod) : addr));
    std::string out = buf;
    if (!symName.empty()) out += "  " + symName;
    if (!lineInfo.empty()) out += "  (" + lineInfo + ")";
    return out;
}

void writeStack(const std::string& header, const std::vector<DWORD64>& frames)
{
    CrashHandler::writeCrashLog(header + " (" + std::to_string(frames.size()) + " frames):");
    int index = 0;
    for (const DWORD64 addr : frames) {
        char number[16];
        std::snprintf(number, sizeof(number), "  [%2d] ", index++);
        CrashHandler::writeCrashLog(number + describeAddress(addr));
    }
}

// Our function that waits on a condition variable, 0 if the thread is busy
// with something else. The wait itself takes the innermost few frames.
DWORD64 waitingFunction(const std::vector<DWORD64>& frames)
{
    const HMODULE program = GetModuleHandleW(nullptr);
    bool waits = false;
    for (size_t i = 0; i < frames.size() && (waits || i < 6); ++i) {
        const std::string symbol = symbolName(frames[i]);
        if (!waits) {
            waits = symbol.find("SleepConditionVariable") != std::string::npos;
            continue;
        }
        HMODULE module = nullptr;
        moduleNameFor(frames[i], &module);
        if (module == program && !std::string_view(symbol).starts_with("std::"))
            return frames[i];
    }
    return 0;
}

void logOtherThreads()
{
    const auto threads = ThreadRegistry::tryLive();
    if (!threads) {
        CrashHandler::writeCrashLog("UI HANG: other threads unknown, the registry is locked");
        return;
    }
    for (const ThreadRegistry::Entry& thread : *threads) {
        if (thread.osThread == 0 || thread.osThread == g_uiThreadId) continue;
        const std::vector<DWORD64> frames = stackOf(thread.osThread);
        if (frames.empty()) continue;
        const std::string header = "UI HANG: meanwhile '" + thread.name + "'";
        if (const DWORD64 waiting = waitingFunction(frames))
            CrashHandler::writeCrashLog(header + " waits in " + describeAddress(waiting));
        else
            writeStack(header, frames);
    }
}

void logStackSample(uint64_t stalledMs, int sampleIndex)
{
    const std::vector<DWORD64> frames = stackOf(g_uiThreadId);
    char header[128];
    std::snprintf(header, sizeof(header),
                  "UI HANG: main thread unresponsive for %.1fs, sample %d",
                  stalledMs / 1000.0, sampleIndex);
    spdlog::warn("[UI-HANG] {}", header);
    writeStack(header, frames);
}

void watchdogLoop(std::stop_token stop)
{
    bool     inStall        = false;
    uint64_t stallStartMs   = 0;   // heartbeat time the stall began from
    uint64_t nextSampleAtMs = 0;
    int      samples        = 0;

    while (!stop.stop_requested()) {
        std::this_thread::sleep_for(kPollInterval);
        if (CrashHandler::isShutdownInProgress()) break;

        const uint64_t lastBeat = g_lastBeatMs.load(std::memory_order_acquire);
        if (lastBeat == 0) continue;               // not armed yet
        const uint64_t now     = nowMs();
        const uint64_t stalled = now > lastBeat ? now - lastBeat : 0;

        if (inStall && lastBeat != stallStartMs) {
            // Heartbeat moved: the stall is over.
            const uint64_t totalMs = lastBeat - stallStartMs;
            char msg[96];
            std::snprintf(msg, sizeof(msg),
                          "UI HANG: main thread recovered after %.1fs",
                          totalMs / 1000.0);
            spdlog::warn("[UI-HANG] {}", msg);
            CrashHandler::writeCrashLog(msg);
            inStall = false;
            continue;
        }

        if (stalled < kStallThresholdMs || IsDebuggerPresent())
            continue;

        if (!inStall) {
            inStall        = true;
            stallStartMs   = lastBeat;
            samples        = 0;
            nextSampleAtMs = now;
        }
        if (samples < kMaxSamples && now >= nextSampleAtMs) {
            logStackSample(stalled, ++samples);
            if (samples == 1) logOtherThreads();
            nextSampleAtMs = now + kResampleIntervalMs;
        }
    }
}

} // namespace

void HangWatchdog::start()
{
    std::lock_guard lock(g_lifecycleMutex);
    if (g_thread.joinable()) return;
    g_uiThreadId = GetCurrentThreadId();
    g_lastBeatMs.store(0, std::memory_order_release);
    g_thread = std::jthread(watchdogLoop);
    SetThreadDescription(g_thread.native_handle(), L"HangWatchdog");
}

void HangWatchdog::heartbeat() noexcept
{
    g_lastBeatMs.store(nowMs(), std::memory_order_release);
}

void HangWatchdog::stop()
{
    std::lock_guard lock(g_lifecycleMutex);
    if (!g_thread.joinable()) return;
    g_thread.request_stop();
    g_thread.join();
}

void HangWatchdog::logUiThreadStack(const char* header)
{
    const DWORD uiThreadId = g_uiThreadId;
    if (uiThreadId == 0 || uiThreadId == GetCurrentThreadId()) return;
    writeStack(header, stackOf(uiThreadId));
}

#else  // !RT_HANG_WATCHDOG_ENABLED

void HangWatchdog::start() {}
void HangWatchdog::heartbeat() noexcept {}
void HangWatchdog::stop() {}
void HangWatchdog::logUiThreadStack(const char*) {}

#endif

} // namespace rt
