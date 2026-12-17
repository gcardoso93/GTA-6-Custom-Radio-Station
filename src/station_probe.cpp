// station_probe.cpp  --  RESEARCH BUILD ONLY. Watches how the game plays a radio track; changes nothing.
//
// Found in game_scarlett_master.exe (1.0.2.1):
//   * 8 radio track slots, 0x580 bytes each, at game+0xAA43FB0 (stride 0x580), updated every audio
//     frame by 0x358F90(track) (called 8 times from 0x358F20).
//   * 0x2436030(track, ?) creates the track's sound: f29110(owner, track+0x4C0, &handle at track+0x498, ...).
//   * 0x1ACFF50 creates a TV's movie sound (external stream sound, type 0x21); 0x1AD06B0(sound, rb, a, b)
//     attaches its ring buffer.
//   * 0x346EF0 is a third user of the external stream sound type (not yet read).
//   * 0x4DA31B0(&handle) turns a sound handle into the sound object (a pure lookup).
// Every hook calls the game's own function first and then only reads memory. Output goes to
// station-probe.log next to radio.log, with millisecond times.

#include "station_probe.hpp"
#include "wheel_probe.hpp"

#include <windows.h>
#include <MinHook.h>
#include <intrin.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace fm {
namespace {

constexpr uintptr_t kTracksRva = 0xAA43FB0;
constexpr uintptr_t kTrackSize = 0x580;
constexpr int kTracks = 8;
constexpr int kDwords = int(kTrackSize / 4);

constexpr uintptr_t kTrackUpdateRva = 0x358F90;
constexpr uintptr_t kTrackSoundRva = 0x2436030;
constexpr uintptr_t kTvSoundRva = 0x1ACFF50;
constexpr uintptr_t kTvAttachRva = 0x1AD06B0;
constexpr uintptr_t kExt3Rva = 0x346EF0;
constexpr uintptr_t kResolveRva = 0x4DA31B0;

constexpr uint8_t kProUpdate[16] = {0x56,0x48,0x83,0xEC,0x20,0x48,0x89,0xCE,0xE8,0xB3,0x93,0xC1,0x01,0x84,0xC0,0x74};
constexpr uint8_t kProSound[16] = {0x41,0x57,0x41,0x56,0x56,0x57,0x55,0x53,0x48,0x81,0xEC,0xF8,0x03,0x00,0x00,0x48};
constexpr uint8_t kProTv[16] = {0x41,0x57,0x41,0x56,0x41,0x54,0x56,0x57,0x55,0x53,0x48,0x81,0xEC,0x40,0x04,0x00};
constexpr uint8_t kProAttach[16] = {0x41,0x56,0x56,0x57,0x53,0x48,0x83,0xEC,0x28,0x49,0x89,0xCE,0x48,0x89,0xD3,0x41};
constexpr uint8_t kProExt3[16] = {0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x56,0x57,0x55,0x53,0x48,0x83,0xEC,0x28};
constexpr uint8_t kProResolve[16] = {0x44,0x0F,0xB6,0x41,0x06,0x44,0x89,0xC2,0x83,0xE2,0x0F,0x48,0x83,0xFA,0x0F,0x75};

constexpr long kMaxBytes = 200L * 1024 * 1024;   // stop writing past 200 MB

uint8_t* g_base = nullptr;
uintptr_t g_lo = 0, g_hi = 0;   // the game module's range
FILE* g_f = nullptr;
std::mutex g_mx;
long g_written = 0;

using UpdateFn = void(__fastcall*)(void*);
using SoundFn = void*(__fastcall*)(void*, void*);
using TvFn = void*(__fastcall*)(void*, void*, void*, void*);
using AttachFn = void*(__fastcall*)(void*, void*, void*, void*);
using Ext3Fn = void*(__fastcall*)(void*, void*, void*, void*);
using ResolveFn = void*(__fastcall*)(const void*);
UpdateFn o_update = nullptr;
SoundFn o_sound = nullptr;
TvFn o_tv = nullptr;
AttachFn o_attach = nullptr;
Ext3Fn o_ext3 = nullptr;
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
    if (g_written > kMaxBytes) std::fprintf(g_f, "probe: 200 MB reached, stopping\n");
}

