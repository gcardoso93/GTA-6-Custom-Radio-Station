// text_hook.cpp  --  give the Custom station its own wheel name (no other text is touched).
//
// Found in game_scarlett_master.exe (1.0.2.1):
//   0x375D280  GetText(ctx, labelHash, flag)            -> text source, then source->vfunc[1]
//   0x37580D0  FindTextSource(ctx, labelHash, ...)      (locked by 0xAB444B8)
//   0x3758400  walk loaded text dictionaries             -> calls 0x4FFE10 per dictionary
//   0x4FFE10   DictLookup(u32 dictionary, u32 labelHash) -> text object*, or null
//              (swiss table: 16-byte groups, entries {u32 hash, ..., object* at +8}); one caller.
//
// The PS5 mod hooked text lookup for the borrowed label and rewrote the string. Here 0x4FFE10 is
// hooked instead: a NEW label (kCustomLabel) returns a private copy of a real text object whose
// string pointer points at the user's name. Every other label goes straight to the original
// function, so no station's text is modified.

#include "text_hook.hpp"
#include "wheel_probe.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace fm {
namespace {

constexpr uintptr_t kDictLookupRva = 0x4FFE10;
constexpr uint8_t kPrologue[14] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xC8, 0xF7, 0xD0, 0xA9, 0xFF, 0xFF, 0x3F, 0x00};

using DictLookupFn = void*(__fastcall*)(uint32_t dict, uint32_t hash);
DictLookupFn g_orig = nullptr;
std::atomic<void*> g_template{nullptr};   // a real text object (for the template label)
std::atomic<void*> g_fake{nullptr};       // our object for kCustomLabel
uint32_t g_template_label = 0;
// g_mem layout: +0x000 Custom's name object, +0x020 song title object, +0x030 artist object,
// +0x400 / +0x800 name buffers, +0x1000 trampoline, +0x2000 / +0x2400 title buffers,
// +0x2800 / +0x2C00 artist buffers. Each text object is {vtable, text pointer}; the pointer is
// switched between its two buffers so a reader on another thread never sees half-written text.
uint8_t* g_mem = nullptr;
bool g_installed = false;
int g_kind = 0;                           // 1 = UTF-8, 2 = UTF-16 (as the template uses)
int g_active = 0;                         // which name buffer the fake object points at

constexpr size_t kMemSize = 0x4000;
constexpr size_t kNameBuf[2] = {0x400, 0x800};   // two 0x400-byte buffers (trampoline is at +0x1000)

// The wheel's song lines: labels joaat("<id>S") / joaat("<id>A") for a made-up text id that changes
// with every song (so the wheel never keeps stale text). 0 = no label.
constexpr uint32_t kSongTextIdBase = 9900000;
struct SongText {
    size_t obj;
    size_t buf[2];
    int active;
    std::atomic<uint32_t> label;
};
SongText g_song[2] = {{0x20, {0x2000, 0x2400}, 0, {0}}, {0x30, {0x2800, 0x2C00}, 0, {0}}};   // title, artist
std::atomic<bool> g_song_ready{false};
uint32_t g_song_n = 0;

// Writes text into a 0x400-byte buffer in the template's encoding. Returns false if it can't be encoded.
bool write_text(uint8_t* str, const std::string& text)
{
    memset(str, 0, 0x400);
    if (g_kind == 1) {
        size_t n = text.size() < 0x3FF ? text.size() : 0x3FF;
        while (n > 0 && n < text.size() && ((unsigned char)text[n] & 0xC0) == 0x80) --n;   // whole characters only
        memcpy(str, text.data(), n);
        return true;
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, reinterpret_cast<wchar_t*>(str), 0x1FF);
    if (n <= 0) {
        // Too long for the buffer: take the longest prefix that fits.
        std::wstring w(text.size() + 1, L'\0');
        const int m = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w.data(), (int)w.size());
        if (m <= 0) return false;
        wchar_t* ws = reinterpret_cast<wchar_t*>(str);
        wcsncpy(ws, w.c_str(), 0x1FE);
        ws[0x1FE] = 0;   // the failed call may have left bytes here
    }
    return true;
}

// Diagnostics: while tracing, remember every label the game finds (game threads only write here),
// with a few return addresses so the code that asked can be located.
constexpr uint32_t kTraceSlots = 4096;
constexpr int kStackDepth = 6;
struct TraceSlot {
    std::atomic<uint32_t> hash{0};
    std::atomic<uint32_t> dict{0};
    std::atomic<void*> obj{nullptr};
    void* stack[kStackDepth];
};
TraceSlot g_trace[kTraceSlots];
std::atomic<bool> g_tracing{false};
std::atomic<uint32_t> g_trace_n{0};

