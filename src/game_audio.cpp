// game_audio.cpp  --  see game_audio.hpp.
#include "game_audio.hpp"
#include "wheel_probe.hpp"   // find_game_base
#include "research.hpp"
#include <MinHook.h>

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
constexpr size_t kRing = kRate * 8;                // 8 s of your music, stereo
constexpr uint64_t kLead = kRate * 35 / 100;       // a new stream starts this far behind the newest sample
constexpr uint64_t kTooOld = kRate * 4;            // a stream further behind than this jumps forward
// Spotify through the game comes in live, exactly as fast as it plays, while the game decodes ahead of
// what you hear: a live source starts further behind so the game never reads past the newest sample.
constexpr uint64_t kLeadLive = kRate * 80 / 100;
std::atomic<bool> g_live{false};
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
// 1 = Back Country's DJ lines at the end of songs. (2 was taken for song intros, but that part of the
// game's files is its horn and car alarm bank; the list no longer contains it.)
std::vector<std::pair<uint64_t, uint32_t>> g_dj_index;

uint32_t index_find(const std::vector<std::pair<uint64_t, uint32_t>>& index, uint64_t key)
{
    auto it = std::lower_bound(index.begin(), index.end(), std::make_pair(key, 0u));
    return it != index.end() && it->first == key ? it->second : 0;
}
uint32_t index_find(uint64_t key) { return index_find(g_index, key); }

// Long show (long_show): Custom's only track is one long show, so at its end the game starts the same show
// again in a new stream. That stream's first packet has no pair to look up, and the show doesn't begin with
// silent packets, so it is known by the packet's own CRC: the first half of the show's index keys (its first
// 64 packets are all there). Sorted; empty = no long show.
std::vector<uint32_t> g_show_crcs;
uint32_t g_show_item = 0;
bool is_show_packet(uint32_t crc) { return std::binary_search(g_show_crcs.begin(), g_show_crcs.end(), crc); }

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
std::atomic<long long> g_dj_muted{0};

// Test builds: every packet that matches the DJ list goes to dj-matches.txt, so recordings that aren't the
// DJ (horn, siren, alarm) can be found and taken out of dj-index.lsix.
#ifndef GTA6CR_DJ_MATCH_LOG
#define GTA6CR_DJ_MATCH_LOG 0
#endif
FILE* g_match_file = nullptr;
long g_match_lines = 0;
constexpr long kMaxMatchLines = 200000;

void match_note(uint64_t stream_key, uint64_t key, uint32_t which, double into, const char* action)
{
    if (!g_match_file || g_match_lines >= kMaxMatchLines) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(g_match_file, "%02d:%02d:%02d.%03d stream=%016llx key=%016llx kind=%s into=%.1f len=%.1f custom=%d %s\n",
                 t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, (unsigned long long)stream_key,
                 (unsigned long long)key, which == 1 ? "end" : "intro", into, g_custom_len.load(),
                 g_custom_playing.load() ? 1 : 0, action);
    ++g_match_lines;
    std::fflush(g_match_file);   // matches are rare now; keep each one even if the game is closed abruptly
}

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
std::atomic<unsigned long long> g_quiet_until{0};   // a skip / source change: its short gap isn't noted
// Where the game last read your music, and when (issue #30). Every few minutes the game ends the Back
// Country song Custom plays in and starts another, in a new stream: that stream carries on from here
// instead of jumping ahead, and the player holds still while no stream reads (see game_feed_hand_depth).
uint64_t g_hand_cursor = 0;
unsigned long long g_hand_ms = 0;
constexpr unsigned long long kHandKeepMs = 10000;   // a gap this long or longer: the music had moved on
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
    unsigned long long last_ms = 0;  // last packet
    bool ever_item = false;
    uint64_t short_frames = 0;       // frames in a row the music ran out (nothing new to play)
    bool refill = false;             // ran out: silent until some music is buffered again
    // Custom's next song: the game starts its stream a few seconds early, and every song file begins with
    // 0.3-0.6 s of silence (3-byte packets) that has no fingerprint. That silence was the stutter at each
    // hidden-song change. The stream that is still in that silence when Custom's song ends is taken as
    // Custom's next song at once, and your music goes on in it without a break.
    uint64_t activated_us = 0;       // its Activate command (0: not seen)
    bool silent_only = true;         // every packet so far was one of those tiny silent ones
    bool next = false;               // taken as Custom's next song before its music could be recognized
    uint32_t next_real = 0;          // real packets since then that weren't recognized
    uint32_t next_wrong = 0;         // packets since then that matched another song than Custom's
    // Research: when the stream was activated and how, its first and last packet, when it became Custom's.
    uint32_t stream_id = 0;
    void* handle = nullptr;
    uint64_t act_us = 0, first_us = 0, last_us = 0, custom_us = 0, first_replaced_us = 0;
    uint32_t before_custom = 0;      // packets decoded before it was found to be Custom's (heard as the game's song)
    bool has_act = false;
    uint8_t act[128] = {};
    void* act_frames[24] = {};
    unsigned short act_nframes = 0;
    uint64_t last_in = 0;            // research: its latest packet's address
    // Custom's next song: its first packets, held back until Custom's song ends (see take_held).
    struct Held { uint8_t b[128]; };
    bool hold = false;
    void* hold_h = nullptr;
    float hold_left = 0.0f;          // time left in Custom's song when it started
    std::vector<Held> held;
};
unsigned long long g_refill_note_ms = 0;
unsigned g_refills = 0;
std::mutex g_st_mu;
std::unordered_map<uint64_t, Stream> g_streams;   // key: connection handle ^ stream id
std::atomic<unsigned long long> g_last_heard{0};
std::atomic<long long> g_replaced{0}, g_missed{0};

// Custom's current stream (under g_st_mu): its key, connection, last packet and position in your music.
uint64_t g_cur_key = 0;
uint64_t g_next_key = 0;     // the stream taken as Custom's next song (0: none)
void* g_cur_h = nullptr;
uint64_t g_cur_last_us = 0;
bool g_cur_tail = false;     // Custom's stream's latest packet was silent after real sound: its song file's end
// Handing over just before the old song's end (under g_st_mu). A song's stream has exactly ceil(length x 50)
// + 2 packets of 20 ms (the game's length of the song: its leading silence, its sound, its closing silence),
// so the plugin knows how many are still to come. The next song's first packets are decoded while the old
// song still plays: handed over only after its end, they were sometimes ready too late and the game began
// the new song 25-55 ms late (a hole).
constexpr uint32_t kEarlyPackets = 5;   // hand over this many packets (100 ms) before the old stream's end
// Off: tested 2026-12-16, the prediction was exact but both changes still had the 35-45 ms hole, so handing
// over early doesn't remove it. Handing over at the closing silence had the fewest holes.
constexpr bool kEarlyHandover = false;
constexpr uint32_t kPacketFrames = 960; // 20 ms at 48 kHz
uint64_t g_early_key = 0;               // the old stream, after a hand-over before its end
uint32_t g_early_left = 0;              // its packets still expected
uint32_t g_early_total = 0;             // its packet count, as predicted
uint64_t g_cur_cursor = 0;
bool g_cur_cursor_set = false;
// Time left in Custom's hidden song, from the game (script thread), and when it was read.
std::atomic<float> g_custom_left{-1.0f};
std::atomic<unsigned long long> g_custom_left_ms{0};
std::atomic<unsigned long long> g_custom_change_ms{0};   // the game's track for Custom changed
constexpr uint32_t kSilentPacket = 24;   // packets shorter than this are the song file's leading silence

