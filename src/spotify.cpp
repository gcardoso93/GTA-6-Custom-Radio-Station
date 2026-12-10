// spotify.cpp  --  Spotify through Windows' media controls (SMTC) and the per-app volume mixer.
#include "spotify.hpp"
#include "apple_uia.hpp"

#include <windows.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <shellapi.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace fm {
namespace {

using namespace winrt::Windows::Media::Control;

LogFn g_log = nullptr;
bool g_in_helper = false;
SpotifyConfig g_cfg;
std::thread g_thread;
std::atomic<bool> g_quit{false};
std::mutex g_mu;
SpotifyState g_state;
enum : LONG { kCmdNext = 1, kCmdPrev = 2, kCmdShuffleOn = 3, kCmdShuffleOff = 4 };
std::deque<LONG> g_cmds;
std::atomic<int> g_target{0};          // 0 = none, 1 = Spotify, 2 = Apple Music
std::atomic<bool> g_want_play{false};
std::string g_player[3] = {"auto", "auto", "auto"};
bool g_launch[3] = {true, true, true};
const char* const kName[3] = {"", "Spotify", "Apple Music"};
std::atomic<float> g_volume{1.0f};
std::atomic<int> g_seek_ms{0};

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring lower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

bool is_spotify_app(const std::wstring& aumid) { return lower(aumid).find(L"spotify") != std::wstring::npos; }
bool is_apple_app(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    return a.find(L"applemusic") != std::wstring::npos || a.find(L"itunes") != std::wstring::npos;
}
bool is_app(int target, const std::wstring& aumid) { return target == 1 ? is_spotify_app(aumid) : is_apple_app(aumid); }

bool is_browser(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    // Apps that show web pages inside themselves (OBS, Discord, Teams, ...) use Edge's web view
    // (msedgewebview2.exe): those aren't a browser with the web player open.
    if (a.find(L"webview") != std::wstring::npos) return false;
    for (const wchar_t* b : {L"chrome", L"msedge", L"firefox", L"opera", L"brave", L"vivaldi", L"308046b0af4a39cb"})
        if (a.find(b) != std::wstring::npos) return true;
    return false;
}

// The player's process names in the Windows volume mixer.
std::vector<std::wstring> mixer_names(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    if (is_spotify_app(a)) return {L"spotify.exe"};
    if (is_apple_app(a)) return {L"applemusic.exe", L"itunes.exe"};
    if (a.find(L"msedge") != std::wstring::npos) return {L"msedge.exe"};
    if (a.find(L"firefox") != std::wstring::npos || a.find(L"308046b0af4a39cb") != std::wstring::npos) return {L"firefox.exe"};
    if (a.find(L"opera") != std::wstring::npos) return {L"opera.exe"};
    if (a.find(L"brave") != std::wstring::npos) return {L"brave.exe"};
    if (a.find(L"vivaldi") != std::wstring::npos) return {L"vivaldi.exe"};
    return {L"chrome.exe"};
}

// Sets (or, with restore, puts back) the volume of the player's audio sessions.
void set_mixer_volume(const std::vector<std::wstring>& names, float v, bool unmute = false)
{
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return;
    IMMDevice* dev = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev))) {
        IAudioSessionManager2* mgr = nullptr;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr)))) {
            IAudioSessionEnumerator* list = nullptr;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&list))) {
                int count = 0;
                list->GetCount(&count);
                for (int i = 0; i < count; ++i) {
                    IAudioSessionControl* ctl = nullptr;
                    if (FAILED(list->GetSession(i, &ctl))) continue;
                    IAudioSessionControl2* ctl2 = nullptr;
                    if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&ctl2)))) {
                        DWORD pid = 0;
                        ctl2->GetProcessId(&pid);
                        wchar_t path[MAX_PATH] = {};
                        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                            DWORD n = MAX_PATH;
                            QueryFullProcessImageNameW(h, 0, path, &n);
                            CloseHandle(h);
                        }
                        std::wstring exe = lower(path);
                        exe = exe.substr(exe.find_last_of(L'\\') + 1);
                        if (std::find(names.begin(), names.end(), exe) != names.end()) {
                            ISimpleAudioVolume* vol = nullptr;
                            if (SUCCEEDED(ctl->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&vol)))) {
                                vol->SetMasterVolume(std::clamp(v, 0.0f, 1.0f), nullptr);
                                if (unmute) vol->SetMute(FALSE, nullptr);
                                vol->Release();
                            }
                        }
                        ctl2->Release();
                    }
                    ctl->Release();
                }
                list->Release();
            }
            mgr->Release();
        }
        dev->Release();
    }
    en->Release();
}

