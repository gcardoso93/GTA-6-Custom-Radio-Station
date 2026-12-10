// game_audio.cpp  --  see game_audio.hpp.
#include "game_audio.hpp"
#include "wheel_probe.hpp"   // find_game_base

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fm {
namespace {

#include "station_table.inc"   // generated from the research catalog: audio.rpf offset -> station, song, length

// GTA VI 1.0.2.1: where xapu.dll!XApuEnqueueCommand's address is kept in the game's import table.
constexpr uintptr_t kEnqueueIatRva = 0x6794158;
// ... and xapu.dll!XApuDequeueResult's. The decoded sound is changed when the game collects it here: a
// runner may decode on its own threads after XApuEnqueueCommand returns (vodka's LARP_AUDIO_ASYNC), and
// then only a result the game dequeues is sure to hold the decoded packet.
constexpr uintptr_t kDequeueIatRva = 0x6794148;
constexpr uint32_t kActivate = 1, kDeactivate = 2, kProcess = 3;
constexpr unsigned kRate = 48000;                  // the game's decode rate
constexpr size_t kRing = kRate * 4;                // 4 s of your music, stereo
constexpr uint64_t kLead = kRate * 35 / 100;       // a new stream starts this far behind the newest sample
constexpr uint64_t kTooOld = kRate * 2;            // a stream further behind than this jumps forward
constexpr float kSameLength = 0.2f;                // seconds
constexpr uint8_t kCustomSource = 1;               // Custom's songs come from radio_back_country

using EnqueueFn = HRESULT (*)(void* handle, const uint8_t* command, uint32_t* total);
using DequeueFn = HRESULT (*)(void* handle, uint8_t* result);

LogFn g_log = nullptr;
void** g_slot = nullptr;
std::atomic<EnqueueFn> g_next{nullptr};
void** g_dq_slot = nullptr;
std::atomic<DequeueFn> g_dq_next{nullptr};
std::atomic<bool> g_on{false};

// ---- fingerprints: crc32(previous packet) << 32 | crc32(packet) -> catalog item (1-based) ----
std::vector<std::pair<uint64_t, uint32_t>> g_index;
uint32_t g_crc[256];

void crc_init()
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crc[i] = c;
    }
}