// Custom's hidden song is at its very end: the game's clock for it counts down to about 0.02 s (read every
// game tick), or the game has just changed its track. (Its stream can pause for 25 ms or more mid-song.)
bool custom_song_ending()
{
    const unsigned long long ms = GetTickCount64();
    const unsigned long long read = g_custom_left_ms.load();
    const float left = g_custom_left.load();
    if (left >= 0.0f && left < 0.5f && ms - read < 1500 && left - (ms - read) / 1000.0f < 0.15f) return true;
    return ms - g_custom_change_ms.load() < 1500;
}
// Custom's hidden song is within its last half second (the game's clock for it, read every game tick).
bool custom_song_near_end()
{
    const unsigned long long ms = GetTickCount64();
    const unsigned long long read = g_custom_left_ms.load();
    const float left = g_custom_left.load();
    return left >= 0.0f && left < 1.0f && ms - read < 1500 && left - (ms - read) / 1000.0f < 0.5f;
}
// Packets of Custom's stream still to come, from the game's length of its song; -1: not known (the stream
// wasn't seen from its first packet, or the count doesn't fit). Called with g_st_mu held.
long cur_packets_left(const Stream& s)
{
    const float len = g_custom_len.load();
    if (!s.activated_us || len <= 1.0f) return -1;
    const long total = (long)std::ceil((double)len * 50.0) + 2;
    const long left = total - (long)s.packets;
    return left >= 0 && left <= 50 ? left : -1;
}
// Custom's stream has finished its song (under g_st_mu): it is gone or no longer Custom's, or its last packet
// was the song file's closing silence. The next song is handed over at once: its first packets must be
// decoded before the old song's sound runs out, or the game starts it a little late (a 25-55 ms hole). Its
// real packets can be 25-30 ms apart near the end, so a pause alone counts only after 60 ms.
bool cur_song_done(uint64_t now_us)
{
    const auto cur = g_streams.find(g_cur_key);
    if (cur == g_streams.end() || !cur->second.custom) return true;
    const uint64_t quiet = now_us - g_cur_last_us;
    return g_cur_tail || quiet > 60000u;
}
// Streams started on Custom's connection 4.6-5.2 s before Custom's song ends (under g_st_mu). Hundreds of
// other sounds start there too; only those whose first packet is a song file's leading silence stay.
std::vector<uint64_t> g_holds;
std::atomic<size_t> g_hold_count{0};
constexpr size_t kMaxHeld = 8;

uint64_t clock_us()
{
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)(t.QuadPart / (double)f.QuadPart * 1e6);
}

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
void fill(Stream& s, float* out, uint32_t frames, uint32_t ch)
{
    static thread_local std::vector<float> tmp;
    tmp.assign((size_t)frames * ch, 0.0f);
    {
        std::lock_guard<std::mutex> lk(g_ring_mu);
        const uint64_t w = g_written;
        const uint64_t lead = g_live.load() ? kLeadLive : kLead;
        if (!s.cursor_set || s.cursor + kTooOld < w || s.cursor > w) {
            const unsigned long long now = GetTickCount64();
            const unsigned long long gap = g_hand_ms ? now - g_hand_ms : ~0ull;
            const bool carry = gap < kHandKeepMs && g_hand_cursor <= w && g_hand_cursor + kTooOld >= w;
            s.cursor = carry ? g_hand_cursor : (w > lead ? w - lead : 0);
            s.cursor_set = true;
            s.refill = false;
            // A new stream takes over from one that stopped (not a second radio playing alongside).
            if (g_log && g_custom_playing.load() && gap >= 60 && gap != ~0ull) {
                static int s_notes = 200;
                if (s_notes-- > 0)
                    g_log(carry ? "game-sound: the game switched Custom's song after a %llu ms gap; your music carries on"
                                : "game-sound: the game switched Custom's song after a %llu ms gap; your music had moved on",
                          gap);
            }
        }
        if (s.cursor < g_flush_at) s.cursor = g_flush_at;   // skipped: the old audio is not played out
        // After running out: stay silent until half the lead is buffered again. Reading each bit the moment
        // it arrived kept the stream at the very edge, so it ran out again and again: heard as crackling.
        if (s.refill && w - s.cursor >= lead / 2) s.refill = false;
        uint32_t i = 0;
        for (; !s.refill && i < frames && s.cursor < w; ++i, ++s.cursor) {
            const size_t k = (size_t)(s.cursor % kRing) * 2;
            if (ch == 2) { tmp[i * 2] = g_ring[k]; tmp[i * 2 + 1] = g_ring[k + 1]; }
            else tmp[i] = 0.5f * (g_ring[k] + g_ring[k + 1]);
        }
        if (i > 0) { g_hand_cursor = s.cursor; g_hand_ms = GetTickCount64(); }
        // The music ran out while Custom plays (the player fell behind): note gaps you'd hear.
        if (i < frames && g_custom_playing.load()) {
            if (!s.refill) {
                s.refill = true;
                ++g_refills;
                if (research_on()) {
                    rlog("feed: your music ran short on stream %08X (cursor %llu, newest %llu, lead %llu frames, live %d)",
                         s.stream_id, (unsigned long long)s.cursor, (unsigned long long)w, (unsigned long long)lead, g_live.load() ? 1 : 0);
                    research_mark("your music ran short");
                }
                if (g_log && GetTickCount64() > g_quiet_until.load() && GetTickCount64() - g_refill_note_ms > 60000) {
                    g_refill_note_ms = GetTickCount64();
                    g_log("game-sound: Custom's sound ran short (%u time(s) so far)%s; a short gap while it buffers",
                          g_refills, g_live.load() ? " on a live source" : "");
                }
            }
            s.short_frames += frames - i;
        } else if (i == frames && s.short_frames) {
            if (research_on())
                rlog("feed: stream %08X has music again after %.0f ms", s.stream_id, s.short_frames * 1000.0 / kRate);
            if (s.short_frames > kRate * 3 / 10 && g_log && GetTickCount64() > g_quiet_until.load())
                g_log("game-sound: Custom's sound ran out for %.1f s (the player fell behind)", s.short_frames / (double)kRate);
            s.short_frames = 0;
        }
    }
    seh_copy(out, tmp.data(), tmp.size() * sizeof(float));
}

// A PROCESS command whose decoded sound is changed when the game dequeues its result.
struct Pending {
    uint64_t key = 0;        // stream_key(handle, stream)
    uint32_t stream = 0, sequence = 0;
    bool custom = false, dj = false;
    uintptr_t out = 0;
    uint32_t frames = 0, out_len = 0;
};
std::unordered_map<void*, std::deque<Pending>> g_pending;   // by connection handle, in enqueue order
constexpr size_t kMaxPending = 1024;                        // per connection; older ones are dropped
std::atomic<long long> g_unmatched{0};

// ---- Custom's next song: its first packets, held back ----
// The game decodes the first 6 packets (120 ms) of Custom's next song the moment it starts that stream,
// about 5 s early, and plays them first when the song begins. Your music for them doesn't exist yet then
// (it is what plays 5 s later), so they were heard as a 120 ms hole whenever the new song began right as
// the old one ended. They are held back here and sent to the decoder when Custom's song ends, and their
// sound carries on your music.
// Called with g_st_mu held: takes the held packets out of the stream; with `music`, queued for your music.
std::vector<Stream::Held> take_held(Stream& s, uint64_t key, void* h, bool music, const char* why)
{
    std::vector<Stream::Held> out;
    out.swap(s.held);
    s.hold = false;
    for (size_t i = 0; i < g_holds.size(); ++i)
        if (g_holds[i] == key) { g_holds.erase(g_holds.begin() + i); break; }
    g_hold_count = g_holds.size();
    if (music) {
        auto& q = g_pending[h];
        for (const auto& c : out) {
            uint32_t stream, sequence, frames, out_len;
            uintptr_t out_ptr;
            memcpy(&stream, c.b + 4, 4);
            memcpy(&sequence, c.b + 8, 4);
            memcpy(&frames, c.b + 36, 4);
            memcpy(&out_len, c.b + 52, 4);
            memcpy(&out_ptr, c.b + 56, 8);
            if (!out_ptr || !frames) continue;
            if (q.size() >= kMaxPending) q.pop_front();
            q.push_back(Pending{key, stream, sequence, true, false, out_ptr, frames, out_len});
        }
    }
    if (research_on() && !out.empty())
        rlog("hold: stream %08X: %zu held packet(s) sent to the decoder %s (%s), %.0f ms after it started", s.stream_id,
             out.size(), music ? "with your music" : "unchanged", why, (clock_us() - s.activated_us) / 1000.0);
    return out;
}