bool in_mod(uint64_t v) { return v >= g_lo && v < g_hi; }
uint32_t rva(uint64_t v) { return in_mod(v) ? uint32_t(v - g_lo) : 0; }
bool heapish(uint64_t v) { return v >= 0x10000 && v < 0x7FFFFFFFFFFFull && (v & 7) == 0 && !in_mod(v); }

// Hex dump of n bytes at p in lines of 64 bytes: "tag +off: ........"
void dump(const char* tag, const void* p, size_t n)
{
    uint8_t b[0x600];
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

// An object: its vtable (as an rva), its bytes, and one level of pointers to objects with a game vtable.
void dump_obj(const char* tag, const void* p, size_t n, int depth)
{
    uint64_t vt = 0;
    if (!p || !rd(p, &vt, 8)) { P("%s %p: unreadable", tag, p); return; }
    P("%s %p vt=%X", tag, p, rva(vt));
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

// The sound object behind a handle.
void dump_handle(const char* tag, const void* handle_at)
{
    uint8_t h[8];
    if (!g_resolve || !rd(handle_at, h, 8)) return;
    void* s = nullptr;
    __try { s = g_resolve(h); }
    __except (EXCEPTION_EXECUTE_HANDLER) { s = nullptr; }
    uint32_t a, b;
    memcpy(&a, h, 4);
    memcpy(&b, h + 4, 4);
    P("%s handle %08X %08X -> sound %p", tag, a, b, s);
    if (s) dump_obj(tag, s, 0x200, 2);
}

// ---- per-track watch ----------------------------------------------------------------------

struct Watch {
    bool seen = false;
    uint32_t last[kDwords] = {};
    uint16_t changes[kDwords] = {};
    uint64_t sound_handle = 0;
    uint64_t obj490 = 0;
    DWORD last_full = 0;
    DWORD last_noisy = 0;
};
Watch g_w[kTracks];

constexpr int kNoisyAfter = 6;   // an offset that changed this often is logged only with other changes

void noisy_line(int t, const uint32_t* cur)
{
    char line[3000];
    int k = std::snprintf(line, sizeof line, "t%d noisy:", t);
    for (int i = 0; i < kDwords && k < int(sizeof line) - 24; ++i)
        if (g_w[t].changes[i] > kNoisyAfter) k += std::snprintf(line + k, sizeof line - k, " %03X=%08X", i * 4, cur[i]);
    P("%s", line);
}

void watch_track(int t, void* tr)
{
    Watch& w = g_w[t];
    uint32_t cur[kDwords];
    if (!rd(tr, cur, kTrackSize)) return;
    const DWORD now = GetTickCount();
    char tag[16];
    std::snprintf(tag, sizeof tag, "t%d", t);
    if (!w.seen) {
        w.seen = true;
        memcpy(w.last, cur, kTrackSize);
        w.last_full = w.last_noisy = now;
        P("t%d first look at %p", t, tr);
        dump(tag, tr, kTrackSize);
        memcpy(&w.sound_handle, reinterpret_cast<uint8_t*>(tr) + 0x498, 8);
        memcpy(&w.obj490, reinterpret_cast<uint8_t*>(tr) + 0x490, 8);
        return;
    }
    char line[3000];
    int k = std::snprintf(line, sizeof line, "t%d:", t);
    bool any = false;
    for (int i = 0; i < kDwords; ++i) {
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
    memcpy(w.last, cur, kTrackSize);
    if (any) {
        P("%s", line);
        noisy_line(t, cur);
        w.last_noisy = now;
    } else if (now - w.last_noisy > 5000) {
        noisy_line(t, cur);
        w.last_noisy = now;
    }
    uint64_t hnd, o490;
    memcpy(&hnd, reinterpret_cast<uint8_t*>(tr) + 0x498, 8);
    memcpy(&o490, reinterpret_cast<uint8_t*>(tr) + 0x490, 8);
    if (hnd != w.sound_handle) {
        w.sound_handle = hnd;
        dump_handle(tag, reinterpret_cast<uint8_t*>(tr) + 0x498);
    }
    if (o490 != w.obj490) {
        w.obj490 = o490;
        if (heapish(o490)) {
            char t2[24];
            std::snprintf(t2, sizeof t2, "t%d.490", t);
            dump_obj(t2, reinterpret_cast<void*>(o490), 0x100, 1);
        }
    }
    if (now - w.last_full > 60000) {
        w.last_full = now;
        dump(tag, tr, kTrackSize);
    }
}

int track_index(void* tr)
{
    const uintptr_t first = uintptr_t(g_base) + kTracksRva;
    const uintptr_t a = uintptr_t(tr);
    if (a < first || a >= first + kTracks * kTrackSize || (a - first) % kTrackSize) return -1;
    return int((a - first) / kTrackSize);
}

// ---- detours ----------------------------------------------------------------------------

void __fastcall d_update(void* tr)
{
    o_update(tr);
    const int t = track_index(tr);
    if (t >= 0) watch_track(t, tr);
}

void* __fastcall d_sound(void* tr, void* b)
{
    const uint32_t from = rva(uint64_t(_ReturnAddress()));
    const int t = track_index(tr);
    P("t%d create sound: begin (track %p, arg %p, from %X)", t, tr, b, from);
    void* r = o_sound(tr, b);
    char tag[24];
    std::snprintf(tag, sizeof tag, "t%d.new", t);
    P("t%d create sound: end -> %p", t, r);
    dump(tag, reinterpret_cast<uint8_t*>(tr) + 0x480, 0x100);
    dump_handle(tag, reinterpret_cast<uint8_t*>(tr) + 0x498);
    return r;
}

int g_tv_logs = 0;
void* __fastcall d_tv(void* a, void* b, void* c, void* d)
{
    const uint32_t from = rva(uint64_t(_ReturnAddress()));
    void* r = o_tv(a, b, c, d);
    if (g_tv_logs < 40) {
        ++g_tv_logs;
        uint64_t vt = 0;
        rd(a, &vt, 8);
        P("tv create: this %p (vt %X) args %p %p %p from %X -> %p", a, rva(vt), b, c, d, from, r);
    }
    return r;
}

void* __fastcall d_attach(void* s, void* rb, void* a, void* b)
{
    const uint32_t from = rva(uint64_t(_ReturnAddress()));
    void* r = o_attach(s, rb, a, b);
    if (g_tv_logs < 40) {
        ++g_tv_logs;
        P("tv attach: sound %p rb %p a=%llX b=%llX from %X", s, rb, (unsigned long long)uintptr_t(a),
          (unsigned long long)uintptr_t(b), from);
        dump_obj("tv.sound", s, 0x118, 1);
        dump_obj("tv.rb", rb, 0x60, 0);
    }
    return r;
}

int g_ext3_logs = 0;
void* __fastcall d_ext3(void* a, void* b, void* c, void* d)
{
    const uint32_t from = rva(uint64_t(_ReturnAddress()));
    if (g_ext3_logs < 30) {
        ++g_ext3_logs;
        uint64_t vt = 0;
        rd(a, &vt, 8);
        P("ext3: this %p (vt %X) args %llX %llX %llX from %X", a, rva(vt), (unsigned long long)uintptr_t(b),
          (unsigned long long)uintptr_t(c), (unsigned long long)uintptr_t(d), from);
    }
    return o_ext3(a, b, c, d);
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
    P("probe: game at %p, size %X", g_base, unsigned(g_hi - g_lo));

    uint8_t cur[16];
    if (rd(g_base + kResolveRva, cur, 16) && memcmp(cur, kProResolve, 16) == 0)
        g_resolve = reinterpret_cast<ResolveFn>(g_base + kResolveRva);
    else
        P("probe: handle lookup not where expected; sounds will not be dumped");

    const MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) { L("probe: MinHook failed"); return; }
    int n = 0;
    n += hook(L, kTrackUpdateRva, kProUpdate, (void*)&d_update, (void**)&o_update, "track update");
    n += hook(L, kTrackSoundRva, kProSound, (void*)&d_sound, (void**)&o_sound, "track sound create");
    n += hook(L, kTvSoundRva, kProTv, (void*)&d_tv, (void**)&o_tv, "TV sound create");
    n += hook(L, kTvAttachRva, kProAttach, (void*)&d_attach, (void**)&o_attach, "TV ring buffer attach");
    n += hook(L, kExt3Rva, kProExt3, (void*)&d_ext3, (void**)&o_ext3, "third stream sound user");
    L("probe: research build, watching %d of 5 game functions (station-probe.log)", n);
}

} // namespace fm