// Picks the player session for the target: its app first (unless player=browser), then a browser.
GlobalSystemMediaTransportControlsSession pick(GlobalSystemMediaTransportControlsSessionManager const& mgr, int target)
{
    GlobalSystemMediaTransportControlsSession app{nullptr}, browser{nullptr};
    if (target < 1 || target > 2) return app;
    for (auto const& s : mgr.GetSessions()) {
        const std::wstring id{s.SourceAppUserModelId()};
        if (!app && is_app(target, id)) app = s;
        else if (!browser && is_browser(id)) browser = s;
    }
    if (g_player[target] == "app") return app;
    if (g_player[target] == "browser") return browser;
    return app ? app : browser;
}

void launch_app(int target)
{
    if (target == 1) ShellExecuteW(nullptr, L"open", L"spotify:", nullptr, nullptr, SW_SHOWMINNOACTIVE);
    else ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:AppsFolder\\AppleInc.AppleMusicWin_nzyj5cx40ttqa!App", nullptr,
                       SW_SHOWMINNOACTIVE);
}

bool start_helper();

void queue(LONG c)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_cmds.push_back(c);
}

// One step of steering the Apple Music app through its window (see apple_uia.hpp).
struct AppleApp {
    bool on = false;              // the window reader is steering the app
    AppleUiaState ua;
    bool have = false;
    ULONGLONG next_poll = 0, next_press = 0;
    int pending = -1, presses = 0;
    float applied_vol = -1.f;
    bool last_want = false, first = true;
    std::wstring key;
    unsigned song_id = 0;
    double base_pos = 0;
    ULONGLONG base_tick = 0;
    bool logged_missing = false, said_shuffle = false;
};

void apple_leave(AppleApp& a)
{
    if (!a.on) return;
    if (a.have && a.ua.known_play && a.ua.playing) apple_uia_play_pause();
    set_mixer_volume({L"applemusic.exe"}, 1.0f);
    apple_uia_reset();
    const unsigned id = a.song_id;
    a = AppleApp{};
    a.song_id = id;
}