// Sends held packets to the decoder, in order. Called without g_st_mu.
void send_held(void* h, std::vector<Stream::Held>& cmds)
{
    const EnqueueFn next = g_next.load();
    for (auto& c : cmds) {
        uint32_t total = 0;
        const HRESULT hr = next(h, c.b, &total);
        if (FAILED(hr)) {
            if (research_on()) rlog("hold: the decoder refused a held packet (hr %08lX)", (unsigned long)hr);
            uintptr_t out_ptr;
            memcpy(&out_ptr, c.b + 56, 8);
            std::lock_guard<std::mutex> lk(g_st_mu);
            auto& q = g_pending[h];
            for (auto it = q.begin(); it != q.end(); ++it)
                if (it->out == out_ptr) { q.erase(it); break; }
        }
    }
    cmds.clear();
}

// Sends the held packets when Custom's song has ended (with your music), or unchanged when holding them
// no longer makes sense. Called on the decoder's threads, without g_st_mu.
void hold_tick()
{
    if (!g_hold_count.load()) return;
    struct Send { void* h; std::vector<Stream::Held> cmds; };
    std::vector<Send> sends;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        const uint64_t now_us = clock_us();
        const bool playing = g_custom_playing.load();
        // Ended: Custom's song is at its very end and its stream has finished it (cur_song_done).
        bool ended = false;
        if (playing && custom_song_ending()) ended = cur_song_done(now_us);
        // Custom's next song: of the streams holding a packet, the one started closest to 4.9 s ago.
        uint64_t best = 0;
        double best_off = 1e18;
        for (const uint64_t k : std::vector<uint64_t>(g_holds)) {
            const auto it = g_streams.find(k);
            if (it == g_streams.end() || it->second.held.empty() || k == g_cur_key) continue;
            const double off = std::fabs((double)(now_us - it->second.activated_us) - 4900000.0);
            if (off < best_off) { best_off = off; best = k; }
        }
        // Or just before the end: the old stream has kEarlyPackets or fewer packets to come.
        uint32_t early = 0;
        if (kEarlyHandover && !ended && best && playing && g_early_key != g_cur_key && custom_song_near_end()) {
            const auto cur = g_streams.find(g_cur_key);
            if (cur != g_streams.end() && cur->second.custom) {
                const long n = cur_packets_left(cur->second);
                if (n > 0 && n <= (long)kEarlyPackets) { ended = true; early = (uint32_t)n; }
            }
        }
        if (!ended) best = 0;
        for (const uint64_t k : std::vector<uint64_t>(g_holds)) {
            const auto it = g_streams.find(k);
            if (it == g_streams.end()) {
                for (size_t i = 0; i < g_holds.size(); ++i)
                    if (g_holds[i] == k) { g_holds.erase(g_holds.begin() + i); break; }
                g_hold_count = g_holds.size();
                continue;
            }
            Stream& s = it->second;
            void* const h = s.hold_h;
            if (k == best) {
                const double after = (now_us - g_cur_last_us) / 1000.0;
                s.next = true;
                s.cursor = g_cur_cursor;
                s.cursor_set = g_cur_cursor_set;
                if (early) {
                    // Your music in it starts where the old stream's will end: past the packets it is still
                    // decoding and the ones still to come.
                    const Stream& old = g_streams[g_cur_key];
                    uint64_t inflight = 0;
                    for (const auto& p : g_pending[g_cur_h])
                        if (p.key == g_cur_key && p.custom) inflight += p.frames;
                    s.cursor = old.cursor + inflight + (uint64_t)early * kPacketFrames;
                    s.cursor_set = old.cursor_set;
                    g_early_key = g_cur_key;
                    g_early_left = early;
                    g_early_total = old.packets + early;
                }
                g_next_key = k;
                g_cur_last_us = now_us;
                g_cur_tail = false;
                if (early) {
                    if (g_log) g_log("game-sound: Custom's next song started; your music carries on in it from its first packet (handed over %u ms before the old one's end)", early * 20);
                    if (research_on()) rlog("next: stream %08X taken as Custom's next song with its held packets, %u packets before the old stream's end (it will have %u, song %.3f s), started %.0f ms before",
                                            s.stream_id, early, g_early_total, g_custom_len.load(), (now_us - s.activated_us) / 1000.0);
                } else {
                    if (g_log) g_log("game-sound: Custom's next song started; your music carries on in it from its first packet (%.0f ms after the last one's sound)", after);
                    if (research_on()) rlog("next: stream %08X taken as Custom's next song with its held packets, %.0f ms after the old one's last packet, started %.0f ms before",
                                            s.stream_id, after, (now_us - s.activated_us) / 1000.0);
                }
                sends.push_back({h, take_held(s, k, h, true, "Custom's song ended")});
            } else if (ended || !playing || now_us - s.activated_us > 8000000) {
                sends.push_back({h, take_held(s, k, h, false, ended ? "another stream was Custom's next song"
                                                          : !playing ? "Custom stopped" : "Custom's song didn't end within 8 s")});
            }
        }
    }
    for (auto& sd : sends)
        if (!sd.cmds.empty()) send_held(sd.h, sd.cmds);
}

// ---- research (research=1) ----
// Every decoder command and result goes into a ring (about a minute); the seconds around each change of
// Custom's hidden song are saved to research-trace-N.bin. Custom's streams are described in research.txt:
// how each started (its Activate command and who sent it), when it was recognized, when it stopped, and
// every hole in the decoded sound handed to the game while Custom is near you.
struct Ev {
    uint64_t us, h, in_ptr, out_ptr;
    uint32_t tid, stream, seq, frames, first_frame, in_len, hr;
    uint16_t item;
    uint8_t kind, flags;
};
static_assert(sizeof(Ev) == 64, "trace record is 64 bytes");
enum : uint8_t { kEvEnq = 1, kEvEnqDone = 2, kEvDeq = 4, kEvCustom = 8, kEvDj = 16, kEvApplied = 32, kEvUnmatched = 64 };
constexpr size_t kEvRing = 1u << 20;
std::mutex g_ev_mu;
std::vector<Ev> g_ev;           // the ring, sized on first use
uint64_t g_ev_n = 0;            // events written so far
struct Capture {
    uint64_t from = 0, to = 0;
    int n = 0;                  // 0: none pending
    std::string why;
};
Capture g_cap;
int g_caps_done = 0;
constexpr int kMaxCaptures = 40;
constexpr uint64_t kCapSide = 12000000;   // us kept on each side of a mark
std::atomic<long long> g_kinds[8];
std::atomic<int> g_unknown_notes{16};
std::atomic<int> g_cmd_notes{150};        // activations / deactivations of any stream, with who sent them
std::atomic<int> g_hole_notes{500};
// Under g_st_mu:
int g_transitions = 0;
uint64_t g_end_us = 0, g_end_last_pkt_us = 0;   // Custom's last stream: when it stopped, its last packet
uint32_t g_end_item = 0;
uint64_t g_last_custom_deq_us = 0;               // last packet of Custom's sound handed to the game
uint64_t g_dump_key = 0;
FILE* g_dump = nullptr;
int g_dump_left = 0, g_dumps_done = 0;

void ev(uint8_t flags, uint8_t kind, void* h, uint32_t stream, uint32_t seq, uint32_t frames = 0, uint32_t first = 0,
        uint32_t in_len = 0, uintptr_t in_ptr = 0, uintptr_t out_ptr = 0, uint32_t hr = 0, uint32_t item = 0)
{
    std::lock_guard<std::mutex> lk(g_ev_mu);
    if (g_ev.empty()) g_ev.resize(kEvRing);
    g_ev[g_ev_n++ % kEvRing] = Ev{research_us(), (uint64_t)(uintptr_t)h, (uint64_t)in_ptr, (uint64_t)out_ptr,
                                  (uint32_t)GetCurrentThreadId(), stream, seq, frames, first, in_len, hr, (uint16_t)item,
                                  kind, flags};
}

