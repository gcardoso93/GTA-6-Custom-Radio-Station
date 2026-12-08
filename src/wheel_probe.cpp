// wheel_probe.cpp  --  read-only survey of the radio wheel data on the PC (Xbox) build.
//
// Goal: find what the PS5 GTA6-FM wrote to put "Custom" on the wheel, on the PC build.
// The PS5 code (src/player/game.c) worked on the radio object it found at eboot+0xDCEC6C0:
//     +0x008 UI table (hash/icon entries, 0x18 each)   +0x010 u16 table count
//     +0x040 station pointer list                       +0x840 u32 total station count
//     +0x964 u32 stations on the wheel                  +0x978 u32 "list changed" flag
//     +0xF68 current station                            +0xF98 vehicle   +0x1008 u8 radio on
//     station +0x368 -> asset, asset +0x08 = name hash
// VISE's RE notes for PC 1.0.2.1: the radio object pointer is at image+0x0AB5CDF8 (+0x08/+0x10
// table, same as PS5), but the station's asset pointer is at +0x360 (PS5: +0x368).
//
// This probe only READS memory (every read is SEH-guarded). It uses the station hashes the game
// itself reports through natives to recognise station objects, then logs where each PS5 field
// lives on PC. Nothing is written.

#include "wheel_probe.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