void apple_step(AppleApp& a, GlobalSystemMediaTransportControlsSessionManager const& mgr)
{
    const ULONGLONG now = GetTickCount64();
    if (!a.on) {
        a.on = true;
        L("media: Apple Music: steering the app through its window");
    }
    if (now >= a.next_poll) {
        a.next_poll = now + 250;
        a.have = apple_uia_poll(a.ua);
    }
    if (!a.have) {
        if (!a.logged_missing) {
            a.logged_missing = true;
            L("media: Apple Music is running but its player bar wasn't found yet (open the app's window once)");
        }
        std::lock_guard<std::mutex> lk(g_mu);
        g_state.target = 2;
        g_state.found = false;
        g_cmds.clear();
        return;
    }
    a.logged_missing = false;

    // Commands from the game.
    std::deque<LONG> cmds;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        cmds.swap(g_cmds);
    }
    for (const LONG c : cmds) {
        if (c == kCmdNext) apple_uia_next();
        else if (c == kCmdPrev) apple_uia_prev();
        else if (!a.said_shuffle) { a.said_shuffle = true; L("media: shuffle isn't available for the Apple Music app (use its own shuffle)"); }
        a.next_poll = 0;
    }

    // Play / pause with the game, the car and the radio. Pressed until the app agrees (a few tries).
    const bool want = g_want_play.load();
    if (a.first || want != a.last_want) {
        a.first = false;
        a.last_want = want;
        a.pending = want ? 1 : 0;
        a.presses = 0;
    }
    if (a.pending >= 0 && a.ua.has_song) {
        if (a.ua.known_play) {
            if (a.ua.playing == (a.pending == 1)) a.pending = -1;
            else if (now >= a.next_press && a.presses < 3) {
                apple_uia_play_pause();
                ++a.presses;
                a.next_press = now + 1500;
                a.next_poll = now + 400;
            }
        } else {
            // The button's name isn't English: use Windows' media controls for this one.
            try {
                for (auto const& s : mgr.GetSessions())
                    if (is_apple_app(std::wstring{s.SourceAppUserModelId()})) {
                        if (a.pending == 1) s.TryPlayAsync().get(); else s.TryPauseAsync().get();
                        break;
                    }
            } catch (...) {}
            a.pending = -1;
        }
    }

    // Scrubbing.
    if (const int ms = g_seek_ms.exchange(0)) {
        const double t = a.base_pos + (a.ua.playing ? (now - a.base_tick) / 1000.0 : 0) + ms / 1000.0;
        if (a.ua.len_s > 0 && t >= a.ua.len_s) apple_uia_next();
        else if (!apple_uia_seek(std::max(0.0, t), a.ua.len_s)) L("media: couldn't move the Apple Music slider");
        a.next_poll = 0;
    }

    // Volume.
    const float v = g_volume.load();
    if (std::fabs(v - a.applied_vol) > 0.004f) {
        a.applied_vol = v;
        set_mixer_volume({L"applemusic.exe"}, v);
    }

    // Song info. The app shows whole seconds: run a smooth clock and resync when it drifts.
    const std::wstring key = a.ua.title + L"\n" + a.ua.artist;
    if (key != a.key) { a.key = key; ++a.song_id; a.base_pos = a.ua.pos_s; a.base_tick = now; }
    double pos = a.base_pos + (a.ua.playing ? (now - a.base_tick) / 1000.0 : 0);
    if (std::fabs(pos - a.ua.pos_s) > 1.5 || !a.ua.playing) { a.base_pos = pos = a.ua.pos_s; a.base_tick = now; }
    std::lock_guard<std::mutex> lk(g_mu);
    g_state.target = 2;
    g_state.found = true;
    g_state.playing = a.ua.playing;
    g_state.title = narrow(a.ua.title);
    g_state.artist = narrow(a.ua.artist);
    g_state.len_s = a.ua.len_s;
    g_state.pos_s = a.ua.len_s > 0 ? std::clamp(pos, 0.0, a.ua.len_s) : 0;
    g_state.song_id = a.song_id + 1000000;   // never equal to the media-controls song ids
}