std::string frames_str(void* const* f, unsigned n)
{
    std::string st;
    for (unsigned i = 0; i < n; ++i) {
        if (i) st += " < ";
        st += research_where(f[i]);
    }
    return st;
}

// The Activate command of a stream: its bytes, and what the pointers in it point to (two levels).
void note_activate(const char* tag, const Stream& s)
{
    if (!s.has_act) { rlog("%s: activate not seen", tag); return; }
    rlog("%s: activate %s", tag, research_hex(s.act, sizeof s.act).c_str());
    for (size_t o = 0; o + 8 <= sizeof s.act; o += 8) {
        uint64_t v;
        memcpy(&v, s.act + o, 8);
        uint8_t d[96];
        if (v <= 0x10000 || v >= 0x7FFFFFFFFFFFull || !seh_copy(d, (const void*)v, sizeof d)) continue;
        rlog("%s:   act+%02zX -> %s: %s", tag, o, research_where((const void*)v).c_str(), research_hex(d, sizeof d).c_str());
        for (size_t p = 0; p + 8 <= 64; p += 8) {
            uint64_t w;
            memcpy(&w, d + p, 8);
            uint8_t e[64];
            if (w <= 0x10000 || w >= 0x7FFFFFFFFFFFull || (w & 7) || !seh_copy(e, (const void*)w, sizeof e)) continue;
            rlog("%s:     act+%02zX +%02zX -> %s: %s", tag, o, p, research_where((const void*)w).c_str(), research_hex(e, sizeof e).c_str());
        }
    }
    rlog("%s: activated from %s", tag, frames_str(s.act_frames, s.act_nframes).c_str());
}

// A stream was just found to play Custom's song. Called with g_st_mu held.
void note_custom_start(Stream& s, uint32_t frames)
{
    const uint64_t now = research_us();
    s.custom_us = now;
    const CatItem& ci = kCatalog[s.item - 1];
    int others = 0;
    for (const auto& kv : g_streams)
        if (&kv.second != &s && kv.second.custom) ++others;
    ++g_transitions;
    rlog("transition %d: stream %08X plays Custom's song %s (%.1f s). activated %.3f, first packet %.3f, recognized %.3f "
         "after %u packets (about %.0f ms of the game's own song went out unchanged). %d other stream(s) on Custom now.",
         g_transitions, s.stream_id, ci.title, ci.seconds, s.act_us / 1e6, s.first_us / 1e6, now / 1e6, s.packets,
         s.packets * (frames ? frames : 960) / 48.0, others);
    if (g_end_us)
        rlog("transition %d: the previous Custom stream (%s) stopped at %.3f, its last packet %.3f: %.0f ms from that "
             "last packet to this stream's first; %.0f ms from it stopping to this one being recognized",
             g_transitions, g_end_item ? kCatalog[g_end_item - 1].title : "?", g_end_us / 1e6, g_end_last_pkt_us / 1e6,
             ((double)s.first_us - (double)g_end_last_pkt_us) / 1000.0, ((double)now - (double)g_end_us) / 1000.0);
    char tag[48];
    snprintf(tag, sizeof tag, "transition %d", g_transitions);
    note_activate(tag, s);
    research_mark("a stream became Custom's");
}

// A stream of Custom's stops (Deactivate, or Activate again). Called with g_st_mu held.
void note_custom_end(const Stream& s, uint32_t kind)
{
    const uint64_t now = research_us();
    g_end_us = now;
    g_end_last_pkt_us = s.last_us;
    g_end_item = s.item;
    rlog("custom stream %08X (%s) %s: first packet %.3f, last %.3f, now %.3f; %u packets, %u with your music; from %s",
         s.stream_id, s.item ? kCatalog[s.item - 1].title : "?", kind == kDeactivate ? "deactivated" : "activated again",
         s.first_us / 1e6, s.last_us / 1e6, now / 1e6, s.packets, s.replaced, research_stack(2).c_str());
    research_mark("Custom's stream stopped");
}

void research_dump(uint64_t key, const Stream& s, const uint8_t* pkt, uint32_t in_len)
{
    if (!g_dump && g_dumps_done < 3 && s.custom && s.item) {
        wchar_t name[64];
        swprintf(name, 64, L"\\research-packets-%d.bin", g_dumps_done + 1);
        g_dump = _wfopen((research_dir() + name).c_str(), L"wb");
        if (!g_dump) { g_dumps_done = 3; return; }
        g_dump_key = key;
        g_dump_left = 500;
        ++g_dumps_done;
        rlog("packets: saving %d packets of %s to research-packets-%d.bin (u32 size + bytes each)", g_dump_left,
             kCatalog[s.item - 1].title, g_dumps_done);
    }
    if (!g_dump || key != g_dump_key) return;
    fwrite(&in_len, 4, 1, g_dump);
    fwrite(pkt, 1, in_len, g_dump);
    if (--g_dump_left <= 0) { fclose(g_dump); g_dump = nullptr; }
}

