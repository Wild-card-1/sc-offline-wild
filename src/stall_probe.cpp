#include "stall_probe.h"

#include "common.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace {

constexpr DWORD kSampleMs     = 200;    // watchdog period
constexpr DWORD kSilentMs     = 1000;   // no ping for this long: the tick chain is stuck
constexpr DWORD kStarvedMs    = 2000;   // pings flow but the fleet stage is never reached
constexpr DWORD kStarvedLogMs = 10000;  // at most one starvation line per 10 s
constexpr int   kSamplesShown = 12;     // distinct RIPs per stall
constexpr int   kLogBudget    = 60;     // total lines this probe may add

std::atomic<uint32_t> g_pings{0};
std::atomic<uint32_t> g_stage{0};
std::atomic<DWORD>    g_lastPing{0};
std::atomic<DWORD>    g_lastDeep{0};   // last time stage 3 or 4 was reached
std::atomic<bool>     g_started{false};
std::atomic<bool>     g_stop{false};
std::atomic<int>      g_lines{0};

DWORD  g_tickThreadId = 0;
HANDLE g_tickThread   = nullptr;

bool Budget() { return g_lines.fetch_add(1) < kLogBudget; }

void Describe(uintptr_t addr, char* out, size_t n) {
    HMODULE mod = nullptr;
    if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(addr), &mod) && mod) {
        char path[MAX_PATH] = {};
        if (GetModuleFileNameA(mod, path, MAX_PATH)) {
            const char* base = path;
            for (const char* p = path; *p; ++p)
                if (*p == '\\' || *p == '/') base = p + 1;
            _snprintf_s(out, n, _TRUNCATE, "%s+0x%llX", base,
                        static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(mod)));
            return;
        }
    }
    _snprintf_s(out, n, _TRUNCATE, "0x%llX (outside every module)", static_cast<unsigned long long>(addr));
}

// The only way to see where a thread is: stop it for the duration of one GetThreadContext and
// resume it before anything else runs (in particular before Log, which takes the logger's lock).
uintptr_t SampleRip() {
    if (!g_tickThread) return 0;
    if (SuspendThread(g_tickThread) == 0xFFFFFFFF) return 0;
    CONTEXT c;
    ZeroMemory(&c, sizeof(c));
    c.ContextFlags = CONTEXT_CONTROL;
    uintptr_t rip = 0;
    if (GetThreadContext(g_tickThread, &c)) rip = static_cast<uintptr_t>(c.Rip);
    ResumeThread(g_tickThread);
    return rip;
}

DWORD WINAPI Watchdog(void*) {
    uint32_t seen = g_pings.load(std::memory_order_relaxed);
    DWORD lastStarvedLog = 0;
    bool stalled = false;
    DWORD stallAt = 0;
    int shown = 0;
    uintptr_t shownRips[kSamplesShown] = {};
    while (!g_stop.load(std::memory_order_relaxed)) {
        Sleep(kSampleMs);
        if (g_stop.load(std::memory_order_relaxed)) break;
        const uint32_t pings = g_pings.load(std::memory_order_relaxed);
        const DWORD now = GetTickCount();
        if (pings != seen) {
            if (stalled && Budget())
                Log("[stall] the game thread came back after %lu ms (stage %u, %d distinct rip sample(s))",
                    static_cast<unsigned long>(now - stallAt), g_stage.load(std::memory_order_relaxed), shown);
            stalled = false;
            seen = pings;
            shown = 0;
            continue;
        }
        if (!stalled) {
            const DWORD last = g_lastPing.load(std::memory_order_relaxed);
            if (now - last < kSilentMs) {
                // Pings flow, so the thread is alive: did the chain still reach the fleet stage?
                if (now - g_lastDeep.load(std::memory_order_relaxed) > kStarvedMs && now - lastStarvedLog > kStarvedLogMs) {
                    lastStarvedLog = now;
                    if (Budget())
                        Log("[stall] ticks flow (%lu ms since the last one) but the fleet stage has not been reached "
                            "for %lu ms; last stage %u",
                            static_cast<unsigned long>(now - last),
                            static_cast<unsigned long>(now - g_lastDeep.load(std::memory_order_relaxed)),
                            g_stage.load(std::memory_order_relaxed));
                }
                continue;
            }
            stalled = true;
            stallAt = last;
            shown = 0;
            if (Budget())
                Log("[stall] no tick for %lu ms on thread %lu (last stage %u); sampling its rip",
                    static_cast<unsigned long>(now - last), static_cast<unsigned long>(g_tickThreadId),
                    g_stage.load(std::memory_order_relaxed));
        }
        if (shown >= kSamplesShown) continue;
        const uintptr_t rip = SampleRip();
        if (!rip) continue;
        bool dup = false;
        for (int i = 0; i < shown; ++i)
            if (shownRips[i] == rip) { dup = true; break; }
        if (dup) continue;
        shownRips[shown++] = rip;
        if (Budget()) {
            char where[128];
            Describe(rip, where, sizeof(where));
            Log("[stall] +%lu ms at %s", static_cast<unsigned long>(now - stallAt), where);
        }
    }
    return 0;
}

void StartWatchdog() {
    g_tickThreadId = GetCurrentThreadId();
    g_tickThread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, g_tickThreadId);
    const DWORD now = GetTickCount();
    g_lastPing.store(now, std::memory_order_relaxed);
    g_lastDeep.store(now, std::memory_order_relaxed);
    if (!g_tickThread) {
        if (Budget()) Log("[stall] probe cannot open thread %lu (%lu); the tick gap is still measured, no rip",
                          static_cast<unsigned long>(g_tickThreadId), GetLastError());
        return;
    }
    HANDLE t = CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr);
    if (!t) {
        if (Budget()) Log("[stall] probe watchdog did not start (%lu); the tick gap is still measured, no rip", GetLastError());
        return;
    }
    CloseHandle(t);
    if (Budget()) Log("[stall] probe armed on thread %lu: stage pings 1-4, 1 s silence or 2 s without stage 3",
                      static_cast<unsigned long>(g_tickThreadId));
}

}  // namespace

namespace stall_probe {

void Ping(int stage) {
    if (g_stop.load(std::memory_order_relaxed)) return;
    if (!g_started.load(std::memory_order_acquire) && !g_started.exchange(true))
        StartWatchdog();
    const DWORD now = GetTickCount();
    g_stage.store(static_cast<uint32_t>(stage), std::memory_order_relaxed);
    g_lastPing.store(now, std::memory_order_relaxed);
    if (stage >= 3) g_lastDeep.store(now, std::memory_order_relaxed);
    g_pings.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace stall_probe