void run()
{
    apple_uia_init(g_log);
    GlobalSystemMediaTransportControlsSessionManager mgr{nullptr};
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    } catch (winrt::hresult_error const& e) {
        L("spotify: Windows media controls unavailable in this process (0x%08X)", (unsigned)e.code().value);
    } catch (...) {
        L("spotify: Windows media controls unavailable in this process");
    }
    if (!mgr && g_in_helper) {
        // Error 0x80070422 = a Windows service this needs is disabled: list the disabled services.
        if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE)) {
            DWORD need = 0, count = 0, resume = 0;
            EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32 | SERVICE_USER_SERVICE, SERVICE_STATE_ALL, nullptr, 0,
                                  &need, &count, &resume, nullptr);
            std::vector<BYTE> buf(need + 4096);
            resume = 0;
            if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32 | SERVICE_USER_SERVICE, SERVICE_STATE_ALL,
                                      buf.data(), (DWORD)buf.size(), &need, &count, &resume, nullptr)) {
                auto* e = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buf.data());
                std::string off;
                for (DWORD i = 0; i < count; ++i) {
                    SC_HANDLE sv = OpenServiceW(scm, e[i].lpServiceName, SERVICE_QUERY_CONFIG);
                    if (!sv) continue;
                    DWORD n2 = 0;
                    QueryServiceConfigW(sv, nullptr, 0, &n2);
                    std::vector<BYTE> cb(n2 + 16);
                    auto* qc = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cb.data());
                    if (QueryServiceConfigW(sv, qc, (DWORD)cb.size(), &n2) && qc->dwStartType == SERVICE_DISABLED) {
                        std::string n = narrow(e[i].lpServiceName);
                        if (off.size() + n.size() > 150) { L("spotify: disabled services: %s", off.c_str()); off.clear(); }
                        off += (off.empty() ? "" : ", ") + n;
                    }
                    CloseServiceHandle(sv);
                }
                if (!off.empty()) L("spotify: disabled services: %s", off.c_str());
            }
            CloseServiceHandle(scm);
        }
    }
    if (!mgr) {
        // The game runner blocks them here: run the controller in a small helper process instead.
        if (!g_in_helper && start_helper()) return;
        L("media: Windows media controls aren't available, so Spotify / Apple Music can't be controlled");
        return;
    }
    std::wstring last_key, last_aumid;
    unsigned song_id = 0;
    bool launched = false, logged_none = false;
    float applied_vol = -1.f;
    int last_play = -1, cur_target = 0, last_status = -1;
    GlobalSystemMediaTransportControlsSession cur{nullptr};   // the player being steered
    bool you_paused = false;      // you paused the player in its app while Custom played it
    bool seen_playing = false;    // playing at the last look
    bool unmute_next = false;     // unmute it with the next volume change
    ULONGLONG next_poll = 0;
    AppleApp apple;
    std::vector<std::wstring> restore_names;   // a player that just stopped being the source
    ULONGLONG restore_at = 0;                  // when to give its mixer volume back (0 = nothing pending)
    int restore_target = 0;                    // the source it was (1 Spotify, 2 Apple Music)
    double seek_pos = 0;                 // Apple Music: where the last scrub sent it
    ULONGLONG seek_tick = 0, seek_hold_until = 0;

    while (!g_quit) {
        Sleep(50);
        apple_uia_tick();
        if (restore_at && GetTickCount64() >= restore_at) {
            // The player left as the source a moment ago: its own volume back (unless it's the source again).
            restore_at = 0;
            // Back on the same app as the source (sources flicked through quickly): keep its volume ours.
            const bool again = g_target.load() == restore_target ||
                               (cur && mixer_names(std::wstring{cur.SourceAppUserModelId()}) == restore_names);
            if (!again) try { set_mixer_volume(restore_names, 1.0f); } catch (...) {}
            restore_names.clear();
            applied_vol = -1.f;   // whatever plays now gets its volume set again
        }
        const int target = g_target.load();
        // Leaving a player (other source, other app, or none): pause it and give it its volume back.
        if (target != cur_target) {
            if (cur) {
                // Pause it, and give its mixer volume back only once it has gone quiet: pausing takes a moment,
                // and full volume before then was heard as a short burst when switching sources.
                try {
                    cur.TryPauseAsync().get();
                    restore_names = mixer_names(std::wstring{cur.SourceAppUserModelId()});
                    restore_target = cur_target;
                    restore_at = GetTickCount64() + 1200;
                } catch (...) {}
            }
            apple_leave(apple);
            cur = nullptr;
            cur_target = target;
            launched = logged_none = false;
            applied_vol = -1.f;
            unmute_next = target != 0;   // picked as the source: a player muted in the mixer gets unmuted
            last_play = -1;
            last_status = -1;
            last_key.clear();
            last_aumid.clear();
            std::lock_guard<std::mutex> lk(g_mu);
            g_state = SpotifyState{};
            g_state.target = target;
            g_cmds.clear();
        }
        if (!target) continue;
        // The Apple Music app: read and steer its window (its media-controls info is unreliable).
        if (target == 2 && g_player[2] == "window") {
            const bool up = apple_uia_running();
            if (up) {
                if (cur) { try { set_mixer_volume(mixer_names(last_aumid), 1.0f); } catch (...) {} cur = nullptr; last_aumid.clear(); }
                apple_step(apple, mgr);
                continue;
            }
            apple_leave(apple);
            {
                if (!logged_none) { logged_none = true; L("media: the Apple Music app isn't running"); }
                if (g_launch[2] && !launched) { launched = true; launch_app(2); L("media: starting the Apple Music app"); }
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = 2;
                g_state.found = false;
                g_cmds.clear();
                continue;
            }
        }
        const bool active = true;
        GlobalSystemMediaTransportControlsSession s{nullptr};
        try { s = pick(mgr, target); } catch (...) {}

        if (!s) {
            if (!logged_none) {
                logged_none = true;
                L("media: no %s player is open (start the %s app, or play something in the web player)", kName[target],
                  kName[target]);
            }
            if (g_launch[target] && !launched && g_player[target] != "browser") {
                launched = true;
                launch_app(target);
                L("media: starting the %s app", kName[target]);
            }
            std::lock_guard<std::mutex> lk(g_mu);
            g_state.target = target;
            g_state.found = false;
            g_cmds.clear();
            last_status = -1;
            last_key.clear();
            continue;
        }
        logged_none = false;
        const std::wstring aumid{s.SourceAppUserModelId()};
        if (aumid != last_aumid) {
            // Switched to another player of the same app (e.g. app -> browser): restore the old one.
            if (cur && !last_aumid.empty()) {
                try { set_mixer_volume(mixer_names(last_aumid), 1.0f); } catch (...) {}
            }
            last_aumid = aumid;
            L("media: %s: using the player '%s'", kName[target], narrow(aumid).c_str());
            applied_vol = -1.f;
            last_play = -1;
        }
        cur = s;
        const auto names = mixer_names(aumid);

        try {
            if (active) {
                // Volume first (Custom's volume and the distance fade when you're out of the car), so a player
                // that is about to start never plays a moment at its old (full) mixer volume.
                const float v = g_volume.load();
                if (std::fabs(v - applied_vol) > 0.004f || unmute_next) {
                    applied_vol = v;
                    set_mixer_volume(names, v, unmute_next);
                    unmute_next = false;
                }
                // Commands from the game (next, previous, shuffle).
                std::deque<LONG> cmds;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    cmds.swap(g_cmds);
                }
                for (const LONG c : cmds) {
                    if (c == kCmdNext) s.TrySkipNextAsync().get();
                    else if (c == kCmdPrev) s.TrySkipPreviousAsync().get();
                    else if (c == kCmdShuffleOn || c == kCmdShuffleOff) s.TryChangeShuffleActiveAsync(c == kCmdShuffleOn).get();
                }
                // Play / pause with the game, the car and the radio. Picking the source (or Custom becoming heard)
                // starts it; Custom stopping being heard (car radio off, out of range, game paused) pauses it.
                // A pause you make in the player's app while Custom plays it is kept until you press play there.
                const int want = g_want_play ? 1 : 0;
                // While a player's session closes or changes, Windows can answer with no playback info or
                // timeline (null, not an error): calling them then crashes the game. Skip the round instead.
                const auto pb_now = s.GetPlaybackInfo();
                if (!pb_now) continue;
                const bool is_playing =
                    pb_now.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                if (last_play == -1) {
                    // Just became the source. At game start (not heard yet) whatever plays is left alone.
                    last_play = want;
                    you_paused = false;
                    if (want && !is_playing) s.TryPlayAsync().get();
                } else if (want != last_play) {
                    last_play = want;
                    if (!want && is_playing) s.TryPauseAsync().get();
                    else if (want && !is_playing && !you_paused) s.TryPlayAsync().get();
                } else if (want && seen_playing && !is_playing) {
                    you_paused = true;   // you paused it in the app while Custom played it
                }
                if (is_playing) you_paused = false;
                seen_playing = is_playing;
                // Scrubbing.
                if (const int ms = g_seek_ms.exchange(0)) {
                    const auto tl = s.GetTimelineProperties();
                    const auto pb = s.GetPlaybackInfo();
                    if (!tl || !pb) continue;
                    const bool is_playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    auto pos = tl.Position();
                    if (is_playing) pos += winrt::clock::now() - tl.LastUpdatedTime();
                    const double len_s = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                    double from_s = std::chrono::duration<double>(pos - tl.StartTime()).count();
                    if (cur_target == 2 && is_apple_app(aumid)) {
                        // The Apple Music app ignores seek requests and reports its new position late:
                        // move its own slider and count from where we sent it for a few seconds.
                        if (seek_hold_until > GetTickCount64())
                            from_s = seek_pos + (is_playing ? (GetTickCount64() - seek_tick) / 1000.0 : 0);
                        const double to_s = std::max(0.0, from_s + ms / 1000.0);
                        if (len_s > 0 && to_s >= len_s) s.TrySkipNextAsync().get();
                        else if (apple_uia_seek_any(to_s, len_s)) {
                            seek_pos = to_s;
                            seek_tick = GetTickCount64();
                            seek_hold_until = seek_tick + 3000;
                            next_poll = 0;
                        } else L("media: couldn't move Apple Music's progress slider");
                    } else {
                        auto target = pos + std::chrono::milliseconds(ms);
                        if (target.count() < 0) target = {};
                        if (target >= tl.EndTime()) s.TrySkipNextAsync().get();
                        else if (!s.TryChangePlaybackPositionAsync(target.count()).get())
                            L("media: this player doesn't allow scrubbing");
                    }
                }
            }

            // Song info and progress for the wheel (a few times a second).
            if (GetTickCount64() >= next_poll) {
                next_poll = GetTickCount64() + 200;
                const auto props = s.TryGetMediaPropertiesAsync().get();
                const auto tl = s.GetTimelineProperties();
                const auto pb = s.GetPlaybackInfo();
                if (!props || !tl || !pb) continue;
                const bool playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                auto pos = tl.Position();
                if (playing) pos += winrt::clock::now() - tl.LastUpdatedTime();
                std::wstring title{props.Title()}, artist{props.Artist()};
                // Apple Music puts "Artist \u2014 Album" in the artist line: keep the artist.
                if (target == 2) {
                    const size_t d = artist.find(L" \u2014 ");
                    if (d != std::wstring::npos) artist.resize(d);
                }
                const int status = (int)pb.PlaybackStatus();
                if (title + L"\n" + artist != last_key || status != last_status) {
                    if (title + L"\n" + artist != last_key) ++song_id;
                    last_key = title + L"\n" + artist;
                    last_status = status;
                    static const char* const kStatus[] = {"closed", "opened", "changing", "stopped", "playing", "paused"};
                    L("media: %s reports %s, song '%s', artist '%s', length %.0f s", kName[target],
                      status >= 0 && status <= 5 ? kStatus[status] : "?", narrow(title).c_str(), narrow(artist).c_str(),
                      std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count());
                }
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = target;
                g_state.found = true;
                g_state.playing = playing;
                g_state.title = narrow(title);
                g_state.artist = narrow(artist);
                g_state.len_s = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                double at_s = std::chrono::duration<double>(pos - tl.StartTime()).count();
                if (seek_hold_until > GetTickCount64()) at_s = seek_pos + (playing ? (GetTickCount64() - seek_tick) / 1000.0 : 0);
                g_state.pos_s = std::clamp(at_s, 0.0, g_state.len_s);
                g_state.song_id = song_id;
            }
        } catch (...) {
            // The player closed or is busy; try again next round.
        }
    }
    apple_leave(apple);
    LockSetForegroundWindow(LSFW_UNLOCK);
    try {
        if (restore_at) set_mixer_volume(restore_names, 1.0f);
        if (cur) {
            cur.TryPauseAsync().get();
            Sleep(400);   // let it go quiet before its full volume comes back
            set_mixer_volume(mixer_names(std::wstring{cur.SourceAppUserModelId()}), 1.0f);
        }
    } catch (...) {}
}


