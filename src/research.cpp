// research.cpp  --  see research.hpp.
#include "research.hpp"
#include "game_audio.hpp"
#include "wheel_inject.hpp"
#include "wheel_probe.hpp"   // find_game_base

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace fm {
namespace {

std::atomic<bool> g_on{false};
std::atomic<float> g_left{-1.0f};                 // Custom's song: time left (natives)
std::atomic<unsigned long long> g_change_ms{0};   // when Custom's hidden track last changed
std::atomic<uintptr_t> g_scan_clone{0};           // a link search asked for (run by the writer thread)
void link_scan(uintptr_t clone);
std::wstring g_dir;
LogFn g_log = nullptr;
LARGE_INTEGER g_qpf{}, g_qp0{};

std::mutex g_q_mu;
std::condition_variable g_q_cv;
std::deque<std::string> g_q;
size_t g_q_dropped = 0;
std::thread g_writer;
std::atomic<bool> g_stop{false};
FILE* g_txt = nullptr;

bool seh_read(void* dst, const void* src, size_t n)
{
    if ((uintptr_t)src < 0x10000) return false;
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---- counting every xapu.dll call the game makes ----
// One stub per imported function: counts the call, keeps its first four arguments and its caller, then
// jumps on to the function. Nothing else is touched (rax is free at a call in the Windows x64 convention).
struct StubData {
    volatile long long count;
    volatile uint64_t a1, a2, a3, a4, ret;
    uint64_t orig;
};
constexpr size_t kStubSize = 128, kCodeSize = 64, kMaxStubs = 256;
struct StubInfo {
    std::string name;
    void** slot = nullptr;
    uint8_t* stub = nullptr;
    long long last = 0;
};
std::vector<StubInfo> g_stubs;
uint8_t* g_stub_mem = nullptr;

void put32(uint8_t*& p, int32_t v) { memcpy(p, &v, 4); p += 4; }
// rip-relative displacement from the end of the instruction (p + 4 after the displacement) to target.
void rip(uint8_t*& p, const void* target, int extra = 0)
{
    put32(p, (int32_t)((const uint8_t*)target - (p + 4 + extra)));
}

uint8_t* make_stub(uint8_t* at, void* orig)
{
    auto* d = reinterpret_cast<StubData*>(at + kCodeSize);
    d->orig = (uint64_t)orig;
    uint8_t* p = at;
    *p++ = 0xF0; *p++ = 0x48; *p++ = 0xFF; *p++ = 0x05; rip(p, (const void*)&d->count);   // lock inc [count]
    *p++ = 0x48; *p++ = 0x89; *p++ = 0x0D; rip(p, (const void*)&d->a1);                  // mov [a1], rcx
    *p++ = 0x48; *p++ = 0x89; *p++ = 0x15; rip(p, (const void*)&d->a2);                  // mov [a2], rdx
    *p++ = 0x4C; *p++ = 0x89; *p++ = 0x05; rip(p, (const void*)&d->a3);                  // mov [a3], r8
    *p++ = 0x4C; *p++ = 0x89; *p++ = 0x0D; rip(p, (const void*)&d->a4);                  // mov [a4], r9
    *p++ = 0x48; *p++ = 0x8B; *p++ = 0x04; *p++ = 0x24;                                  // mov rax, [rsp]
    *p++ = 0x48; *p++ = 0x89; *p++ = 0x05; rip(p, (const void*)&d->ret);                 // mov [ret], rax
    *p++ = 0xFF; *p++ = 0x25; rip(p, (const void*)&d->orig);                             // jmp [orig]
    return at;
}

bool patch_slot(void** slot, void* fn, void** old)
{
    DWORD prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) return false;
    *old = InterlockedExchangePointer(slot, fn);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), prot, &ignored);
    return true;
}