// Fingerprints one packet (the packet is the game's input, readable before it is decoded) and decides
// what happens to its decoded sound. Called with g_st_mu held.
void analyse(Stream& s, uint64_t skey, const uint8_t* c, uint32_t frames, uint32_t in_len, uintptr_t in_ptr, uint32_t out_len)
{
    uint8_t pkt[4096];
    if (in_ptr && in_len >= 24 && in_len <= sizeof pkt && seh_copy(pkt, (const void*)in_ptr, in_len)) {
        const uint32_t crc = crc32(pkt, in_len);
        if (s.have_prev) {
            if (const uint32_t item = index_find((uint64_t)s.prev_crc << 32 | crc); item >= 1 && item <= kItems) {
                // A stream plays one recording from start to end: once it is Custom's song, it stays so.
                // When a real station plays the same song too, the first stream found is Custom's.
                // Custom's songs come only from Back Country: another station's song of about the same length
                // (EOO, 204.32 s, against PICKUP_MAN, 204.38 s) is not Custom's, however close the lengths are.
                // With the long show (long_show), Custom's only track is that show, so it counts too.
                bool custom;
                const bool own = kCatalog[item - 1].station == kCustomSource || (g_show_item && item == g_show_item);
                const int m = own ? is_custom_song(kCatalog[item - 1].seconds) : 0;
                if (s.custom && s.item == item) custom = true;
                else if (m == 2) {
                    // Back Country plays the same song right now: it can only be Custom's with Custom tuned.
                    // (A stream taken as Custom's next track can play the same recording as the one ending: the
                    // long show starts again. The old stream doesn't make it someone else's.)
                    custom = g_custom_playing.load();
                    for (const auto& kv : g_streams)
                        if (&kv.second != &s && kv.second.custom && kv.second.item == item && !s.next) { custom = false; break; }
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
                    // (A stream taken as Custom's next song counts too: in the test a nearby radio's new Back
                    // Country song was taken here while Custom's real next song was still in its silence.)
                    for (const auto& kv : g_streams)
                        if (&kv.second != &s && (kv.second.custom || kv.second.next) && now - kv.second.last_ms < 1000) {
                            other = true;
                            break;
                        }
                    if (!other) {
                        custom = true;
                        if (g_log) g_log("game-sound: recognized Custom's song by its station (the game's length for it lagged)");
                    }
                }
                if (custom != s.custom && g_log)
                    g_log("game-sound: a stream %s Custom's song (%s, %.1f s)", custom ? "plays" : "no longer plays",
                          kCatalog[item - 1].title, kCatalog[item - 1].seconds);
                const bool became = custom && !s.custom;
                // A stream taken as Custom's next song is given back only when several packets agree it is
                // another song: one packet pair can match another song by chance (seen at a song's start).
                if (s.next) {
                    if (custom) {
                        if (research_on()) rlog("next: stream %08X recognized: %s (Custom's, as expected)", s.stream_id, kCatalog[item - 1].title);
                        s.next = false;
                    } else if (++s.next_wrong >= 5) {
                        if (g_log) g_log("game-sound: the stream taken as Custom's next song plays %s instead; given back", kCatalog[item - 1].title);
                        if (research_on()) rlog("next: stream %08X plays %s: NOT Custom's, given back", s.stream_id, kCatalog[item - 1].title);
                        s.next = false;
                    } else if (research_on()) {
                        rlog("next: stream %08X matched %s once (%u); kept for now", s.stream_id, kCatalog[item - 1].title, s.next_wrong);
                    }
                }
                s.custom = custom;
                s.item = item;
                s.ever_item = true;
                if (became && research_on()) note_custom_start(s, frames);
                else if (!custom && research_on() && s.packets < 3)
                    rlog("stream %08X plays %s (%s, %.1f s): not Custom's (Custom's length %.2f)", s.stream_id,
                         kCatalog[item - 1].title, kCatalog[item - 1].role, kCatalog[item - 1].seconds, g_custom_len.load());
                ++s.matched;
            }
        }
        // Custom's DJ: one of the DJ's own recordings while Custom is near you. Nothing else can match:
        // dialogue, people and other stations are different recordings. (A real Back Country radio right
        // next to Custom loses its DJ lines too: they are the same recordings.)
        if (s.have_prev && !s.custom && !s.ever_item && !g_dj_index.empty()) {
            const uint64_t key = (uint64_t)s.prev_crc << 32 | crc;
            if (const uint32_t which = index_find(g_dj_index, key)) {
                const unsigned long long now = GetTickCount64();
                const unsigned long long song_ms = g_custom_song_ms.load();
                const double into = song_ms ? (now - song_ms) / 1000.0 : -1.0;
                static std::atomic<int> s_dj_logs{300};
                const char* action = s.dj ? "muted" : "left";
                if (!s.dj) {
                    // The DJ list holds only the DJ's own lines, so a match while Custom is near is the DJ.
                    // (A window around the song's start and end was tried: the song's start time isn't
                    // known well enough, and it let real DJ lines through.)
                    if (g_custom_playing.load()) {
                        s.dj = true;
                        action = "muted";
                        ++g_dj_muted;
                        if (g_log && s_dj_logs.fetch_sub(1) > 0)
                            g_log("game-sound: silenced Custom's DJ (%s), %.1f s into Custom's song",
                                  which == 1 ? "end-of-song line" : "song intro", into);
                    } else if (!s.dj_noted && g_log && s_dj_logs.fetch_sub(1) > 0) {
                        s.dj_noted = true;
                        g_log("game-sound: the DJ's recording plays but Custom isn't near you; left alone");
                    }
                }
                match_note(skey, key, which, into, action);
            }
        }
        if (research_on()) research_dump(skey, s, pkt, in_len);
        s.prev_crc = crc;
        s.have_prev = true;
    } else {
        s.have_prev = false;
    }

    s.last_ms = GetTickCount64();
    if (research_on()) {
        s.last_us = research_us();
        if (!s.packets) s.first_us = s.last_us;
    }
    ++s.packets;
    if (frames) s.ch = out_len / (4 * frames) >= 2 ? 2 : 1;
}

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
        fill(s, reinterpret_cast<float*>(p.out), n, ch);
        if (p.key == g_cur_key || p.key == g_next_key) {
            g_cur_cursor = s.cursor;
            g_cur_cursor_set = s.cursor_set;
        }
        if (research_on()) {
            const uint64_t now = research_us();
            if (!s.first_replaced_us) {
                s.first_replaced_us = now;
                rlog("stream %08X: first packet with your music handed to the game at %.3f (%.0f ms after its first packet)",
                     s.stream_id, now / 1e6, ((double)now - (double)s.first_us) / 1000.0);
            }
            if (g_last_custom_deq_us && now - g_last_custom_deq_us > 100000 && g_custom_playing.load() &&
                g_hole_notes.fetch_sub(1) > 0) {
                rlog("hole: no sound of Custom's handed to the game for %.0f ms (stream %08X, packet %u)",
                     (now - g_last_custom_deq_us) / 1000.0, s.stream_id, s.packets);
                research_mark("a hole in Custom's sound");
            }
            g_last_custom_deq_us = now;
        }
        g_last_heard = GetTickCount64();
        ++g_replaced;
    }
}