// ---- helper process (rundll32 "<this .asi>",SpotifyHelper <game pid>) ----------------------
// Shared memory: the game writes the wishes and commands, the helper writes the player state.
struct Shared {
    volatile LONG active, want_play, seek_ms;
    volatile float volume;
    volatile LONG cmd_w, cmd_r;
    LONG cmds[16];
    volatile LONG state_seq;          // odd while the helper writes the state
    LONG found, playing;
    unsigned song_id;
    double pos_s, len_s;
    char title[256], artist[256];
    volatile LONG log_w;
    char log[16][200];
    volatile ULONGLONG helper_ms;     // helper heartbeat
    LONG target;                      // which app the state belongs to
};
Shared* g_shm = nullptr;
HANDLE g_map = nullptr;
std::thread g_pump;
LONG g_log_r = 0;

std::wstring shm_name(DWORD pid) { return L"Local\\GTA6CustomRadio_Spotify_" + std::to_wstring(pid); }

bool map_shared(DWORD pid, bool create)
{
    g_map = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), shm_name(pid).c_str())
                   : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name(pid).c_str());
    if (!g_map) return false;
    g_shm = static_cast<Shared*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (g_shm && create) { memset(g_shm, 0, sizeof(Shared)); g_shm->volume = 1.0f; }
    return g_shm != nullptr;
}

