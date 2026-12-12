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
//   logo.png      optional: Custom's logo on the wheel (see custom_logo.cpp)
//   radio.log     this plugin's log (also mirrored into vise.log)

#include "custom_logo.hpp"
#include "radio_engine.hpp"
#include "wheel_probe.hpp"
#include "wheel_inject.hpp"
#include "world_mix.hpp"
#include "text_hook.hpp"
#include "meta_hook.hpp"
#include "song_hook.hpp"
#include "overlay.hpp"
#include "radio_volume_hook.hpp"
#include "radio_objects.hpp"
#include "game_audio.hpp"
#include "ds_pad.hpp"
#include "spotify_capture.hpp"
#include "youtube.hpp"
#include "spotify.hpp"
#include "level.hpp"

#include <vise_game.hpp>

#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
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
// Apple Music source: still in testing, left out of release builds (1 = include it).
#ifndef GTA6CR_APPLE_MUSIC
#define GTA6CR_APPLE_MUSIC 0
#endif

struct Config {
    bool radio_off_mode = false;     // mode=radio_off
    bool wheel_mode = true;          // mode=wheel: Custom station on the radio wheel
    std::string station_name = "Custom";
    bool silence_clone = true;
    bool long_track = true;                           // experiment: force a 2-hour track on our hidden stations
    bool separate_stations = true;   // wheel: each music source is its own station (no source button)
    bool custom_text = true;
    int  station_icon = 0;
    std::string custom_logo = "logo.png";   // picture in the data folder; shown as Custom's logo if it exists
    bool mute_game_radio = true;
    bool shuffle = true;
    int  volume = 35;
    int  start_station = 0;
    bool pause_unfocused = true;
    bool show_song = true;               // put the song playing on Custom in its wheel label
    bool song_lines = true;              // the wheel's own song title / artist lines for Custom
    std::string wheel_text = "{station}";   // Custom's wheel label while a song plays
    int  song_max_chars = 40;            // longest title / artist / song text on the wheel (0 = no limit)
    int  key_toggle = VK_F8, key_pause = VK_PAUSE, key_next = VK_NEXT, key_prev = VK_PRIOR;
    int  key_next_track = VK_END, key_prev_track = VK_HOME;
    int  key_vol_up = VK_OEM_6, key_vol_down = VK_OEM_4;
    WORD pad_toggle = 0;   // not needed in wheel mode
    WORD pad_pause = XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_X;
    WORD pad_next_track = XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_A;
    WORD pad_prev_track = XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_B;
    WORD pad_next = 0;   // next music source (Local / YouTube links), any time; X on the open wheel does it too
    WORD pad_prev = 0;
    WORD pad_vol_up = 0, pad_vol_down = 0, pad_shuffle = 0;
    WORD pad_scrub_hold = XINPUT_GAMEPAD_DPAD_LEFT;   // hold this, then RT/LT scrub
    int  scrub_step = 5;                              // seconds per step
    int  key_scrub_fwd = 0, key_scrub_back = 0;
    int  key_shuffle = 0;
    bool song_bar = true;                             // progress bar (needs the .luau script)
    float bar_x = 0.4350f, bar_y = 0.2850f, bar_w = 0.1220f, bar_h = 0.0055f, bar_text = 0.0250f;
    float speaker_bar_x = 0.4350f, speaker_bar_y = 0.2800f;   // the bar under a speaker's menu
    uint32_t bar_color = 0xFF8C00FF;                  // RRGGBBAA
    bool wheel_volume = true;                         // Y/B on the open radio wheel = volume
    bool show_controls = true;                        // controls box in the bottom-left while the wheel is open
    int button_names = 0;                             // 0 = from the controller in use, 1 = PlayStation, 2 = Xbox
    WORD pad_wheel_vol_up = XINPUT_GAMEPAD_Y, pad_wheel_vol_down = XINPUT_GAMEPAD_B;
    WORD pad_wheel_source = XINPUT_GAMEPAD_X;          // next music source while the wheel is open
    int  volume_step = 5;
    int  game_radio_volume = 100;                     // game stations, 0..100
    float vol_bar_height = 0.085f;
    float vol_bar_seconds = 2.0f;
    int  media_slider = 1;                            // which game volume slider is Media (radio)
    bool play_outside = true;                         // keep playing from the car after getting out
    float outside_range = 35.0f;                      // metres until it fades out
    float outside_volume = 0.7f;                      // level just outside the car
    bool play_from_radios = true;                     // radios in the world (speakers, stereos) can play Custom
    float radio_range = 15.0f;                        // metres until a radio object fades out
    float radio_volume = 0.8f;                        // level right next to a radio object
    bool spatial_sound = true;                        // heard from outside: left/right, point source, muffling
    bool game_sound = true;                           // Custom through the game's own sound engine (game_audio.cpp)
    float car_muffle = 0.5f;                          // 0-1, how muffled the car sounds from outside
    bool yt_auto_download = true, yt_auto_update = true;
    int  yt_cache_mb = 2048;
    bool spotify = true;                              // "Spotify" source on Custom
    std::string spotify_player = "auto";              // auto | app | browser
    bool spotify_launch = true;
    bool apple_music = GTA6CR_APPLE_MUSIC != 0;       // "Apple Music" source on Custom
    std::string apple_music_player = "auto";
    bool apple_music_launch = true;
    float spotify_boost = 0.0f;                       // dB on top of Spotify's automatic level
    float music_boost = 6.0f;                         // dB on Custom heard through the game (game_sound=1)
    bool level_songs = true;                          // even out how loud songs are (ReplayGain / measured)
    float level_target = -12.0f;                      // LUFS every song is brought to
    bool level_album = false;                         // level_mode=album: prefer album gain tags
    std::string world_genre = "any";                  // cars / world radios pick Custom: any, a genre, or none
    int world_share = 10;                             // world_genre=any: percent of picks that become Custom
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
    "; 1 = Custom is played by the game's own sound engine (car, speakers, outside: real direction,\n"
    ";     distance, walls). Needs custom-index.lsix next to this file; dj-index.lsix there also keeps\n"
    ";     the DJ quiet on Custom. 0 = the plugin plays it itself (the settings marked [own player]).\n"
    "game_sound=1\n"
    "; extra loudness in dB for Custom through the game (game_sound=1): the game plays radio quieter\n"
    "; than the plugin's own player. A limiter keeps loud songs from distorting. 0 = none.\n"
    "music_boost=6\n"
    "; Even out how loud your songs are (local music and YouTube; Spotify does this itself): every song is\n"
    "; brought to about the same loudness, so a quiet song isn't drowned out and a loud one doesn't blast.\n"
    "; Uses a song's ReplayGain tag when it has one, otherwise measures the song once in the background\n"
    "; (the results are kept in loudness.txt). 1 = on, 0 = songs play at their own loudness.\n"
    "level_songs=1\n"
    "; the loudness songs are brought to, in LUFS: higher (e.g. -10) = louder, lower (e.g. -16) = quieter\n"
    "level_target=-12\n"
    "; track = every song on its own. album = songs with album ReplayGain tags keep their album's own\n"
    ";         loud and quiet parts (songs without album tags are leveled on their own)\n"
    "level_mode=track\n"
    "; Passing cars and radios in the world (shops, bars, parked cars) pick their station by genre.\n"
    "; any (the default) = whatever they like, world_share percent of them play Custom, with your music.\n"
    "; Or give Custom one of the game's genres: drivers and places that like it sometimes play Custom.\n"
    "; none = only you ever tune to Custom. Change the word, then restart the game.\n"
    "; A specific genre reaches more of them than its family: modern_hip_hop is picked by fans of\n"
    "; modern_hip_hop and fans of hip_hop, but hip_hop only by fans of hip_hop (the game's own rule).\n"
    ";   hip-hop:   modern_hip_hop  classic_hip_hop  latin_hip_hop (latin fans too)  grime  hip_hop\n"
    ";   pop:       eighties_pop  synth_pop  pop_rnb  pop_ballads  pop\n"
    ";   rock:      classic_rock  modern_rock  punk  surf  rock_ballads  rock\n"
    ";   dance:     club_edm  club_house  club_techno  latin_dance (latin fans too)  dance\n"
    ";   latin:     latin_pop  latin_classic_pop  latin_modern_pop (pop fans too)  mexican  latin\n"
    ";   country:   country_classic  country_modern  country\n"
    ";   reggae:    reggae_classic  reggae_modern  reggae\n"
    ";   jazz:      smooth_jazz  jazz\n"
    ";   soul:      soul  funk  motown  blues\n"
    ";   talk:      left_wing_talk  right_wing_talk  talk_radio\n"
    ";   only their own fans: metal  nu_metal  thrash_metal  club_dance  club_pop  club_latin_dance\n"
    ";              club_hiphop_classic  club_hiphop_modern  club_rock_classic  haitian  eighties\n"
    ";              ballads  classical  meditation  all\n"
    "; any  = every taste: cars and places pick Custom about world_share percent of the time, whatever\n"
    ";        they like (cars and places tuned to one fixed station are never changed). The default.\n"
    "; none = never: a car or place that lands on Custom picks another station\n"
    "; (only with game_sound=1: without it the game has nothing of yours to play on those radios)\n"
    "world_genre=any\n"
    "; with world_genre=any: percent of the stations picked for cars and places that become Custom (0-100)\n"
    "world_share=10\n"
    "; [own player] 1 = remove the copied station's songs so only your music plays on Custom\n"
    "; (with game_sound=1 the songs stay: the game plays them and your music replaces them)\n"
    "silence_clone=1\n"
    "; How your music shows on the radio wheel (wheel mode):\n"
    "; 1 = (default) separate stations: Custom plays your music folder, and after it each folder in\n"
    ";     stations\\ (e.g. stations\\Metal), Spotify and each link in youtube.txt get a station of their\n"
    ";     own (up to 5). Pick them like the game's stations.\n"
    "; 0 = only Custom is on the wheel, as in 1.3.1. Press X (Square) with the radio wheel open on\n"
    ";     Custom, or Page Down / Page Up, to switch it between your music, folders, Spotify and YouTube.\n"
    "; Hide a station: spotify=0 below, a # in front of its line in youtube.txt, or delete its folder.\n"
    "; A station's own logo: logo.png in its folder, or logos\\<station name>.png (e.g. logos\\Spotify.png).\n"
    "separate_stations=1\n"
    "; 1 = give Custom its own name via a text hook (0 = safe mode, borrows a hidden station's name)\n"
    "custom_text=1\n"
    "; wheel mode: logo. 0 = default, or 1-22 = use the logo of that station on the wheel\n"
    "; (numbered in the order the game lists its stations; try a few)\n"
    "; -1 = the logo of Thrillbilly Mud Club Radio (a hidden station, so no other station shows it)\n"
    "station_icon=0\n"
    "; your own logo for Custom: a picture with this name in this folder (PNG, JPG, BMP, ...; square,\n"
    "; best 256x256). If the file is there, it replaces station_icon. Empty = off.\n"
    "custom_logo=logo.png\n"
    "; silence the car's own radio while Custom is on\n"
    "mute_game_radio=1\n"
    "shuffle=1\n"
    "volume=35\n"
    "pause_when_unfocused=1\n"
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
    ";\n"
    "; Controller (XInput): RB LB A B X Y UP DOWN LEFT RIGHT BACK START LS RS joined with +\n"
"; (toggle is only needed in hotkey mode, e.g. pad_toggle=LB+B)\n"
    "pad_toggle=\n"
    "pad_pause=RB+X\n"
    "pad_next_track=RB+A\n"
    "pad_prev_track=RB+B\n"
    "; volume / shuffle on the controller (empty = not bound), e.g. LB+RIGHT\n"
    "pad_vol_up=\n"
    "pad_vol_down=\n"
    "pad_shuffle=\n"
    "; scrubbing: hold pad_scrub_hold, then RT = forward, LT = back.\n"
    "; half press = 1-second steps, full press = scrub_step_seconds steps\n"
    "pad_scrub_hold=LEFT\n"
    "scrub_step_seconds=5\n"
    "; keyboard scrubbing (held keys repeat), e.g. key_scrub_fwd=0x27 for the right arrow\n"
    "key_scrub_fwd=\n"
    "key_scrub_back=\n"
    "key_shuffle=\n"
    ";\n"
    "; progress bar under the song title/artist while the radio wheel is open, with the\n"
    "; position on the left and the song length on the right. Position/size are fractions of\n"
    "; the game window (0.5 = middle); bar_text = height of the times.\n"
    "song_bar=1\n"
    "bar_x=0.4350\n"
    "bar_y=0.2850\n"
    "bar_width=0.1220\n"
    "bar_height=0.0055\n"
    "bar_text=0.0250\n"
    "; RRGGBB or RRGGBBAA\n"
    "bar_color=FF8C00\n"
    ";\n"
    "; volume on the radio wheel: while the wheel is open, the configured buttons change the volume of the\n"
    "; station playing (Custom's own volume, or the game radio's). A vertical bar under the song\n"
    "; bar shows it for vol_bar_seconds, then fades.\n"
    "wheel_volume=1\n"
    "; 1 = show the controller controls in the bottom-left corner while the radio wheel is open\n"
    "show_controls=1\n"
    "; button names on screen: auto (from the controller in use), playstation or xbox\n"
    "button_names=auto\n"
    "pad_wheel_vol_up=Y\n"
    "pad_wheel_vol_down=B\n"
    "volume_step=5\n"
    "; game stations' volume, 0-100 (changed in game with the volume buttons on the wheel; start value)\n"
    "game_radio_volume=100\n"
    "vol_bar_height=0.085\n"
    "vol_bar_seconds=2\n"
    ";\n"
    "; [own player] the next settings only matter with game_sound=0; otherwise the game's own sound\n"
    "; does all of this (outside the car, speakers in the world, direction and muffling).\n"
    "; keep Custom playing from the car after you get out while the engine and radio stay on,\n"
    "; fading out with distance like the game's radio (range in metres; level just outside, 0-1)\n"
    "play_outside_car=1\n"
    "outside_range=35\n"
    "outside_volume=0.7\n"
    "; how muffled the car sounds from outside, 0 (clear) - 1 (very)\n"
    "car_muffle=0.5\n"
    ";\n"
    "; radios in the world (portable speakers, stereos): tune one to Custom and it plays your music\n"
    "; from where it stands (range in metres; level right next to it, 0-1)\n"
    "play_from_radios=1\n"
    "radio_range=15\n"
    "radio_volume=0.8\n"
    "; sound heard from outside comes from its direction (left/right from the camera), is a single\n"
    "; point instead of the song's stereo, and gets muffled behind you, far away and through the car\n"
    "spatial_sound=1\n"
    ";\n"
    "; YouTube / YouTube Music: put video, album or playlist links in youtube.txt (one per line).\n"
    "; Each link becomes its own station on the wheel, named as in youtube.txt (with\n"
    "; separate_stations=0: a music source on Custom, after Local Music).\n"
    "; The first time, the mod downloads the tools it needs (yt-dlp, deno, ffmpeg; about 150 MB)\n"
    "; into the tools folder. 0 = don't download them (put yt-dlp.exe, deno.exe and ffmpeg.exe there yourself)\n"
    "youtube_auto_download=1\n"
    "; 1 = update yt-dlp at each start (YouTube changes often; an old yt-dlp stops working)\n"
    "youtube_auto_update=1\n"
    "; songs are kept in the cache folder after their first play, up to this many MB (0 = no cache)\n"
    "youtube_cache_mb=2048\n"
    "; separate_stations=0 only: switch music source on Custom with the source button shown in the\n"
    "; controls box, or these buttons / keys at any time\n"
    "pad_wheel_source=X\n"
    "pad_next_source=\n"
    "pad_prev_source=\n"
    "key_next_source=PGDN\n"
    "key_prev_source=PGUP\n"
    ";\n"
    "; Spotify: a \"Spotify\" station (separate_stations=0: a source on Custom); 0 = no Spotify. It steers the Spotify app or the web player\n"
    "; (play / pause, next, previous, scrubbing, song info, volume) through Windows' media controls.\n"
    "; No login or Premium needed. spotify_player: auto (app first, else a browser), app, or browser\n"
    "spotify=1\n"
    "spotify_player=auto\n"
    "; 1 = start the Spotify app when you pick Spotify and no player is open\n"
    "spotify_launch=1\n"
#if GTA6CR_APPLE_MUSIC
    ";\n"
    "; Apple Music: an \"Apple Music\" source that steers the Apple Music app or the web player\n"
    "; (music.apple.com) the same way. apple_music_player: auto (app first, else a browser), app, browser, or window (reads the\n"
    "; app's own window instead of Windows' media controls)\n"
    "apple_music=1\n"
    "apple_music_player=auto\n"
    "; 1 = start the Apple Music app when you pick the source and no player is open\n"
    "apple_music_launch=1\n"
#endif
    ";\n"
    "; With the Spotify app and game_sound=1, Spotify is heard through the game like your music (the app\n"
    "; itself is turned almost silent meanwhile) and brought to a normal music level automatically.\n"
    "; spotify_boost: extra loudness in dB on top of that (e.g. 3 = louder, -3 = quieter)\n"
    "spotify_boost=0\n";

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
            // PlayStation names for the same buttons
            {"CROSS", XINPUT_GAMEPAD_A}, {"CIRCLE", XINPUT_GAMEPAD_B}, {"SQUARE", XINPUT_GAMEPAD_X},
            {"TRIANGLE", XINPUT_GAMEPAD_Y}, {"L1", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"R1", XINPUT_GAMEPAD_RIGHT_SHOULDER},
            {"CREATE", XINPUT_GAMEPAD_BACK}, {"SHARE", XINPUT_GAMEPAD_BACK}, {"OPTIONS", XINPUT_GAMEPAD_START},
            {"L3", XINPUT_GAMEPAD_LEFT_THUMB}, {"R3", XINPUT_GAMEPAD_RIGHT_THUMB},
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
    std::string add, notes;   // notes: the comment lines right above a setting, added with it
    for_each_line(kDefaultIni, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty()) return;
        if (line[0] == ';') { notes += raw + "\n"; return; }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) { notes.clear(); return; }
        const std::string key = upper(trim(line.substr(0, eq)));
        if (have_upper.find("\n" + key + "=") == std::string::npos) add += notes + raw + "\n";
        notes.clear();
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
        else if (k == "LONG_TRACK") c.long_track = atoi(v.c_str()) != 0;
        else if (k == "SEPARATE_STATIONS") c.separate_stations = atoi(v.c_str()) != 0;
        else if (k == "STATION_ICON") c.station_icon = atoi(v.c_str());
        else if (k == "CUSTOM_LOGO") c.custom_logo = v;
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
        else if (k == "KEY_NEXT" || k == "KEY_NEXT_SOURCE") c.key_next = parse_key(v);
        else if (k == "KEY_PREV" || k == "KEY_PREV_SOURCE") c.key_prev = parse_key(v);
        else if (k == "KEY_PAUSE") c.key_pause = parse_key(v);
        else if (k == "KEY_NEXT_TRACK" || k == "KEY_SKIP") c.key_next_track = parse_key(v);
        else if (k == "KEY_PREV_TRACK") c.key_prev_track = parse_key(v);
        else if (k == "KEY_VOL_UP") c.key_vol_up = parse_key(v);
        else if (k == "KEY_VOL_DOWN") c.key_vol_down = parse_key(v);
        else if (k == "PAD_TOGGLE") c.pad_toggle = parse_pad(v);
        else if (k == "PAD_NEXT" || k == "PAD_NEXT_SOURCE") c.pad_next = parse_pad(v);
        else if (k == "PAD_PREV" || k == "PAD_PREV_SOURCE") c.pad_prev = parse_pad(v);
        else if (k == "PAD_WHEEL_SOURCE") c.pad_wheel_source = parse_pad(v);
        else if (k == "SPOTIFY") c.spotify = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_PLAYER") { c.spotify_player = v; for (auto& ch : c.spotify_player) ch = (char)tolower((unsigned char)ch); }
        else if (k == "SPOTIFY_LAUNCH") c.spotify_launch = atoi(v.c_str()) != 0;