// Lists every module loaded in the game, and every function the game imports (to research-imports.txt).
// The game's xapu.dll imports get a counting stub, except the two game_audio.cpp already wraps.
void scan_imports()
{
    auto* base = find_game_base();
    FILE* f = _wfopen((g_dir + L"\\research-imports.txt").c_str(), L"w");
    if (!f) return;
    std::fprintf(f, "# modules loaded in the game process\n");
    if (HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId()); snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{sizeof me};
        for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me))
            std::fprintf(f, "module %p size %08lX %ls\n", me.modBaseAddr, me.modBaseSize, me.szExePath);
        CloseHandle(snap);
    }
    if (!base) { std::fclose(f); return; }
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    std::fprintf(f, "\n# the game's imports (game base %p)\n", base);
    g_stub_mem = (uint8_t*)VirtualAlloc(nullptr, kStubSize * kMaxStubs, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    {
        for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); dir.VirtualAddress && d->Name; ++d) {
            const char* dll = reinterpret_cast<const char*>(base + d->Name);
            const bool xapu = _stricmp(dll, "xapu.dll") == 0;
            auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
            auto** slots = reinterpret_cast<void**>(base + d->FirstThunk);
            size_t n = 0;
            for (; names[n].u1.AddressOfData; ++n) {}
            std::fprintf(f, "dll %s (%zu functions)\n", dll, n);
            const bool listed = xapu || strstr(dll, "audio") || strstr(dll, "AUDIO") || strstr(dll, "xaudio") ||
                                strstr(dll, "Audio") || strstr(dll, "mm") || strstr(dll, "ds") || strstr(dll, "xapu");
            for (size_t i = 0; i < n; ++i) {
                char name[160];
                if (IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)) snprintf(name, sizeof name, "#%llu", (unsigned long long)IMAGE_ORDINAL64(names[i].u1.Ordinal));
                else snprintf(name, sizeof name, "%s", reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData)->Name);
                if (listed || n < 40)
                    std::fprintf(f, "  %s!%s  iat game+%llX -> %s\n", dll, name, (unsigned long long)((uint8_t*)&slots[i] - base),
                                 research_where(slots[i]).c_str());
                if (xapu && g_stub_mem && g_stubs.size() < kMaxStubs && strcmp(name, "XApuEnqueueCommand") &&
                    strcmp(name, "XApuDequeueResult")) {
                    uint8_t* s = make_stub(g_stub_mem + g_stubs.size() * kStubSize, slots[i]);
                    void* old = nullptr;
                    if (patch_slot(&slots[i], s, &old)) g_stubs.push_back({std::string(name), &slots[i], s, 0});
                }
            }
        }
    }
    std::fprintf(f, "\n# %zu xapu.dll functions are counted; see 'xapu:' lines in research.txt\n", g_stubs.size());
    std::fclose(f);
}

void report_stubs(bool all)
{
    for (auto& s : g_stubs) {
        auto* d = reinterpret_cast<StubData*>(s.stub + kCodeSize);
        const long long c = d->count;
        if (c == s.last && !all) continue;
        rlog("xapu: %s called %lld times (+%lld); last args %llX %llX %llX %llX from %s", s.name.c_str(), c, c - s.last,
             (unsigned long long)d->a1, (unsigned long long)d->a2, (unsigned long long)d->a3, (unsigned long long)d->a4,
             research_where((const void*)d->ret).c_str());
        s.last = c;
    }
}

void writer()
{
    unsigned long long next_report = GetTickCount64() + 10000;
    while (!g_stop.load()) {
        std::deque<std::string> q;
        size_t dropped = 0;
        {
            std::unique_lock<std::mutex> lk(g_q_mu);
            g_q_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return !g_q.empty() || g_stop.load(); });
            q.swap(g_q);
            dropped = g_q_dropped;
            g_q_dropped = 0;
        }
        if (g_txt) {
            for (auto& l : q) std::fputs(l.c_str(), g_txt);
            if (dropped) std::fprintf(g_txt, "(%zu research lines dropped: too many at once)\n", dropped);
            std::fflush(g_txt);
        }
        game_audio_research_flush();
        research_xaudio_flush(false);
        // The link search runs here, never on the game's script thread: there it held the game up to
        // a second per search (a frozen game around every song change in the first test).
        if (const uintptr_t c = g_scan_clone.exchange(0)) link_scan(c);
        if (GetTickCount64() >= next_report) {
            next_report = GetTickCount64() + 10000;
            report_stubs(false);
        }
    }
}

