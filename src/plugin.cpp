// plugin.cpp  --  GTA6 Custom Radio, a VISE plugin (GTA VI 1.0.2.1, PC runners)
//
// Built on mastersword64/GTA6-FM (PS5 payload), ported to a VISE .asi plugin.
//
// What changed from the PS5 version and why:
//   * PS5 game hooks (radio-wheel clone, silent-audio cave, name-capture cave, pad reads) used
//     hard-coded PPSA38500 eboot addresses. PC runners execute the Xbox build of 1.0.2.1, where
//     every one of those addresses is different, so none of them are used here.
//   * Instead the game side uses VISE's verified natives:
//       PLAYER_PED_ID / GET_VEHICLE_PED_IS_USING   -> "am I in a vehicle"
//       AUDIO::_SET_ENTITY_RADIO_VOLUME (h,f32,b)  -> silence the car radio while Custom plays
//       AUDIO::_GET_PLAYER_RADIO_STATION_HASH (->u32) -> optional "Radio Off = Custom" mode
//   * Audio plays straight from the game process (waveOut), see radio_engine.cpp.
//
// Files (created on first run next to the plugin):   plugins\gta6-custom-radio\
//   radio.ini     settings + key/button bindings
//   music\        your own mp3 / flac / wav / ogg files (sub-folders scanned)
//   radio.log     this plugin's log (also mirrored into vise.log)

#include "radio_engine.hpp"
#include "wheel_probe.hpp"
#include "wheel_inject.hpp"
#include "text_hook.hpp"
#include "meta_hook.hpp"
#include "song_hook.hpp"

#include <vise_game.hpp>

#include <windows.h>
#include <xinput.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

namespace {

namespace N = vise::natives;

// ---- logging (thread-safe; worker thread lines are forwarded to vise.log from the tick) ------
vise::Host g_host(nullptr);
std::mutex g_log_mx;
std::deque<std::string> g_log_queue;
FILE* g_log_file = nullptr;

void logf(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mx);
    if (g_log_file) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::fprintf(g_log_file, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        std::fflush(g_log_file);
    }
    if (g_log_queue.size() < 256) g_log_queue.emplace_back(buf);
}

void flush_log_to_host()
{
    std::deque<std::string> q;
    {
        std::lock_guard<std::mutex> lk(g_log_mx);
        q.swap(g_log_queue);
    }
    for (auto& s : q) g_host.log(VISE_LOG_INFO, s);
}

// ---- config ------------------------------------------------------------------------------
struct Config {
    bool radio_off_mode = false;     // mode=radio_off
    bool wheel_mode = true;          // mode=wheel: Custom station on the radio wheel
    std::string station_name = "Custom";
    bool silence_clone = true;
    bool respect_turn_off = true;        // wheel mode: Custom stops while the car radio is turned off
    bool live_radio = false;             // behave like a real station (no controls, keeps playing)
    bool custom_text = true;
    int  station_icon = 0;
    bool mute_game_radio = true;
    bool shuffle = true;
    int  volume = 35;
    int  start_station = 0;
    bool pause_unfocused = true;
    bool show_song = true;               // put the song playing on Custom in its wheel label
    bool song_lines = true;              // the wheel's own song title / artist lines for Custom
    std::string wheel_text = "{station}";   // Custom's wheel label while a song plays
    int  song_max_chars = 40;            // longest title / artist / song text on the wheel (0 = no limit)
    int  key_toggle = VK_F8, key_pause = VK_PAUSE, key_next = 0, key_prev = 0;
    int  key_next_track = VK_END, key_prev_track = VK_HOME, key_probe = VK_F7;
    int  key_vol_up = VK_OEM_6, key_vol_down = VK_OEM_4;
    WORD pad_toggle = 0;   // not needed in wheel mode
    WORD pad_pause = XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_X;
    WORD pad_next_track = XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_A;
    WORD pad_prev_track = XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_B;
    WORD pad_next = 0;   // music sources: only Local Music now
    WORD pad_prev = 0;
    WORD pad_probe = XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_BACK;
    WORD pad_vol_up = 0, pad_vol_down = 0, pad_shuffle = 0;
    int  key_shuffle = 0;
};

