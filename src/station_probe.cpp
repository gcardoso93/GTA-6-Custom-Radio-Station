// station_probe.cpp  --  RESEARCH BUILD ONLY. Watches how the game creates and plays sounds; changes nothing.
//
// v2. Found in game_scarlett_master.exe (1.0.2.1):
//   * 0x513CCB0(&handle, sound) stores (sound null: clears) a new sound's handle; 392 call sites, so every sound passes it.
//     A sound's +0x18 points at its metadata, whose first byte is the sound type (0x21 = external stream).
//   * 0x1ACFF50 / 0x1AD06B0 create an external stream sound and attach its ring buffer (seen in v1:
//     stereo, 48000 Hz, 0x2EE00-byte ring buffer, created from 0x43DAC9A).
//   * 0x4DA31B0(&handle) turns a handle into the sound object (a pure lookup).
// v1 showed the 8 static track slots at game+0xAA43FB0 stay empty: they are not the radio's tracks.
//
// Every hook calls the game's own function and only reads memory. A sound created from the radio
// code (game+0x2380000..0x2480000) is dumped with its call chain and then watched: a thread reads it
// and the memory around its handle every 50 ms and logs what changes. Every other caller is counted,
// and the counts are logged once a minute. Output: station-probe.log, with millisecond times.

#include "station_probe.hpp"
#include "wheel_probe.hpp"