bool start_helper()
{
    if (!map_shared(GetCurrentProcessId(), true)) return false;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&start_helper), &self);
    wchar_t path[MAX_PATH * 2] = {}, sys[MAX_PATH] = {};
    GetModuleFileNameW(self, path, MAX_PATH * 2);
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(sys) + L"\\rundll32.exe\" \"" + path + L"\",SpotifyHelper " +
                       std::to_wstring(GetCurrentProcessId());
    for (int t = 1; t <= 2; ++t)
        cmd += L" " + std::wstring(g_player[t].begin(), g_player[t].end()) + L" " + (g_launch[t] ? L"1" : L"0");
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        L("spotify: could not start the helper (%lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    L("media: controlling Spotify / Apple Music through a helper process");
    // Pump: pass the helper's log lines on to radio.log.
    g_pump = std::thread([] {
        while (!g_quit) {
            Sleep(100);
            while (g_log_r < g_shm->log_w) {
                char line[201];
                memcpy(line, g_shm->log[g_log_r % 16], 200);
                line[200] = 0;
                ++g_log_r;
                L("%s", line);
            }
        }
    });
    return true;
}

void helper_log(const char* fmt, ...)
{
    if (!g_shm) return;
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    const LONG i = g_shm->log_w;
    memcpy(g_shm->log[i % 16], buf, sizeof buf);
    InterlockedIncrement(&g_shm->log_w);
}

} // namespace