const char kDefaultIni[] =
    "; GTA6 Custom Radio - settings\n"
    ";\n"
    "; mode = wheel      adds a Custom station to the radio wheel (the toggle key also works)\n"
    "; mode = hotkey     press the toggle key/button in a vehicle to switch the Custom radio on/off\n"
    "; mode = radio_off  Custom plays whenever the game radio is set to OFF on the radio wheel\n"
    "mode=wheel\n"
    "; wheel mode: name shown on the radio wheel\n"
    "station_name=Custom\n"
        "; 1 = remove the copied station's songs so only your music plays on Custom\n"
    "silence_clone=1\n"
    "; 1 = give Custom its own name via a text hook (0 = safe mode, borrows a hidden station's name)\n"
    "custom_text=1\n"
    "; wheel mode: logo. 0 = default, or 1-22 = use the logo of that station on the wheel\n"
    "; (numbered clockwise in the order the game lists them; see radio.log after a probe)\n"
    "station_icon=0\n"
    "; silence the car's own radio while Custom is on\n"
    "mute_game_radio=1\n"
    "shuffle=1\n"
    "volume=35\n"
    "pause_when_unfocused=1\n"
    "; wheel mode: 1 = Custom stops when you turn the car radio off (the wheel's Turn Off button)\n"
    "respect_turn_off=1\n"
    "; 1 = live radio, like the game's stations: Custom keeps playing while you're not listening\n"
    "; (you tune back in mid-song), and the song, pause, volume and shuffle controls are off\n"
    "live_radio=0\n"
    "; wheel mode: 1 = show the song title and artist on the radio wheel's own song lines\n"
    "; (the smaller text under the station name), like the game's stations. Needs custom_text=1.\n"
    "song_lines=1\n"
    "; wheel mode: 1 = also put the song in Custom's name on the wheel (see wheel_text).\n"
    "; Needs custom_text=1.\n"
    "show_song=1\n"
    "; Custom's name on the wheel while a song plays. {station} = station_name,\n"
    "; {title} / {artist} = from the file's tags, {song} = Artist - Title. ~n~ = new line.\n"
    "; With song_lines=0, try wheel_text=\"{station} | {song}\" or \"{station}~n~{title}~n~{artist}\"\n"
    "wheel_text=\"{station}\"\n"
    "; longest title / artist / song on the wheel, in characters (0 = no limit)\n"
    "song_max_chars=40\n"
    ";\n"
    "; Keyboard: F1-F12, PGUP, PGDN, HOME, END, INSERT, DELETE, PAUSE, NUMPLUS, NUMMINUS,\n"
    "; a letter/digit, [ ] - = , or a hex virtual-key code like 0x77. Leave empty to disable.\n"
    "key_toggle=F8\n"
    "key_pause=PAUSE\n"
    "key_next_track=END\n"
    "key_prev_track=HOME\n"
    "key_vol_up=]\n"
    "key_vol_down=[\n"
    "; radio wheel probe (read-only, writes results to radio.log)\n"
    "key_probe=F7\n"
    ";\n"
    "; Controller (XInput): RB LB A B X Y UP DOWN LEFT RIGHT BACK START LS RS joined with +\n"
"; (toggle is only needed in hotkey mode, e.g. pad_toggle=LB+B)\n"
    "pad_toggle=\n"
    "pad_pause=RB+X\n"
    "pad_next_track=RB+A\n"
    "pad_prev_track=RB+B\n"
    "pad_probe=RB+BACK\n"
    "; volume / shuffle on the controller (empty = not bound), e.g. LB+RIGHT\n"
    "pad_vol_up=\n"
    "pad_vol_down=\n"
    "pad_shuffle=\n"
    "key_shuffle=\n";

std::string trim(std::string s)
{
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    s = s.substr(a, b - a + 1);
    const size_t c = s.find(" ;");
    if (c != std::string::npos) s = trim(s.substr(0, c));
    return s;
}

std::string upper(std::string s)
{
    for (auto& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

int parse_key(std::string v)
{
    v = upper(trim(v));
    if (v.empty()) return 0;
    if (v.rfind("0X", 0) == 0) return (int)strtol(v.c_str(), nullptr, 16);
    if (v[0] == 'F' && v.size() >= 2 && isdigit((unsigned char)v[1])) {
        const int n = atoi(v.c_str() + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    struct { const char* n; int vk; } names[] = {
        {"PGUP", VK_PRIOR}, {"PAGEUP", VK_PRIOR}, {"PGDN", VK_NEXT}, {"PAGEDOWN", VK_NEXT},
        {"HOME", VK_HOME}, {"END", VK_END}, {"PAUSE", VK_PAUSE}, {"INSERT", VK_INSERT}, {"DELETE", VK_DELETE},
        {"NUMPLUS", VK_ADD}, {"NUMMINUS", VK_SUBTRACT}, {"[", VK_OEM_4}, {"]", VK_OEM_6},
        {"-", VK_OEM_MINUS}, {"=", VK_OEM_PLUS}, {",", VK_OEM_COMMA}, {".", VK_OEM_PERIOD},
    };
    for (auto& n : names)
        if (v == n.n) return n.vk;
    if (v.size() == 1 && isalnum((unsigned char)v[0])) return v[0];
    return 0;
}

WORD parse_pad(std::string v)
{
    v = upper(trim(v));
    WORD bits = 0;
    size_t pos = 0;
    while (pos <= v.size()) {
        size_t e = v.find('+', pos);
        if (e == std::string::npos) e = v.size();
        const std::string t = trim(v.substr(pos, e - pos));
        pos = e + 1;
        struct { const char* n; WORD b; } names[] = {
            {"RB", XINPUT_GAMEPAD_RIGHT_SHOULDER}, {"LB", XINPUT_GAMEPAD_LEFT_SHOULDER},
            {"A", XINPUT_GAMEPAD_A}, {"B", XINPUT_GAMEPAD_B}, {"X", XINPUT_GAMEPAD_X}, {"Y", XINPUT_GAMEPAD_Y},
            {"UP", XINPUT_GAMEPAD_DPAD_UP}, {"DOWN", XINPUT_GAMEPAD_DPAD_DOWN},
            {"LEFT", XINPUT_GAMEPAD_DPAD_LEFT}, {"RIGHT", XINPUT_GAMEPAD_DPAD_RIGHT},
            {"BACK", XINPUT_GAMEPAD_BACK}, {"START", XINPUT_GAMEPAD_START},
            {"LS", XINPUT_GAMEPAD_LEFT_THUMB}, {"RS", XINPUT_GAMEPAD_RIGHT_THUMB},
        };
        for (auto& n : names)
            if (t == n.n) bits |= n.b;
    }
    return bits;
}

bool read_text(const std::wstring& path, std::string& out)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char buf[4096];
    size_t r;
    out.clear();
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, r);
    fclose(f);
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF)
        out.erase(0, 3);
    return true;
}

void write_text_if_missing(const std::wstring& path, const char* text)
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    if (FILE* f = _wfopen(path.c_str(), L"wb")) {
        fputs(text, f);
        fclose(f);
    }
}