// ---- Custom's station object ----
struct Watched {
    uintptr_t addr = 0;
    size_t size = 0;
    std::string name;
    std::vector<uint8_t> last;
    std::map<size_t, unsigned> changes;   // offset -> how often it changed
};
std::vector<Watched> g_watch;
uintptr_t g_watch_clone = 0;
int g_full_dumps = 0;

bool heap_ptr(uint64_t v) { return v > 0x10000 && v < 0x7FFFFFFFFFFFull && (v & 7) == 0; }

void dump_block(const char* tag, uintptr_t a, size_t n)
{
    std::vector<uint8_t> b(n);
    if (!seh_read(b.data(), (const void*)a, n)) { rlog("%s: %p unreadable", tag, (void*)a); return; }
    for (size_t o = 0; o < n; o += 32) rlog("%s +%03zX: %s", tag, o, research_hex(&b[o], (std::min)((size_t)32, n - o)).c_str());
}

void watch_setup(uintptr_t clone)
{
    g_watch.clear();
    g_watch_clone = clone;
    g_watch.push_back({clone, 0x1000, "custom", {}, {}});
    // Everything Custom's station object points to (its own copies and the game's shared data), 1 level.
    std::vector<uint8_t> b(0x1000);
    if (!seh_read(b.data(), (const void*)clone, b.size())) return;
    for (size_t o = 0; o + 8 <= b.size() && g_watch.size() < 160; o += 8) {
        uint64_t v;
        memcpy(&v, &b[o], 8);
        if (!heap_ptr(v) || (v >= clone && v < clone + 0x1000)) continue;
        uint8_t probe[8];
        if (!seh_read(probe, (const void*)v, 8)) continue;
        bool dup = false;
        for (auto& w : g_watch) if (w.addr == v) { dup = true; break; }
        if (dup) continue;
        char name[48];
        snprintf(name, sizeof name, "custom+%03zX->", o);
        g_watch.push_back({(uintptr_t)v, 0x200, name, {}, {}});
    }
    rlog("station: watching Custom's station object %p (0x1000 bytes) and %zu blocks it points to", (void*)clone, g_watch.size() - 1);
    dump_block("station-at-start", clone, 0x1000);
}

void dump_stations()
{
    FILE* f = _wfopen((g_dir + L"\\research-stations.txt").c_str(), L"w");
    if (!f) return;
    const uintptr_t obj = wheel_radio_object();
    const uint32_t n = wheel_station_count();
    std::fprintf(f, "# radio object %p, %u stations (station object 0x668 bytes, asset 0x100 bytes)\n", (void*)obj, n);
    for (uint32_t i = 0; i < n && i < 256; ++i) {
        const uintptr_t s = wheel_station(i);
        std::fprintf(f, "\nstation %u at %p hash %08X%s\n", i, (void*)s, wheel_station_hash(s), s == wheel_clone() ? " (Custom)" : "");
        std::vector<uint8_t> b(0x668);
        if (!s || !seh_read(b.data(), (const void*)s, b.size())) { std::fprintf(f, "  unreadable\n"); continue; }
        for (size_t o = 0; o < b.size(); o += 32)
            std::fprintf(f, "  +%03zX: %s\n", o, research_hex(&b[o], (std::min)((size_t)32, b.size() - o)).c_str());
        uint64_t asset = 0;
        memcpy(&asset, &b[0x360], 8);
        uint8_t a[0x100];
        if (heap_ptr(asset) && seh_read(a, (const void*)asset, sizeof a))
            for (size_t o = 0; o < sizeof a; o += 32) std::fprintf(f, "  asset +%03zX: %s\n", o, research_hex(&a[o], 32).c_str());
    }
    std::fclose(f);
}

} // namespace

bool research_on() { return g_on.load(); }
const std::wstring& research_dir() { return g_dir; }

uint64_t research_us()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return g_qpf.QuadPart ? (uint64_t)((t.QuadPart - g_qp0.QuadPart) * 1000000.0 / g_qpf.QuadPart) : 0;
}