void trace_record(uint32_t dict, uint32_t hash, void* obj)
{
    const uint32_t i = g_trace_n.fetch_add(1);
    if (i >= kTraceSlots) return;
    // Skip this function and the detour; no allocation (the stack walk only reads unwind data).
    RtlCaptureStackBackTrace(2, kStackDepth, g_trace[i].stack, nullptr);
    g_trace[i].dict = dict;
    g_trace[i].obj = obj;
    g_trace[i].hash = hash;
}

void* __fastcall detour(uint32_t dict, uint32_t hash)
{
    if (hash == kCustomLabel) {
        if (void* f = g_fake.load()) {
            if (g_tracing.load(std::memory_order_relaxed)) trace_record(dict, hash, f);
            return f;
        }
    }
    if (g_song_ready.load(std::memory_order_acquire)) {
        for (const SongText& s : g_song) {
            if (hash && hash == s.label.load(std::memory_order_acquire)) {
                void* o = g_mem + s.obj;
                if (g_tracing.load(std::memory_order_relaxed)) trace_record(dict, hash, o);
                return o;
            }
        }
    }
    void* r = g_orig(dict, hash);
    if (r && hash == g_template_label && !g_template.load()) g_template = r;
    if (r && g_tracing.load(std::memory_order_relaxed)) trace_record(dict, hash, r);
    return r;
}

uint32_t joaat(const char* s)
{
    uint32_t h = 0;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        h += (uint8_t)c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

// Radio track labels are joaat("<text id>S") for the song and joaat("<text id>A") for the artist
// (as in GTA V). Reverse table for text ids below kMaxTextId: {hash, id * 2 + (artist ? 1 : 0)}.
constexpr uint32_t kMaxTextId = 200000;
std::vector<std::pair<uint32_t, uint32_t>> g_track_labels;

bool track_label(uint32_t hash, uint32_t* id, bool* artist)
{
    if (g_track_labels.empty()) {
        g_track_labels.reserve(kMaxTextId * 2);
        char b[16];
        for (uint32_t n = 0; n < kMaxTextId; ++n) {
            snprintf(b, sizeof b, "%uS", n);
            g_track_labels.push_back({joaat(b), n * 2});
            snprintf(b, sizeof b, "%uA", n);
            g_track_labels.push_back({joaat(b), n * 2 + 1});
        }
        std::sort(g_track_labels.begin(), g_track_labels.end());
    }
    const auto it = std::lower_bound(g_track_labels.begin(), g_track_labels.end(), std::make_pair(hash, 0u));
    if (it == g_track_labels.end() || it->first != hash) return false;
    *id = it->second / 2;
    *artist = it->second & 1;
    return true;
}

bool rd(uintptr_t a, void* out, size_t n)
{
    if (a < 0x10000) return false;
    __try { memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// NUL-terminated printable text (UTF-8) or UTF-16 at p? Returns 1 = UTF-8, 2 = UTF-16, 0 = no.
int text_kind(uintptr_t p, char* preview, size_t pn)
{
    uint8_t b[128];
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || !rd(p, b, sizeof b)) return 0;
    size_t n = 0;
    while (n < sizeof b && b[n] && (b[n] >= 0x20 || b[n] == '\t')) ++n;
    if (n >= 2 && n < sizeof b && b[n] == 0) {
        snprintf(preview, pn, "%.*s", (int)n, reinterpret_cast<char*>(b));
        return 1;
    }
    size_t w = 0;
    while (w * 2 + 1 < sizeof b && b[w * 2 + 1] == 0 && b[w * 2] >= 0x20) ++w;
    if (w >= 2 && w * 2 + 1 < sizeof b && b[w * 2] == 0 && b[w * 2 + 1] == 0) {
        size_t k = 0;
        for (; k < w && k + 1 < pn; ++k) preview[k] = (char)b[k * 2];
        preview[k] = 0;
        return 2;
    }
    return 0;
}

} // namespace

bool text_hook_install(LogFn L, uint32_t template_label)
{
    if (g_installed) return true;
    uint8_t* base = find_game_base();
    if (!base) { L("text: game image not found"); return false; }
    uint8_t* target = base + kDictLookupRva;
    uint8_t cur[14] = {};
    if (!rd((uintptr_t)target, cur, 14) || memcmp(cur, kPrologue, 14) != 0) {
        L("text: dictionary lookup not where expected (different game build?), using fallback name");
        return false;
    }
    g_template_label = template_label;
    g_mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMemSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_mem) { L("text: alloc failed"); return false; }

    // Trampoline: the 14 original bytes, then jmp [rip] back to target+14.
    uint8_t* tramp = g_mem + 0x1000;
    memcpy(tramp, kPrologue, 14);
    const uint8_t jmp_abs[6] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(tramp + 14, jmp_abs, 6);
    const uint64_t back = (uint64_t)(uintptr_t)(target + 14);
    memcpy(tramp + 20, &back, 8);
    g_orig = reinterpret_cast<DictLookupFn>(tramp);

    // Patch: jmp [rip] -> detour (exactly 14 bytes, over whole instructions).
    uint8_t patch[14];
    memcpy(patch, jmp_abs, 6);
    const uint64_t to = (uint64_t)(uintptr_t)&detour;
    memcpy(patch + 6, &to, 8);
    DWORD old = 0;
    if (!VirtualProtect(target, 14, PAGE_EXECUTE_READWRITE, &old)) { L("text: VirtualProtect failed"); return false; }
    memcpy(target, patch, 14);
    FlushInstructionCache(GetCurrentProcess(), target, 14);
    DWORD tmp;
    VirtualProtect(target, 14, old, &tmp);
    g_installed = true;
    L("text: hooked dictionary lookup at game+%X; Custom label %08X", (unsigned)kDictLookupRva, kCustomLabel);
    return true;
}