template <typename F>
void for_each_line(const std::string& text, F&& fn)
{
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(pos, e - pos);
        pos = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        fn(line);
    }
}

// Appends settings that a newer plugin version knows about but the user's radio.ini lacks,
// with their default values, so the file never has to be deleted after an update.
void add_missing_ini_keys(const std::wstring& path)
{
    std::string have;
    if (!read_text(path, have)) return;
    std::string have_upper = "\n" + upper(have);
    std::string add;
    for_each_line(kDefaultIni, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == ';') return;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return;
        const std::string key = upper(trim(line.substr(0, eq)));
        if (have_upper.find("\n" + key + "=") == std::string::npos) add += raw + "\n";
    });
    if (add.empty()) return;
    if (FILE* f = _wfopen(path.c_str(), L"ab")) {
        if (!have.empty() && have.back() != '\n') fputs("\n", f);
        fputs("; --- added by a GTA6 Custom Radio update ---\n", f);
        fputs(add.c_str(), f);
        fclose(f);
    }
}

Config load_config(const std::wstring& path)
{
    Config c;
    std::string text;
    if (!read_text(path, text)) return c;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == ';' || line[0] == '#') return;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return;
        const std::string k = upper(trim(line.substr(0, eq)));
        const std::string v = trim(line.substr(eq + 1));
        if (k == "MODE") {
            c.radio_off_mode = upper(v) == "RADIO_OFF";
            c.wheel_mode = upper(v) == "WHEEL";
        }
        else if (k == "STATION_NAME") c.station_name = v;
        else if (k == "CUSTOM_TEXT") c.custom_text = atoi(v.c_str()) != 0;
        else if (k == "SILENCE_CLONE") c.silence_clone = atoi(v.c_str()) != 0;
        else if (k == "RESPECT_TURN_OFF") c.respect_turn_off = atoi(v.c_str()) != 0;
        else if (k == "LIVE_RADIO") c.live_radio = atoi(v.c_str()) != 0;
        else if (k == "STATION_ICON") c.station_icon = atoi(v.c_str());
        else if (k == "MUTE_GAME_RADIO") c.mute_game_radio = atoi(v.c_str()) != 0;
        else if (k == "SHUFFLE") c.shuffle = atoi(v.c_str()) != 0;
        else if (k == "VOLUME") c.volume = atoi(v.c_str());
        else if (k == "START_STATION") c.start_station = atoi(v.c_str());
        else if (k == "PAUSE_WHEN_UNFOCUSED") c.pause_unfocused = atoi(v.c_str()) != 0;
        else if (k == "SHOW_SONG") c.show_song = atoi(v.c_str()) != 0;
        else if (k == "SONG_LINES") c.song_lines = atoi(v.c_str()) != 0;
        else if (k == "WHEEL_TEXT")
            c.wheel_text = v.size() >= 2 && v.front() == '"' && v.back() == '"' ? v.substr(1, v.size() - 2) : v;
        else if (k == "SONG_MAX_CHARS") c.song_max_chars = atoi(v.c_str());
        else if (k == "KEY_TOGGLE") c.key_toggle = parse_key(v);
        else if (k == "KEY_NEXT") c.key_next = parse_key(v);
        else if (k == "KEY_PREV") c.key_prev = parse_key(v);
        else if (k == "KEY_PAUSE") c.key_pause = parse_key(v);
        else if (k == "KEY_NEXT_TRACK" || k == "KEY_SKIP") c.key_next_track = parse_key(v);
        else if (k == "KEY_PREV_TRACK") c.key_prev_track = parse_key(v);
        else if (k == "KEY_PROBE") c.key_probe = parse_key(v);
        else if (k == "KEY_VOL_UP") c.key_vol_up = parse_key(v);
        else if (k == "KEY_VOL_DOWN") c.key_vol_down = parse_key(v);
        else if (k == "PAD_TOGGLE") c.pad_toggle = parse_pad(v);
        else if (k == "PAD_NEXT") c.pad_next = parse_pad(v);
        else if (k == "PAD_PREV") c.pad_prev = parse_pad(v);
        else if (k == "PAD_PAUSE") c.pad_pause = parse_pad(v);
        else if (k == "PAD_NEXT_TRACK" || k == "PAD_SKIP") c.pad_next_track = parse_pad(v);
        else if (k == "PAD_PREV_TRACK") c.pad_prev_track = parse_pad(v);
        else if (k == "PAD_PROBE") c.pad_probe = parse_pad(v);
        else if (k == "PAD_VOL_UP") c.pad_vol_up = parse_pad(v);
        else if (k == "PAD_VOL_DOWN") c.pad_vol_down = parse_pad(v);
        else if (k == "PAD_SHUFFLE") c.pad_shuffle = parse_pad(v);
        else if (k == "KEY_SHUFFLE") c.key_shuffle = parse_key(v);
    });
    return c;
}

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::vector<fm::Station> load_stations(const std::wstring& path)
{
    std::vector<fm::Station> out;
    std::string text;
    if (!read_text(path, text)) return out;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        // Name=URL  (split at the '=' that precedes "http")
        const size_t h = line.find("=http");
        if (h == std::string::npos) return;
        fm::Station s;
        s.name = widen(trim(line.substr(0, h)));
        s.url = trim(line.substr(h + 1));
        if (!s.name.empty()) out.push_back(std::move(s));
    });
    return out;
}