#include <windows.h>
#include <MinHook.h>
#include <intrin.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace fm {
namespace {

constexpr uintptr_t kSetHandleRva = 0x513CCB0;
constexpr uintptr_t kTvSoundRva = 0x1ACFF50;
constexpr uintptr_t kTvAttachRva = 0x1AD06B0;
constexpr uintptr_t kResolveRva = 0x4DA31B0;
constexpr uintptr_t kRadioLo = 0x2380000, kRadioHi = 0x2480000;

constexpr uint8_t kProTv[16] = {0x41,0x57,0x41,0x56,0x41,0x54,0x56,0x57,0x55,0x53,0x48,0x81,0xEC,0x40,0x04,0x00};
constexpr uint8_t kProAttach[16] = {0x41,0x56,0x56,0x57,0x53,0x48,0x83,0xEC,0x28,0x49,0x89,0xCE,0x48,0x89,0xD3,0x41};
constexpr uint8_t kProResolve[16] = {0x44,0x0F,0xB6,0x41,0x06,0x44,0x89,0xC2,0x83,0xE2,0x0F,0x48,0x83,0xFA,0x0F,0x75};
// push rsi / sub rsp,20h / test rdx,rdx / jne +14h / or byte [rcx+6],0Fh / or word [rcx+4],..
constexpr uint8_t g_pro_set[16] = {0x56,0x48,0x83,0xEC,0x20,0x48,0x85,0xD2,0x75,0x14,0x80,0x49,0x06,0x0F,0x66,0x81};

constexpr long kMaxBytes = 300L * 1024 * 1024;

uint8_t* g_base = nullptr;
uintptr_t g_lo = 0, g_hi = 0;
FILE* g_f = nullptr;
std::mutex g_mx;
long g_written = 0;

using SetHandleFn = void*(__fastcall*)(void*, void*);
using TvFn = void*(__fastcall*)(void*, void*, void*, void*);
using AttachFn = void*(__fastcall*)(void*, void*, void*, void*);
using ResolveFn = void*(__fastcall*)(const void*);
SetHandleFn o_set = nullptr;
TvFn o_tv = nullptr;
AttachFn o_attach = nullptr;
ResolveFn g_resolve = nullptr;

bool rd(const void* a, void* out, size_t n)
{
    __try { memcpy(out, a, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void P(const char* fmt, ...)
{
    if (!g_f) return;
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_written > kMaxBytes) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(g_f, "[%02d:%02d:%02d.%03d] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf);
    std::fflush(g_f);
    g_written += n + 16;
    if (g_written > kMaxBytes) std::fprintf(g_f, "probe: 300 MB reached, stopping\n");
}

bool in_mod(uint64_t v) { return v >= g_lo && v < g_hi; }
uint32_t rva(uint64_t v) { return in_mod(v) ? uint32_t(v - g_lo) : 0; }
bool heapish(uint64_t v) { return v >= 0x10000 && v < 0x7FFFFFFFFFFFull && (v & 7) == 0 && !in_mod(v); }

void dump(const char* tag, const void* p, size_t n)
{
    uint8_t b[0x800];
    if (n > sizeof b) n = sizeof b;
    if (!rd(p, b, n)) { P("%s %p: unreadable", tag, p); return; }
    for (size_t o = 0; o < n; o += 64) {
        char line[200];
        int k = std::snprintf(line, sizeof line, "%s +%03zX:", tag, o);
        for (size_t i = o; i < o + 64 && i < n; i += 4) {
            uint32_t d;
            memcpy(&d, b + i, 4);
            k += std::snprintf(line + k, sizeof line - k, " %08X", d);
        }
        P("%s", line);
    }
}

// The sound type: the first byte of the metadata at sound+0x18.
int sound_type(const void* s)
{
    uint64_t meta = 0;
    uint8_t t = 0;
    if (!s || !rd(reinterpret_cast<const uint8_t*>(s) + 0x18, &meta, 8) || meta < 0x10000 ||
        !rd(reinterpret_cast<const void*>(meta), &t, 1))
        return -1;
    return t;
}

void dump_obj(const char* tag, const void* p, size_t n, int depth)
{
    uint64_t vt = 0;
    if (!p || !rd(p, &vt, 8)) { P("%s %p: unreadable", tag, p); return; }
    P("%s %p vt=%X type=%d", tag, p, rva(vt), sound_type(p));
    dump(tag, p, n);
    if (depth <= 0) return;
    uint64_t q[0x200 / 8] = {};
    size_t m = n < sizeof q ? n : sizeof q;
    if (!rd(p, q, m)) return;
    for (size_t i = 1; i < m / 8; ++i) {
        if (!heapish(q[i])) continue;
        uint64_t cvt = 0;
        if (!rd(reinterpret_cast<const void*>(q[i]), &cvt, 8) || !in_mod(cvt)) continue;
        char t2[64];
        std::snprintf(t2, sizeof t2, "%s.%03zX", tag, i * 8);
        dump_obj(t2, reinterpret_cast<const void*>(q[i]), 0x120, depth - 1);
    }
}

// "from A < B < C ...": the game's return addresses, innermost first.
void chain(char* out, size_t cap, int skip)
{
    void* fr[12] = {};
    const USHORT n = RtlCaptureStackBackTrace(DWORD(skip + 1), 12, fr, nullptr);
    int k = std::snprintf(out, cap, "from");
    for (USHORT i = 0; i < n && k < int(cap) - 16; ++i) {
        const uint32_t r = rva(uint64_t(fr[i]));
        if (r) k += std::snprintf(out + k, cap - k, " %X", r);
        else k += std::snprintf(out + k, cap - k, " ?");
    }
}

// ---- watches: memory read every 50 ms, changes logged -------------------------------------

constexpr int kWatches = 24;
constexpr size_t kWatchBytes = 0x600;
constexpr int kNoisyAfter = 6;

struct Watch {
    std::atomic<bool> used{false};
    char tag[32] = {};
    const uint8_t* at = nullptr;
    size_t n = 0;
    bool seen = false;
    uint32_t last[kWatchBytes / 4] = {};
    uint16_t changes[kWatchBytes / 4] = {};
    DWORD last_noisy = 0;
    int dead_reads = 0;
};
Watch g_w[kWatches];
std::mutex g_wmx;   // registration vs. the watch thread
int g_wnext = 0;
std::atomic<int> g_wid{0};

void watch_add(const char* tag, const void* at, size_t n)
{
    std::lock_guard<std::mutex> lk(g_wmx);
    Watch& w = g_w[g_wnext];
    g_wnext = (g_wnext + 1) % kWatches;
    if (w.used) P("%s: no longer watched (replaced)", w.tag);
    w.used = false;
    std::snprintf(w.tag, sizeof w.tag, "%s", tag);
    w.at = static_cast<const uint8_t*>(at);
    w.n = n > kWatchBytes ? kWatchBytes : n;
    w.seen = false;
    memset(w.changes, 0, sizeof w.changes);
    w.dead_reads = 0;
    w.used = true;
    P("%s: watching %p (+%zX bytes)", w.tag, at, w.n);
}

void watch_step(Watch& w, DWORD now)
{
    uint32_t cur[kWatchBytes / 4];
    const int nd = int(w.n / 4);
    if (!rd(w.at, cur, w.n)) {
        if (++w.dead_reads == 1) P("%s: unreadable now", w.tag);
        if (w.dead_reads > 20) { P("%s: gone, stop watching", w.tag); w.used = false; }
        return;
    }
    w.dead_reads = 0;
    if (!w.seen) {
        w.seen = true;
        memcpy(w.last, cur, w.n);
        w.last_noisy = now;
        return;
    }
    char line[3500];
    int k = std::snprintf(line, sizeof line, "%s:", w.tag);
    bool any = false;
    for (int i = 0; i < nd; ++i) {
        if (cur[i] == w.last[i]) continue;
        if (w.changes[i] < 0xFFFF) ++w.changes[i];
        if (w.changes[i] <= kNoisyAfter && k < int(sizeof line) - 40) {
            k += std::snprintf(line + k, sizeof line - k, " %03X:%08X>%08X", i * 4, w.last[i], cur[i]);
            any = true;
        } else if (w.changes[i] == kNoisyAfter + 1 && k < int(sizeof line) - 40) {
            k += std::snprintf(line + k, sizeof line - k, " %03X=noisy", i * 4);
            any = true;
        }
    }
    memcpy(w.last, cur, w.n);
    if (any || now - w.last_noisy > 2000) {
        if (any) P("%s", line);
        k = std::snprintf(line, sizeof line, "%s noisy:", w.tag);
        bool some = false;
        for (int i = 0; i < nd && k < int(sizeof line) - 24; ++i)
            if (w.changes[i] > kNoisyAfter) { k += std::snprintf(line + k, sizeof line - k, " %03X=%08X", i * 4, cur[i]); some = true; }
        if (some) P("%s", line);
        w.last_noisy = now;
    }
}

void watch_thread()
{
    for (;;) {
        Sleep(50);
        const DWORD now = GetTickCount();
        std::lock_guard<std::mutex> lk(g_wmx);
        for (Watch& w : g_w)
            if (w.used) watch_step(w, now);
    }
}

// ---- caller counts for every other sound -------------------------------------------------

constexpr int kSlots = 2048;
std::atomic<uint32_t> g_caller[kSlots];
std::atomic<uint32_t> g_count[kSlots];
std::atomic<uint32_t> g_type_seen[kSlots];   // last sound type from that caller (+1)

void count_caller(uint32_t r, int type)
{
    uint32_t h = (r * 2654435761u) % kSlots;
    for (int i = 0; i < 32; ++i, h = (h + 1) % kSlots) {
        uint32_t c = g_caller[h].load(std::memory_order_relaxed);
        if (c == 0 && g_caller[h].compare_exchange_strong(c, r)) c = r;
        if (c == r) {
            g_count[h].fetch_add(1, std::memory_order_relaxed);
            g_type_seen[h].store(uint32_t(type + 1), std::memory_order_relaxed);
            return;
        }
    }
}

void counts_thread()
{
    for (;;) {
        Sleep(60000);
        char line[3500];
        int k = std::snprintf(line, sizeof line, "sound creates by caller (rva:count:type):");
        for (int i = 0; i < kSlots && k < int(sizeof line) - 32; ++i) {
            const uint32_t c = g_caller[i].load(), n = g_count[i].exchange(0);
            if (c && n) k += std::snprintf(line + k, sizeof line - k, " %X:%u:%d", c, n, int(g_type_seen[i].load()) - 1);
        }
        P("%s", line);
    }
}

// ---- detours ----------------------------------------------------------------------------

std::atomic<int> g_radio_logs{0};

void* __fastcall d_set(void* handle_at, void* sound)
{
    void* r = o_set(handle_at, sound);
    const uint32_t from = rva(uint64_t(_ReturnAddress()));
    const int type = sound_type(sound);
    if (!sound) {
        if (from >= kRadioLo && from < kRadioHi) P("radio handle cleared at %p from %X", handle_at, from);
        return r;
    }
    if (from >= kRadioLo && from < kRadioHi) {
        const int id = ++g_radio_logs;
        char ch[200];
        chain(ch, sizeof ch, 0);
        uint32_t h[2] = {};
        rd(handle_at, h, 8);
        P("radio sound #%d: type %d, sound %p, handle at %p = %08X %08X, %s", id, type, sound, handle_at, h[0], h[1], ch);
        if (id <= 300) {
            char tag[32];
            std::snprintf(tag, sizeof tag, "r%d", id);
            dump_obj(tag, sound, 0x200, 2);
            std::snprintf(tag, sizeof tag, "r%d.near", id);
            dump(tag, static_cast<uint8_t*>(handle_at) - 0x500, 0x600);
            std::snprintf(tag, sizeof tag, "w%d.sound", id);
            watch_add(tag, sound, 0x200);
            std::snprintf(tag, sizeof tag, "w%d.owner", id);
            watch_add(tag, static_cast<uint8_t*>(handle_at) - 0x500, 0x600);
        }
    } else if (type == 0x21) {
        char ch[200];
        chain(ch, sizeof ch, 0);
        P("stream sound (type 33): sound %p, handle at %p, %s", sound, handle_at, ch);
        count_caller(from, type);
    } else {
        count_caller(from, type);
    }
    return r;
}

std::atomic<int> g_tv_dumps{0};
void* __fastcall d_tv(void* a, void* b, void* c, void* d)
{
    char ch[200];
    chain(ch, sizeof ch, 0);
    void* r = o_tv(a, b, c, d);
    uint64_t vt = 0;
    rd(a, &vt, 8);
    P("stream create: this %p (vt %X) args %llX %llX %llX -> %p, %s", a, rva(vt), (unsigned long long)uintptr_t(b),
      (unsigned long long)uintptr_t(c), (unsigned long long)uintptr_t(d), r, ch);
    return r;
}

void* __fastcall d_attach(void* s, void* rb, void* a, void* b)
{
    void* r = o_attach(s, rb, a, b);
    P("stream attach: sound %p rb %p channels %llu rate %llu", s, rb, (unsigned long long)uintptr_t(a),
      (unsigned long long)uintptr_t(b));
    if (++g_tv_dumps <= 3) dump_obj("stream.sound", s, 0x118, 1);
    return r;
}

bool hook(LogFn L, uintptr_t rv, const uint8_t (&pro)[16], void* det, void** orig, const char* name)
{
    uint8_t* target = g_base + rv;
    uint8_t cur[16];
    if (!rd(target, cur, 16) || memcmp(cur, pro, 16) != 0) {
        L("probe: %s at game+%X is not what was expected; not watched", name, (unsigned)rv);
        P("probe: %s at game+%X: bytes differ, not watched", name, (unsigned)rv);
        return false;
    }
    if (MH_CreateHook(target, det, orig) != MH_OK || MH_EnableHook(target) != MH_OK) {
        L("probe: could not hook %s", name);
        return false;
    }
    P("probe: watching %s at game+%X", name, (unsigned)rv);
    return true;
}

} // namespace

void station_probe_install(LogFn L, const std::wstring& dir)
{
    static bool done = false;
    if (done) return;
    done = true;
    g_base = find_game_base();
    if (!g_base) { L("probe: game not found"); return; }
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    g_lo = uintptr_t(g_base);
    g_hi = g_lo + nt->OptionalHeader.SizeOfImage;

    const std::wstring path = dir + L"\\station-probe.log";
    MoveFileExW(path.c_str(), (path + L".prev").c_str(), MOVEFILE_REPLACE_EXISTING);
    g_f = _wfopen(path.c_str(), L"w");
    if (!g_f) { L("probe: cannot write station-probe.log"); return; }
    P("probe v2: game at %p, size %X", g_base, unsigned(g_hi - g_lo));

    uint8_t cur[16];
    if (rd(g_base + kResolveRva, cur, 16) && memcmp(cur, kProResolve, 16) == 0)
        g_resolve = reinterpret_cast<ResolveFn>(g_base + kResolveRva);

    const MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) { L("probe: MinHook failed"); return; }
    int n = 0;
    n += hook(L, kSetHandleRva, g_pro_set, (void*)&d_set, (void**)&o_set, "sound handle store");
    n += hook(L, kTvSoundRva, kProTv, (void*)&d_tv, (void**)&o_tv, "stream sound create");
    n += hook(L, kTvAttachRva, kProAttach, (void*)&d_attach, (void**)&o_attach, "stream ring buffer attach");
    std::thread(watch_thread).detach();
    std::thread(counts_thread).detach();
    L("probe v2: research build, watching %d of 3 game functions (station-probe.log)", n);
}

} // namespace fm