bool text_hook_have_template() { return g_template.load() != nullptr; }
bool text_hook_ready() { return g_fake.load() != nullptr; }
void text_hook_disable()
{
    g_song_ready = false;
    g_fake = nullptr;
}

bool text_hook_build(LogFn L, const std::string& name)
{
    if (g_fake.load()) return true;
    const uintptr_t t = (uintptr_t)g_template.load();
    if (!t || name.empty()) return false;
    uint8_t obj[0x100] = {};
    if (!rd(t, obj, sizeof obj)) { L("text: template object unreadable"); return false; }
    for (int off = 0; off < 0x40; off += 16) {
        L("text: template +%02X: %016llx %016llx", off, *reinterpret_cast<unsigned long long*>(obj + off),
          *reinterpret_cast<unsigned long long*>(obj + off + 8));
    }
    // Text objects are { vtable (in the game image), const char* text }: on 1.0.2.1 the text is at +8.
    const uintptr_t base = (uintptr_t)find_game_base();
    const uint64_t vt = *reinterpret_cast<uint64_t*>(obj);
    if (!base || vt < base || vt >= base + 0x10000000ull) {
        L("text: template object has no vtable at +0 (%llx); using fallback name", (unsigned long long)vt);
        return false;
    }
    const int field = 8;
    char preview[96] = {};
    const int kind = text_kind((uintptr_t)*reinterpret_cast<uint64_t*>(obj + field), preview, sizeof preview);
    if (!kind) { L("text: template +8 is not text; using fallback name"); return false; }
    L("text: template text at +%02X (%s): \"%s\"", field, kind == 1 ? "UTF-8" : "UTF-16", preview);

    uint8_t* fake = g_mem;
    memset(g_mem, 0, 0x1000);
    memcpy(fake, obj, 0x10);   // vtable + text pointer only
    g_kind = kind;
    g_active = 0;
    if (!write_text(g_mem + kNameBuf[0], name)) return false;
    const uint64_t sp = (uint64_t)(uintptr_t)(g_mem + kNameBuf[0]);
    memcpy(fake + field, &sp, 8);
    // The song title / artist objects: same model, each pointing at its first (empty) buffer.
    for (SongText& s : g_song) {
        memcpy(g_mem + s.obj, obj, 0x10);
        memset(g_mem + s.buf[0], 0, 0x400);
        const uint64_t bp = (uint64_t)(uintptr_t)(g_mem + s.buf[0]);
        memcpy(g_mem + s.obj + field, &bp, 8);
        s.active = 0;
        s.label = 0;
    }
    g_song_ready.store(true, std::memory_order_release);
    g_fake = fake;
    L("text: Custom label %08X now reads \"%s\"", kCustomLabel, name.c_str());
    return true;
}

void text_hook_trace_start()
{
    if (!g_installed) return;
    for (auto& s : g_trace) {
        s.hash = 0;
        s.obj = nullptr;
        s.dict = 0;
        memset(s.stack, 0, sizeof s.stack);
    }
    g_trace_n = 0;
    g_tracing = true;
}