void scan_music(const std::wstring& dir, std::vector<std::wstring>& out, int depth = 0)
{
    if (depth > 6 || out.size() > 20000) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring full = dir + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_music(full, out, depth + 1);
            continue;
        }
        std::wstring l = name;
        for (auto& c : l) c = (wchar_t)towlower(c);
        for (const wchar_t* ext : {L".mp3", L".flac", L".wav", L".ogg"}) {
            const size_t n = wcslen(ext);
            if (l.size() > n && l.compare(l.size() - n, n, ext) == 0) { out.push_back(full); break; }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Remembered between game sessions in state.ini
std::wstring g_state_path;
bool g_last_custom = false;            // the player's last radio choice was Custom
int g_saved_station = -1;              // Custom's source (Local Music / stream index)
bool g_restore_pending = true;         // tune back to Custom after a load
double g_restore_wait = 0.0;

void save_state()
{
    if (g_state_path.empty()) return;
    if (FILE* f = _wfopen(g_state_path.c_str(), L"wb")) {
        fprintf(f, "; GTA6 Custom Radio state (written by the plugin)\nlast_custom=%d\ncustom_station=%d\n", g_last_custom ? 1 : 0,
                g_saved_station);
        fclose(f);
    }
}

void load_state()
{
    std::string text;
    if (!read_text(g_state_path, text)) return;
    for_each_line(text, [](const std::string& raw) {
        const std::string line = trim(raw);
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == ';') return;
        const std::string k = upper(trim(line.substr(0, eq)));
        const int v = atoi(line.c_str() + eq + 1);
        if (k == "LAST_CUSTOM") g_last_custom = v != 0;
        else if (k == "CUSTOM_STATION") g_saved_station = v;
    });
}

// ---- input -------------------------------------------------------------------------------
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetStateFn g_xinput = nullptr;

bool game_focused()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

struct EdgeKeys {
    bool prev[256] = {};
    bool pressed(int vk, bool focused)
    {
        if (vk <= 0 || vk > 255) return false;
        const bool down = focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
        const bool e = down && !prev[vk];
        prev[vk] = down;
        return e;
    }
};

WORD g_pad_prev = 0;
WORD g_pad_now = 0;

void poll_pad()
{
    g_pad_prev = g_pad_now;
    g_pad_now = 0;
    if (!g_xinput) return;
    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_STATE st{};
        if (g_xinput(i, &st) == ERROR_SUCCESS) { g_pad_now = st.Gamepad.wButtons; return; }
    }
}

bool pad_combo(WORD combo)
{
    if (!combo) return false;
    return (g_pad_now & combo) == combo && (g_pad_prev & combo) != combo;
}

// ---- state ---------------------------------------------------------------------------------
Config g_cfg;
fm::RadioEngine g_engine;
bool g_engine_started = false;
vise_handle_t g_tick{};
bool g_tick_registered = false;
EdgeKeys g_keys;

bool g_custom_on = false;              // hotkey mode toggle
bool g_user_paused = false;            // pause/play button
bool g_game_paused = false;            // pause menu (game timer stopped)
int32_t g_last_game_timer = 0;
double g_timer_still = 0.0;            // real seconds the game timer has not moved
int g_wheel_fails = 0;
int g_text_state = 0;                  // 0 = hook not installed, 1 = waiting for template, 2 = done
int g_text_tries = 0;
unsigned g_song_seq = 0;               // engine now-playing version last put on the wheel
bool g_song_logged = false;

// Cuts text to song_max_chars characters (UTF-8 aware), ending in "...".
std::string cut_text(std::string s)
{
    if (g_cfg.song_max_chars > 0) {
        size_t chars = 0, i = 0;
        for (; i < s.size(); ++i) {
            if (((unsigned char)s[i] & 0xC0) == 0x80) continue;   // UTF-8 continuation byte
            if (chars == (size_t)g_cfg.song_max_chars) break;
            ++chars;
        }
        if (i < s.size()) {
            s.resize(i);
            while (!s.empty() && s.back() == ' ') s.pop_back();
            s += "...";
        }
    }
    return s;
}

void replace_all(std::string& s, const std::string& from, const std::string& to)
{
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
}