uint32_t crc32(const uint8_t* p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = g_crc[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// The DJ's own recordings (dj-index.lsix, made from the game's audio files by make_dj_index.py):
// 1 = Back Country's DJ lines at the end of songs, 2 = its song intros.
std::vector<std::pair<uint64_t, uint32_t>> g_dj_index;

uint32_t index_find(const std::vector<std::pair<uint64_t, uint32_t>>& index, uint64_t key)
{
    auto it = std::lower_bound(index.begin(), index.end(), std::make_pair(key, 0u));
    return it != index.end() && it->first == key ? it->second : 0;
}
uint32_t index_find(uint64_t key) { return index_find(g_index, key); }

bool load_index(const std::wstring& path, std::vector<std::pair<uint64_t, uint32_t>>& g_index)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    static const char kMagic[8] = {'L', 'S', 'I', 'X', 1, 0, 0, 0};
    char hdr[12] = {};
    uint32_t n = 0;
    bool ok = fread(hdr, 1, 12, f) == 12 && memcmp(hdr, kMagic, 8) == 0;
    if (ok) {
        memcpy(&n, hdr + 8, 4);
        std::vector<uint8_t> raw((size_t)n * 12);
        ok = n > 0 && fread(raw.data(), 1, raw.size(), f) == raw.size();
        if (ok) {
            g_index.resize(n);
            for (uint32_t i = 0; i < n; ++i) {
                memcpy(&g_index[i].first, &raw[(size_t)i * 12], 8);
                memcpy(&g_index[i].second, &raw[(size_t)i * 12 + 8], 4);
            }
            if (!std::is_sorted(g_index.begin(), g_index.end())) std::sort(g_index.begin(), g_index.end());
        }
    }
    fclose(f);
    return ok;
}

// ---- song lengths ----
constexpr size_t kStations = sizeof(kStationHashes) / sizeof(kStationHashes[0]);
constexpr size_t kItems = sizeof(kCatalog) / sizeof(kCatalog[0]);
std::atomic<float> g_custom_len{0.0f};
std::atomic<float> g_station_len[kStations];

std::atomic<unsigned long long> g_custom_song_ms{0};   // when Custom's current song started (tick time)
std::atomic<bool> g_custom_playing{false};              // Custom is heard (your car or a speaker near you)
std::atomic<unsigned long long> g_flush_ms{0};          // when the last new song / skip / station switch began
std::atomic<int> g_our_cat{-1};                         // catalog station of the songs ours play (diagnostics)
std::atomic<long long> g_dj_muted{0};

// 0: not Custom's song. 1: Custom's song. 2: Custom's song, but a real station plays the very same song
// right now (Custom shares Back Country's songs), so the stream could be either.
int is_custom_song(float len)
{
    const float c = g_custom_len.load();
    // The game's length for the playing song is a little under the catalog's (about 0.05-0.1 s).
    const float dc = std::fabs(c - len);
    if (len <= 0 || c <= 0 || dc > kSameLength) return 0;
    int result = 1;
    for (size_t i = 0; i < kStations; ++i) {
        const float v = g_station_len[i].load();
        if (v <= 0) continue;
        if (std::fabs(v - c) < 0.02f) result = 2;            // the same song as Custom's, on a real station
        else if (std::fabs(v - len) <= dc) return 0;         // another station's song of nearly the same length
    }
    return result;
}

// ---- your music: a ring of stereo float at 48 kHz ----
std::mutex g_ring_mu;
std::vector<float> g_ring(kRing * 2);
uint64_t g_written = 0;            // frames written so far
uint64_t g_flush_at = 0;           // frame where the newest song / skip starts
unsigned g_in_rate = 0;
double g_in_pos = 1.0;             // resampler read position in g_work
std::vector<float> g_work;         // last 3 input frames, then the new ones (stereo)

// ---- decode streams ----
struct Stream {
    bool have_prev = false;
    uint32_t prev_crc = 0;
    bool custom = false;
    bool cursor_set = false;
    uint64_t cursor = 0;
    // Packets, matched and replaced ones (counters), the catalog item it plays, its channels.
    uint32_t packets = 0, matched = 0, replaced = 0, item = 0, ch = 0;
    bool dj = false;                 // silenced as Custom's DJ
    bool dj_noted = false;           // "left alone" logged once
    bool hush_logged = false;        // silenced while your music carried over: logged once
    uint32_t stream_id = 0;          // research: the stream id, and its Activate command
    bool has_act = false;
    uint8_t act[64] = {};
    unsigned long long last_ms = 0;  // last packet
    bool ever_item = false;
    uint32_t reject_logged = 0;      // the item whose "not Custom's" reason was logged
    bool provisional = false;        // taken as Custom's next song before it's recognized (see g_end)
    unsigned long long prov_ms = 0;
    unsigned long long start_ms = 0; // its first packet
    bool handed_over = false;        // Custom's stream that stopped: its place went to the next song
    uint64_t gap = 0;                // frames of silence in a row: your music wasn't there in time
    uint64_t gap_flush = 0;          // g_flush_at when the gap began (a new song or skip isn't a stutter)
};
std::mutex g_st_mu;
std::unordered_map<uint64_t, Stream> g_streams;   // key: connection handle ^ stream id
// Where Custom's last stream ended (under g_st_mu). Every few minutes the game moves on to its next song:
// the new stream picks up your music right there, before it's recognized, so the music doesn't stutter.
struct StreamEnd { bool valid = false; unsigned long long ms = 0; uint64_t cursor = 0; };
StreamEnd g_end;
// Diagnostics: when Custom's last stream stopped, and why (a song change that wasn't carried over).
unsigned long long g_custom_stop_ms = 0;
uint32_t g_custom_stop_item = 0;
const char* g_custom_stop_how = "";
constexpr unsigned long long kEndWindowMs = 1000;   // a new stream this soon after is taken as the next song
// Not recognized as Custom's song by then: it isn't. The next song is usually recognized within 1-7 packets
// (30 ms), sometimes only after about 25 (300 ms); a stream of another station (switching stations right
// then) gets at most this much of your music.
constexpr unsigned long long kProvisionalMs = 600;
std::atomic<unsigned long long> g_last_heard{0};
std::atomic<long long> g_replaced{0}, g_missed{0};

uint64_t stream_key(void* h, uint32_t stream) { return (uint64_t)(uintptr_t)h * 0x9E3779B97F4A7C15ull ^ stream; }

bool seh_copy(void* dst, const void* src, size_t n)
{
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool seh_zero(void* dst, size_t n)
{
    __try { memset(dst, 0, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Writes `frames` of your music for this stream into the game's decoded buffer.
// quiet: the stream is coming back after a pause, so falling behind is expected.
void fill(Stream& s, float* out, uint32_t frames, uint32_t ch, bool quiet)
{
    static thread_local std::vector<float> tmp;
    tmp.assign((size_t)frames * ch, 0.0f);
    uint64_t ended_gap = 0, jumped = 0;
    {
        std::lock_guard<std::mutex> lk(g_ring_mu);
        const uint64_t w = g_written;
        if (s.cursor_set && s.cursor + kTooOld < w && !quiet) jumped = w - s.cursor;
        if (!s.cursor_set || s.cursor + kTooOld < w || s.cursor > w) {
            s.cursor = w > kLead ? w - kLead : 0;
            s.cursor_set = true;
        }
        if (s.cursor < g_flush_at) s.cursor = g_flush_at;   // skipped: the old audio is not played out
        uint32_t i = 0;
        for (; i < frames && s.cursor < w; ++i, ++s.cursor) {
            const size_t k = (size_t)(s.cursor % kRing) * 2;
            if (ch == 2) { tmp[i * 2] = g_ring[k]; tmp[i * 2 + 1] = g_ring[k + 1]; }
            else tmp[i] = 0.5f * (g_ring[k] + g_ring[k + 1]);
        }
        // Diagnostics for stutters: a short run of silence in the middle of a song means your music
        // wasn't there in time. Long gaps are pauses; a gap over a new song or skip is the song starting.
        if (i < frames) {
            // A gap that starts just after a new song, skip or station switch is the music starting.
            if (s.gap == 0) s.gap_flush = GetTickCount64() - g_flush_ms.load() < 1500 ? ~0ull : g_flush_at;
            s.gap += frames - i;
        } else if (s.gap) {
            if (s.gap_flush == g_flush_at && s.gap < kRate * 3) ended_gap = s.gap;
            s.gap = 0;
        }
    }
    static std::atomic<int> s_gap_logs{40};
    if ((ended_gap || jumped) && g_log && s_gap_logs.fetch_sub(1) > 0) {
        if (ended_gap) g_log("game-sound: your music stuttered: %llu ms of silence (it wasn't ready in time)",
                             (unsigned long long)(ended_gap * 1000 / kRate));
        else g_log("game-sound: the game fell %llu ms behind your music and jumped ahead",
                   (unsigned long long)(jumped * 1000 / kRate));
    }
    seh_copy(out, tmp.data(), tmp.size() * sizeof(float));
}

// A PROCESS command whose decoded sound is changed when the game dequeues its result (PR #12).
struct Pending {
    uint64_t key = 0;        // stream_key(handle, stream)
    uint32_t stream = 0, sequence = 0;
    bool custom = false, dj = false, quiet = false;
    uintptr_t out = 0;
    uint32_t frames = 0, out_len = 0;
};
std::unordered_map<void*, std::deque<Pending>> g_pending;   // by connection handle, in enqueue order
constexpr size_t kMaxPending = 1024;                        // per connection; older ones are dropped
std::atomic<long long> g_unmatched{0};

// Changes one decoded packet: silence for the DJ, your music for Custom's song. Called with g_st_mu held.
void apply(const Pending& p)
{
    if (!p.out || !p.frames) return;
    Stream& s = g_streams[p.key];
    if (p.dj) {
        const uint32_t ch = s.ch ? s.ch : 1;
        seh_zero(reinterpret_cast<void*>(p.out), (std::min)(p.out_len, p.frames * 4u * ch));
    }
    if (p.custom) {
        ++s.replaced;
        const uint32_t ch = p.out_len / (4 * p.frames) >= 2 ? 2 : 1;
        const uint32_t n = (std::min)(p.frames, p.out_len / (4 * ch));
        fill(s, reinterpret_cast<float*>(p.out), n, ch, p.quiet);
        g_last_heard = GetTickCount64();
        ++g_replaced;
    }
}

// Research (a real station later): who hands a radio song's packets to the decoder, what the stream's
// Activate command holds, and the raw packets of a few songs, saved to files. Only while g_research is on.
std::atomic<bool> g_research{false};
std::wstring g_research_dir;
std::atomic<int> g_research_notes{24};
uint64_t g_dump_key = 0;        // the stream whose packets are being saved (under g_st_mu)
FILE* g_dump = nullptr;
int g_dump_left = 0, g_dumps_done = 0;

std::string hex(const uint8_t* p, size_t n)
{
    std::string s;
    char b[4];
    for (size_t i = 0; i < n; ++i) { snprintf(b, sizeof b, "%02X", p[i]); s += b; if (i % 8 == 7 && i + 1 < n) s += ' '; }
    return s;
}

std::string where(const void* a)
{
    HMODULE m = nullptr;
    char b[320];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)a, &m) && m) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* name = strrchr(path, '\\');
        snprintf(b, sizeof b, "%s+0x%llX", name ? name + 1 : path, (unsigned long long)((uintptr_t)a - (uintptr_t)m));
    } else {
        MEMORY_BASIC_INFORMATION mi{};
        if (VirtualQuery(a, &mi, sizeof mi))
            snprintf(b, sizeof b, "%p (alloc %p +0x%llX, type %lX, protect %lX)", a, mi.AllocationBase,
                     (unsigned long long)((uintptr_t)a - (uintptr_t)mi.AllocationBase), mi.Type, mi.Protect);
        else snprintf(b, sizeof b, "%p", a);
    }
    return b;
}

// First packet of a stream found to be a song: where it came from. Called with g_st_mu held.
void research_note(const Stream& s, uint32_t item, bool custom, const uint8_t* c, uintptr_t in_ptr,
                   const uint8_t* pkt, uint32_t in_len)
{
    if (!g_log || g_research_notes.fetch_sub(1) <= 0) return;
    const CatItem& ci = kCatalog[item - 1];
    g_log("research: %s (%s, %.1f s, %s) on stream %08X after %u packets; activate: %s", ci.title, ci.role,
          ci.seconds, custom ? "Custom's" : "not Custom's", (unsigned)s.stream_id, s.packets,
          s.has_act ? hex(s.act, sizeof s.act).c_str() : "(not seen)");
    if (s.has_act)
        for (size_t o = 8; o + 8 <= sizeof s.act; o += 8) {
            uintptr_t v;
            memcpy(&v, s.act + o, 8);
            uint8_t d[64];
            if (v > 0x10000 && v < 0x7FFFFFFFFFFFull && (v & 7) == 0 && seh_copy(d, (const void*)v, sizeof d))
                g_log("research:   activate+%zu -> %s: %s", o, where((const void*)v).c_str(), hex(d, sizeof d).c_str());
        }
    g_log("research:   process header: %s", hex(c, 36).c_str());
    g_log("research:   packet (%u bytes) at %s: %s", in_len, where((const void*)in_ptr).c_str(),
          hex(pkt, (std::min)(in_len, 32u)).c_str());
    void* frames[28];
    const USHORT n = RtlCaptureStackBackTrace(0, 28, frames, nullptr);
    std::string st;
    for (USHORT i = 0; i < n; ++i) { if (i) st += " < "; st += where(frames[i]); }
    g_log("research:   called from: %s", st.c_str());
}

void research_dump(uint64_t key, const Stream& s, uint32_t item, const uint8_t* pkt, uint32_t in_len)
{
    if (!g_dump && g_dumps_done < 3 && s.custom && item) {
        wchar_t name[96];
        swprintf(name, 96, L"\\research-packets-%d.bin", g_dumps_done + 1);
        g_dump = _wfopen((g_research_dir + name).c_str(), L"wb");
        if (!g_dump) { g_dumps_done = 3; return; }
        g_dump_key = key;
        g_dump_left = 500;
        ++g_dumps_done;
        if (g_log) g_log("research: saving %d packets of %s to research-packets-%d.bin (u32 size + bytes each)",
                         g_dump_left, kCatalog[item - 1].title, g_dumps_done);
    }
    if (!g_dump || key != g_dump_key) return;
    fwrite(&in_len, 4, 1, g_dump);
    fwrite(pkt, 1, in_len, g_dump);
    if (--g_dump_left <= 0) { fclose(g_dump); g_dump = nullptr; }
}

HRESULT hooked_enqueue(void* h, const uint8_t* cmd, uint32_t* total)
{
    const EnqueueFn next = g_next.load();
    uint8_t c[64];
    if (!g_on.load() || !cmd || !seh_copy(c, cmd, sizeof c)) return next(h, cmd, total);
    uint32_t kind, stream, sequence;
    memcpy(&kind, c, 4);
    memcpy(&stream, c + 4, 4);
    memcpy(&sequence, c + 8, 4);
    if (kind != kActivate && kind != kDeactivate && kind != kProcess) return next(h, cmd, total);

    const uint64_t key = stream_key(h, stream);
    static std::atomic<int> s_change_logs{100};
    if (kind != kProcess) {
        const HRESULT hr = next(h, cmd, total);
        std::lock_guard<std::mutex> lk(g_st_mu);
        Stream& s = g_streams[key];
        if (s.custom && !s.provisional && s.cursor_set) {
            g_end = {true, GetTickCount64(), s.cursor};
            g_custom_stop_ms = g_end.ms;
            g_custom_stop_item = s.item;
            g_custom_stop_how = kind == kDeactivate ? "the game stopped it" : "the game restarted it";
        }
        s = Stream{};
        if (g_research.load()) {
            s.stream_id = stream;
            if (kind == kActivate) { memcpy(s.act, c, sizeof s.act); s.has_act = true; }
            if (g_dump && key == g_dump_key) { fclose(g_dump); g_dump = nullptr; }
        }
        return hr;
    }

    // Decide before the packet is queued: a runner that decodes on its own threads may hand the result
    // to the game (on another thread) before XApuEnqueueCommand even returns.
    bool queued = false;
    uintptr_t queued_out = 0;
    {
    std::lock_guard<std::mutex> lk(g_st_mu);
    Stream& s = g_streams[key];
    const unsigned long long now_ms = GetTickCount64();
    if (s.packets == 0) s.start_ms = now_ms;
    s.stream_id = stream;
    // A new stream around when Custom's ended: the game's next song. Play your music on it at once, from
    // where the last one stopped; it's checked below and given back if it isn't Custom's song. The game
    // may start the next song a moment before the last one ends, so a stream up to 1 s old still counts.
    if (!s.custom && !s.dj && !s.ever_item && !s.prov_ms && now_ms - s.start_ms < kEndWindowMs) {
        if (!g_end.valid) {
            // The game may not say a stream ended: a Custom stream that stopped getting packets counts too.
            for (auto& kv : g_streams)
                if (kv.second.custom && !kv.second.provisional && !kv.second.handed_over && kv.second.cursor_set &&
                    now_ms - kv.second.last_ms >= 150 && now_ms - kv.second.last_ms < kEndWindowMs) {
                    g_end = {true, kv.second.last_ms, kv.second.cursor};
                    kv.second.handed_over = true;
                    g_custom_stop_ms = kv.second.last_ms;
                    g_custom_stop_item = kv.second.item;
                    g_custom_stop_how = "it stopped getting sound";
                    break;
                }
        }
        if (g_end.valid && now_ms - g_end.ms < kEndWindowMs && g_custom_playing.load()) {
            s.custom = s.provisional = true;
            s.prov_ms = now_ms;
            if (g_log && s_change_logs.fetch_sub(1) > 0)
                g_log("game-sound: a new stream takes Custom's place (Custom's last stream ended %llu ms ago)", now_ms - g_end.ms);
            s.cursor = g_end.cursor;
            s.cursor_set = true;
            g_end.valid = false;
        }
    }

    // Process: { id[24], pitch_ramp, target_pitch, first_frame, frame_count, input_length, input*, output_length, output* }
    uint32_t frames, in_len, out_len;
    uintptr_t in_ptr, out_ptr;
    memcpy(&frames, c + 36, 4);
    memcpy(&in_len, c + 40, 4);
    memcpy(&in_ptr, c + 44, 8);
    memcpy(&out_len, c + 52, 4);
    memcpy(&out_ptr, c + 56, 8);

    uint8_t pkt[4096];
    if (in_ptr && in_len >= 24 && in_len <= sizeof pkt && seh_copy(pkt, (const void*)in_ptr, in_len)) {
        const uint32_t crc = crc32(pkt, in_len);
        if (s.have_prev) {
            if (const uint32_t item = index_find((uint64_t)s.prev_crc << 32 | crc); item >= 1 && item <= kItems) {
                // A stream plays one recording from start to end: once it is Custom's song, it stays so.
                // When a real station plays the same song too, the first stream found is Custom's.
                bool custom;
                const int m = is_custom_song(kCatalog[item - 1].seconds);
                const bool was = s.custom && !s.provisional;
                if (s.provisional) {
                    s.custom = false;   // decided now, like any new stream
                    s.provisional = false;
                    const bool yes = m == 1 || m == 2;
                    if (!yes) g_end = {true, now_ms, s.cursor};   // not the next song: the next stream can still take over
                    if (g_log && s_change_logs.fetch_sub(1) > 0)
                        g_log(yes ? "game-sound: the game moved to its next song (%s); your music carried on (recognized after %u packets, %llu ms)"
                                  : "game-sound: a new stream after Custom's song isn't Custom's (%s); given back after %u packets, %llu ms",
                              kCatalog[item - 1].title, s.packets, now_ms - s.prov_ms);
                }
                if (s.custom && s.item == item) custom = true;
                else if (m == 2) {
                    custom = true;
                    for (const auto& kv : g_streams)
                        if (&kv.second != &s && kv.second.custom && kv.second.item == item) { custom = false; break; }
                } else custom = m == 1;
                // Fallback: the game's track length for Custom can lag (the radio switched back on, a
                // load), and then nothing matched. While Custom is the radio you hear and no stream is
                // Custom's, a Back Country song (Custom's songs come from it) that the real Back Country
                // isn't playing right now is Custom's.
                const CatItem& ci = kCatalog[item - 1];
                if (!custom && !s.custom && ci.station == kCustomSource && !strcmp(ci.role, "music") &&
                    g_custom_playing.load() &&
                    std::fabs(g_station_len[kCustomSource].load() - ci.seconds) > kSameLength) {
                    const unsigned long long now = GetTickCount64();
                    bool other = false;
                    for (const auto& kv : g_streams)
                        if (&kv.second != &s && kv.second.custom && now - kv.second.last_ms < 1000) { other = true; break; }
                    if (!other) {
                        custom = true;
                        if (g_log) g_log("game-sound: recognized Custom's song by its station (the game's length for it lagged)");
                    }
                }
                if (custom != was && g_log)
                    g_log("game-sound: a stream %s Custom's song (%s, %.1f s)", custom ? "plays" : "no longer plays",
                          kCatalog[item - 1].title, kCatalog[item - 1].seconds);
                // Recognized as Custom's without being carried over: still go on from where Custom's last
                // stream stopped, if that was just now, instead of a fresh place in your music.
                // The game started another sound first and that one got the carry-over: this is the real next
                // song, so it takes the other one's place in your music, and the other is given back.
                // Given back too early (recognized late): it was the next song after all. It still has its place
                // in your music; the carry-over it left for others is dropped.
                if (custom && !was && s.prov_ms && s.cursor_set) {
                    g_end.valid = false;
                    if (g_log && s_change_logs.fetch_sub(1) > 0)
                        g_log("game-sound: the game moved to its next song (%s), recognized late (%u packets, %llu ms); "
                              "your music carried on", kCatalog[item - 1].title, s.packets, now_ms - s.prov_ms);
                }
                if (custom && !was && !s.cursor_set) {
                    for (auto& kv : g_streams)
                        if (&kv.second != &s && kv.second.provisional) {
                            s.cursor = kv.second.cursor;
                            s.cursor_set = true;
                            kv.second.custom = kv.second.provisional = false;
                            if (g_log && s_change_logs.fetch_sub(1) > 0)
                                g_log("game-sound: the game moved to its next song (%s) on another stream; your music "
                                      "carried on (recognized after %u packets)", kCatalog[item - 1].title, s.packets);
                            break;
                        }
                }
                if (custom && !was && !s.cursor_set && g_end.valid && now_ms - g_end.ms < kEndWindowMs) {
                    s.cursor = g_end.cursor;
                    s.cursor_set = true;
                    g_end.valid = false;
                    if (g_log && s_change_logs.fetch_sub(1) > 0)
                        g_log("game-sound: the game moved to its next song (%s); recognized after %u packets, your music "
                              "goes on from where it was", kCatalog[item - 1].title, s.packets);
                } else if (custom && !was && g_log) {
                    unsigned long long last = 0;   // Custom's other streams: when they last played
                    for (const auto& kv : g_streams)
                        if (&kv.second != &s && kv.second.custom && !kv.second.provisional) last = (std::max)(last, kv.second.last_ms);
                    // Only right after Custom's last song (a song change), not when you tune in.
                    if (last && now_ms - last < 2000 && s_change_logs.fetch_sub(1) > 0)
                        g_log("game-sound: not carried over: %s recognized after %u packets (%llu ms); Custom's last stream "
                              "played %llu ms ago", kCatalog[item - 1].title, s.packets, now_ms - s.start_ms, now_ms - last);
                    else if (!(last && now_ms - last < 2000) && g_custom_stop_ms && now_ms - g_custom_stop_ms < 15000 &&
                             s_change_logs.fetch_sub(1) > 0)
                        g_log("game-sound: not carried over: %s recognized after %u packets (%llu ms); Custom's last song "
                              "(%s) ended %llu ms before this stream began (%s)", kCatalog[item - 1].title, s.packets,
                              now_ms - s.start_ms,
                              g_custom_stop_item ? kCatalog[g_custom_stop_item - 1].title : "?",
                              s.start_ms > g_custom_stop_ms ? s.start_ms - g_custom_stop_ms : 0ull, g_custom_stop_how);
                }
                if (!s.ever_item && g_research.load()) research_note(s, item, custom, c, in_ptr, pkt, in_len);
                s.custom = custom;
                s.item = item;
                s.ever_item = true;
                ++s.matched;
                // Diagnostics: a song of the station ours are copied from plays near you, but isn't taken as
                // Custom's (then the real song is heard). Logged once per song, with what the match compared.
                if (custom) g_our_cat = kCatalog[item - 1].station;
                else if (g_custom_playing.load() && kCatalog[item - 1].station == g_our_cat.load() &&
                         s.reject_logged != item && g_log) {
                    s.reject_logged = item;
                    const float c = g_custom_len.load(), len = kCatalog[item - 1].seconds;
                    float other_len = 0;
                    for (size_t k = 0; k < kStations; ++k) {
                        const float v = g_station_len[k].load();
                        if (v > 0 && std::fabs(v - len) <= std::fabs(c - len) + 0.001f) { other_len = v; break; }
                    }
                    g_log("game-sound: %s (%.1f s) plays near you but isn't taken as Custom's: the game says the song "
                          "of the station you hear is %.1f s; a real station's song %.1f s (match %d)",
                          kCatalog[item - 1].title, len, c, other_len, m);
                }
            }
        }
        // Custom's DJ: one of the DJ's own recordings while Custom is near you. Nothing else can match:
        // dialogue, people and other stations are different recordings. (A real Back Country radio right
        // next to Custom loses its DJ lines too: they are the same recordings.)
        if (s.have_prev && !s.dj && (!s.custom || s.provisional) && !s.ever_item && !g_dj_index.empty()) {
            if (const uint32_t which = index_find(g_dj_index, (uint64_t)s.prev_crc << 32 | crc)) {
                const unsigned long long now = GetTickCount64();
                if (s.provisional) {   // the DJ's line, not the next song
                    s.custom = s.provisional = false;
                    g_end = {true, now, s.cursor};
                    if (g_log && s_change_logs.fetch_sub(1) > 0)
                        g_log("game-sound: a new stream after Custom's song is the DJ's; given back after %u packets", s.packets);
                }
                static std::atomic<int> s_dj_logs{300};
                if (g_custom_playing.load()) {
                    s.dj = true;
                    ++g_dj_muted;
                    if (g_log && s_dj_logs.fetch_sub(1) > 0)
                        g_log("game-sound: silenced Custom's DJ (%s), %.1f s into Custom's song",
                              which == 1 ? "end-of-song line" : "song intro", (now - g_custom_song_ms.load()) / 1000.0);
                } else if (!s.dj_noted && g_log && s_dj_logs.fetch_sub(1) > 0) {
                    s.dj_noted = true;
                    g_log("game-sound: the DJ's recording plays but Custom isn't near you; left alone");
                }
            }
        }
        if (g_research.load()) research_dump(key, s, s.item, pkt, in_len);
        s.prev_crc = crc;
        s.have_prev = true;
    } else {
        s.have_prev = false;
    }

    const bool resumed = s.last_ms && now_ms - s.last_ms > 1000;   // no packets for a while: the game was paused
    s.last_ms = GetTickCount64();
    ++s.packets;
    if (s.provisional && s.last_ms - s.prov_ms >= kProvisionalMs) {
        s.custom = s.provisional = false;
        g_end = {true, s.last_ms, s.cursor};   // not the next song: the next stream can still take over
        if (g_log && s_change_logs.fetch_sub(1) > 0)
            g_log("game-sound: a new stream after Custom's song wasn't recognized in %llu ms; given back (%u packets)",
                  kProvisionalMs, s.packets);
    }
    if (frames) s.ch = out_len / (4 * frames) >= 2 ? 2 : 1;
    // The game sometimes starts Custom's next song on a second stream while the first new stream already
    // carries your music: until that second one is recognized (a few packets), its own sound would be heard
    // (a note of the game's song). A young, unrecognized stream while another one carries your music on is
    // silenced until it's known.
    bool hush = false;
    if (!s.custom && !s.dj && !s.ever_item && now_ms - s.start_ms < kProvisionalMs && g_custom_playing.load())
        for (const auto& kv : g_streams)
            if (&kv.second != &s && kv.second.provisional) { hush = true; break; }
    if (hush) {
        static std::atomic<int> s_hush_logs{60};
        if (!s.hush_logged && g_log && s_hush_logs.fetch_sub(1) > 0)
            g_log("game-sound: silenced a new stream while your music carries over (until it's recognized)");
        s.hush_logged = true;
    }
    if ((s.custom || s.dj || hush) && out_ptr && frames) {
        auto& q = g_pending[h];
        if (q.size() >= kMaxPending) q.pop_front();
        q.push_back(Pending{key, stream, sequence, s.custom, s.dj || hush, resumed, out_ptr, frames, out_len});
        queued = true;
        queued_out = out_ptr;
    }
    }
    const HRESULT hr = next(h, cmd, total);
    if (FAILED(hr) && queued) {
        // Not queued after all (queue full, bad stream): its sound never comes.
        std::lock_guard<std::mutex> lk(g_st_mu);
        auto& q = g_pending[h];
        for (auto it = q.end(); it != q.begin();) {
            --it;
            if (it->key == key && it->sequence == sequence && it->out == queued_out) { q.erase(it); break; }
        }
    }
    return hr;
}

// XApuDequeueResult: the game collects one finished command. Its result starts with the command's id
// { kind, stream, sequence, options, context }; the decoded sound is in the game's buffer by now.
HRESULT hooked_dequeue(void* h, uint8_t* result)
{
    const DequeueFn next = g_dq_next.load();
    const HRESULT hr = next(h, result);
    if (hr != S_OK || !result || !g_on.load()) return hr;
    uint8_t id[12];
    if (!seh_copy(id, result, sizeof id)) return hr;
    uint32_t kind, stream, sequence;
    memcpy(&kind, id, 4);
    memcpy(&stream, id + 4, 4);
    memcpy(&sequence, id + 8, 4);
    if (kind != kProcess) return hr;

    std::lock_guard<std::mutex> lk(g_st_mu);
    auto pit = g_pending.find(h);
    if (pit == g_pending.end() || pit->second.empty()) return hr;
    auto& q = pit->second;
    // Results come in the order commands were queued; match the stream and its command's number.
    auto found = q.end();
    for (auto it = q.begin(); it != q.end(); ++it)
        if (it->stream == stream && it->sequence == sequence) { found = it; break; }
    if (found == q.end()) {
        ++g_unmatched;
        return hr;
    }
    apply(*found);
    q.erase(found);
    return hr;
}

bool readable(const void* p, size_t n, bool exec)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    if (exec && !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

bool patch(void** slot, void* fn, void** old)
{
    DWORD prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) return false;
    *old = InterlockedExchangePointer(slot, fn);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), prot, &ignored);
    return true;
}

} // namespace