namespace fm {
namespace {

constexpr uintptr_t kAnchorRva = 0x496AAF;      // same unique code the no-vignette/FOV plugins anchor on
constexpr uintptr_t kRadioPtrRva = 0x0AB5CDF8;  // audRadioAudioEntity* (VISE re-deep notes)
constexpr uint8_t kAnchorBytes[] = {0x80, 0x3D, 0, 0, 0, 0, 0x01, 0x75, 0x27, 0x48, 0x8D,
                                    0x0D, 0,    0, 0, 0, 0xBA, 0x90, 0xBD, 0x91, 0x17};
constexpr char kAnchorMask[] = "xx????xxxxxx????xxxxx";

uint8_t* g_base = nullptr;

bool rd(uintptr_t a, void* out, size_t n)
{
    if (a < 0x10000) return false;
    __try {
        memcpy(out, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
uint64_t rq(uintptr_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
uint32_t rd32(uintptr_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }
uint16_t rd16(uintptr_t a) { uint16_t v = 0; rd(a, &v, 2); return v; }
uint8_t rd8(uintptr_t a) { uint8_t v = 0; rd(a, &v, 1); return v; }

bool match_at(const uint8_t* p)
{
    for (size_t i = 0; i < sizeof(kAnchorBytes); ++i)
        if (kAnchorMask[i] == 'x' && p[i] != kAnchorBytes[i]) return false;
    return true;
}

uint8_t* scan_region(const uint8_t* base, size_t size)
{
    __try {
        if (size < sizeof(kAnchorBytes)) return nullptr;
        const size_t last = size - sizeof(kAnchorBytes);
        for (size_t i = 0; i <= last; ++i)
            if (base[i] == kAnchorBytes[0] && match_at(base + i)) return const_cast<uint8_t*>(base) + i;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

} // namespace

uint8_t* find_game_base()
{
    if (g_base) return g_base;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&find_game_base), &self);
    const uint8_t* self_lo = reinterpret_cast<const uint8_t*>(self);
    const uint8_t* self_hi = self_lo;
    if (self) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(self);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(self_lo + dos->e_lfanew);
        self_hi = self_lo + nt->OptionalHeader.SizeOfImage;
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uint8_t* addr = static_cast<const uint8_t*>(si.lpMinimumApplicationAddress);
    const uint8_t* end = static_cast<const uint8_t*>(si.lpMaximumApplicationAddress);
    MEMORY_BASIC_INFORMATION mbi;
    while (addr < end && VirtualQuery(addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const uint8_t* b = static_cast<const uint8_t*>(mbi.BaseAddress);
        const size_t sz = mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        const bool exec = prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
        const bool is_self = b < self_hi && b + sz > self_lo;
        if (mbi.State == MEM_COMMIT && exec && !(mbi.Protect & PAGE_GUARD) && !is_self) {
            if (uint8_t* hit = scan_region(b, sz)) { g_base = hit - kAnchorRva; return g_base; }
        }
        if (b + sz <= addr) break;
        addr = b + sz;
    }
    return nullptr;
}

namespace {

struct Known {
    const std::vector<uint32_t>* hashes;
    uint32_t cur;
    bool has(uint32_t h) const
    {
        if (!h) return false;
        if (h == cur) return true;
        for (uint32_t k : *hashes) if (k == h) return true;
        return false;
    }
};

// A station object: its asset pointer (at +0x360 on PC per VISE notes, +0x368 on PS5) points at
// a RadioStationSettings whose +0x08 is one of the station hashes the game reported.
int station_asset_off(uintptr_t s, const Known& k, uint32_t* hash_out)
{
    if (s < 0x10000 || (s & 7)) return -1;
    for (int off : {0x360, 0x368}) {
        const uint64_t asset = rq(s + off);
        if (!asset) continue;
        const uint32_t h = rd32(asset + 8);
        if (k.has(h)) { if (hash_out) *hash_out = h; return off; }
    }
    return -1;
}

} // namespace

void run_wheel_probe(const ProbeInput& in, LogFn L)
{
    L("probe: ===== radio wheel probe (read-only) =====");
    L("probe: natives: current station %08X, index %d, radio on %d, unlocked stations %d",
      in.cur_hash, in.cur_index, in.radio_on ? 1 : 0, in.unlocked);
    {
        std::string line;
        char b[16];
        for (size_t i = 0; i < in.hashes.size(); ++i) {
            snprintf(b, sizeof b, "%s%08X", i ? " " : "", in.hashes[i]);
            line += b;
        }
        L("probe: station hashes: %s", line.c_str());
    }
    if (!in.cur_hash)
        L("probe: WARNING radio is OFF; tune the car radio to a real station and probe again for best results");

    uint8_t* base = find_game_base();
    if (!base) { L("probe: could not find the game image (anchor signature missing)"); return; }
    L("probe: game image base %p", static_cast<void*>(base));

    const uintptr_t obj = (uintptr_t)rq((uintptr_t)base + kRadioPtrRva);
    L("probe: [base+0x%X] radio object = %p", (unsigned)kRadioPtrRva, reinterpret_cast<void*>(obj));
    if (!obj) { L("probe: radio object pointer is null"); return; }

    const Known known{&in.hashes, in.cur_hash};

    // PS5 offsets read as-is, for direct comparison.
    L("probe: at PS5 offsets: +0x840=%u +0x964=%u +0x978=%u +0xF68=%llx +0xF98=%llx +0x1008=%u",
      rd32(obj + 0x840), rd32(obj + 0x964), rd32(obj + 0x978), (unsigned long long)rq(obj + 0xF68),
      (unsigned long long)rq(obj + 0xF98), rd8(obj + 0x1008));

    // Walk the first 0x2000 bytes: every qword that is a recognised station pointer.
    constexpr size_t kSpan = 0x2000;
    struct Hit { size_t off; uintptr_t s; uint32_t h; int aoff; };
    std::vector<Hit> hits;
    for (size_t off = 0; off < kSpan; off += 8) {
        const uintptr_t q = (uintptr_t)rq(obj + off);
        uint32_t h = 0;
        const int aoff = station_asset_off(q, known, &h);
        if (aoff >= 0) hits.push_back({off, q, h, aoff});
    }
    L("probe: %zu station pointers inside the radio object", hits.size());

    // Group into contiguous runs (the station list) and single pointers (current station etc.).
    size_t list_off = 0, list_len = 0;
    for (size_t i = 0; i < hits.size();) {
        size_t j = i + 1;
        while (j < hits.size() && hits[j].off == hits[j - 1].off + 8) ++j;
        const size_t len = j - i;
        L("probe:   run at +0x%zX, %zu stations (first %08X, asset at station+0x%X)", hits[i].off, len, hits[i].h,
          (unsigned)hits[i].aoff);
        if (len > list_len) { list_len = len; list_off = hits[i].off; }
        if (len <= 2)
            for (size_t k = i; k < j; ++k)
                L("probe:   single +0x%zX -> %llx hash %08X%s", hits[k].off, (unsigned long long)hits[k].s, hits[k].h,
                  hits[k].h == in.cur_hash ? "  <== CURRENT STATION" : "");
        i = j;
    }
    if (!list_len) { L("probe: no station list found; send this log"); return; }
    L("probe: station list = +0x%zX (%zu entries recognised)", list_off, list_len);

    // Full list with the wheel stations flagged; the list may continue past recognised hashes.
    uintptr_t cur_station = 0;
    for (size_t i = 0; i < 300; ++i) {
        const uintptr_t s = (uintptr_t)rq(obj + list_off + i * 8);
        if (!s) { L("probe:   list[%zu] = null (end)", i); break; }
        const uint64_t a360 = rq(s + 0x360), a368 = rq(s + 0x368);
        const uint32_t h360 = a360 ? rd32(a360 + 8) : 0, h368 = a368 ? rd32(a368 + 8) : 0;
        if (i < 40 || known.has(h360) || known.has(h368))
            L("probe:   list[%zu] %llx  h@360=%08X h@368=%08X%s", i, (unsigned long long)s, h360, h368,
              (h360 == in.cur_hash || h368 == in.cur_hash) && in.cur_hash ? "  <== current" : "");
        if ((h360 == in.cur_hash || h368 == in.cur_hash) && in.cur_hash) cur_station = s;
        if (i >= 40 && !known.has(h360) && !known.has(h368) && i > list_len + 8) {
            L("probe:   (stopping dump at %zu)", i);
            break;
        }
    }

    // Small u32 fields that could be the counts (PS5: total +0x840, wheel +0x964).
    {
        std::string line;
        char b[48];
        for (size_t off = 0; off < kSpan; off += 4) {
            const uint32_t v = rd32(obj + off);
            const bool near_list = v + 3 >= list_len && v <= list_len + 3;
            const bool near_unl = in.unlocked > 0 && v + 2 >= (uint32_t)in.unlocked && v <= (uint32_t)in.unlocked + 2;
            if ((near_list || near_unl) && v >= 5 && v < 400) {
                snprintf(b, sizeof b, " +0x%zX=%u", off, v);
                line += b;
            }
        }
        L("probe: count candidates (u32 near %zu or %d):%s", list_len, in.unlocked, line.c_str());
    }

    // Pointers to the current station anywhere in the object (PS5 +0xF68).
    if (cur_station) {
        std::string line;
        char b[24];
        for (size_t off = 0; off < kSpan; off += 8)
            if ((uintptr_t)rq(obj + off) == cur_station && (off < list_off || off >= list_off + 300 * 8)) {
                snprintf(b, sizeof b, " +0x%zX", off);
                line += b;
            }
        L("probe: current-station pointer at:%s", line.empty() ? " (none outside the list)" : line.c_str());

        // Station struct self-pointers (PS5 template check: +0x0->+0x0, +0x18->+0x20, +0x198->+0x1A0, +0x270->+0x278).
        line.clear();
        for (size_t k = 0; k < 0x700; k += 8) {
            const uint64_t v = rq(cur_station + k);
            if (v >= cur_station && v < cur_station + 0x1000) {
                snprintf(b, sizeof b, " +0x%zX->+0x%llX", k, (unsigned long long)(v - cur_station));
                line += b;
            }
        }
        L("probe: current station %llx self-pointers:%s", (unsigned long long)cur_station, line.c_str());
        const uint64_t asset = rq(cur_station + 0x360);
        L("probe: current station +0x624=%08X  asset(+0x360)=%llx asset+0x38=%08X asset+0x3C=%08X",
          rd32(cur_station + 0x624), (unsigned long long)asset, rd32(asset + 0x38), rd32(asset + 0x3C));
    }

    // UI name/icon table (PS5: +0x08 pointer, +0x10 u16 count, 0x18-byte entries {hash, hash2, icon ptr}).
    const uint64_t tab = rq(obj + 0x8);
    const uint16_t tcnt = rd16(obj + 0x10);
    L("probe: UI table +0x8=%llx count(+0x10)=%u", (unsigned long long)tab, tcnt);
    if (tab && tcnt && tcnt <= 128) {
        for (uint16_t i = 0; i < tcnt; ++i) {
            const uintptr_t e = (uintptr_t)tab + i * 0x18u;
            const uint32_t h0 = rd32(e), h1 = rd32(e + 4);
            const uint64_t p = rq(e + 8), x = rq(e + 0x10);
            L("probe:   ui[%u] %08X %08X %llx %llx%s%s", i, h0, h1, (unsigned long long)p, (unsigned long long)x,
              h0 == 0xFD094486u ? "  <== PS5 slot fd094486" : "", h0 == 0x914C61B6u ? "  <== PS5 icon donor" : "");
        }
    }
    L("probe: ===== end of probe =====");
}

void probe_search_values(const std::vector<uint32_t>& values, LogFn L)
{
    if (values.empty()) return;
    uint8_t* base = find_game_base();
    if (!base) return;
    const uintptr_t radio = (uintptr_t)rq((uintptr_t)base + kRadioPtrRva);
    const uintptr_t cur = radio ? (uintptr_t)rq(radio + 0xF60) : 0;
    if (!cur) { L("search: no current station"); return; }
    const uint64_t asset = rq(cur + 0x360);
    L("search: current station %llx (hash %08X); looking for %zu value(s), 3 pointer levels deep",
      (unsigned long long)cur, asset ? rd32(asset + 8) : 0, values.size());

    // Breadth-first over every pointer-looking qword; each node is read in 0x100 chunks (SEH-guarded).
    struct Node { uintptr_t a; uint32_t size; int depth; int parent; uint32_t off; };
    struct Hit { int node; uint32_t off; uint32_t value; };
    constexpr size_t kMaxNodes = 6000;
    std::vector<Node> nodes;
    std::vector<Hit> hits;
    std::unordered_set<uintptr_t> seen;
    std::vector<uint8_t> buf;
    nodes.push_back({cur, 0x700, 0, -1, 0});
    seen.insert(cur);
    for (size_t i = 0; i < nodes.size(); ++i) {
        const Node n = nodes[i];
        buf.assign(n.size, 0);
        uint32_t got = 0;
        while (got < n.size && rd(n.a + got, buf.data() + got, 0x100)) got += 0x100;
        for (uint32_t o = 0; o + 4 <= got; o += 4) {
            uint32_t v;
            memcpy(&v, buf.data() + o, 4);
            for (uint32_t want : values)
                if (v == want) hits.push_back({(int)i, o, v});
        }
        if (n.depth >= 3) continue;
        for (uint32_t o = 0; o + 8 <= got && nodes.size() < kMaxNodes; o += 8) {
            uint64_t q;
            memcpy(&q, buf.data() + o, 8);
            if (q < 0x10000 || q > 0x7FFFFFFFFFFFull || (q & 7)) continue;
            if (!seen.insert((uintptr_t)q).second) continue;
            nodes.push_back({(uintptr_t)q, n.depth == 0 ? 0x800u : 0x400u, n.depth + 1, (int)i, o});
        }
    }
    L("search: %zu memory blocks read, %zu match(es)%s", nodes.size(), hits.size(),
      nodes.size() >= kMaxNodes ? " (block limit reached)" : "");

    const uintptr_t img = (uintptr_t)base;
    size_t logged = 0;
    for (int depth = 0; depth <= 3; ++depth) {
        for (const Hit& h : hits) {
            if (nodes[h.node].depth != depth) continue;
            if (++logged > 80) { L("search: (more matches not shown)"); return; }
            // Path from the station: station+0xA->+0xB->+0xC means [[station+0xA]+0xB]+0xC.
            int chain[8];
            int nc = 0;
            for (int k = h.node; k > 0 && nc < 8; k = nodes[k].parent) chain[nc++] = k;
            std::string path = "station";
            char b[48];
            for (int k = nc - 1; k >= 0; --k) {
                snprintf(b, sizeof b, "+0x%X->", nodes[chain[k]].off);
                path += b;
            }
            snprintf(b, sizeof b, "+0x%X", h.off);
            path += b;
            const uintptr_t at = nodes[h.node].a + h.off;
            uint32_t ctx[8] = {};
            rd(at - 16, ctx, sizeof ctx);
            char where[40] = "";
            if (nodes[h.node].a >= img && nodes[h.node].a < img + 0x10000000ull)
                snprintf(where, sizeof where, " (block in game image +%llX)", (unsigned long long)(nodes[h.node].a - img));
            L("search: %08X (%u) at %s  [%llx]%s  around: %08X %08X %08X %08X | %08X %08X %08X %08X", h.value, h.value,
              path.c_str(), (unsigned long long)at, where, ctx[0], ctx[1], ctx[2], ctx[3], ctx[4], ctx[5], ctx[6], ctx[7]);
        }
    }
}

} // namespace fm