// Custom's wheel label from wheel_text: {station}, {title}, {artist}, {song}.
std::string wheel_label(const fm::NowPlaying& np)
{
    const std::string name = g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
    if (np.text.empty() || g_cfg.wheel_text.empty()) return name;
    std::string out = g_cfg.wheel_text;
    replace_all(out, "{station}", name);
    replace_all(out, "{title}", cut_text(np.title));
    replace_all(out, "{artist}", cut_text(np.artist));
    replace_all(out, "{song}", cut_text(np.text));
    // A file without an artist leaves a separator or line break dangling at the end: drop it.
    for (bool changed = true; changed;) {
        changed = false;
        while (!out.empty() && (out.back() == ' ' || out.back() == '|' || out.back() == '-')) { out.pop_back(); changed = true; }
        if (out.size() >= 3 && out.compare(out.size() - 3, 3, "~n~") == 0) { out.resize(out.size() - 3); changed = true; }
    }
    return out.empty() ? name : out;
}
constexpr uint32_t kTemplateLabel = 0xFD094486u;   // a real label, only read as a model
double g_wheel_retry = 0.0;
bool g_active = false;                 // Custom audio currently playing
bool g_heard = false;                  // live radio: Custom has played at least once
double g_away = 0.0;                   // live radio: game seconds Custom went unheard
vise::NativeHandle g_muted_veh{};      // vehicle whose radio we silenced
double g_mute_timer = 0.0;
uint32_t g_last_station_hash = 0xFFFFFFFFu;
int32_t g_last_radio_power = -1;
bool g_logged_mute_result = false;

constexpr uint32_t kRadioOffHash = 0x077E9145u;   // joaat("OFF"), per VISE RE docs

bool same(const vise::NativeHandle& a, const vise::NativeHandle& b) { return a.lo == b.lo && a.hi == b.hi; }

void set_vehicle_radio_volume(const vise::game::NativeInvoker& inv, const vise::NativeHandle& veh, float v)
{
    if (!veh.valid()) return;
    const auto r = inv.try_call<bool>(N::AUDIO::_SET_ENTITY_RADIO_VOLUME, veh, v, true);
    if (!g_logged_mute_result || v > 0.5f) {
        logf("custom-radio: _SET_ENTITY_RADIO_VOLUME(%.1f) -> %s", v, r.has_value() ? (*r ? "true" : "false") : "call failed");
        g_logged_mute_result = true;
    }
}

void announce()
{
    const int i = g_engine.station_index();
    logf("custom-radio: station %d/%zu: %s (volume %d)", i + 1, g_engine.station_count(),
         narrow(g_engine.station_name(i)).c_str(), g_engine.volume());
}