#if GTA6CR_APPLE_MUSIC
        else if (k == "APPLE_MUSIC") c.apple_music = atoi(v.c_str()) != 0;
#endif
        else if (k == "APPLE_MUSIC_PLAYER") { c.apple_music_player = v; for (auto& ch : c.apple_music_player) ch = (char)tolower((unsigned char)ch); }
        else if (k == "MUSIC_BOOST") c.music_boost = (float)atof(v.c_str());
        else if (k == "LEVEL_SONGS") c.level_songs = atoi(v.c_str()) != 0;
        else if (k == "LEVEL_TARGET") c.level_target = std::clamp((float)atof(v.c_str()), -30.0f, -5.0f);
        else if (k == "LEVEL_MODE") c.level_album = upper(v) == "ALBUM";
        else if (k == "WORLD_GENRE") c.world_genre = v;
        else if (k == "WORLD_SHARE") c.world_share = atoi(v.c_str());
        else if (k == "SPOTIFY_BOOST") c.spotify_boost = (float)atof(v.c_str());
        else if (k == "APPLE_MUSIC_LAUNCH") c.apple_music_launch = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_AUTO_DOWNLOAD") c.yt_auto_download = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_AUTO_UPDATE") c.yt_auto_update = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_CACHE_MB") c.yt_cache_mb = atoi(v.c_str());
        else if (k == "PAD_PAUSE") c.pad_pause = parse_pad(v);
        else if (k == "PAD_NEXT_TRACK" || k == "PAD_SKIP") c.pad_next_track = parse_pad(v);
        else if (k == "PAD_PREV_TRACK") c.pad_prev_track = parse_pad(v);
        else if (k == "PAD_VOL_UP") c.pad_vol_up = parse_pad(v);
        else if (k == "PAD_VOL_DOWN") c.pad_vol_down = parse_pad(v);
        else if (k == "PAD_SHUFFLE") c.pad_shuffle = parse_pad(v);
        else if (k == "PAD_SCRUB_HOLD") c.pad_scrub_hold = parse_pad(v);
        else if (k == "SCRUB_STEP_SECONDS") c.scrub_step = atoi(v.c_str());
        else if (k == "KEY_SCRUB_FWD") c.key_scrub_fwd = parse_key(v);
        else if (k == "KEY_SCRUB_BACK") c.key_scrub_back = parse_key(v);
        else if (k == "KEY_SHUFFLE") c.key_shuffle = parse_key(v);
        else if (k == "SONG_BAR") c.song_bar = atoi(v.c_str()) != 0;
        else if (k == "BAR_X") c.bar_x = (float)atof(v.c_str());
        else if (k == "BAR_Y") c.bar_y = (float)atof(v.c_str());
        else if (k == "SPEAKER_BAR_X") c.speaker_bar_x = (float)atof(v.c_str());
        else if (k == "SPEAKER_BAR_Y") c.speaker_bar_y = (float)atof(v.c_str());
        else if (k == "BAR_WIDTH") c.bar_w = (float)atof(v.c_str());
        else if (k == "BAR_HEIGHT") c.bar_h = (float)atof(v.c_str());
        else if (k == "BAR_TEXT") c.bar_text = (float)atof(v.c_str());
        else if (k == "WHEEL_VOLUME") c.wheel_volume = atoi(v.c_str()) != 0;
        else if (k == "SHOW_CONTROLS") c.show_controls = atoi(v.c_str()) != 0;
        else if (k == "BUTTON_NAMES") {
            const std::string u = upper(trim(v));
            c.button_names = u == "PLAYSTATION" || u == "PS" ? 1 : u == "XBOX" ? 2 : 0;
        }
        else if (k == "PAD_WHEEL_VOL_UP") c.pad_wheel_vol_up = parse_pad(v);
        else if (k == "PAD_WHEEL_VOL_DOWN") c.pad_wheel_vol_down = parse_pad(v);
        else if (k == "VOLUME_STEP") c.volume_step = atoi(v.c_str());
        else if (k == "GAME_RADIO_VOLUME") c.game_radio_volume = std::clamp(atoi(v.c_str()), 0, 100);
        else if (k == "VOL_BAR_HEIGHT") c.vol_bar_height = (float)atof(v.c_str());
        else if (k == "VOL_BAR_SECONDS") c.vol_bar_seconds = (float)atof(v.c_str());
        else if (k == "MEDIA_SLIDER") c.media_slider = atoi(v.c_str());
        else if (k == "PLAY_OUTSIDE_CAR") c.play_outside = atoi(v.c_str()) != 0;
        else if (k == "OUTSIDE_RANGE") c.outside_range = (float)atof(v.c_str());
        else if (k == "OUTSIDE_VOLUME") c.outside_volume = (float)atof(v.c_str());
        else if (k == "GAME_SOUND") c.game_sound = atoi(v.c_str()) != 0;
        else if (k == "PLAY_FROM_RADIOS") c.play_from_radios = atoi(v.c_str()) != 0;
        else if (k == "RADIO_RANGE") c.radio_range = (float)atof(v.c_str());
        else if (k == "RADIO_VOLUME") c.radio_volume = (float)atof(v.c_str());
        else if (k == "SPATIAL_SOUND") c.spatial_sound = atoi(v.c_str()) != 0;
        else if (k == "CAR_MUFFLE") c.car_muffle = (float)atof(v.c_str());
        else if (k == "BAR_COLOR") {
            std::string h = v;
            if (!h.empty() && h[0] == '#') h.erase(0, 1);
            uint32_t col = (uint32_t)strtoul(h.c_str(), nullptr, 16);
            if (h.size() <= 6) col = (col << 8) | 0xFF;
            c.bar_color = col;
        }
    });
    // radio.ini files from before 1.3.2 hold the old, smaller bar as numbers: move those (only if
    // unchanged) to the new size, centred at the same place.
    auto same = [](float a, float b) { return std::fabs(a - b) < 0.00005f; };
    if (same(c.bar_x, 0.4490f) && same(c.bar_w, 0.0940f)) { c.bar_x = 0.4350f; c.bar_w = 0.1220f; }
    if (same(c.bar_y, 0.2800f)) c.bar_y = 0.2850f;
    if (same(c.bar_h, 0.0042f)) c.bar_h = 0.0055f;
    if (same(c.bar_text, 0.0190f)) c.bar_text = 0.0250f;
    if (same(c.speaker_bar_x, 0.4490f)) c.speaker_bar_x = 0.4350f;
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