HRESULT hooked_enqueue(void* h, const uint8_t* cmd, uint32_t* total)
{
    const EnqueueFn next = g_next.load();
    uint8_t c[64];
    if (!g_on.load() || !cmd || !seh_copy(c, cmd, sizeof c)) return next(h, cmd, total);
    hold_tick();
    uint32_t kind, stream, sequence;
    memcpy(&kind, c, 4);
    memcpy(&stream, c + 4, 4);
    memcpy(&sequence, c + 8, 4);
    const bool research = research_on();
    if (research) {
        ++g_kinds[kind < 7 ? kind : 7];
        if (kind != kActivate && kind != kDeactivate && kind != kProcess) {
            uint8_t big[128] = {};
            const bool got = seh_copy(big, cmd, sizeof big);
            if (g_unknown_notes.fetch_sub(1) > 0)
                rlog("decoder: command of kind %u on stream %08X: %s; from %s", kind, stream,
                     research_hex(got ? big : c, got ? sizeof big : sizeof c).c_str(), research_stack(2).c_str());
            ev(kEvEnq, (uint8_t)kind, h, stream, sequence);
            const HRESULT hr = next(h, cmd, total);
            ev(kEvEnqDone, (uint8_t)kind, h, stream, sequence, 0, total ? *total : 0, 0, 0, 0, (uint32_t)hr);
            return hr;
        }
    }
    if (kind != kActivate && kind != kDeactivate && kind != kProcess) return next(h, cmd, total);

    const uint64_t key = stream_key(h, stream);
    if (kind != kProcess) {
        {   // Packets held back for this stream go first, unchanged.
            std::vector<Stream::Held> flush;
            {
                std::lock_guard<std::mutex> lk(g_st_mu);
                const auto it = g_streams.find(key);
                if (it != g_streams.end() && it->second.hold)
                    flush = take_held(it->second, key, h, false, kind == kDeactivate ? "the game stopped it" : "the game started it again");
            }
            if (!flush.empty()) send_held(h, flush);
        }
        if (research) ev(kEvEnq, (uint8_t)kind, h, stream, sequence);
        const HRESULT hr = next(h, cmd, total);
        std::unique_lock<std::mutex> lk(g_st_mu);
        if (key == g_early_key) {
            const Stream& old = g_streams[key];
            if (research) rlog("early: stream %08X stopped after %u packets; %u were predicted (%+d)", old.stream_id, old.packets,
                               g_early_total, (int)old.packets - (int)g_early_total);
            g_early_key = 0;
            g_early_left = 0;
        }
        if (research) {
            Stream& old = g_streams[key];
            ev(kEvEnqDone | (old.custom ? kEvCustom : 0), (uint8_t)kind, h, stream, sequence, 0, total ? *total : 0, 0, 0, 0,
               (uint32_t)hr, old.item);
            if (old.custom) note_custom_end(old, kind);
            if (g_dump && key == g_dump_key) { fclose(g_dump); g_dump = nullptr; }
            if (g_cmd_notes.fetch_sub(1) > 0)
                rlog("decoder: %s stream %08X on %p (hr %08lX): %s; from %s", kind == kActivate ? "activate" : "deactivate",
                     stream, h, (unsigned long)hr, research_hex(c, sizeof c).c_str(), research_stack(2).c_str());
        }
        g_streams[key] = Stream{};
        if (kind == kActivate) g_streams[key].activated_us = clock_us();
        // Custom's next song: started on Custom's connection 4.87-4.98 s before Custom's song ends. Every
        // stream started in that window is a candidate until its first packet shows whether it is a song.
        if (kind == kActivate && h == g_cur_h && g_cur_key && key != g_cur_key && g_custom_playing.load()) {
            const unsigned long long ms = GetTickCount64();
            const float left = g_custom_left.load() - (ms - g_custom_left_ms.load()) / 1000.0f;
            if (left >= 4.6f && left <= 5.2f && ms - g_custom_left_ms.load() < 1500 && clock_us() - g_cur_last_us < 1000000 &&
                g_holds.size() < 64) {
                Stream& s = g_streams[key];
                s.hold = true;
                s.hold_h = h;
                s.hold_left = left;
                g_holds.push_back(key);
                g_hold_count = g_holds.size();
            }
        }
        if (research) {
            Stream& s = g_streams[key];
            s.stream_id = stream;
            s.handle = h;
            if (kind == kActivate) {
                s.act_us = research_us();
                s.has_act = seh_copy(s.act, cmd, sizeof s.act) || seh_copy(s.act, cmd, 64);
                s.act_nframes = RtlCaptureStackBackTrace(1, 24, s.act_frames, nullptr);
            }
        }
        lk.unlock();
        return hr;
    }

    // Process: { id[24], pitch_ramp, target_pitch, first_frame, frame_count, input_length, input*, output_length, output* }
    uint32_t frames, in_len, out_len;
    uintptr_t in_ptr, out_ptr;
    memcpy(&frames, c + 36, 4);
    memcpy(&in_len, c + 40, 4);
    memcpy(&in_ptr, c + 44, 8);
    memcpy(&out_len, c + 52, 4);
    memcpy(&out_ptr, c + 56, 8);

    // Decide before the packet is queued: a runner that decodes on its own threads may hand the result
    // to the game (on another thread) before XApuEnqueueCommand even returns.
    bool queued = false;
    bool hold_this = false;
    std::vector<Stream::Held> flush;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        Stream& s = g_streams[key];
        if (research && !s.stream_id) { s.stream_id = stream; s.handle = h; }
        if (research) s.last_in = in_ptr;
        analyse(s, key, c, frames, in_len, in_ptr, out_len);
        const uint64_t now_us = clock_us();
        const bool silent = in_len < kSilentPacket;
        if (!silent) s.silent_only = false;
        if (s.hold) {
            // The long show's first packet: the show starting again (it has real sound, so it isn't silent).
            const bool show_start = s.held.empty() && s.have_prev && is_show_packet(s.prev_crc);   // (s.hold: no packet yet)
            if (s.held.size() < kMaxHeld && ((silent && s.silent_only) || show_start) && now_us - s.activated_us < 500000) {
                Stream::Held hc{};
                if (!seh_copy(hc.b, cmd, sizeof hc.b)) memcpy(hc.b, c, sizeof c);
                s.held.push_back(hc);
                hold_this = true;
                if (research && s.held.size() == 1)
                    rlog("hold: stream %08X (started with %.2f s left in Custom's song) begins with %s: held back",
                         stream, s.hold_left, show_start ? "the long show's first packet" : "a silent packet");
            } else {
                // The game wants more of it before Custom's song ended: it goes on as it always did.
                flush = take_held(s, key, h, false, silent ? "the game asked for more of it first" : "it has real sound");
            }
        }
        if (hold_this) {
            // Sent to the decoder when Custom's song ends (hold_tick).
        } else if (s.custom && key == g_early_key && g_early_left) {
            // The old song's last packets, after its next song was handed over just before its end.
            --g_early_left;
        } else if (s.custom && key == g_cur_key && silent && g_next_key && g_next_key != key) {
            // The old song's closing silence after its next song was handed over: nothing changes.
        } else if (s.custom) {
            // The old song played on after all (a stall, not its end): the stream taken as its next song
            // goes back to the game. Only the old stream itself playing on counts; another stream found to
            // be Custom's doesn't.
            if (g_next_key && g_next_key != key && key == g_cur_key) {
                const auto nx = g_streams.find(g_next_key);
                if (nx != g_streams.end() && nx->second.next) {
                    nx->second.next = false;
                    if (g_log) g_log("game-sound: Custom's song went on; the stream taken as its next song is given back");
                    if (research) rlog("next: stream %08X given back: Custom's stream %08X played on%s", nx->second.stream_id, s.stream_id,
                                       key == g_early_key ? " (more packets than predicted)" : "");
                }
            }
            // While a next song is pending, a third stream found to be Custom's (another radio on Custom)
            // doesn't take over the place of Custom's current stream.
            const bool third = g_next_key && key != g_next_key && key != g_cur_key;
            if (!third) {
                if (key == g_cur_key || key == g_next_key) g_next_key = 0;
                g_cur_key = key;
                g_cur_h = h;
                g_cur_last_us = now_us;
                g_cur_tail = silent && !s.silent_only;
                g_cur_cursor = s.cursor;
                g_cur_cursor_set = s.cursor_set;
            }
        } else if (s.next) {
            g_cur_last_us = now_us;   // the stream carrying your music now
            g_cur_tail = false;
            g_cur_cursor = s.cursor;
            if (!silent && ++s.next_real > 100) {   // 2 s of real sound that isn't a known song: not Custom's
                s.next = false;
                if (g_log) g_log("game-sound: the stream taken as Custom's next song wasn't recognized; given back");
            }
        } else if (silent && s.silent_only && s.activated_us && g_cur_key && key != g_cur_key && h == g_cur_h &&
                   g_custom_playing.load()) {
            // Custom's stream has finished its song (cur_song_done: its closing silence) at the end of
            // its song, and this stream was started 2-8 s before (the game starts the next song about 4.8 s
            // early; a stream started just now is some other sound): it is Custom's next song.
            const bool song_end = custom_song_ending();
            const bool cur_done = cur_song_done(now_us);
            const uint64_t age = now_us - s.activated_us;
            if (song_end && cur_done && now_us - g_cur_last_us < 2000000 && age >= 2000000 && age <= 8000000) {
                bool other = false;   // only one such stream, or it isn't clear which one is Custom's
                for (const auto& kv : g_streams)
                    if (kv.first != key && kv.second.next) { other = true; break; }
                if (!other) {
                    s.next = true;
                    g_next_key = key;
                    s.cursor = g_cur_cursor;
                    s.cursor_set = g_cur_cursor_set;
                    if (g_log) g_log("game-sound: Custom's next song started; your music carries on in it (%.0f ms after the last one's sound)",
                                     (now_us - g_cur_last_us) / 1000.0);
                    if (research) rlog("next: stream %08X taken as Custom's next song, %.0f ms after the old one's last packet, activated %.0f ms before",
                                       s.stream_id, (now_us - g_cur_last_us) / 1000.0, (now_us - s.activated_us) / 1000.0);
                    g_cur_last_us = now_us;
                    g_cur_tail = false;
                }
            }
        }
        if (research) {
            uint32_t first_frame;
            memcpy(&first_frame, c + 32, 4);
            ev(kEvEnq | (s.custom ? kEvCustom : 0) | (s.dj ? kEvDj : 0), kProcess, h, stream, sequence, frames, first_frame,
               in_len, in_ptr, out_ptr, 0, s.item);
        }
        if (!hold_this && (s.custom || s.next || s.dj) && out_ptr && frames) {
            auto& q = g_pending[h];
            if (q.size() >= kMaxPending) q.pop_front();
            q.push_back(Pending{key, stream, sequence, s.custom || s.next, s.dj, out_ptr, frames, out_len});
            queued = true;
        }
    }
    if (!flush.empty()) send_held(h, flush);
    if (hold_this) return S_OK;   // queued later, by hold_tick
    const HRESULT hr = next(h, cmd, total);
    if (research) ev(kEvEnqDone, kProcess, h, stream, sequence, 0, total ? *total : 0, 0, 0, 0, (uint32_t)hr);
    if (FAILED(hr) && queued) {
        // Not queued after all (queue full, bad stream): its sound never comes.
        std::lock_guard<std::mutex> lk(g_st_mu);
        auto& q = g_pending[h];
        for (auto it = q.end(); it != q.begin();) {
            --it;
            if (it->key == key && it->sequence == sequence && it->out == out_ptr) { q.erase(it); break; }
        }
    }
    return hr;
}

// XApuDequeueResult: the game collects one finished command. Its result starts with the command's id
// { kind, stream, sequence, options, context }; the decoded sound is in the game's buffer by now.
HRESULT dequeue_inner(void* h, uint8_t* result);

HRESULT hooked_dequeue(void* h, uint8_t* result)
{
    const HRESULT hr = dequeue_inner(h, result);
    if (g_on.load()) hold_tick();
    return hr;
}