void spotify_start(LogFn log, const SpotifyConfig& cfg)
{
    if (g_thread.joinable()) return;
    g_log = log;
    g_cfg = cfg;
    g_player[1] = cfg.player;
    g_launch[1] = cfg.launch;
    g_player[2] = cfg.apple_player;
    g_launch[2] = cfg.apple_launch;
    g_quit = false;
    g_thread = std::thread(run);
}

void spotify_stop()
{
    if (g_shm) { g_shm->active = 0; Sleep(150); }   // the helper pauses Spotify and restores its volume
    g_quit = true;
    if (g_pump.joinable()) g_pump.join();
    if (g_thread.joinable()) g_thread.join();
}

namespace {
void push_cmd(LONG c)
{
    const LONG w = g_shm->cmd_w;
    g_shm->cmds[w % 16] = c;
    InterlockedIncrement(&g_shm->cmd_w);
}
} // namespace

void spotify_set_active(int target) { if (g_shm) g_shm->active = target; else g_target = target; }
void spotify_set_playing(bool p) { if (g_shm) g_shm->want_play = p; else g_want_play = p; }
void spotify_next() { if (g_shm) push_cmd(kCmdNext); else queue(kCmdNext); }
void spotify_prev() { if (g_shm) push_cmd(kCmdPrev); else queue(kCmdPrev); }
void spotify_seek_by(int ms) { if (g_shm) InterlockedExchangeAdd(&g_shm->seek_ms, ms); else g_seek_ms += ms; }
void spotify_set_shuffle(bool on)
{
    if (g_shm) push_cmd(on ? kCmdShuffleOn : kCmdShuffleOff);
    else queue(on ? kCmdShuffleOn : kCmdShuffleOff);
}
void spotify_set_volume(float v) { if (g_shm) g_shm->volume = v; else g_volume = v; }