void rlog(const char* fmt, ...)
{
    if (!g_on.load()) return;
    char buf[2048];
    SYSTEMTIME st;
    GetLocalTime(&st);
    const uint64_t us = research_us();
    int k = snprintf(buf, sizeof buf, "[%02d:%02d:%02d.%03d %10.3f t%05lu] ", st.wHour, st.wMinute, st.wSecond,
                     st.wMilliseconds, us / 1e6, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + k, sizeof buf - k - 2, fmt, ap);
    va_end(ap);
    std::string line(buf);
    line += '\n';
    {
        std::lock_guard<std::mutex> lk(g_q_mu);
        if (g_q.size() < 200000) g_q.push_back(std::move(line));
        else ++g_q_dropped;
    }
    g_q_cv.notify_one();
}

std::string research_hex(const uint8_t* p, size_t n)
{
    std::string s;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
        snprintf(b, sizeof b, "%02X", p[i]);
        s += b;
        if (i % 8 == 7 && i + 1 < n) s += ' ';
    }
    return s;
}

std::string research_where(const void* a)
{
    HMODULE m = nullptr;
    char b[400];
    if (!a) return "0";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)a, &m) && m) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* name = strrchr(path, '\\');
        snprintf(b, sizeof b, "%s+0x%llX", name ? name + 1 : path, (unsigned long long)((uintptr_t)a - (uintptr_t)m));
    } else {
        MEMORY_BASIC_INFORMATION mi{};
        if (VirtualQuery(a, &mi, sizeof mi))
            snprintf(b, sizeof b, "%p(alloc %p+0x%llX type %lX prot %lX)", a, mi.AllocationBase,
                     (unsigned long long)((uintptr_t)a - (uintptr_t)mi.AllocationBase), mi.Type, mi.Protect);
        else snprintf(b, sizeof b, "%p", a);
    }
    return b;
}

std::string research_stack(int skip)
{
    void* frames[40];
    const USHORT n = RtlCaptureStackBackTrace((ULONG)skip, 40, frames, nullptr);
    std::string st;
    for (USHORT i = 0; i < n; ++i) {
        if (i) st += " < ";
        st += research_where(frames[i]);
    }
    return st;
}

void research_start(LogFn log, const std::wstring& data_dir)
{
    if (g_on.load()) return;
    g_log = log;
    g_dir = data_dir + L"\\research";
    // The last session's files are kept: its research folder is renamed research-<date>-<time>.
    if (GetFileAttributesW(g_dir.c_str()) != INVALID_FILE_ATTRIBUTES) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t name[64];
        swprintf(name, 64, L"\\research-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        MoveFileW(g_dir.c_str(), (data_dir + name).c_str());
    }
    CreateDirectoryW(g_dir.c_str(), nullptr);
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_qp0);
    g_txt = _wfopen((g_dir + L"\\research.txt").c_str(), L"w");
    if (!g_txt) { log("research: cannot write to %ls; research is off", g_dir.c_str()); return; }
    g_on = true;
    g_stop = false;
    {
        SYSTEMTIME st;
        GetLocalTime(&st);
        rlog("research: session started %04d-%02d-%02d %02d:%02d:%02d; game sound %s", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond, game_audio_installed() ? "on" : "off");
    }
    scan_imports();
    research_xaudio_start();
    rlog("research: %zu xapu.dll functions counted", g_stubs.size());
    g_writer = std::thread(writer);
    log("research: on; everything goes to %ls (send that folder after playing)", g_dir.c_str());
}

void research_stop()
{
    if (!g_on.load()) return;
    report_stubs(true);
    g_stop = true;
    g_q_cv.notify_one();
    if (g_writer.joinable()) g_writer.join();
    game_audio_research_flush(true);
    research_xaudio_stop();
    research_xaudio_flush(true);
    // Put the game's imports back; the stub memory stays (a call may still be running through it).
    for (auto& s : g_stubs) {
        void* old = nullptr;
        patch_slot(s.slot, (void*)reinterpret_cast<StubData*>(s.stub + kCodeSize)->orig, &old);
    }
    g_stubs.clear();
    {
        std::lock_guard<std::mutex> lk(g_q_mu);
        if (g_txt) {
            for (auto& l : g_q) std::fputs(l.c_str(), g_txt);
            std::fputs("research: session ended\n", g_txt);
            std::fclose(g_txt);
            g_txt = nullptr;
        }
        g_q.clear();
    }
    g_on = false;
}