const char kDefaultYoutube[] =
    "# GTA6 Custom Radio - YouTube / YouTube Music links\n"
    "#\n"
    "# One link per line: a playlist, an album or a single video. YouTube Music links work too.\n"
    "# Each link becomes its own station on the radio wheel, after Custom, named as below\n"
    "# (with separate_stations=0 in radio.ini it is a music source on Custom instead).\n"
    "# You can put a name before a link:\n"
    "#   Chill Mix=https://music.youtube.com/playlist?list=...\n"
    "# Lines starting with # are ignored. Restart the game after editing this file.\n"
    "\n";

std::vector<fm::Station> load_youtube(const std::wstring& path)
{
    std::vector<fm::Station> out;
    std::string text;
    if (!read_text(path, text)) return out;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        const size_t h = line.find("http");
        if (h == std::string::npos) return;
        std::string url = trim(line.substr(h));
        if (url.find("youtube.com") == std::string::npos && url.find("youtu.be") == std::string::npos) return;
        std::string name = h > 0 ? trim(line.substr(0, h)) : std::string();
        if (!name.empty() && name.back() == '=') name = trim(name.substr(0, name.size() - 1));
        if (name.empty()) name = "YouTube " + std::to_string(out.size() + 1);
        fm::Station s;
        s.name = widen(name);
        s.url = url;
        s.youtube = true;
        out.push_back(std::move(s));
    });
    return out;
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
std::string g_saved_source;            // its name (preferred over the index)
int g_saved_station = -1;              // Custom's source (Local Music / stream index)
bool g_restore_pending = true;         // tune back to Custom after a load

// Separate stations: wheel station -> engine station. [0] = Custom, then the extra stations.
struct WheelStation {
    uint32_t hash;
    int engine;
    std::string name;
    std::wstring logo;   // its own picture (stations\<name>\logo.png or logos\<name>.png), or empty
};
std::vector<WheelStation> g_wstations;
bool g_multi = false;                  // more than one Custom station on the wheel (no source button)
uint32_t g_play_hash = 0xF60CF1EAu;    // the Custom station whose music plays now (fm::kCustomHash)
uint32_t g_outside_hash = 0;           // the station of the car heard from outside
float g_outside_dist = 0.0f;            // how far that car is (game sound)

int wheel_station_of(uint32_t h)
{
    for (size_t i = 0; i < g_wstations.size(); ++i)
        if (g_wstations[i].hash == h) return (int)i;
    return -1;
}
// One of our stations: Custom, or (separate stations) an extra one.
bool ours(uint32_t h) { return h == 0xF60CF1EAu || (g_multi && wheel_station_of(h) > 0); }
bool g_game_sound_flag = false;        // mirrors g_game_sound (declared later)
// Heard from outside / from speakers through the plugin's own 3D sound: only without game sound
// (with game sound the game plays every station of ours itself, in its own 3D).
bool plugin_3d(uint32_t h) { return ours(h) && !g_game_sound_flag; }
uint32_t g_radio_hash = 0;             // the station of the nearest speaker the plugin plays
uint32_t g_speaker_hash = 0;           // game sound: the station of the nearest speaker of ours in earshot
float g_speaker_dist = 0.0f;            // how far that speaker is (headphones: right at you)
double g_restore_wait = 0.0;

