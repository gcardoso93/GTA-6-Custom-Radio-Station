// perf.hpp  --  performance test builds only (branches perf-test / perf-baseline, never released).
// Times the plugin's own work: its per-frame tick, and what it adds to the game's audio decoding.
#pragma once

#include <windows.h>

#include <atomic>

namespace perf {

inline double qpc_us()
{
    static const double per_us = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return (double)f.QuadPart / 1e6;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / per_us;
}

// The audio hook (the game's audio thread): calls, total and longest time, in 0.1 us.
inline std::atomic<unsigned long long> g_hook_calls{0}, g_hook_tenths{0}, g_hook_max_tenths{0};

struct HookScope {
    double t0 = qpc_us();
    ~HookScope()
    {
        const unsigned long long d = (unsigned long long)((qpc_us() - t0) * 10.0);
        g_hook_calls.fetch_add(1, std::memory_order_relaxed);
        g_hook_tenths.fetch_add(d, std::memory_order_relaxed);
        unsigned long long m = g_hook_max_tenths.load(std::memory_order_relaxed);
        while (d > m && !g_hook_max_tenths.compare_exchange_weak(m, d, std::memory_order_relaxed)) {}
    }
};

} // namespace perf