void VISE_CALL on_tick(void*, double dt)
{
    flush_log_to_host();
    if (!g_engine_started) return;
    g_engine.heartbeat();

    const vise::game::NativeInvoker inv(g_host);

    // Game paused? The game timer stops (and frame time drops to 0) while the pause menu is open.
    {
        const int32_t gt = inv.call<int32_t>(N::MISC::GET_GAME_TIMER);
        const float ft = inv.call<float>(N::MISC::GET_FRAME_TIME);
        if (gt + 5000 < g_last_game_timer) {   // game timer went back: a save was (re)loaded
            g_restore_pending = true;
            g_restore_wait = 0.0;
            logf("custom-radio: new game session detected");
        }
        if (gt == g_last_game_timer) g_timer_still += dt; else g_timer_still = 0.0;
        g_last_game_timer = gt;
        const bool paused = ft <= 0.0f || g_timer_still > 0.15;
        if (paused != g_game_paused) {
            g_game_paused = paused;
            logf("custom-radio: game %s (timer %d, frame time %.4f)", paused ? "paused" : "resumed", gt, ft);
        }
    }
    const bool focused = game_focused();
    poll_pad();

    // Vehicle state through natives.
    vise::NativeHandle veh{};
    const auto ped = inv.call<vise::NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (ped.valid()) veh = inv.call<vise::NativeHandle>(N::PED::GET_VEHICLE_PED_IS_USING, ped, false);
    const bool in_vehicle = veh.valid();

    // Input. Live radio (like the game's stations): no song, pause, volume or shuffle controls;
    // in wheel mode not the toggle either (the wheel and its Turn Off button do that).
    const bool ctl = !g_cfg.live_radio;
    const bool ctl_toggle = !(g_cfg.live_radio && g_cfg.wheel_mode);
    const bool k_toggle = ctl_toggle && (g_keys.pressed(g_cfg.key_toggle, focused) || pad_combo(g_cfg.pad_toggle));
    const bool k_next = ctl && (g_keys.pressed(g_cfg.key_next, focused) || pad_combo(g_cfg.pad_next));
    const bool k_prev = ctl && (g_keys.pressed(g_cfg.key_prev, focused) || pad_combo(g_cfg.pad_prev));
    const bool k_pause = ctl && (g_keys.pressed(g_cfg.key_pause, focused) || pad_combo(g_cfg.pad_pause));
    const bool k_ntrack = ctl && (g_keys.pressed(g_cfg.key_next_track, focused) || pad_combo(g_cfg.pad_next_track));
    const bool k_ptrack = ctl && (g_keys.pressed(g_cfg.key_prev_track, focused) || pad_combo(g_cfg.pad_prev_track));
    const bool k_probe = g_keys.pressed(g_cfg.key_probe, focused) || pad_combo(g_cfg.pad_probe);
    const bool k_up = ctl && (g_keys.pressed(g_cfg.key_vol_up, focused) || pad_combo(g_cfg.pad_vol_up));
    const bool k_down = ctl && (g_keys.pressed(g_cfg.key_vol_down, focused) || pad_combo(g_cfg.pad_vol_down));
    const bool k_shuffle = ctl && (g_keys.pressed(g_cfg.key_shuffle, focused) || pad_combo(g_cfg.pad_shuffle));
    if (k_shuffle) {
        g_cfg.shuffle = !g_cfg.shuffle;
        g_engine.set_shuffle(g_cfg.shuffle);
        logf("custom-radio: shuffle %s", g_cfg.shuffle ? "on" : "off");
    }

    if (k_toggle && !g_cfg.radio_off_mode) {
        g_custom_on = !g_custom_on;
        logf("custom-radio: Custom radio %s", g_custom_on ? "ON" : "OFF");
        if (g_custom_on) announce();
    }
    if (k_next) { g_engine.next_station(); announce(); g_saved_station = g_engine.station_index(); save_state(); }
    if (k_prev) { g_engine.prev_station(); announce(); g_saved_station = g_engine.station_index(); save_state(); }
    const bool custom_selected_prev = g_active || g_user_paused;
    if (k_pause && custom_selected_prev) { g_user_paused = !g_user_paused; logf("custom-radio: %s", g_user_paused ? "paused" : "playing"); }
    if (k_ntrack && custom_selected_prev) { g_engine.next_track(); logf("custom-radio: next track"); }
    if (k_ptrack && custom_selected_prev) { g_engine.prev_track(); logf("custom-radio: previous track"); }
    if (k_probe) {
        fm::ProbeInput pi;
        pi.cur_hash = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
        pi.cur_index = inv.call<int32_t>(N::AUDIO::GET_PLAYER_RADIO_STATION_INDEX);
        pi.radio_on = inv.call<bool>(N::AUDIO::_GET_LOCAL_PLAYER_RADIO_IS_ON);
        pi.unlocked = inv.call<int32_t>(N::AUDIO::GET_NUM_UNLOCKED_RADIO_STATIONS);
        for (int32_t i = 0; i < pi.unlocked && i < 128; ++i)
            pi.hashes.push_back(inv.call<uint32_t>(N::AUDIO::GET_RADIO_STATION_NAME, i));
        fm::run_wheel_probe(pi, &logf);
    }
    if (k_up) { g_engine.change_volume(5); logf("custom-radio: volume %d", g_engine.volume()); }
    if (k_down) { g_engine.change_volume(-5); logf("custom-radio: volume %d", g_engine.volume()); }

    // Custom's own name: hook the game's text lookup and build a private text object for it.
    if (g_cfg.wheel_mode && g_text_state == 0 && !g_cfg.custom_text) {
        g_text_state = 2;
        fm::wheel_set_label(kTemplateLabel);
        logf("custom-radio: custom_text=0, Custom uses a borrowed name");
    }
    if (g_cfg.wheel_mode && g_text_state == 0) {
        fm::meta_hook_install(&logf);
        g_text_state = fm::text_hook_install(&logf, kTemplateLabel) ? 1 : 2;
        // The song lines answer labels through the text hook, so they need it.
        if (g_text_state == 1 && g_cfg.song_lines) fm::song_hook_install(&logf);
        fm::wheel_set_label(kTemplateLabel);   // fallback until our own label works
    }
    if (g_text_state == 1) {
        // Asking the game whether the model label exists makes it look the label up (read only).
        (void)inv.call<bool>(N::HUD::DOES_TEXT_LABEL_EXIST, kTemplateLabel);
        if (fm::text_hook_have_template()) {
            const std::string name = g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
            if (fm::text_hook_build(&logf, name)) {
                // Ask the game itself whether Custom's label now resolves; only use it if it does.
                const bool ok = inv.call<bool>(N::HUD::DOES_TEXT_LABEL_EXIST, fm::kCustomLabel);
                logf("custom-radio: Custom text label check: %s", ok ? "exists" : "MISSING, hook turned off");
                if (ok) fm::wheel_set_label(fm::kCustomLabel);
                else fm::text_hook_disable();
            }
            g_text_state = 2;
        } else if (++g_text_tries > 600) {
            logf("custom-radio: text model never looked up; Custom will show a borrowed name");
            g_text_state = 2;
        }
    }

    // Now playing: put the current song in Custom's wheel label when it changes.
    if (g_cfg.wheel_mode && (g_cfg.show_song || g_cfg.song_lines) && g_text_state == 2 && fm::text_hook_ready()) {
        const unsigned seq = g_engine.now_playing_seq();
        if (seq != g_song_seq) {
            g_song_seq = seq;
            const fm::NowPlaying np = g_engine.now_playing();
            if (g_cfg.show_song) {
                const std::string label = wheel_label(np);
                const bool ok = fm::text_hook_set(label);
                if (!g_song_logged || !ok) {
                    logf("custom-radio: wheel label %s \"%s\"", ok ? "now shows songs, e.g." : "could not be set to", label.c_str());
                    g_song_logged = true;
                }
            }
            if (g_cfg.song_lines) {
                const std::string title = np.text.empty() ? std::string() : cut_text(np.title);
                const std::string artist = np.text.empty() ? std::string() : cut_text(np.artist);
                fm::text_hook_set_song(title, artist);
            }
        }
    }
    fm::song_hook_report(&logf);

    // Radio wheel: add Custom once the name is settled (retries a few times, then gives up).
    if (g_cfg.wheel_mode && g_text_state == 2 && g_wheel_fails < 5) {
        g_wheel_retry -= dt;
        if (g_wheel_retry <= 0.0) {
            g_wheel_retry = 2.0;
            if (!fm::wheel_custom_on_wheel()) {
                if (fm::wheel_inject(&logf)) {
                    g_wheel_fails = 0;
                    fm::meta_hook_set_custom_settings(fm::wheel_custom_settings());
                }
                else if (in_vehicle && ++g_wheel_fails == 5)
                    logf("custom-radio: wheel injection gave up; the toggle key still works");
            }
        }
    }

    // Is Custom selected?
    bool selected = false;
    if (g_cfg.wheel_mode) {
        if (in_vehicle) {
            const uint32_t h = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
            // The car radio's power (the wheel's Turn Off / Turn On button). With the second
            // argument true, the native returns the vehicle radio emitter's state byte
            // (+0x3D7 on 1.0.2.1); bit 0 = on. The station hash alone does not change.
            // With false it also asks the emitter's own is-on check (vtable +0x68). Right after
            // getting into a car the state byte already reads on while the radio is still off (the
            // wheel shows OFF); the emitter check only turns on with the radio itself. Need both.
            const int32_t power = inv.call<int32_t>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, veh, true);
            const bool power_v = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, veh, false);
            const bool radio_on = (power & 1) != 0 && power_v;
            static int s_last_power_v = -1;
            if (h != g_last_station_hash || power != g_last_radio_power || (int)power_v != s_last_power_v) {
                logf("custom-radio: game radio station %08X%s, radio %s (state %02X, emitter check %d)", h,
                     h == fm::kCustomHash ? " = Custom" : "", radio_on ? "on" : "OFF", (unsigned)power & 0xFF,
                     power_v ? 1 : 0);
                g_last_station_hash = h;
                g_last_radio_power = power;
                s_last_power_v = power_v ? 1 : 0;
            }
            selected = (h == fm::kCustomHash && (radio_on || !g_cfg.respect_turn_off)) || g_custom_on;
            // The wheel's song lines: only this vehicle, and only while it is tuned to Custom.
            if (h == fm::kCustomHash) fm::song_hook_set_vehicle(veh.lo, veh.hi);
            else fm::song_hook_set_vehicle(0, 0);
            // Remember the player's choice (0 = radio still starting / off: ignored).
            if (h != 0 && !g_restore_pending && (h == fm::kCustomHash) != g_last_custom) {
                g_last_custom = h == fm::kCustomHash;
                save_state();
            }
            // After a load: if Custom was the last choice, note whether the game brought it back.
            if (g_restore_pending) {
                if (!g_last_custom) {
                    g_restore_pending = false;
                } else if (fm::wheel_custom_on_wheel()) {
                    g_restore_wait += dt;
                    if (h == fm::kCustomHash) {
                        g_restore_pending = false;
                        logf("custom-radio: the game restored Custom by itself");
                    } else if (g_restore_wait > 1.5) {
                        // Don't force it with _CHANGE_ENTITY_RADIO_STATION: on 1.0.2.1 that call
                        // can fail and then crash the game a moment later (null write in a game
                        // thread). Leave the station alone; Custom is one pick away on the wheel.
                        logf("custom-radio: the game did not restore Custom after the load; pick it on the wheel");
                        g_restore_pending = false;
                    }
                }
            }

        }
    } else if (g_cfg.radio_off_mode) {
        if (in_vehicle) {
            const uint32_t h = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
            if (h != g_last_station_hash) {
                logf("custom-radio: game radio station hash %08X%s", h, h == kRadioOffHash ? " (OFF -> Custom)" : "");
                g_last_station_hash = h;
            }
            selected = h == kRadioOffHash;
        }
    } else {
        selected = g_custom_on;
    }

    const bool active = selected && in_vehicle && !g_user_paused && !g_game_paused &&
                        (focused || !g_cfg.pause_unfocused);
    // Live radio: the station keeps going while nobody listens (out of the car, another station,
    // radio off, game in the background), but not while the game itself is paused. The engine
    // catches up on that time when Custom plays again. Short breaks (a glance at the radio wheel, a
    // quick off/on) just resume: skipping a few seconds would only sound like a glitch.
    if (g_cfg.live_radio && g_heard && !active && !g_game_paused) g_away += dt;
    if (active != g_active) {
        g_active = active;
        if (active && g_cfg.live_radio) {
            if (g_away >= 10.0) g_engine.skip_ahead(g_away);
            g_away = 0.0;
            g_heard = true;
        }
        g_engine.set_playing(active);
    }

    // Keep the car's own radio silent while Custom plays (hotkey mode).
    const bool want_mute = !g_cfg.radio_off_mode && g_cfg.mute_game_radio && selected && in_vehicle;
    if (g_muted_veh.valid() && (!want_mute || !same(g_muted_veh, veh))) {
        set_vehicle_radio_volume(inv, g_muted_veh, 1.0f);
        g_muted_veh = {};
    }
    if (want_mute) {
        g_mute_timer -= dt;
        if (!same(g_muted_veh, veh) || g_mute_timer <= 0.0) {
            set_vehicle_radio_volume(inv, veh, 0.0f);
            g_muted_veh = veh;
            g_mute_timer = 1.0;   // re-apply every second in case the game resets it
        }
    }
}