void research_natives(const ResearchNatives& n)
{
    if (!g_on.load()) return;
    static ResearchNatives last;
    static unsigned long long last_ms = 0;
    static int count = 0;
    const unsigned long long now = GetTickCount64();
    const bool track = n.custom_track != last.custom_track || std::fabs(n.custom_len - last.custom_len) > 0.01f;
    const bool heard = n.heard_track != last.heard_track || n.player_station != last.player_station;
    // The remaining time should go down as fast as the clock: a jump means the game moved the song.
    const float expect = last.custom_left - (now - last_ms) / 1000.0f;
    const bool jump = !track && last_ms && std::fabs(n.custom_left - expect) > 0.4f;
    const bool flags = n.custom_here != last.custom_here || n.in_vehicle != last.in_vehicle || n.custom_heard != last.custom_heard;
    if (track || heard || jump || flags || now - last_ms >= 1000 || (n.custom_left < 8.0f && n.custom_left > 0)) {
        rlog("natives: custom track %08X len %.2f left %.2f time %.2f/%d | player station %08X track %08X len %.2f left %.2f | here %d car %d heard %d%s%s%s",
             n.custom_track, n.custom_len, n.custom_left, n.custom_time, n.custom_time_i, n.player_station, n.heard_track,
             n.heard_len, n.heard_left, n.custom_here, n.in_vehicle, n.custom_heard, track ? " <TRACK CHANGE>" : "",
             heard ? " <HEARD CHANGE>" : "", jump ? " <TIME JUMP>" : "");
        if (now - last_ms >= 1000 || track || heard || jump || flags) { last = n; last_ms = now; }
    }
    g_left = n.custom_left;
    if (track) g_change_ms = now;
    if (track && count++ > 0) {
        research_mark("natives: Custom's hidden track changed");
        static int dumps = 0;
        if (dumps++ < 25 && g_watch_clone) dump_block("station-at-track-change", g_watch_clone, 0x1000);
    }
}

// ---- the link from Custom's station to its sound stream ----
// Around each song change, follows every pointer out of Custom's station object (its current and next
// track at +020/+028 swap at each change), up to 4 levels, and looks for what identifies a sound stream:
// its decoder object (the Activate command's +40), its connection, or its packet buffer.
std::map<std::string, int> g_link_seen;   // match text -> times seen
int g_link_scans = 0;