bool game_audio_install(LogFn log, const std::wstring& index_path)
{
    g_log = log;
    if (g_slot) return true;
    uint8_t* base = find_game_base();
    if (!base) { log("game-sound: the game was not found in memory"); return false; }
    auto** slot = reinterpret_cast<void**>(base + kEnqueueIatRva);
    if (!readable(slot, sizeof(void*), false) || !readable(*slot, 1, true)) {
        log("game-sound: the game's audio decoder import is not where expected (another game version?)");
        return false;
    }
    crc_init();
    if (!load_index(index_path, g_index)) {
        log("game-sound: fingerprint index %ls missing or unreadable", index_path.c_str());
        return false;
    }
    g_work.assign(3 * 2, 0.0f);
    g_next = reinterpret_cast<EnqueueFn>(*slot);
    void* old = nullptr;
    if (!patch(slot, reinterpret_cast<void*>(&hooked_enqueue), &old)) {
        log("game-sound: cannot change the decoder import");
        return false;
    }
    g_slot = slot;
    auto** dq_slot = reinterpret_cast<void**>(base + kDequeueIatRva);
    if (readable(dq_slot, sizeof(void*), false) && readable(*dq_slot, 1, true)) {
        g_dq_next = reinterpret_cast<DequeueFn>(*dq_slot);
        if (patch(dq_slot, reinterpret_cast<void*>(&hooked_dequeue), &old)) g_dq_slot = dq_slot;
    }
    if (!g_dq_slot) {
        log("game-sound: cannot wrap the decoder's result import; Custom is not heard through the game");
        patch(g_slot, reinterpret_cast<void*>(g_next.load()), &old);
        g_slot = nullptr;
        return false;
    }
    g_on = true;
    log("game-sound: on (%zu fingerprints, %zu songs); Custom is heard through the game's own sound", g_index.size(), kItems);
    {
        std::wstring dj = index_path;
        const size_t slash = dj.find_last_of(L"\\/");
        dj = (slash == std::wstring::npos ? std::wstring() : dj.substr(0, slash + 1)) + L"dj-index.lsix";
        if (load_index(dj, g_dj_index))
            log("game-sound: DJ silencer ready (%zu fingerprints of the DJ's own recordings)", g_dj_index.size());
        else
            log("game-sound: dj-index.lsix missing; the DJ is not silenced");
    }
    return true;
}