std::wstring module_dir()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&module_dir), &self);
    wchar_t buf[MAX_PATH * 2] = {};
    GetModuleFileNameW(self, buf, (DWORD)std::size(buf));
    std::wstring p = buf;
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}

} // namespace


VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK) return status;
    if (const auto status = vise::fill_info(info, "gta6-custom-radio", "1.0.0", "based on GTA6-FM by mastersword64"); status != VISE_OK)
        return status;
    g_host = api;

    const std::wstring mdir = module_dir();
    const std::wstring dir = mdir + L"\\gta6-custom-radio";
    // An older install (GTA6-FM for VISE) used plugins\\gta6-fm: take its settings and music over.
    const std::wstring old_dir = mdir + L"\\gta6-fm";
    bool migrated = false;
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES &&
        (GetFileAttributesW(old_dir.c_str()) & FILE_ATTRIBUTE_DIRECTORY) &&
        GetFileAttributesW(old_dir.c_str()) != INVALID_FILE_ATTRIBUTES)
        migrated = MoveFileW(old_dir.c_str(), dir.c_str()) != 0;
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW((dir + L"\\music").c_str(), nullptr);
    write_text_if_missing(dir + L"\\radio.ini", kDefaultIni);
    add_missing_ini_keys(dir + L"\\radio.ini");
    g_log_file = _wfopen((dir + L"\\radio.log").c_str(), L"w");

    if (migrated) logf("custom-radio: moved your settings and music from plugins\\gta6-fm to plugins\\gta6-custom-radio");
    // The old plugin file must not run at the same time (both would hook the same game functions).
    if (GetFileAttributesW((mdir + L"\\gta6-fm.asi").c_str()) != INVALID_FILE_ATTRIBUTES) {
        logf("custom-radio: the old plugins\\gta6-fm.asi is still installed. Delete it and restart; "
             "GTA6 Custom Radio stays off until then.");
        flush_log_to_host();
        return VISE_OK;
    }
    g_cfg = load_config(dir + L"\\radio.ini");
    fm::wheel_set_icon_slot(g_cfg.station_icon);
    fm::wheel_set_silence(g_cfg.silence_clone);

    std::vector<std::wstring> files;
    scan_music(dir + L"\\music", files);
    std::vector<fm::Station> stations;
    if (!files.empty()) stations.push_back({L"Local Music", ""});

    logf("custom-radio: %zu music files, mode=%s, data folder %s", files.size(),
         g_cfg.wheel_mode ? "wheel" : g_cfg.radio_off_mode ? "radio_off" : "hotkey", narrow(dir).c_str());

    if (HMODULE xi = LoadLibraryW(L"xinput1_4.dll"))
        g_xinput = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xi, "XInputGetState"));

    if (!api.has_natives()) {
        logf("custom-radio: host has no natives capability; plugin idle");
        flush_log_to_host();
        return VISE_OK;
    }
    if (!api.has_capability("script_tick")) {
        logf("custom-radio: host has no script_tick capability; plugin idle");
        flush_log_to_host();
        return VISE_OK;
    }
    if (stations.empty()) {
        logf("custom-radio: no music files found; put some in %s\\music and restart", narrow(dir).c_str());
        flush_log_to_host();
        return VISE_OK;
    }

    g_state_path = dir + L"\\state.ini";
    load_state();
    g_engine.set_live(g_cfg.live_radio);
    g_engine.start(&logf, std::move(stations), std::move(files), g_cfg.shuffle, g_cfg.volume, 0);
    logf("custom-radio: remembered: last choice %s", g_last_custom ? "Custom" : "another station");
    g_engine_started = true;

    if (api.register_tick(&on_tick, nullptr, &g_tick) == VISE_OK) {
        g_tick_registered = true;
        logf("custom-radio: ready. %s", g_cfg.wheel_mode
                                       ? (g_cfg.live_radio ? "Pick Custom on the radio wheel in a vehicle (live radio: no keys)."
                                                           : "Pick Custom on the radio wheel in a vehicle (F8 also toggles).")
                                   : g_cfg.radio_off_mode ? "Set the radio wheel to OFF in a vehicle to hear Custom."
                                   : "In a vehicle press the toggle key (default F8).");
        logf("custom-radio: radio wheel probe: in a vehicle with the radio on a station, press F7 / RB+Back");
    }
    flush_log_to_host();
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (g_host.get() != host) return;
    if (g_tick_registered) g_host.unregister_tick(g_tick);
    g_tick_registered = false;
    if (g_muted_veh.valid()) {
        const vise::game::NativeInvoker inv(g_host);
        set_vehicle_radio_volume(inv, g_muted_veh, 1.0f);
        g_muted_veh = {};
    }
    if (g_engine_started) g_engine.stop();
    g_engine_started = false;
    flush_log_to_host();
    if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
    g_host = vise::Host(nullptr);
}