void save_state()
{
    if (g_state_path.empty()) return;
    if (FILE* f = _wfopen(g_state_path.c_str(), L"wb")) {
        // The source is saved by name too, so adding or removing YouTube links doesn't change it.
        fprintf(f, "; GTA6 Custom Radio state (written by the plugin)\nlast_custom=%d\ncustom_station=%d\ncustom_source=%s\n",
                g_last_custom ? 1 : 0, g_saved_station, g_saved_source.c_str());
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
        else if (k == "CUSTOM_SOURCE") g_saved_source = trim(line.substr(eq + 1));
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
BYTE g_lt = 0, g_rt = 0;
double g_scrub_timer = 0.0;
bool g_custom_live = false;            // in a vehicle, radio on, Custom tuned (last tick)
bool g_game_sound = false;             // Custom goes through the game's own sound engine
double g_music_only_timer = 0.0;       // seconds until Custom is set to songs only again
int g_game_sound_tries = 0;            // game-sound hookup retries left
double g_game_sound_retry = 1.0;
std::wstring g_dir;                    // the plugin's data folder
bool g_custom_here = false;            // Custom tuned near you, playing or paused (last tick)
bool g_custom_speaker_near = false;    // a radio object within hearing range is on and tuned to Custom
constexpr float kSpeakerHearing = 40.0f;   // metres: about where the game's own speaker sound fades out
int g_song_state = 0;                  // progress bar: 0 = not set up, 1 = running, 2 = unavailable
bool g_bar_show_last = false;

unsigned long long g_source_ms = 0;    // when the music source was switched (shown on screen briefly)
vise::NativeHandle g_custom_veh{};     // the car Custom was playing in (kept after getting out)
bool g_outside_last = false;
int g_outside_kind = 0;                 // 0 = none, 1 = the car (from outside), 2 = a radio object
double g_radio_scan = 0.0;              // seconds until the radio objects are checked again
// The radio right at you (headphones, or a speaker you stand by): checked every frame, not only
// 4 times a second with the others, so switching its station is followed at once.
vise::NativeHandle g_near_radio{};
bool g_speaker_is_near = false;          // g_speaker_hash came from g_near_radio
// The last song shown on each station of yours: shown at once when you switch to it, until the
// player has switched over and gives the song itself.
std::vector<std::pair<uint32_t, std::pair<std::string, std::string>>> g_station_text;
bool g_radio_found = false;             // a radio object near you plays Custom
vise::Vec3 g_radio_pos{};
float g_radio_dist = 0.0f;
double g_spatial_log = 0.0;
double g_outside_grace = 0.0;
int g_game_vol = -1;                   // game stations' volume 0..100 (-1 = not loaded yet)
int g_game_vol_applied = -1;           // last value set on g_game_vol_veh
vise::NativeHandle g_game_vol_veh{};
double g_game_vol_timer = 0.0;
unsigned long long g_vol_ms = 0;       // last volume change (for the volume bar)
int g_vol_shown = 0;                   // value the volume bar shows
int g_vol_dir = 0;                     // D-pad held: +1 / -1
double g_vol_repeat = 0.0;
int g_radio_on_last = -1;

bool g_pad_sony = false, g_pad_xinput = false;   // controllers seen in the last poll

void poll_pad()
{
    g_pad_prev = g_pad_now;
    g_pad_now = 0;
    g_lt = g_rt = 0;
    uint16_t b = 0;
    uint8_t lt = 0, rt = 0;
    g_pad_sony = fm::ds_pad_state(&b, &lt, &rt);
    g_pad_xinput = false;
    for (DWORD i = 0; g_xinput && i < 4; ++i) {
        XINPUT_STATE st{};
        if (g_xinput(i, &st) == ERROR_SUCCESS) {
            g_pad_xinput = true;
            g_pad_now = st.Gamepad.wButtons;
            g_lt = st.Gamepad.bLeftTrigger;
            g_rt = st.Gamepad.bRightTrigger;
            break;
        }
    }
    // The PlayStation controller read directly counts too, even when an Xbox-style controller is there:
    // a virtual one (vise-mnk, bundled with VISE) would otherwise hide the DualSense from the mod.
    // Under DSX / DS4Windows the same press arrives from both and simply sets the same button.
    if (g_pad_sony) {
        g_pad_now |= b;
        g_lt = std::max(g_lt, lt);
        g_rt = std::max(g_rt, rt);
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

// "RB + A", "D-pad Left", ... for the controls box.
// Which names the screen uses: the setting, or the controller in use (a PlayStation controller read
// directly wins, also under DSX; otherwise an Xbox-style controller means Xbox names).
bool g_names_xbox = false;                         // last decision (kept while no controller reports)

bool xbox_names()
{
    if (g_cfg.button_names == 1) return false;
    if (g_cfg.button_names == 2) return true;
    if (g_pad_sony) g_names_xbox = false;
    else if (g_pad_xinput) g_names_xbox = true;
    return g_names_xbox;
}

std::string pad_name(WORD w)
{
    struct Name { WORD bit; const char* ps; const char* xb; };
    static const Name kNames[] = {
        {XINPUT_GAMEPAD_LEFT_SHOULDER, "L1", "LB"},       {XINPUT_GAMEPAD_RIGHT_SHOULDER, "R1", "RB"},
        {XINPUT_GAMEPAD_BACK, "Create", "View"},          {XINPUT_GAMEPAD_START, "Options", "Menu"},
        {XINPUT_GAMEPAD_LEFT_THUMB, "L3", "LS"},          {XINPUT_GAMEPAD_RIGHT_THUMB, "R3", "RS"},
        {XINPUT_GAMEPAD_DPAD_UP, "D-pad Up", "D-pad Up"}, {XINPUT_GAMEPAD_DPAD_DOWN, "D-pad Down", "D-pad Down"},
        {XINPUT_GAMEPAD_DPAD_LEFT, "D-pad Left", "D-pad Left"}, {XINPUT_GAMEPAD_DPAD_RIGHT, "D-pad Right", "D-pad Right"},
        {XINPUT_GAMEPAD_A, "Cross", "A"}, {XINPUT_GAMEPAD_B, "Circle", "B"},
        {XINPUT_GAMEPAD_X, "Square", "X"}, {XINPUT_GAMEPAD_Y, "Triangle", "Y"},
    };
    const bool xb = xbox_names();
    std::string out;
    for (auto& n : kNames)
        if (w & n.bit) out += (out.empty() ? "" : " + ") + std::string(xb ? n.xb : n.ps);
    return out;
}

// The controller controls that apply right now (Custom: its own; game stations: volume only).
std::vector<std::pair<std::string, std::string>> controls_list(bool custom, bool speaker = false)
{
    std::vector<std::pair<std::string, std::string>> c;
    const std::string wheel = "Hold D-pad Left + ";   // the radio wheel is open while D-pad Left is held
    if (custom) {
        if (g_cfg.pad_pause) c.push_back({"Play / pause", pad_name(g_cfg.pad_pause)});
        if (g_cfg.pad_next_track) c.push_back({"Next song", pad_name(g_cfg.pad_next_track)});
        if (g_cfg.pad_prev_track) c.push_back({"Previous song", pad_name(g_cfg.pad_prev_track)});
        if (g_cfg.pad_scrub_hold) {
            const std::string hold = "Hold " + pad_name(g_cfg.pad_scrub_hold) + " + ";
            c.push_back({"Scrub forward", hold + (xbox_names() ? "RT" : "R2")});
            c.push_back({"Scrub back", hold + (xbox_names() ? "LT" : "L2")});
        }
    }
    if (speaker) {
        if (g_multi) return c;
        if (g_cfg.pad_wheel_source && g_engine.station_count() > 1)
            c.push_back({"Next music source", pad_name(g_cfg.pad_wheel_source)});
        if (g_cfg.pad_next && g_engine.station_count() > 1) c.push_back({"Next music source", pad_name(g_cfg.pad_next)});
        return c;
    }
    if (g_cfg.wheel_volume) {
        if (g_cfg.pad_wheel_vol_up) c.push_back({"Volume up", wheel + pad_name(g_cfg.pad_wheel_vol_up)});
        if (g_cfg.pad_wheel_vol_down) c.push_back({"Volume down", wheel + pad_name(g_cfg.pad_wheel_vol_down)});
    }
    if (g_multi) return c;
    if (custom && g_cfg.pad_wheel_source && g_engine.station_count() > 1)
        c.push_back({"Next music source", wheel + pad_name(g_cfg.pad_wheel_source)});
    if (custom && g_cfg.pad_next && g_engine.station_count() > 1) c.push_back({"Next music source", pad_name(g_cfg.pad_next)});
    return c;
}
bool g_engine_started = false;
vise_handle_t g_tick{};
bool g_tick_registered = false;
EdgeKeys g_keys;

bool g_custom_on = false;              // hotkey mode toggle
bool g_user_paused = false;            // pause/play button

// Your pause holds until you press play, switch the music source or turn the radio back on:
// those mean you want to hear Custom again (it stayed silent before).
void resume_after_pause(const char* why)
{
    if (!g_user_paused) return;
    g_user_paused = false;
    logf("custom-radio: playing (%s)", why);
}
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
vise::NativeHandle g_muted_veh{};      // vehicle whose radio we silenced
double g_mute_timer = 0.0;
uint32_t g_last_station_hash = 0xFFFFFFFFu;
bool g_logged_mute_result = false;

constexpr uint32_t kRadioOffHash = 0x077E9145u;   // joaat("OFF"), per VISE RE docs

bool same(const vise::NativeHandle& a, const vise::NativeHandle& b) { return a.lo == b.lo && a.hi == b.hi; }

void set_vehicle_radio_volume(const vise::game::NativeInvoker& inv, const vise::NativeHandle& veh, float v)
{
    if (!veh.valid()) return;
    // 3rd argument false: the override is owned like a script's (true used a global owner id
    // and had no audible effect on the game stations).
    const auto r = inv.try_call<bool>(N::AUDIO::_SET_ENTITY_RADIO_VOLUME, veh, v, false);
    static float last = -1.f;
    if (!g_logged_mute_result || v != last) {
        last = v;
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

int g_game_w = 0, g_game_h = 0;   // the game's output size (0 = unknown)

void VISE_CALL on_tick(void*, double dt)
{
    flush_log_to_host();
    if (!g_engine_started) return;
    g_engine.heartbeat();
    g_game_sound_flag = g_game_sound;

    const vise::game::NativeInvoker inv(g_host);

    // The game's output size: VISE's overlay draws in the game's picture, which can be bigger than the
    // window when a runner scales it down (Nerr: 3840x2160 shown in a smaller window). Checked every 2 s.
    {
        static double res_timer = 0.0;
        res_timer -= dt;
        if (res_timer <= 0.0) {
            res_timer = 2.0;
            alignas(16) int32_t w[4] = {}, h[4] = {};
            inv.call<void>(N::GRAPHICS::GET_ACTUAL_SCREEN_RESOLUTION, &w[0], &h[0]);
            const bool ok = w[0] >= 640 && h[0] >= 360 && w[0] <= 16384 && h[0] <= 16384;
            if ((ok ? w[0] : 0) != g_game_w || (ok ? h[0] : 0) != g_game_h) {
                g_game_w = ok ? w[0] : 0;
                g_game_h = ok ? h[0] : 0;
                const HWND gw = static_cast<HWND>(fm::overlay_game_window());
                RECT rc{};
                if (gw) GetClientRect(gw, &rc);
                logf("overlay: game picture %dx%d, game window %ldx%ld%s", w[0], h[0], rc.right, rc.bottom,
                     ok ? "" : " (picture size not usable: the bars follow the window)");
            }
        }
    }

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

    // Input.
    const bool k_toggle = g_keys.pressed(g_cfg.key_toggle, focused) || pad_combo(g_cfg.pad_toggle);
    const bool k_next = g_keys.pressed(g_cfg.key_next, focused) || pad_combo(g_cfg.pad_next);
    const bool k_prev = g_keys.pressed(g_cfg.key_prev, focused) || pad_combo(g_cfg.pad_prev);
    const bool k_pause = g_keys.pressed(g_cfg.key_pause, focused) || pad_combo(g_cfg.pad_pause);
    const bool k_ntrack = g_keys.pressed(g_cfg.key_next_track, focused) || pad_combo(g_cfg.pad_next_track);
    const bool k_ptrack = g_keys.pressed(g_cfg.key_prev_track, focused) || pad_combo(g_cfg.pad_prev_track);
    const bool k_up = g_keys.pressed(g_cfg.key_vol_up, focused) || pad_combo(g_cfg.pad_vol_up);
    const bool k_down = g_keys.pressed(g_cfg.key_vol_down, focused) || pad_combo(g_cfg.pad_vol_down);
    const bool k_shuffle = g_keys.pressed(g_cfg.key_shuffle, focused) || pad_combo(g_cfg.pad_shuffle);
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
    if ((k_next || k_prev) && !g_multi && (g_custom_live || g_custom_here) && g_engine.station_count() > 1) {
        if (k_next) g_engine.next_station(); else g_engine.prev_station();
        resume_after_pause("switched source");
        announce();
        g_saved_station = g_engine.station_index();
        g_saved_source = narrow(g_engine.station_name(g_saved_station));
        save_state();
        g_source_ms = GetTickCount64();
    }
    // Song/pause buttons only while Custom is tuned AND the car radio is on (state from the last tick).
    // With game sound also while Custom plays from a speaker or a parked car near you (last tick).
    // (Custom tuned near you counts even while paused, so the same button resumes it.)
    const bool custom_selected_prev = g_custom_live || g_custom_here;

    // Scrubbing (only while Custom is playing): hold the scrub button, then RT forward / LT back.
    {
        // Half press = 1-second steps (precise), full press = scrub_step_seconds steps (fast).
        int dir = 0, step = 1;
        const int fast = std::max(1, g_cfg.scrub_step);
        const bool hold = g_cfg.pad_scrub_hold && (g_pad_now & g_cfg.pad_scrub_hold) == g_cfg.pad_scrub_hold;
        if (hold && g_rt > 30) { dir = 1; step = g_rt > 200 ? fast : 1; }
        else if (hold && g_lt > 30) { dir = -1; step = g_lt > 200 ? fast : 1; }
        else if (focused && g_cfg.key_scrub_fwd && (GetAsyncKeyState(g_cfg.key_scrub_fwd) & 0x8000)) dir = 1;
        else if (focused && g_cfg.key_scrub_back && (GetAsyncKeyState(g_cfg.key_scrub_back) & 0x8000)) dir = -1;
        if (dir && g_active) {
            g_scrub_timer -= dt;
            if (g_scrub_timer <= 0.0) {
                g_engine.seek_by(dir * step * 1000);
                g_scrub_timer = 0.25;
            }
        } else {
            g_scrub_timer = 0.0;   // first press acts at once
        }
    }

    if (k_pause && custom_selected_prev) { g_user_paused = !g_user_paused; logf("custom-radio: %s", g_user_paused ? "paused" : "playing"); }
    if (k_ntrack && custom_selected_prev) { g_engine.next_track(); logf("custom-radio: next track"); }
    if (k_ptrack && custom_selected_prev) { g_engine.prev_track(); logf("custom-radio: previous track"); }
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
                for (size_t i = 1; ok && i < g_wstations.size(); ++i) {
                    const bool named = fm::text_hook_set_extra_name((int)i - 1, g_wstations[i].name);
                    if (named) fm::wheel_set_extra_label((int)i - 1, g_wstations[i].hash);
                    logf("custom-radio: station %s on the wheel as %08X%s", g_wstations[i].name.c_str(),
                         g_wstations[i].hash, named ? "" : " (name could not be set, shown as Custom)");
                }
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
                const std::string label = wheel_label(g_play_hash == fm::kCustomHash ? np : fm::NowPlaying{});
                const bool ok = fm::text_hook_set(label);
                if (!g_song_logged || !ok) {
                    logf("custom-radio: wheel label %s \"%s\"", ok ? "now shows songs, e.g." : "could not be set to", label.c_str());
                    g_song_logged = true;
                }
            }
            if (g_cfg.song_lines) {
                const std::string title = np.text.empty() ? std::string() : cut_text(np.title);
                const std::string artist = np.text.empty() ? std::string() : cut_text(np.artist);
                // Which station's song this is, so another station of yours doesn't show it meanwhile.
                uint32_t text_hash = fm::kCustomHash;
                for (size_t i = 0; g_multi && i < g_wstations.size(); ++i)
                    if (g_wstations[i].engine == np.station) { text_hash = g_wstations[i].hash; break; }
                if (!np.text.empty()) {
                    auto it = std::find_if(g_station_text.begin(), g_station_text.end(),
                                           [&](const auto& e) { return e.first == text_hash; });
                    if (it == g_station_text.end()) g_station_text.push_back({text_hash, {title, artist}});
                    else it->second = {title, artist};
                }
                // The last station's song, while the plugin already switched: keep the new station's lines.
                if (!g_multi || text_hash == g_play_hash) {
                    fm::text_hook_set_song(title, artist);
                    fm::song_hook_set_text_station(text_hash);
                }
            }
        }
    }
    fm::song_hook_report(&logf);

    // Game sound not hooked at startup (the game may not be fully loaded yet): try again once a second.
    if (g_game_sound_tries > 0 && (g_game_sound_retry -= dt) <= 0.0) {
        g_game_sound_retry = 1.0;
        --g_game_sound_tries;
        g_game_sound = fm::game_audio_install(&logf, g_dir + L"\\custom-index.lsix");
        if (g_game_sound) { g_game_sound_tries = 0; logf("game-sound: hooked on a later try"); }
        else if (g_game_sound_tries == 0) logf("game-sound: gave up; Custom uses the plugin's own player");
        fm::wheel_set_silence(g_cfg.silence_clone && !g_game_sound);
        fm::wheel_set_world_genre(g_game_sound ? g_cfg.world_genre.c_str() : "none");
        fm::world_mix_set_policy(&logf, g_game_sound ? g_cfg.world_genre.c_str() : "none", g_cfg.world_share,
                                 g_cfg.wheel_mode);
    }

    // Radio wheel: add Custom once the name is settled (retries a few times, then gives up). Waits while
    // game sound is still being hooked: the copied station is built differently with and without it.
    if (g_cfg.wheel_mode && g_text_state == 2 && g_wheel_fails < 5 && g_game_sound_tries == 0) {
        g_wheel_retry -= dt;
        if (g_wheel_retry <= 0.0) {
            g_wheel_retry = 2.0;
            fm::wheel_keep_genre(&logf);
            fm::wheel_set_extra_count(g_multi ? (int)g_wstations.size() - 1 : 0);
            if (!fm::wheel_all_on_wheel()) {
                if (fm::wheel_inject(&logf)) {
                    g_wheel_fails = 0;
                    fm::meta_hook_set_custom_settings(fm::wheel_custom_settings());
                    for (int i = 0; i < fm::kMaxExtraStations; ++i)
                        fm::meta_hook_set_extra_settings(i, fm::wheel_extra_settings(i));
                }
                else if (in_vehicle && ++g_wheel_fails == 5)
                    logf("custom-radio: wheel injection gave up; the toggle key still works");
            }
        }
    }

    // Is Custom selected?
    bool selected = false;
    uint32_t tuned_ours = 0;   // the Custom station tuned in this car (radio on), or 0
    if (g_cfg.wheel_mode) {
        if (in_vehicle) {
            const uint32_t h = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
            if (h != g_last_station_hash) {
                const int wi = g_multi ? wheel_station_of(h) : -1;
                logf("custom-radio: game radio station %08X%s%s (wheel current=clone: %d)", h,
                     h == fm::kCustomHash ? " = Custom" : "", wi > 0 ? " = Custom station " : "",
                     fm::wheel_custom_is_current() ? 1 : 0);
                if (wi > 0) logf("custom-radio: that is the %s station", g_wstations[wi].name.c_str());
                g_last_station_hash = h;
            }
            // The car radio can be switched off with Custom still the tuned station: don't play then.
            const bool on = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, veh);
            if ((int)on != g_radio_on_last) {
                logf("custom-radio: car radio %s", on ? "on" : "off");
                if (on && g_radio_on_last == 0) resume_after_pause("car radio on");
                g_radio_on_last = on;
            }
            const bool radio_off = !on;
            selected = (ours(h) && !radio_off) || g_custom_on;
            if (ours(h) && !radio_off) tuned_ours = h;
            // The wheel's song lines: only this vehicle, and only while its radio plays Custom.
            fm::song_hook_set_player_vehicle(veh.lo, veh.hi);
            if (ours(h) && !radio_off) fm::song_hook_set_vehicle(veh.lo, veh.hi);
            else fm::song_hook_set_vehicle(0, 0);
            // Remember the player's choice (0 = radio still starting / off: ignored).
            if (h != 0 && !g_restore_pending && ours(h) != g_last_custom) {
                g_last_custom = ours(h);
                save_state();
            }
            // After a load: if Custom was the last choice, note whether the game brought it back.
            if (g_restore_pending) {
                if (!g_last_custom) {
                    g_restore_pending = false;
                } else if (fm::wheel_custom_on_wheel()) {
                    // 0 = the radio is still starting after the load: give it up to 15 s to report a station.
                    g_restore_wait += h != 0 ? dt : dt * 0.1;
                    if (ours(h)) {
                        g_restore_pending = false;
                        const int wi = g_multi ? wheel_station_of(h) : 0;
                        logf("custom-radio: the game restored %s by itself", wi > 0 ? g_wstations[wi].name.c_str() : "Custom");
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

    g_custom_live = selected && in_vehicle;

    // Out of the car: keep playing from it while its radio stays on (engine running) on Custom,
    // quieter with distance (the game's own car radio does the same).
    bool outside = false;
    float gain = 1.0f;
    int src_kind = 0;           // where Custom is heard from: 1 = the car (from outside), 2 = a radio object
    vise::Vec3 src_pos{};
    if (g_cfg.wheel_mode && in_vehicle) {
        // Remember the car while Custom plays in it. The game can switch the radio's on-flag off
        // while the player is still climbing out, so only forget it for another station / car.
        g_outside_hash = 0;
        if (g_custom_live) { g_custom_veh = veh; g_outside_grace = 1.0; }
        else if (!same(g_custom_veh, veh) || (g_last_station_hash != 0 && !ours(g_last_station_hash)))
            g_custom_veh = {};
    } else if (g_game_sound && g_multi && g_cfg.wheel_mode && g_custom_veh.valid() && ped.valid()) {
        // Game sound: the game plays the car from outside itself; only note which station of ours it
        // is on, while it is in earshot, so that station's music is the one played.
        const bool exists = inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, g_custom_veh);
        const bool on = exists && inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, g_custom_veh);
        const uint32_t st = on ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, g_custom_veh) : 0;
        const bool in_earshot = on && ped.valid() &&
                          [&] {
                              const vise::Vec3 a = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, ped, true);
                              const vise::Vec3 b = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, g_custom_veh, true);
                              const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
                              g_outside_dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                              return g_outside_dist <= kSpeakerHearing;
                          }();
        g_outside_hash = in_earshot && ours(st) ? st : 0;
        if (!exists) g_custom_veh = {};
    } else if (!g_game_sound && g_cfg.wheel_mode && g_cfg.play_outside && g_custom_veh.valid() && ped.valid()) {
        const bool exists = inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, g_custom_veh);
        const bool engine = exists && inv.call<bool>(N::VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING, g_custom_veh);
        const bool on = exists && inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, g_custom_veh);
        const uint32_t st = exists ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, g_custom_veh) : 0;
        const uint32_t tuned = exists ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_TUNED_RADIO_STATION, g_custom_veh) : 0;
        static int s_last_log = -1;
        const int key = exists | engine << 1 | on << 2 | (st == fm::kCustomHash) << 3 | (tuned == fm::kCustomHash) << 4;
        if (key != s_last_log) {
            s_last_log = key;
            logf("custom-radio: out of the car: exists %d engine %d radio on %d station %08X tuned %08X", exists, engine,
                 on, st, tuned);
        }
        // The game's own "radio on" flag follows the car radio (it goes off with the engine);
        // GET_IS_VEHICLE_ENGINE_RUNNING reads 0 for a parked car with the engine left on.
        (void)engine;
        const bool radio = on && (plugin_3d(st) || plugin_3d(tuned));
        if (radio) { g_outside_grace = 1.0; g_outside_hash = plugin_3d(st) ? st : tuned; }
        else g_outside_grace -= dt;   // ride out a brief flicker
        if (g_outside_grace > 0.0) {
            src_pos = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, g_custom_veh, true);
            src_kind = 1;
            outside = true;
        } else {
            g_custom_veh = {};
        }
    } else if (!in_vehicle) {
        g_custom_veh = {};
    }
    // Radios in the world (portable speakers, stereos) tuned to Custom: play from the nearest one,
    // unless Custom already plays in the car you're in. Checked 4 times a second.
    const vise::Vec3 me = ped.valid() ? inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, ped, true) : vise::Vec3{};
    auto dist = [](const vise::Vec3& a, const vise::Vec3& b) {
        return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
    };
    // With game sound the game plays them itself; the scan then only tells the song-name hook which
    // radios are on Custom.
    if (g_cfg.wheel_mode && (g_game_sound || (g_cfg.play_from_radios && !g_custom_live)) && ped.valid()) {
        g_radio_scan -= dt;
        if (g_radio_scan <= 0.0) {
            g_radio_scan = 0.25;
            g_radio_found = false;
            std::vector<std::pair<uint64_t, uint64_t>> on_custom;
            bool custom_in_range = false;   // a speaker on Custom close enough to hear (game sound)
            float speaker_best = kSpeakerHearing;
            uint32_t speaker_hash = 0;
            static std::vector<std::pair<fm::RadioObject, long long>> s_seen;   // last state per object, for the log
            vise::NativeHandle near_h{};
            float near_d = 3.0f;   // headphones are at you; a speaker you stand right by counts too
            float speaker_best_near = -1.0f;
            for (const fm::RadioObject& o : fm::radio_objects_list()) {
                const vise::NativeHandle h{o.lo, o.hi};
                long long key = 0;
                uint32_t st = 0;
                vise::Vec3 p{};
                if (!inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, h)) {
                    fm::radio_objects_forget(o);
                } else {
                    const bool on = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, h);
                    st = inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, h);
                    key = 1 | (on ? 2 : 0) | (ours(st) ? 4 : 0) | (long long)st << 8;
                    if (g_game_sound && on) {
                        const float dn = dist(me, inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, h, false));
                        if (dn < near_d) { near_d = dn; near_h = h; }
                    }
                    if (on && ours(st)) {
                        on_custom.push_back({o.lo, o.hi});
                        // Far-away speakers on Custom don't keep your music running.
                        if (g_game_sound) {
                            const float d = dist(me, inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, h, false));
                            if (d <= kSpeakerHearing) custom_in_range = true;
                            if (d <= speaker_best) { speaker_best = d; speaker_hash = st; speaker_best_near = d; }
                        }
                    }
                    if (on && plugin_3d(st) && g_cfg.play_from_radios && !g_custom_live) {
                        p = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, h, false);
                        const float d = dist(me, p);
                        if (!g_radio_found || d < g_radio_dist) {
                            g_radio_found = true; g_radio_dist = d; g_radio_pos = p; g_radio_hash = st;
                        }
                    }
                }
                auto it = std::find_if(s_seen.begin(), s_seen.end(), [&](const auto& e) { return e.first.lo == o.lo && e.first.hi == o.hi; });
                if (it == s_seen.end()) { s_seen.push_back({o, -1}); it = s_seen.end() - 1; }
                if (it->second != key) {
                    it->second = key;
                    if (key == 0) logf("radios: a radio object is gone");
                    else logf("radios: radio object %016llX: %s%s (station %08X)", (unsigned long long)o.hi, key & 2 ? "on" : "off",
                              key & 4 ? ", on Custom" : "", st);
                }
            }
            if (s_seen.size() > 64) s_seen.erase(s_seen.begin(), s_seen.begin() + 32);
            fm::song_hook_set_radios(on_custom);
            g_custom_speaker_near = custom_in_range;
            g_speaker_hash = speaker_hash;
            g_speaker_dist = speaker_best;
            g_near_radio = near_h;
            g_speaker_is_near = near_h.valid() && speaker_hash && speaker_best_near >= 0.0f && speaker_best_near <= near_d;
        } else if (g_game_sound && g_near_radio.valid()) {
            // Between scans: the radio right at you, every frame.
            if (!inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, g_near_radio)) {
                g_near_radio = {};
            } else {
                const bool on = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, g_near_radio);
                const uint32_t st = on ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, g_near_radio) : 0;
                if (on && ours(st)) {
                    g_speaker_hash = st;
                    g_speaker_dist = 0.0f;
                    g_speaker_is_near = true;
                    g_custom_speaker_near = true;
                } else if (g_speaker_is_near) {
                    g_speaker_hash = 0;   // switched to a game station or turned off
                    g_speaker_is_near = false;
                }
            }
        }
        if (g_radio_found) {
            const float range = std::max(5.0f, g_cfg.radio_range);
            const float d = dist(me, g_radio_pos);
            // Use the radio if it is the better-placed source (closer for its own range than the car).
            const bool use = src_kind == 0 ||
                             d / range < dist(me, src_pos) / std::max(5.0f, g_cfg.outside_range);
            if (use && d < range) { src_kind = 2; src_pos = g_radio_pos; outside = true; }
        }
    } else {
        g_radio_found = false;
    }

    // Heard from a source in the world: volume by distance, and where it comes from.
    fm::SpatialParams sp{};
    if (src_kind != 0 && ped.valid()) {
        const bool car = src_kind == 1;
        const float range = std::max(5.0f, car ? g_cfg.outside_range : g_cfg.radio_range);
        const float d = dist(me, src_pos);
        // Real sound: half as loud each time the distance doubles (from 1.5 m), then a gentle
        // fade to silence over the last 30% of the range.
        const float law = 1.5f / std::max(1.5f, d);
        const float edge = std::clamp((range - d) / (0.3f * range), 0.0f, 1.0f);
        gain = std::clamp(car ? g_cfg.outside_volume : g_cfg.radio_volume, 0.0f, 1.0f) * law * edge * edge;
        if (g_cfg.spatial_sound) {
            // Which way you face: from the camera to your character (third person); in first person
            // (camera on the character) from the camera's rotation, z = heading in radians.
            const vise::Vec3 cam = inv.call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_COORD);
            float fx = me.x - cam.x, fy = me.y - cam.y;
            float flen = std::sqrt(fx * fx + fy * fy);
            const char* how = "camera to you";
            if (flen < 0.4f) {
                const vise::Vec3 rot = inv.call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_ROT, 2);
                fx = -std::sin(rot.z); fy = std::cos(rot.z); flen = 1.0f;
                how = "camera rotation";
            }
            fx /= flen; fy /= flen;
            // Direction to the source from your character (the listener).
            float vx = src_pos.x - me.x, vy = src_pos.y - me.y;
            const float len = std::sqrt(vx * vx + vy * vy);
            float behind = 0.0f;
            if (len > 0.3f) {
                vx /= len; vy /= len;
                sp.pan = (vx * fy - vy * fx) * std::clamp(len / 1.0f, 0.0f, 1.0f);   // right = (fy, -fx)
                behind = std::max(0.0f, -(vx * fx + vy * fy));
            }
            sp.active = true;
            sp.point = std::clamp(0.7f + d / 4.0f, 0.0f, 1.0f);
            sp.device = car ? 0.4f : 1.0f;
            sp.muffle = std::min(1.0f, (car ? std::clamp(g_cfg.car_muffle, 0.0f, 1.0f) : 0.0f) + 0.25f * behind +
                                           0.25f * std::min(1.0f, d / range) + ((!car && in_vehicle) ? 0.4f : 0.0f));
            sp.room = d / (d + 4.0f);
            if ((g_spatial_log -= dt) <= 0.0) {
                g_spatial_log = 3.0;
                logf("custom-radio: 3D %s %.1f m: volume %.2f, pan %+.2f, behind %.2f, muffle %.2f, room %.2f (facing %.2f %.2f from %s)",
                     car ? "car" : "radio", d, gain, sp.pan, behind, sp.muffle, sp.room, fx, fy, how);
            }
        }
    }
    g_engine.set_spatial(sp);

    if (src_kind != g_outside_kind) {
        g_outside_kind = src_kind;
        g_spatial_log = 0.0;
        logf("custom-radio: %s", src_kind == 1 ? "out of the car, Custom keeps playing from it"
                                 : src_kind == 2 ? "Custom plays from a radio near you"
                                                 : "back to normal playback");
    }
    g_outside_last = outside;
    g_engine.set_gain(gain);

    // Progress bar under the wheel's song lines (overlay window, see overlay.cpp).
    if (g_cfg.wheel_mode && (g_cfg.song_bar || g_cfg.wheel_volume) && g_song_state == 0 && g_text_state == 2 &&
        fm::text_hook_ready()) {
        fm::overlay_start(&logf);
        g_song_state = 1;
    }
    if (g_song_state == 1) {
        const fm::NowPlaying np = g_engine.now_playing();
        // Wheel on screen: it asks for Custom's song line every frame while it is open.
        const unsigned long long seen = fm::song_hook_last_answer_ms();
        bool show = g_cfg.song_bar && g_custom_live && seen && GetTickCount64() - seen < 350;
        // Radio wheel open (any station): D-pad up/down = volume of the station playing.
        const unsigned long long any = fm::song_hook_last_call_ms();
        const bool wheel_open = in_vehicle && any && GetTickCount64() - any < 350;
        // A speaker's menu showing Custom's song (it asks for Custom's lines every frame while open).
        const unsigned long long radio_seen = fm::song_hook_last_radio_answer_ms();
        const bool speaker = g_cfg.song_bar && !in_vehicle && radio_seen && GetTickCount64() - radio_seen < 350;
        // Not while a bumper is held: RB+A / RB+B are the song buttons.
        const WORD shoulders = XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER;
        auto held = [&](WORD c) {
            return c && (g_pad_now & c) == c && (g_pad_now & shoulders & ~c) == 0;
        };
        const bool up = g_cfg.wheel_volume && wheel_open && held(g_cfg.pad_wheel_vol_up);
        const bool down = g_cfg.wheel_volume && wheel_open && held(g_cfg.pad_wheel_vol_down);
        if (!wheel_open) g_vol_ms = 0;   // the volume bar goes with the wheel
        // X on the open wheel: next music source on Custom (not with a bumper: RB+X is pause).
        if (((wheel_open && g_custom_live) || speaker) && !g_multi && g_engine.station_count() > 1 && pad_combo(g_cfg.pad_wheel_source) &&
            (g_pad_now & shoulders) == 0) {
            g_engine.next_station();
            resume_after_pause("switched source");
            announce();
            g_saved_station = g_engine.station_index();
        g_saved_source = narrow(g_engine.station_name(g_saved_station));
            save_state();
            g_source_ms = GetTickCount64();
        }
        const int dir = up == down ? 0 : (up ? 1 : -1);
        bool step_now = false;
        if (dir != g_vol_dir) { g_vol_dir = dir; step_now = dir != 0; g_vol_repeat = 0.45; }
        else if (dir != 0 && (g_vol_repeat -= dt) <= 0.0) { step_now = true; g_vol_repeat = 0.12; }
        if (step_now) {
            const int d = dir * std::max(1, g_cfg.volume_step);
            if (g_custom_live) {
                g_engine.change_volume(d);
                g_vol_shown = g_engine.volume();
                logf("custom-radio: Custom volume %d", g_vol_shown);
            } else {
                g_game_vol = std::clamp(g_game_vol + d, 0, 100);
                g_vol_shown = g_game_vol;
                logf("custom-radio: game radio volume %d", g_vol_shown);
            }
            g_vol_ms = GetTickCount64();
        }
        // A speaker's menu showing Custom's song: the bar goes under its lines (own position).
        if (speaker && !show) show = true;
        if (show != g_bar_show_last) {
            g_bar_show_last = show;
            logf("bar: %s", show ? "shown" : "hidden");
        }
        fm::OverlayState o;
        o.show = show;
        o.pos_s = np.pos_s;
        o.len_s = np.len_s;
        o.x = speaker ? g_cfg.speaker_bar_x : g_cfg.bar_x;
        o.y = speaker ? g_cfg.speaker_bar_y : g_cfg.bar_y;
        o.w = g_cfg.bar_w;
        o.h = g_cfg.bar_h;
        o.text_size = g_cfg.bar_text;
        o.vol = g_vol_shown;
        o.vol_ms = g_vol_ms;
        o.vol_hold_s = g_cfg.vol_bar_seconds;
        o.vol_h = g_cfg.vol_bar_height;
        o.source = narrow(g_engine.station_name(g_engine.station_index()));
        o.xbox_names = xbox_names();
        o.game_w = g_game_w;
        o.game_h = g_game_h;
        o.wheel_open = g_cfg.show_controls && (wheel_open || speaker);
        if (o.wheel_open) {
            o.controls = speaker ? controls_list(true, true) : controls_list(g_custom_live);
            o.controls_title = (g_custom_live || speaker) ? "CUSTOM RADIO CONTROLS" : "RADIO CONTROLS";
        }
        o.source_ms = g_source_ms;
        const uint32_t c = g_cfg.bar_color;
        o.fill[0] = (uint8_t)(c >> 24); o.fill[1] = (uint8_t)(c >> 16);
        o.fill[2] = (uint8_t)(c >> 8);  o.fill[3] = (uint8_t)c;
        fm::overlay_update(o);
    }
    // Game sound: song lengths for game_audio.cpp, and play whenever the game decodes Custom near you.
    if (g_game_sound) {
        float lens[32] = {};
        const size_t n = std::min<size_t>(fm::game_audio_station_count(), 32);
        for (size_t i = 0; i < n; ++i) lens[i] = inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_DURATION, fm::game_audio_station_hash(i));
        // The song length tells the station's stream apart: the station of ours whose music plays now.
        fm::game_audio_set_lengths(inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_DURATION, g_multi ? g_play_hash : fm::kCustomHash),
                                   lens, n);
        g_engine.set_game_feed(true);
        // Custom: songs only, no DJ or ads (the copied station has its own). Repeated in case the game resets it.
        static bool s_long_talk = false;   // experiment: songs-only turned off so a long show can play
        if ((g_music_only_timer -= dt) <= 0.0) {
            g_music_only_timer = 5.0;
            inv.call<void>(N::AUDIO::_SET_RADIO_STATION_MUSIC_ONLY, fm::kCustomHash, !s_long_talk);
            for (size_t i = 1; g_multi && i < g_wstations.size(); ++i)
                inv.call<void>(N::AUDIO::_SET_RADIO_STATION_MUSIC_ONLY, g_wstations[i].hash, !s_long_talk);
            static bool s_logged = false;
            if (!s_logged) { s_logged = true; logf("game-sound: Custom set to songs only (no ads or talk segments)"); }
        }
        // Experiment (long_track): the stutters come from the hidden station changing songs every few
        // minutes. Find one of the game's very long tracks (talk shows of 50 min to 2 h on WWFM, The Vault,
        // On U) and force it on our stations, so the hidden song almost never changes.
        static double s_long_timer = 3.0;
        if (g_cfg.long_track && (s_long_timer -= dt) <= 0.0) {
            s_long_timer = 1.0;
            static const uint32_t kLong[] = {0xACBC6409u /* WWFM */, 0x914C61B6u /* The Vault */, 0x2D31AB60u /* On U */};
            static uint32_t s_seen[3] = {};
            static int s_skips[3] = {};
            static int s_phase = 0, s_logs = 120;
            static uint32_t s_hash = 0;
            static float s_len = 0;
            auto L = [&](const char* f, auto... a) { if (s_logs-- > 0) logf(f, a...); };
            if (s_phase == 0) {
                bool more = false;
                for (int k = 0; k < 3 && !s_hash; ++k) {
                    const float len = inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_DURATION, kLong[k]);
                    const uint32_t h = inv.call<uint32_t>(N::AUDIO::GET_CURRENT_TRACK_SOUND_NAME, kLong[k]);
                    if (h != s_seen[k]) {
                        s_seen[k] = h;
                        L("long-track: station %08X plays track %08X (%.1f s)", kLong[k], h, len);
                        if (len >= 1500.f && h) { s_hash = h; s_len = len; break; }
                        // Not a long one: skip that station on to its next track (it isn't the one you hear).
                        if (len > 5.f && s_skips[k] < 30) {
                            ++s_skips[k];
                            inv.call<int32_t>(N::AUDIO::_SKIP_RADIO_CURRENT_TRACK_TO_TIME, kLong[k], len - 0.5f);
                        }
                    }
                    more = more || s_skips[k] < 30;
                }
                if (s_hash) { s_phase = 1; L("long-track: found track %08X, %.0f min", s_hash, s_len / 60.f); }
                else if (!more) { s_phase = 9; L("long-track: no long track found; gave up"); }
            }
            if (s_phase >= 1 && s_phase < 9) {
                // Our stations: force the long track; if it isn't taken, end the current song so the forced
                // one comes next, and as a last try let the station play talk.
                static int s_tries = 0;
                std::vector<uint32_t> ours{fm::kCustomHash};
                for (size_t i = 1; g_multi && i < g_wstations.size(); ++i) ours.push_back(g_wstations[i].hash);
                bool all = true;
                for (uint32_t st : ours) {
                    const uint32_t h = inv.call<uint32_t>(N::AUDIO::GET_CURRENT_TRACK_SOUND_NAME, st);
                    const float len = inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_DURATION, st);
                    if (h == s_hash) continue;
                    all = false;
                    if (s_tries % 5 == 0) {
                        inv.call<void>(N::AUDIO::_FORCE_RADIO_STATION_TRACK, st, s_hash);
                        L("long-track: forced %08X on station %08X (it plays %08X, %.1f s)", s_hash, st, h, len);
                    }
                    if (s_tries == 4 || s_tries == 14) {
                        const int32_t ok = inv.call<int32_t>(N::AUDIO::_SKIP_RADIO_CURRENT_TRACK_TO_TIME, st, len - 0.5f);
                        L("long-track: station %08X: ended its song so the forced one comes next (%s)", st, ok ? "ok" : "refused");
                    }
                }
                if (s_tries == 10 && !all && !s_long_talk) {
                    s_long_talk = true;
                    g_music_only_timer = 0.0;
                    L("long-track: not taken with songs only; letting our stations play talk to try again");
                }
                if (all && s_phase != 2) {
                    s_phase = 2;
                    L("long-track: all our stations play the long track (%.0f min)", s_len / 60.f);
                } else if (!all) {
                    if (s_phase == 2) { s_phase = 1; s_tries = 0; L("long-track: a station left the long track; forcing again"); }
                    else if (++s_tries == 25) { s_phase = 9; L("long-track: the long track wasn't taken; gave up"); }
                }
            }
        }
    }
    const bool heard = g_game_sound && (fm::game_audio_custom_heard(1500) || (g_custom_speaker_near && !in_vehicle));
    // Separate stations: play the station tuned in your car, or the car heard from outside; speakers
    // (and game sound heard around you) play the main Custom.
    if (g_multi) {
        uint32_t want = 0;
        if (tuned_ours) want = tuned_ours;
        // Out of the car with a speaker of ours closer than it (headphones are right at you): the speaker.
        else if (g_outside_hash && (src_kind == 1 || (g_game_sound && !in_vehicle)) &&
                 !(g_game_sound && g_custom_speaker_near && g_speaker_hash && g_speaker_dist < g_outside_dist))
            want = g_outside_hash;
        else if (src_kind == 2 && g_radio_hash) want = g_radio_hash;
        else if (g_game_sound && g_custom_speaker_near && g_speaker_hash) want = g_speaker_hash;
        // Game sound heard around you is the station playing now (its song length is what's matched):
        // keep it. Switching to Custom here made Custom play a note when the radio came back on.
        else if (heard && !(selected && in_vehicle)) want = g_play_hash;
        const int wi = want ? wheel_station_of(want) : -1;
        if (wi >= 0 && want != g_play_hash) {
            g_play_hash = want;
            g_engine.select_station(g_wstations[wi].engine);
            resume_after_pause("switched station");   // like switching source with one Custom station
            fm::song_hook_set_station(want);
            g_song_seq = ~0u;   // refresh the wheel's song text for the new station
            // Its last song at once (each station goes on with the song you left), until the player gives it.
            if (g_cfg.song_lines && g_text_state == 2 && fm::text_hook_ready())
                for (const auto& e : g_station_text)
                    if (e.first == want) {
                        fm::text_hook_set_song(e.second.first, e.second.second);
                        fm::song_hook_set_text_station(want);
                        break;
                    }
            logf("custom-radio: playing the %s station (%s)", g_wstations[wi].name.c_str(),
                 narrow(g_engine.station_name(g_wstations[wi].engine)).c_str());
        }
    }
    const bool active = ((selected && in_vehicle) || outside || heard) && !g_user_paused && !g_game_paused &&
                        (focused || !g_cfg.pause_unfocused);
    // Custom tuned near you (your car, or a speaker), whether playing or paused.
    // (A speaker or car radio on Custom within 40 m counts too, before its song is recognized.)
    g_custom_here = (selected && in_vehicle) || outside || heard || (g_game_sound && g_custom_speaker_near);
    if (g_game_sound) {
        // The DJ silencer only matches the DJ's own recordings, so it needs no dialogue check. It runs
        // whenever Custom is tuned near you, also while your music is paused.
        fm::game_audio_set_custom_playing(g_custom_here);
    }
    if (active != g_active) {
        g_active = active;
        g_engine.set_playing(active);
    }

    // Keep the car's own radio silent while Custom plays (hotkey mode).
    const bool want_mute = !g_game_sound && !g_cfg.radio_off_mode && g_cfg.mute_game_radio && selected && in_vehicle;
    if (g_muted_veh.valid() && (!want_mute || !same(g_muted_veh, veh))) {
        set_vehicle_radio_volume(inv, g_muted_veh, 1.0f);
        g_muted_veh = {};
    }
    // Game stations: their own volume on top of the Media slider (see radio_volume_hook.cpp).
    if (g_game_vol >= 0 && g_game_vol != g_game_vol_applied) {
        fm::radio_volume_set(g_game_vol / 100.0f);
        g_game_vol_applied = g_game_vol;
    }
    {
        int sl[6];
        static int last[6] = {-1, -1, -1, -1, -1, -1};
        if (fm::radio_volume_sliders(sl) && memcmp(sl, last, sizeof sl) != 0) {
            memcpy(last, sl, sizeof sl);
            logf("radiovol: game volume sliders %d %d %d %d %d %d", sl[0], sl[1], sl[2], sl[3], sl[4], sl[5]);
        }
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
    if (const auto status = vise::fill_info(info, "gta6-custom-radio", "1.5.0", "based on GTA6-FM by mastersword64"); status != VISE_OK)
        return status;
    g_host = api;

    const std::wstring mdir = module_dir();
    const std::wstring dir = mdir + L"\\gta6-custom-radio";
    g_dir = dir;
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
    // Game sound: the copied station keeps its songs, so the game streams them on Custom; their
    // decoded sound is then replaced with yours (game_audio.cpp). Without it, the copy stays silent.
    g_game_sound = g_cfg.wheel_mode && g_cfg.game_sound && fm::game_audio_install(&logf, dir + L"\\custom-index.lsix");
    g_game_sound_tries = (g_cfg.wheel_mode && g_cfg.game_sound && !g_game_sound) ? 30 : 0;   // retried once a second
    fm::wheel_set_silence(g_cfg.silence_clone && !g_game_sound);
    fm::wheel_set_world_genre(g_game_sound ? g_cfg.world_genre.c_str() : "none");
    fm::world_mix_set_policy(&logf, g_game_sound ? g_cfg.world_genre.c_str() : "none", g_cfg.world_share,
                             g_cfg.wheel_mode);

    std::vector<std::wstring> files;
    scan_music(dir + L"\\music", files);
    std::vector<fm::Station> stations;
    if (!files.empty()) stations.push_back({L"Local Music", ""});
    // Folder stations: each folder inside stations\ is a station of its own (named after the folder).
    {
        const std::wstring sdir = dir + L"\\stations";
        CreateDirectoryW(sdir.c_str(), nullptr);
        std::vector<std::wstring> names;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((sdir + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring n = fd.cFileName;
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n != L"." && n != L"..") names.push_back(n);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::sort(names.begin(), names.end());
        for (const std::wstring& n : names) {
            fm::Station fs;
            fs.name = n;
            scan_music(sdir + L"\\" + n, fs.files);
            logf("custom-radio: station folder %s: %zu songs", narrow(n).c_str(), fs.files.size());
            if (!fs.files.empty()) stations.push_back(std::move(fs));
        }
    }
    if (g_cfg.spotify) {
        fm::Station sp;
        sp.name = L"Spotify";
        sp.media = 1;
        stations.push_back(std::move(sp));
    }
    if (g_cfg.apple_music) {
        fm::Station am;
        am.name = L"Apple Music";
        am.media = 2;
        stations.push_back(std::move(am));
    }
    write_text_if_missing(dir + L"\\youtube.txt", kDefaultYoutube);
    std::vector<std::string> yt_urls;
    std::vector<int> yt_station;
    for (auto& s : load_youtube(dir + L"\\youtube.txt")) {
        yt_station.push_back((int)stations.size());
        yt_urls.push_back(s.url);
        stations.push_back(std::move(s));
    }

    logf("custom-radio: %zu music files, mode=%s, data folder %s", files.size(),
         g_cfg.wheel_mode ? "wheel" : g_cfg.radio_off_mode ? "radio_off" : "hotkey", narrow(dir).c_str());

    if (HMODULE xi = LoadLibraryW(L"xinput1_4.dll"))
        g_xinput = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xi, "XInputGetState"));
    fm::ds_pad_start(&logf);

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
        logf("custom-radio: no music files or YouTube links found; put music in %s\\music or links in "
             "youtube.txt and restart", narrow(dir).c_str());
        flush_log_to_host();
        return VISE_OK;
    }

    g_state_path = dir + L"\\state.ini";
    load_state();
    int start = g_saved_station >= 0 && g_saved_station < (int)stations.size() ? g_saved_station : 0;
    for (size_t i = 0; i < stations.size(); ++i)
        if (!g_saved_source.empty() && narrow(stations[i].name) == g_saved_source) start = (int)i;
    // Separate stations: Custom plays the first source (your music folder), each other source is a
    // station of its own on the wheel.
    if (g_cfg.wheel_mode && g_cfg.separate_stations && stations.size() > 1) {
        const std::string name = g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
        g_wstations.push_back({fm::kCustomHash, 0, name, {}});
        // A station's own picture: logo.png (or .jpg / .jpeg / .bmp) in its folder, else logos\<name>.png.
        CreateDirectoryW((dir + L"\\logos").c_str(), nullptr);
        auto find_logo = [&](const fm::Station& s) -> std::wstring {
            std::vector<std::wstring> tries;
            for (const wchar_t* ext : {L".png", L".jpg", L".jpeg", L".bmp"}) {
                if (s.url.empty() && !s.youtube && s.media == 0 && !s.files.empty())
                    tries.push_back(dir + L"\\stations\\" + s.name + L"\\logo" + ext);
                tries.push_back(dir + L"\\logos\\" + s.name + ext);
            }
            for (const std::wstring& p : tries)
                if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
            return {};
        };
        for (size_t i = 1; i < stations.size(); ++i) {
            if ((int)g_wstations.size() > fm::kMaxExtraStations) {
                logf("custom-radio: more than %d extra stations; %s left out", fm::kMaxExtraStations,
                     narrow(stations[i].name).c_str());
                continue;
            }
            g_wstations.push_back({fm::kExtraStationHash[g_wstations.size() - 1], (int)i, narrow(stations[i].name),
                                   find_logo(stations[i])});
        }
        g_multi = true;
        start = 0;
        logf("custom-radio: separate stations: Custom + %zu more on the wheel", g_wstations.size() - 1);
    }
    logf("custom-radio: Custom starts on its last source: %s", narrow(stations[start].name).c_str());
    {
        fm::LevelConfig lc;
        lc.on = g_cfg.level_songs;
        lc.target = g_cfg.level_target;
        lc.album = g_cfg.level_album;
        fm::level_start(&logf, dir, lc, files);
    }
    g_engine.start(&logf, std::move(stations), std::move(files), g_cfg.shuffle, g_cfg.volume, start);
    if (g_cfg.spotify || g_cfg.apple_music) {
        fm::SpotifyConfig sc;
        sc.player = g_cfg.spotify_player;
        sc.launch = g_cfg.spotify_launch;
        sc.apple_player = g_cfg.apple_music_player;
        sc.apple_launch = g_cfg.apple_music_launch;
        fm::spotify_start(&logf, sc);
        fm::spotcap_set_boost_db(g_cfg.spotify_boost);
        fm::game_feed_set_boost_db(g_cfg.music_boost);
        fm::spotcap_start(&logf);
    }
    if (!yt_urls.empty()) {
        fm::YtConfig yc;
        yc.dir = dir;
        yc.auto_download = g_cfg.yt_auto_download;
        yc.auto_update = g_cfg.yt_auto_update;
        yc.cache_mb = g_cfg.yt_cache_mb;
        fm::yt_start(&logf, yc, yt_urls, [yt_station](int i, std::vector<fm::YtTrack> t) {
            if (i >= 0 && i < (int)yt_station.size()) g_engine.set_tracks(yt_station[i], std::move(t));
        });
    }
    g_game_vol = g_cfg.game_radio_volume;
    if (g_cfg.media_slider >= 0 && g_cfg.media_slider < 6)
        fm::radio_volume_hook_install(&logf, fm::kSliderVars[g_cfg.media_slider]);
    if (g_cfg.wheel_mode && (g_cfg.play_from_radios || g_game_sound)) fm::radio_objects_install(&logf);
    logf("custom-radio: remembered: last choice %s", g_last_custom ? "Custom" : "another station");
    g_engine_started = true;

    // Logos of your own: Custom's logo.png goes into the hidden Thrillbilly station's logo (station_icon
    // -1, slot 0); the stations' own pictures into the logos of five more hidden stations (slots 1-5).
    if (g_cfg.wheel_mode) {
        std::vector<std::wstring> pics(fm::kLogoSlots);
        if (!g_cfg.custom_logo.empty()) {
            const std::wstring logo = dir + L"\\" + widen(g_cfg.custom_logo);
            if (GetFileAttributesW(logo.c_str()) != INVALID_FILE_ATTRIBUTES) {
                fm::wheel_set_icon_slot(-1);
                pics[0] = logo;
                logf("logo: using %s as Custom's logo", g_cfg.custom_logo.c_str());
            }
        }
        int slot = 1;
        for (size_t i = 1; g_multi && i < g_wstations.size(); ++i) {
            if (g_wstations[i].logo.empty()) continue;
            if (slot >= fm::kLogoSlots) {
                logf("logo: no logo slot left for the %s station's picture (%d stations can have one)",
                     g_wstations[i].name.c_str(), fm::kLogoSlots - 1);
                continue;
            }
            pics[slot] = g_wstations[i].logo;
            fm::wheel_set_extra_logo((int)i - 1, fm::custom_logo_slot_code(slot));
            logf("logo: the %s station uses %s", g_wstations[i].name.c_str(), narrow(g_wstations[i].logo).c_str());
            ++slot;
        }
        bool any = false;
        for (const auto& p : pics) any = any || !p.empty();
        if (any) fm::custom_logo_start_slots(&logf, pics);
    }

    if (api.register_tick(&on_tick, nullptr, &g_tick) == VISE_OK) {
        g_tick_registered = true;
        logf("custom-radio: ready. %s", g_cfg.wheel_mode ? "Pick Custom on the radio wheel in a vehicle (F8 also toggles)."
                                   : g_cfg.radio_off_mode ? "Set the radio wheel to OFF in a vehicle to hear Custom."
                                   : "In a vehicle press the toggle key (default F8).");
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
    fm::overlay_stop();
    fm::yt_stop();
    fm::custom_logo_stop();
    fm::radio_objects_uninstall();
    fm::world_mix_uninstall();
    fm::game_audio_uninstall();
    fm::ds_pad_stop();
    fm::level_stop();
    if (g_engine_started) g_engine.stop();
    fm::spotcap_stop();
    fm::spotify_stop();
    g_engine_started = false;
    flush_log_to_host();
    if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
    g_host = vise::Host(nullptr);
}