SpotifyState spotify_state()
{
    if (g_shm) {
        SpotifyState st;
        for (int tries = 0; tries < 4; ++tries) {
            const LONG a = g_shm->state_seq;
            if (a & 1) { Sleep(0); continue; }
            st.found = g_shm->found != 0;
            st.playing = g_shm->playing != 0;
            st.song_id = g_shm->song_id;
            st.target = g_shm->target;
            st.pos_s = g_shm->pos_s;
            st.len_s = g_shm->len_s;
            st.title.assign(g_shm->title, strnlen(g_shm->title, 255));
            st.artist.assign(g_shm->artist, strnlen(g_shm->artist, 255));
            if (g_shm->state_seq == a) break;
        }
        return st;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    return g_state;
}

} // namespace fm

// Entry point of the helper process: rundll32 "<plugin>.asi",SpotifyHelper <game pid>.
// It runs the same controller and mirrors everything through the shared memory; it ends with the game.
extern "C" __declspec(dllexport) void CALLBACK SpotifyHelperW(HWND, HINSTANCE, LPWSTR args, int)
{
    using namespace fm;
    const DWORD pid = wcstoul(args, nullptr, 10);
    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!game || !map_shared(pid, false)) return;
    g_in_helper = true;
    g_log = &helper_log;
    // Arguments: <game pid> <Spotify player> <launch 0|1> <Apple Music player> <launch 0|1>
    wchar_t p1[16] = L"auto", p2[16] = L"auto";
    int l1 = 1, l2 = 1;
    swscanf(args, L"%*lu %15ls %d %15ls %d", p1, &l1, p2, &l2);
    g_player[1] = narrow(p1);
    g_launch[1] = l1 != 0;
    g_player[2] = narrow(p2);
    g_launch[2] = l2 != 0;
    g_quit = false;
    std::thread worker(run);
    LONG cmd_r = 0;
    while (WaitForSingleObject(game, 30) == WAIT_TIMEOUT) {
        g_shm->helper_ms = GetTickCount64();
        g_target = g_shm->active;
        g_want_play = g_shm->want_play != 0;
        g_volume = g_shm->volume;
        if (const LONG ms = InterlockedExchange(&g_shm->seek_ms, 0)) g_seek_ms += ms;
        while (cmd_r < g_shm->cmd_w) {
            const LONG c = g_shm->cmds[cmd_r % 16];
            ++cmd_r;
            queue(c);
        }
        SpotifyState st;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            st = g_state;
        }
        InterlockedIncrement(&g_shm->state_seq);
        g_shm->found = st.found;
        g_shm->playing = st.playing;
        g_shm->song_id = st.song_id;
        g_shm->target = st.target;
        g_shm->pos_s = st.pos_s;
        g_shm->len_s = st.len_s;
        strncpy(g_shm->title, st.title.c_str(), 255);
        g_shm->title[255] = 0;
        strncpy(g_shm->artist, st.artist.c_str(), 255);
        g_shm->artist[255] = 0;
        InterlockedIncrement(&g_shm->state_seq);
    }
    g_target = 0;   // pause the player and give it its volume back on the way out
    Sleep(400);
    g_quit = true;
    worker.join();
    CloseHandle(game);
}

namespace fm {

} // namespace fm
