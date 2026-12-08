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

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace fm {
namespace {

constexpr uintptr_t kDictLookupRva = 0x4FFE10;
constexpr uint8_t kPrologue[14] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xC8, 0xF7, 0xD0, 0xA9, 0xFF, 0xFF, 0x3F, 0x00};

using DictLookupFn = void*(__fastcall*)(uint32_t dict, uint32_t hash);
DictLookupFn g_orig = nullptr;
std::atomic<void*> g_template{nullptr};   // a real text object (for the template label)
std::atomic<void*> g_fake{nullptr};       // our object for kCustomLabel
uint32_t g_template_label = 0;
uint8_t* g_mem = nullptr;                 // fake object at +0, name buffers at +0x400 / +0x800
bool g_installed = false;
int g_kind = 0;                           // 1 = UTF-8, 2 = UTF-16 (as the template uses)
int g_active = 0;                         // which name buffer the fake object points at

constexpr size_t kNameBuf[2] = {0x400, 0x800};   // two 0x400-byte buffers (trampoline is at +0x1000)

// Writes text into name buffer i in the template's encoding. Returns false if it can't be encoded.
bool write_name(int i, const std::string& text)
{
    uint8_t* str = g_mem + kNameBuf[i];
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

// Diagnostics: while tracing, remember every label the game finds (game threads only write here).
constexpr uint32_t kTraceSlots = 4096;
struct TraceSlot {
    std::atomic<uint32_t> hash{0};
    std::atomic<uint32_t> dict{0};
    std::atomic<void*> obj{nullptr};
};
TraceSlot g_trace[kTraceSlots];
std::atomic<bool> g_tracing{false};
std::atomic<uint32_t> g_trace_n{0};

void* __fastcall detour(uint32_t dict, uint32_t hash)
{
    if (hash == kCustomLabel) {
        if (void* f = g_fake.load()) {
            if (g_tracing.load(std::memory_order_relaxed)) {
                const uint32_t i = g_trace_n.fetch_add(1);
                if (i < kTraceSlots) { g_trace[i].dict = dict; g_trace[i].obj = f; g_trace[i].hash = hash; }
            }
            return f;
        }
    }
    void* r = g_orig(dict, hash);
    if (r && hash == g_template_label && !g_template.load()) g_template = r;
    if (r && g_tracing.load(std::memory_order_relaxed)) {
        const uint32_t i = g_trace_n.fetch_add(1);
        if (i < kTraceSlots) { g_trace[i].dict = dict; g_trace[i].obj = r; g_trace[i].hash = hash; }
    }
    return r;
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
    g_mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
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
void text_hook_disable() { g_fake = nullptr; }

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
    if (!write_name(0, name)) return false;
    const uint64_t sp = (uint64_t)(uintptr_t)(g_mem + kNameBuf[0]);
    memcpy(fake + field, &sp, 8);
    g_fake = fake;
    L("text: Custom label %08X now reads \"%s\"", kCustomLabel, name.c_str());
    return true;
}

void text_hook_trace_start()
{
    if (!g_installed) return;
    for (auto& s : g_trace) { s.hash = 0; s.obj = nullptr; s.dict = 0; }
    g_trace_n = 0;
    g_tracing = true;
}

void text_hook_trace_stop(LogFn L)
{
    if (!g_tracing.exchange(false)) return;
    Sleep(5);   // let a lookup that is mid-write finish
    const uint32_t n = g_trace_n.load() < kTraceSlots ? g_trace_n.load() : kTraceSlots;
    L("trace: %u text lookups while tracing%s (each label once; text shown as the game stores it):", g_trace_n.load(),
      g_trace_n.load() > kTraceSlots ? ", list cut short" : "");
    uint32_t seen[kTraceSlots];
    uint32_t nseen = 0;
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
    }
}

bool text_hook_set(const std::string& text)
{
    if (!g_fake.load() || !g_kind || text.empty()) return false;
    // Fill the buffer the game is NOT reading, then switch the text pointer in one aligned
    // 8-byte store, so a lookup on another thread sees either the old or the new name.
    const int next = g_active ^ 1;
    if (!write_name(next, text)) return false;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(g_mem + 8), (LONG64)(uintptr_t)(g_mem + kNameBuf[next]));
    g_active = next;
    return true;
}

} // namespace fm