void game_audio_uninstall()
{
    g_on = false;
    if (g_slot) {
        void* old = nullptr;
        patch(g_slot, reinterpret_cast<void*>(g_next.load()), &old);
        g_slot = nullptr;
    }
    if (g_dq_slot) {
        void* old = nullptr;
        patch(g_dq_slot, reinterpret_cast<void*>(g_dq_next.load()), &old);
        g_dq_slot = nullptr;
    }
}

bool game_audio_installed() { return g_slot != nullptr; }

size_t game_audio_station_count() { return kStations; }
uint32_t game_audio_station_hash(size_t i) { return i < kStations ? kStationHashes[i] : 0; }

void game_audio_set_lengths(float custom, const float* stations, size_t n)
{
    if (std::fabs(custom - g_custom_len.load()) > 0.05f) g_custom_song_ms = GetTickCount64();
    g_custom_len = custom;
    for (size_t i = 0; i < kStations; ++i) g_station_len[i] = i < n ? stations[i] : 0.0f;
}

std::atomic<float> g_feed_boost{1.0f};

void game_feed_set_boost_db(float db) { g_feed_boost = std::pow(10.0f, std::clamp(db, -12.0f, 18.0f) / 20.0f); }

// Soft limiter: untouched below 0.8, then eases towards 1.0 instead of clipping.
inline float soft_limit(float x)
{
    const float a = std::fabs(x);
    if (a <= 0.8f) return x;
    const float y = 0.8f + 0.2f * std::tanh((a - 0.8f) / 0.2f);
    return x < 0 ? -y : y;
}