HRESULT dequeue_inner(void* h, uint8_t* result)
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
    const bool research = research_on();
    if (kind != kProcess) {
        if (research) ev(kEvDeq, (uint8_t)kind, h, stream, sequence);
        return hr;
    }

    std::lock_guard<std::mutex> lk(g_st_mu);
    auto pit = g_pending.find(h);
    if (pit == g_pending.end() || pit->second.empty()) {
        if (research) ev(kEvDeq, (uint8_t)kind, h, stream, sequence);
        return hr;
    }
    auto& q = pit->second;
    // Results come in the order commands were queued; match the stream and its command's number.
    auto found = q.end();
    for (auto it = q.begin(); it != q.end(); ++it)
        if (it->stream == stream && it->sequence == sequence) { found = it; break; }
    if (found == q.end()) {
        ++g_unmatched;
        if (research) ev(kEvDeq, (uint8_t)kind, h, stream, sequence);
        return hr;
    }
    apply(*found);
    if (research)
        ev(kEvDeq | kEvApplied | (found->custom ? kEvCustom : 0) | (found->dj ? kEvDj : 0), (uint8_t)kind, h, stream, sequence,
           found->frames, 0, 0, 0, found->out);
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

// ---- Research: who ends Custom's stream ----
// The game frees a decoder by queueing it at game+0x4EE8EC0 (the audio update later deactivates its stream,
// game+0x4F20630). The call stack there shows the game code that decided Custom's song is over: the place a
// patch would keep the stream open. Only Custom's own decoders are logged.
namespace {
constexpr uintptr_t kQueueFreeRva = 0x4EE8EC0;
constexpr uint32_t kDecoderStreamOff = 0x5B58;   // the decoder's XApu stream id (game+0x4F20916)
using QueueFreeFn = void (*)(void*);
QueueFreeFn g_queue_free_orig = nullptr;
std::atomic<int> g_free_notes{0};

bool seh_read32(const void* p, uint32_t& v)
{
    __try { v = *reinterpret_cast<const volatile uint32_t*>(p); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void queue_free_detour(void* dec)
{
    if (research_on() && dec) {
        uint32_t id = 0;
        if (seh_read32(static_cast<uint8_t*>(dec) + kDecoderStreamOff, id)) {
            bool custom = false, next = false;
            const char* item = "?";
            uint32_t packets = 0;
            {
                std::lock_guard<std::mutex> lk(g_st_mu);
                for (const auto& kv : g_streams)
                    if (kv.second.stream_id == id && (kv.second.custom || kv.second.next)) {
                        custom = kv.second.custom;
                        next = kv.second.next;
                        packets = kv.second.packets;
                        if (kv.second.item) item = kCatalog[kv.second.item - 1].title;
                        break;
                    }
            }
            if ((custom || next) && g_free_notes.fetch_add(1) < 200) {
                const float left = g_custom_left.load() - (GetTickCount64() - g_custom_left_ms.load()) / 1000.0f;
                rlog("free: Custom's decoder %p (stream %08X, %s, %u packets, about %.2f s left in Custom's song) queued to be freed; from %s",
                     dec, id, item, packets, left, research_stack(1).c_str());
                research_mark("free: Custom's decoder");
            }
        }
    }
    g_queue_free_orig(dec);
}

void install_free_hook(LogFn log, uint8_t* base)
{
    uint8_t* fn = base + kQueueFreeRva;
    uint8_t b[8] = {};
    if (!seh_copy(b, fn, sizeof b) || b[0] != 0x0F || b[1] != 0xB7 || b[2] != 0x15 || b[7] != 0x48) {
        log("research: the decoder-free function is not where expected; not traced");
        return;
    }
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) { log("research: MinHook unavailable"); return; }
    if (MH_CreateHook(fn, reinterpret_cast<void*>(&queue_free_detour), reinterpret_cast<void**>(&g_queue_free_orig)) != MH_OK ||
        MH_EnableHook(fn) != MH_OK) {
        log("research: cannot hook the decoder-free function");
        return;
    }
    log("research: tracing who frees Custom's decoders (game+%X)", (unsigned)kQueueFreeRva);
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
    install_free_hook(log, base);
    {
        std::wstring dj = index_path;
        const size_t slash = dj.find_last_of(L"\\/");
        dj = (slash == std::wstring::npos ? std::wstring() : dj.substr(0, slash + 1)) + L"dj-index.lsix";
        if (load_index(dj, g_dj_index)) {
            log("game-sound: DJ silencer ready (%zu fingerprints of the DJ's own recordings)", g_dj_index.size());
#if GTA6CR_DJ_MATCH_LOG
            const std::wstring ml = dj.substr(0, dj.size() - wcslen(L"dj-index.lsix")) + L"dj-matches.txt";
            g_match_file = _wfopen(ml.c_str(), L"a");
            if (g_match_file) {
                std::fprintf(g_match_file, "# new session\n");
                std::fflush(g_match_file);
                log("game-sound: test build: sounds matching the DJ list are written to dj-matches.txt");
            }
#endif
        }
        else
            log("game-sound: dj-index.lsix missing; the DJ is not silenced");
    }
    return true;
}

void game_audio_uninstall()
{
    {
        std::vector<std::pair<void*, std::vector<Stream::Held>>> f;
        {
            std::lock_guard<std::mutex> lk(g_st_mu);
            for (const uint64_t k : std::vector<uint64_t>(g_holds)) {
                const auto it = g_streams.find(k);
                if (it != g_streams.end() && it->second.hold)
                    f.emplace_back(it->second.hold_h, take_held(it->second, k, it->second.hold_h, false, "the plugin is unloading"));
            }
            g_holds.clear();
            g_hold_count = 0;
        }
        for (auto& x : f)
            if (!x.second.empty()) send_held(x.first, x.second);
    }
    g_on = false;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        if (g_match_file) { std::fclose(g_match_file); g_match_file = nullptr; }
    }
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

void game_audio_set_long_show(uint32_t station_hash)
{
    std::vector<uint32_t> crcs;
    uint32_t item = 0;
    for (size_t st = 0; st < kStations && station_hash; ++st) {
        if (kStationHashes[st] != station_hash) continue;
        for (size_t i = 0; i < kItems; ++i)   // the station's longest recording: its show
            if (kCatalog[i].station == st && (!item || kCatalog[i].seconds > kCatalog[item - 1].seconds)) item = (uint32_t)i + 1;
    }
    if (item)
        for (const auto& kv : g_index)
            if (kv.second == item) crcs.push_back((uint32_t)(kv.first >> 32));
    std::sort(crcs.begin(), crcs.end());
    crcs.erase(std::unique(crcs.begin(), crcs.end()), crcs.end());
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        g_show_crcs.swap(crcs);
        g_show_item = item;
    }
    if (g_log && station_hash)
        g_log(item ? "game-sound: long show: its next start is known by %zu packet fingerprints (%.1f s show)"
                   : "game-sound: long show: station %08X has no show in the index", item ? g_show_crcs.size() : (size_t)station_hash,
              item ? kCatalog[item - 1].seconds : 0.0);
}

void game_audio_set_custom_left(float seconds)
{
    g_custom_left = seconds;
    g_custom_left_ms = GetTickCount64();
}

void game_audio_set_lengths(float custom, const float* stations, size_t n)
{
    if (std::fabs(custom - g_custom_len.load()) > 0.05f) g_custom_song_ms = g_custom_change_ms = GetTickCount64();
    g_custom_len = custom;
    for (size_t i = 0; i < kStations; ++i) g_station_len[i] = i < n ? stations[i] : 0.0f;
}

std::atomic<float> g_feed_boost{1.0f};

void game_feed_set_boost_db(float db) { g_feed_boost = std::pow(10.0f, std::clamp(db, -12.0f, 18.0f) / 20.0f); }

// Limiter for music_boost: rides the volume instead of bending the wave. When a boosted peak would pass
// kCeiling the gain drops at once just enough, then comes back up over about a quarter second. (1.3.3
// bent every sample above 0.8 instead: with +6 dB that squashed loud songs' bass up to 30% of the time,
// which sounded "bass boosted".) Same gain on both channels, so the stereo picture stays put.
constexpr float kCeiling = 0.95f;
float g_lim_gain = 1.0f;                                   // under g_ring_mu
const float kLimRelease = 1.0f - std::exp(-1.0f / (0.25f * 48000.0f));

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
        float out[2];
        for (int c = 0; c < 2; ++c) {
            const float y0 = g_work[(i - 1) * 2 + c], y1 = g_work[i * 2 + c], y2 = g_work[(i + 1) * 2 + c],
                        y3 = g_work[(i + 2) * 2 + c];
            const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
            const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            const float d = -0.5f * y0 + 0.5f * y2;
            out[c] = (((a * t + b) * t + d) * t + y1) * boost;
        }
        const float peak = (std::max)(std::fabs(out[0]), std::fabs(out[1]));
        const float want = peak > kCeiling ? kCeiling / peak : 1.0f;
        g_lim_gain = want < g_lim_gain ? want : g_lim_gain + (want - g_lim_gain) * kLimRelease;
        for (int c = 0; c < 2; ++c) g_ring[w + c] = std::clamp(out[c] * g_lim_gain, -1.0f, 1.0f);
        ++g_written;
        g_in_pos += step;
    }
    // Keep the last 3 input frames for the next call.
    const size_t keep_from = total - 3;
    g_work.erase(g_work.begin(), g_work.begin() + keep_from * 2);
    g_in_pos -= (double)keep_from;
}