void text_hook_trace_stop(LogFn L, uint32_t track_sound)
{
    if (!g_tracing.exchange(false)) return;
    Sleep(5);   // let a lookup that is mid-write finish
    const uint32_t n = g_trace_n.load() < kTraceSlots ? g_trace_n.load() : kTraceSlots;
    L("trace: %u text lookups while tracing%s (each label once; text shown as the game stores it):", g_trace_n.load(),
      g_trace_n.load() > kTraceSlots ? ", list cut short" : "");
    uint32_t seen[kTraceSlots];
    uint32_t nseen = 0;
    std::vector<uint32_t> ids;   // track text ids seen in song title / artist labels
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t h = g_trace[i].hash.load();
        void* o = g_trace[i].obj.load();
        if (!h || !o) continue;
        bool dup = false;
        for (uint32_t k = 0; k < nseen && !dup; ++k) dup = seen[k] == h;
        if (dup) continue;
        seen[nseen++] = h;
        uint64_t p = 0;
        char preview[96] = {};
        const int kind = rd((uintptr_t)o + 8, &p, 8) ? text_kind((uintptr_t)p, preview, sizeof preview) : 0;
        L("trace: label %08X dict %08X -> %s\"%s\"", h, g_trace[i].dict.load(), kind == 2 ? "(UTF-16) " : "",
          kind ? preview : "<not text>");

        uint32_t id = 0;
        bool artist = false;
        if (h != kCustomLabel && track_label(h, &id, &artist)) {
            L("trace:   = joaat(\"%u%c\"): track text id %u, %s", id, artist ? 'A' : 'S', id, artist ? "artist" : "song title");
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
            std::string st;
            const uintptr_t img = (uintptr_t)find_game_base();
            for (void* f : g_trace[i].stack) {
                if (!f) break;
                char b[32];
                const uintptr_t a = (uintptr_t)f;
                if (img && a >= img && a < img + 0x10000000ull) snprintf(b, sizeof b, " game+%llX", (unsigned long long)(a - img));
                else snprintf(b, sizeof b, " %llx", (unsigned long long)a);
                st += b;
            }
            L("trace:   asked from:%s", st.empty() ? " (no stack)" : st.c_str());
        }
    }

    // Where does the station keep the text id (and the track's sound hash)?
    if (!ids.empty()) {
        std::vector<uint32_t> values = ids;
        if (track_sound) values.push_back(track_sound);
        if (track_sound) L("trace: current track sound hash %08X (GET_CURRENT_TRACK_SOUND_NAME)", track_sound);
        probe_search_values(values, L);
    } else {
        L("trace: no song title / artist labels seen; probe again on a real station with a song playing");
    }
}

bool text_hook_set(const std::string& text)
{
    if (!g_fake.load() || !g_kind || text.empty()) return false;
    // Fill the buffer the game is NOT reading, then switch the text pointer in one aligned
    // 8-byte store, so a lookup on another thread sees either the old or the new name.
    const int next = g_active ^ 1;
    if (!write_text(g_mem + kNameBuf[next], text)) return false;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(g_mem + 8), (LONG64)(uintptr_t)(g_mem + kNameBuf[next]));
    g_active = next;
    return true;
}

bool text_hook_set_song(const std::string& title, const std::string& artist)
{
    if (!g_fake.load() || !g_kind || !g_song_ready.load()) return false;
    const uint32_t id = kSongTextIdBase + (g_song_n++ % 10000);
    const std::string* text[2] = {&title, &artist};
    for (int i = 0; i < 2; ++i) {
        SongText& s = g_song[i];
        if (text[i]->empty()) { s.label.store(0, std::memory_order_release); continue; }
        // Fill the buffer the game is not reading, switch the pointer, then publish the new label.
        const int next = s.active ^ 1;
        if (!write_text(g_mem + s.buf[next], *text[i])) { s.label.store(0, std::memory_order_release); continue; }
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(g_mem + s.obj + 8), (LONG64)(uintptr_t)(g_mem + s.buf[next]));
        s.active = next;
        char b[16];
        snprintf(b, sizeof b, "%u%c", id, i == 0 ? 'S' : 'A');
        s.label.store(joaat(b), std::memory_order_release);
    }
    return true;
}

uint32_t text_hook_song_label(bool artist)
{
    if (!g_fake.load(std::memory_order_relaxed)) return 0;
    return g_song[artist ? 1 : 0].label.load(std::memory_order_acquire);
}

} // namespace fm