void game_feed_push(const int16_t* in, size_t frames, unsigned rate, float gain)
{
    if (!g_on.load() || !rate || !frames) return;
    std::lock_guard<std::mutex> lk(g_ring_mu);
    if (rate != g_in_rate) {
        g_in_rate = rate;
        g_in_pos = 1.0;
        g_work.assign(3 * 2, 0.0f);
    }
    const float k = gain / 32768.0f;
    const float boost = g_feed_boost.load();
    const size_t old = g_work.size() / 2;
    g_work.resize((old + frames) * 2);
    for (size_t i = 0; i < frames * 2; ++i) g_work[old * 2 + i] = in[i] * k;
    const size_t total = g_work.size() / 2;
    const double step = (double)rate / kRate;
    // Cubic (Catmull-Rom) resampling to 48 kHz.
    while (g_in_pos + 2.0 < (double)total) {
        const size_t i = (size_t)g_in_pos;
        const float t = (float)(g_in_pos - (double)i);
        const size_t w = (size_t)(g_written % kRing) * 2;
        for (int c = 0; c < 2; ++c) {
            const float y0 = g_work[(i - 1) * 2 + c], y1 = g_work[i * 2 + c], y2 = g_work[(i + 1) * 2 + c],
                        y3 = g_work[(i + 2) * 2 + c];
            const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
            const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            const float d = -0.5f * y0 + 0.5f * y2;
            g_ring[w + c] = soft_limit((((a * t + b) * t + d) * t + y1) * boost);
        }
        ++g_written;
        g_in_pos += step;
    }
    // Keep the last 3 input frames for the next call.
    const size_t keep_from = total - 3;
    g_work.erase(g_work.begin(), g_work.begin() + keep_from * 2);
    g_in_pos -= (double)keep_from;
}

void game_audio_set_custom_playing(bool on) { g_custom_playing = on; }

void game_audio_set_research(bool on, const std::wstring& dir)
{
    std::lock_guard<std::mutex> lk(g_st_mu);
    g_research_dir = dir;
    g_research = on;
}

void game_feed_flush()
{
    std::lock_guard<std::mutex> lk(g_ring_mu);
    g_flush_at = g_written;
    g_flush_ms = GetTickCount64();
}

bool game_audio_custom_heard(unsigned ms)
{
    const unsigned long long t = g_last_heard.load();
    return t && GetTickCount64() - t < ms;
}

void game_audio_stats(long long* replaced, long long* missed)
{
    *replaced = g_replaced.load();
    *missed = g_missed.load();
}

} // namespace fm