void game_audio_set_custom_playing(bool on) { g_custom_playing = on; }

void game_feed_set_live(bool on)
{
    if (g_live.exchange(on) == on) return;
    // Switched between a live source and the others: streams take their place again at the new lead.
    std::lock_guard<std::mutex> lk(g_st_mu);
    for (auto& kv : g_streams) kv.second.cursor_set = false;
}

void game_feed_flush()
{
    rlog("feed: your song changed or skipped: streams move on to the new audio");
    std::lock_guard<std::mutex> lk(g_ring_mu);
    g_flush_at = g_written;
    g_quiet_until = GetTickCount64() + 4000;
}

long long game_feed_depth()
{
    // Lock order as in the packet hook: streams, then the ring.
    std::lock_guard<std::mutex> sl(g_st_mu);
    std::lock_guard<std::mutex> rl(g_ring_mu);
    const unsigned long long now = GetTickCount64();
    long long best = -1;
    for (const auto& kv : g_streams) {
        const Stream& s = kv.second;
        if (!s.custom || !s.cursor_set || now - s.last_ms > 500) continue;
        const uint64_t from = s.cursor < g_flush_at ? g_flush_at : s.cursor;
        const long long d = g_written > from ? (long long)(g_written - from) : 0;
        if (best < 0 || d < best) best = d;
    }
    return best;
}

long long game_feed_hand_depth()
{
    std::lock_guard<std::mutex> rl(g_ring_mu);
    if (!g_hand_ms || GetTickCount64() - g_hand_ms >= kHandKeepMs || g_hand_cursor > g_written) return -1;
    const uint64_t from = g_hand_cursor < g_flush_at ? g_flush_at : g_hand_cursor;
    return g_written > from ? (long long)(g_written - from) : 0;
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

void research_mark(const char* why)
{
    if (!research_on()) return;
    const uint64_t now = research_us();
    int n = 0;
    bool fresh = false;
    {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        if (g_cap.n == 0) {
            if (g_caps_done < kMaxCaptures) {
                g_cap.n = ++g_caps_done;
                g_cap.from = now > kCapSide ? now - kCapSide : 0;
                g_cap.to = now + kCapSide;
                g_cap.why = why;
                fresh = true;
            }
        } else {
            g_cap.to = (std::min)((std::max)(g_cap.to, now + kCapSide), g_cap.from + 5 * kCapSide);
            if (g_cap.why.size() < 400) { g_cap.why += "; "; g_cap.why += why; }
        }
        n = g_cap.n;
    }
    // The sound queued for playback is kept around Custom's song changes (not around every hole).
    if (strstr(why, "track changed") || strstr(why, "probe:") || strstr(why, "a stream became Custom's")) research_xaudio_mark(now);   // one recording per song change or probe
    if (n) rlog("mark: %s (trace %d%s)", why, n, fresh ? ", new" : "");
    else rlog("mark: %s (no more traces are saved this session)", why);
}

void game_audio_research_streams(std::vector<ResearchStream>& out, uint64_t since_us)
{
    out.clear();
    std::lock_guard<std::mutex> lk(g_st_mu);
    for (const auto& kv : g_streams) {
        const Stream& s = kv.second;
        if (!(s.custom || s.next || (s.act_us && s.act_us >= since_us))) continue;
        ResearchStream r;
        r.id = s.stream_id;
        r.handle = (uint64_t)(uintptr_t)s.handle;
        if (s.has_act) { memcpy(&r.act40, s.act + 0x40, 8); memcpy(&r.act48, s.act + 0x48, 8); }
        r.last_in = s.last_in;
        r.activated_us = s.act_us;
        r.custom = s.custom;
        r.next = s.next;
        r.item = s.item;
        out.push_back(r);
    }
}

void game_audio_research_flush(bool final)
{
    if (!research_on()) return;
    static unsigned long long next_kinds = 0;
    if (GetTickCount64() >= next_kinds || final) {
        next_kinds = GetTickCount64() + 10000;
        long long r = g_replaced.load(), u = g_unmatched.load();
        rlog("decoder: commands so far by kind: activate %lld, deactivate %lld, process %lld, 0: %lld, 4: %lld, 5: %lld, "
             "6: %lld, other %lld; packets with your music %lld, results not matched %lld, traces %d", g_kinds[1].load(),
             g_kinds[2].load(), g_kinds[3].load(), g_kinds[0].load(), g_kinds[4].load(), g_kinds[5].load(),
             g_kinds[6].load(), g_kinds[7].load(), r, u, g_caps_done);
    }
    Capture c;
    std::vector<Ev> out;
    uint64_t lo = 0, hi = 0;
    {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        if (!g_cap.n || (!final && research_us() < g_cap.to)) return;
        c = g_cap;
        g_cap = Capture{};
        hi = g_ev_n;
        lo = hi > kEvRing ? hi - kEvRing : 0;
        // Events are in time order: find the first one inside the capture.
        uint64_t a = lo, b = hi;
        while (a < b) {
            const uint64_t m = a + (b - a) / 2;
            if (g_ev[m % kEvRing].us < c.from) a = m + 1; else b = m;
        }
        lo = a;
    }
    // Copied a piece at a time, so the decoder threads never wait long.
    for (uint64_t i = lo; i < hi;) {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        const uint64_t oldest = g_ev_n > kEvRing ? g_ev_n - kEvRing : 0;
        if (i < oldest) i = oldest;
        const uint64_t end = (std::min)(hi, i + 8192);
        for (; i < end; ++i) {
            const Ev& e = g_ev[i % kEvRing];
            if (e.us > c.to) { i = hi; break; }
            out.push_back(e);
        }
    }
    wchar_t name[64];
    swprintf(name, 64, L"\\research-trace-%d.bin", c.n);
    if (FILE* f = _wfopen((research_dir() + name).c_str(), L"wb")) {
        const char magic[8] = {'G', 'C', 'R', 'T', 'R', 'C', '1', 0};
        const uint64_t cnt = out.size();
        fwrite(magic, 1, 8, f);
        fwrite(&cnt, 8, 1, f);
        fwrite(&c.from, 8, 1, f);
        fwrite(&c.to, 8, 1, f);
        if (!out.empty()) fwrite(out.data(), sizeof(Ev), out.size(), f);
        fclose(f);
    }
    rlog("trace %d saved: research-trace-%d.bin, %zu commands from %.3f to %.3f s%s (%s)", c.n, c.n, out.size(),
         c.from / 1e6, c.to / 1e6, !out.empty() && out.front().us > c.from + 500000 ? ", the oldest part was already gone" : "",
         c.why.c_str());
}

} // namespace fm