namespace {

void link_scan(uintptr_t clone)
{
    const uint64_t started = research_us();
    bool cut = false;
    std::vector<ResearchStream> streams;
    const uint64_t now = research_us();
    game_audio_research_streams(streams, now > 12000000 ? now - 12000000 : 0);
    if (streams.empty()) return;
    std::map<uint64_t, std::string> exact;                       // value -> what it is
    std::vector<std::pair<std::pair<uint64_t, uint64_t>, std::string>> ranges;
    for (const auto& r : streams) {
        char d[96];
        snprintf(d, sizeof d, "stream %08X%s%s (activated %.1f s ago)", r.id, r.custom ? " CUSTOM" : "", r.next ? " NEXT" : "",
                 r.activated_us ? (now - r.activated_us) / 1e6 : -1.0);
        if (r.act40) exact[r.act40] = std::string("decoder object of ") + d;
        if (r.act48 && r.act48 != r.act40) exact[r.act48] = std::string("activate+48 of ") + d;
        if (r.handle) exact[r.handle] = "decoder connection";
        if (r.last_in) ranges.push_back({{r.last_in - 0x8000, r.last_in + 0x8000}, std::string("packet buffer of ") + d});
    }
    struct Node { uintptr_t a; std::string path; int depth; };
    std::vector<Node> todo{{clone, "custom", 0}};
    std::unordered_set<uintptr_t> seen{clone};
    int nodes = 0, matches = 0;
    std::vector<uint8_t> b(0x680);
    while (!todo.empty() && nodes < 3000) {
        if ((nodes & 31) == 0 && research_us() - started > 40000) { cut = true; break; }   // at most 40 ms
        Node n = todo.back();
        todo.pop_back();
        const size_t size = n.depth == 0 ? 0x668 : 0x200;
        // Only plain committed read/write memory: never a guard page (a thread's stack edge) or code.
        MEMORY_BASIC_INFORMATION mi{};
        if (!VirtualQuery((const void*)n.a, &mi, sizeof mi) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & (PAGE_READWRITE | PAGE_READONLY)) ||
            n.a + size > (uintptr_t)mi.BaseAddress + mi.RegionSize)
            continue;
        if (!seh_read(b.data(), (const void*)n.a, size)) continue;
        ++nodes;
        for (size_t o = 0; o + 8 <= size; o += 8) {
            uint64_t v;
            memcpy(&v, &b[o], 8);
            if (!v) continue;
            char at[24];
            snprintf(at, sizeof at, "+%03zX", o);
            std::string what;
            if (auto it = exact.find(v); it != exact.end()) what = it->second;
            else for (const auto& r : ranges) if (v >= r.first.first && v < r.first.second) { what = r.second; break; }
            if (!what.empty()) {
                const std::string line = n.path + at + " = " + what;
                if (g_link_seen[line]++ < 3) {
                    rlog("link: %s (value %llX, depth %d)", line.c_str(), (unsigned long long)v, n.depth);
                    ++matches;
                }
            }
            if (n.depth < 4 && heap_ptr(v) && !seen.count((uintptr_t)v) && seen.size() < 20000) {
                seen.insert((uintptr_t)v);
                todo.push_back({(uintptr_t)v, n.path + at + "->", n.depth + 1});
            }
        }
    }
    if (g_link_scans++ < 400)
        rlog("link: scan of %d blocks for %zu streams in %.1f ms%s: %d new matches", nodes, streams.size(),
             (research_us() - started) / 1000.0, cut ? " (cut short)" : "", matches);
}

} // namespace

void research_station_tick()
{
    if (!g_on.load()) return;
    const uintptr_t clone = wheel_clone();
    if (!clone) return;
    if (clone != g_watch_clone) {
        watch_setup(clone);
        dump_stations();
    }
    for (auto& w : g_watch) {
        std::vector<uint8_t> b(w.size);
        if (!seh_read(b.data(), (const void*)w.addr, w.size)) continue;
        if (w.last.empty()) { w.last = b; continue; }
        for (size_t o = 0; o + 8 <= w.size; o += 8) {
            uint64_t a, c;
            memcpy(&a, &w.last[o], 8);
            memcpy(&c, &b[o], 8);
            if (a == c) continue;
            unsigned& k = w.changes[o];
            ++k;
            // A field that changes all the time (a timer) is noted 60 times, then every 200th change.
            if (k <= 60 || k % 200 == 0) {
                float fa[2], fc[2];
                memcpy(fa, &a, 8);
                memcpy(fc, &c, 8);
                rlog("station: %s%p +%03zX: %016llX -> %016llX (as floats %g %g -> %g %g)%s", w.name.c_str(), (void*)w.addr, o,
                     (unsigned long long)a, (unsigned long long)c, fa[0], fa[1], fc[0], fc[1],
                     k == 60 ? " (changes often: now noted every 200th time)" : "");
            }
        }
        w.last.swap(b);
    }
    // The link search: twice a second from 8 s before the end of Custom's song to 3 s after it changed.
    static unsigned long long next_scan = 0;
    const unsigned long long ms = GetTickCount64();
    const float left = g_left.load();
    // Off: under vodka each block read took about 1 ms, so a search got through only 32-64 blocks, and
    // 130 searches in two sessions found no pointer from Custom's station to a stream.
    constexpr bool kLinkSearch = false;
    if (kLinkSearch && ms >= next_scan && ((left > 0 && left < 8.0f) || ms - g_change_ms.load() < 3000)) {
        next_scan = ms + 500;
        g_scan_clone = clone;
    }
}

} // namespace fm
