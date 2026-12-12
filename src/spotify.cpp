// spotify.cpp  --  Spotify through Windows' media controls (SMTC) and the per-app volume mixer.
#include "spotify.hpp"
#include "mixer_session.hpp"
#include <map>
#include <wrl/client.h>
#include "apple_uia.hpp"
#include "spotify_capture.hpp"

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
#include <condition_variable>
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
SpotifySelection g_selection;
std::thread g_service;
std::mutex g_service_mu;
std::condition_variable g_service_cv;
bool g_available = false, g_capture = false, g_stopping = false;
std::atomic<bool> g_quit{false};
std::mutex g_mu;
SpotifyState g_state;
enum : LONG { kCmdNext = 1, kCmdPrev = 2, kCmdShuffleOn = 3, kCmdShuffleOff = 4 };
std::deque<LONG> g_cmds;
std::atomic<bool> g_want_play{false};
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

// Only the controlling thread (in process or in the helper) owns mixer writes.
// Hold a reference to exactly the session touched, not every future stream of
// the same executable. Delayed release lets an outgoing player pause first.
struct MixerSessions {
    struct Entry {
        Microsoft::WRL::ComPtr<ISimpleAudioVolume> volume;
        MixerSession level;
        ULONGLONG due=0;
    };
    std::map<std::wstring,Entry> sessions;
    void release_later(){
        const auto due=GetTickCount64()+1200;
        for(auto& [id,e]:sessions) if(!e.due)e.due=due;
    }
    void restore_due(ULONGLONG now){
        for(auto it=sessions.begin();it!=sessions.end();){
            auto& e=it->second;
            if(e.due && now>=e.due){
                e.level.restore(e.volume.Get());
                it=sessions.erase(it);
            }else ++it;
        }
    }
    void restore_all(){
        for(auto& [id,e]:sessions)e.level.restore(e.volume.Get());
        sessions.clear();
    }
    ~MixerSessions(){restore_all();}
};
int set_mixer_volume(MixerSessions& owner,const std::vector<std::wstring>& names,float v,bool unmute=false)
{
    int changed = 0;
    v = std::clamp(v, 0.0f, 1.0f);
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return 0;
    IMMDeviceCollection* devs = nullptr;
    UINT ndev = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) devs->GetCount(&ndev);
    for (UINT d = 0; d < ndev; ++d) {
        IMMDevice* dev = nullptr;
        if (FAILED(devs->Item(d, &dev))) continue;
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
                                LPWSTR id=nullptr;
                                if(SUCCEEDED(ctl2->GetSessionInstanceIdentifier(&id)) && id){
                                    auto& entry=owner.sessions[id];
                                    CoTaskMemFree(id);
                                    entry.volume=vol;
                                    entry.due=0;
                                    if(entry.level.apply(vol,v,unmute))++changed;
                                }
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
    if (devs) devs->Release();
    en->Release();
    return changed;
}

// Windows only says a browser is playing, not which site. The Spotify (and Apple Music) web player always
// names the song's album; a YouTube video or most other sites don't. So with player=auto a browser only
// counts when what it plays has an album, and a YouTube tab isn't taken for the web player.
bool has_album(GlobalSystemMediaTransportControlsSession const& s)
{
    try {
        const auto p = s.TryGetMediaPropertiesAsync().get();
        return p && !p.AlbumTitle().empty();
    } catch (...) {
        return false;
    }
}

// Picks the player session for the target: its app first (unless player=browser), then a browser.
GlobalSystemMediaTransportControlsSession pick(GlobalSystemMediaTransportControlsSessionManager const& mgr, int target, std::string_view player)
{
    GlobalSystemMediaTransportControlsSession app{nullptr}, browser{nullptr}, any_browser{nullptr};
    if (target < 1 || target > 2) return app;
    for (auto const& s : mgr.GetSessions()) {
        const std::wstring id{s.SourceAppUserModelId()};
        if (!app && is_app(target, id)) app = s;
        else if (is_browser(id)) {
            if (!any_browser) any_browser = s;
            if (!browser && has_album(s)) browser = s;
        }
    }
    if (player == "app") return app;
    if (player == "browser") return any_browser;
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

void apple_leave(AppleApp& a, MixerSessions& mixer)
{
    if (!a.on) return;
    if (a.have && a.ua.known_play && a.ua.playing) apple_uia_play_pause();
    mixer.release_later();
    apple_uia_reset();
    const unsigned id = a.song_id;
    a = AppleApp{};
    a.song_id = id;
}

void apple_step(AppleApp& a, GlobalSystemMediaTransportControlsSessionManager const& mgr, MixerSessions& mixer)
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
        if (!want) {
            mixer.release_later();
            a.applied_vol = -1.f;
        }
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
    if (want && std::fabs(v - a.applied_vol) > 0.004f) {
        a.applied_vol = v;
        set_mixer_volume(mixer,{L"applemusic.exe"}, v);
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
    ULONGLONG vol_check_at = 0;   // when to look at the player's sound streams again
    bool told_new_stream = false;
    int last_play = -1, cur_target = 0, last_status = -1;
    uint32_t cur_activation = 0;
    GlobalSystemMediaTransportControlsSession cur{nullptr};   // the player being steered
    bool you_paused = false;      // you paused the player in its app while Custom played it
    bool seen_playing = false;    // playing at the last look
    bool unmute_next = false;     // unmute it with the next volume change
    ULONGLONG next_poll = 0;
    AppleApp apple;
    MixerSessions mixer;
    double seek_pos = 0;                 // Apple Music: where the last scrub sent it
    ULONGLONG seek_tick = 0, seek_hold_until = 0;

    while (!g_quit) {
        Sleep(50);
        apple_uia_tick();
        mixer.restore_due(GetTickCount64());
        const auto activation = g_selection.current();
        const int target = SpotifySelection::target(activation);
        const auto player = SpotifySelection::player(activation);
        const bool launch = SpotifySelection::launch(activation);
        // Leaving a player (other source, other app, or none): pause it and give it its volume back.
        if (activation != cur_activation) {
            cur_activation = activation;
            if(cur){
                try { cur.TryPauseAsync().get(); } catch (...) {}
                mixer.release_later();
            }
            apple_leave(apple,mixer);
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
        // A remembered selection alone is not consent to launch an app or
        // change a mixer. An already controlled player can still be paused.
        if (!target || (!g_want_play && !cur && !apple.on)) continue;
        // The Apple Music app: read and steer its window (its media-controls info is unreliable).
        if (target == 2 && player == "window") {
            const bool up = apple_uia_running();
            if (up) {
                if (cur) { mixer.release_later(); cur = nullptr; last_aumid.clear(); }
                apple_step(apple, mgr,mixer);
                continue;
            }
            apple_leave(apple,mixer);
            {
                if (!logged_none) { logged_none = true; L("media: the Apple Music app isn't running"); }
                if (g_want_play && launch && !launched) { launched = true; launch_app(2); L("media: starting the Apple Music app"); }
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = 2;
                g_state.found = false;
                g_cmds.clear();
                continue;
            }
        }
        GlobalSystemMediaTransportControlsSession s{nullptr};
        try { s = g_want_play ? pick(mgr, target, player) : cur; } catch (...) {}

        if (!s) {
            if (cur) {
                mixer.release_later();
                cur=nullptr;
                last_aumid.clear();
                unmute_next=true;
                last_play=-1;
                applied_vol=-1.f;
            }
            if (!logged_none) {
                logged_none = true;
                L("media: no %s player is open (start the %s app, or play something in the web player)", kName[target],
                  kName[target]);
            }
            if (SpotifySelection::should_launch(activation,g_want_play.load(),launched) &&
                activation==g_selection.current() && !g_quit) {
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
                mixer.release_later();
                unmute_next=true;
            }
            last_aumid = aumid;
            L("media: %s: using the player '%s'", kName[target], narrow(aumid).c_str());
            applied_vol = -1.f;
            last_play = -1;
        }
        cur = s;
        const auto names = mixer_names(aumid);

        try {
            if (activation == g_selection.current() && !g_quit) {
                // Volume first (Custom's volume and the distance fade when you're out of the car), so a player
                // that is about to start never plays a moment at its old (full) mixer volume.
                // Checked again a few times a second, not only when it changes: a paused player often has no
                // sound stream at all, and opens a new one (at its own volume) when it starts playing. Set once,
                // that stream played at full volume, straight to the speakers instead of through the game.
                const float v = g_volume.load();
                const ULONGLONG vnow = GetTickCount64();
                const bool changed_v = std::fabs(v - applied_vol) > 0.004f || unmute_next;
                if (g_want_play && (changed_v || vnow >= vol_check_at || last_play!=1)) {
                    applied_vol = v;
                    vol_check_at = vnow + 100;
                    const int n = set_mixer_volume(mixer,names, v, unmute_next);
                    unmute_next = false;
                    if (!changed_v && n > 0 && !told_new_stream) {
                        told_new_stream = true;
                        L("media: %s opened a new sound stream; it's turned to Custom's volume too", kName[target]);
                    }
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
                // A session that is going away (track change, player closing) can hand back null objects with
                // S_OK. Calling into one is an access violation, which catch (...) doesn't stop: skip this round.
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
                    if (!want) {
                        mixer.release_later();
                        unmute_next=true;
                        if(is_playing)s.TryPauseAsync().get();
                    }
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
                    if (!tl || !pb) {
                        L("media: the player has no timeline right now, the scrub is dropped");
                        continue;
                    }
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
                if (!props || !tl || !pb) continue;   // session going away: poll again in 200 ms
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
                g_state.desktop_spotify = target==1 && is_spotify_app(aumid);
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
    apple_leave(apple,mixer);
    LockSetForegroundWindow(LSFW_UNLOCK);
    try {
        if (cur) {
            cur.TryPauseAsync().get();
            Sleep(400);
        }
    } catch (...) {}
    mixer.restore_all();
}


// ---- helper process (rundll32 "<this .asi>",SpotifyHelper <game pid>) ----------------------
// Shared memory: the game writes the wishes and commands, the helper writes the player state.
struct Shared {
    volatile LONG activation, want_play, seek_ms, shutdown;
    volatile float volume;
    volatile LONG cmd_w, cmd_r;
    LONG cmds[16];
    volatile LONG state_seq;          // odd while the helper writes the state
    LONG found, playing, desktop_spotify;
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
void unmap_shared()
{
    if (g_shm) { UnmapViewOfFile(g_shm); g_shm = nullptr; }
    if (g_map) { CloseHandle(g_map); g_map = nullptr; }
}

std::wstring shm_name(DWORD pid) { return L"Local\\GTA6CustomRadio_Spotify_" + std::to_wstring(pid); }

bool map_shared(DWORD pid, bool create)
{
    g_map = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), shm_name(pid).c_str())
                   : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name(pid).c_str());
    if (!g_map) return false;
    g_shm = static_cast<Shared*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (g_shm && create) { memset(g_shm, 0, sizeof(Shared)); g_shm->volume = 1.0f; }
    if (!g_shm) { unmap_shared(); return false; }
    return true;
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
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        L("spotify: could not start the helper (%lu)", GetLastError());
        unmap_shared();
        return false;
    }
    CloseHandle(pi.hThread);
    L("media: controlling Spotify / Apple Music through a helper process");
    LONG log_r = 0;
    // The controller thread owns the mapping and the process, including teardown. No engine
    // or game thread can dereference a partially initialized or already unmapped bridge.
    while (!g_quit && WaitForSingleObject(pi.hProcess, 30) == WAIT_TIMEOUT) {
        g_shm->volume = g_volume.load();
        g_shm->want_play = g_want_play.load();
        InterlockedExchange(&g_shm->activation, static_cast<LONG>(g_selection.current()));
        if (int ms = g_seek_ms.exchange(0)) InterlockedExchangeAdd(&g_shm->seek_ms, ms);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            while (!g_cmds.empty() && g_shm->cmd_w-g_shm->cmd_r<16) {
                g_shm->cmds[g_shm->cmd_w%16] = g_cmds.front();
                g_cmds.pop_front();
                InterlockedIncrement(&g_shm->cmd_w);
            }
            const LONG a = InterlockedCompareExchange(&g_shm->state_seq,0,0);
            if (!(a & 1)) {
                SpotifyState st;
                st.found = g_shm->found != 0;
                st.playing = g_shm->playing != 0;
                st.desktop_spotify = g_shm->desktop_spotify != 0;
                st.target = g_shm->target;
                st.song_id = g_shm->song_id;
                st.pos_s = g_shm->pos_s;
                st.len_s = g_shm->len_s;
                st.title.assign(g_shm->title, strnlen(g_shm->title,255));
                st.artist.assign(g_shm->artist, strnlen(g_shm->artist,255));
                if (InterlockedCompareExchange(&g_shm->state_seq,0,0)==a) g_state=std::move(st);
            }
        }
        while (log_r < g_shm->log_w) {
            char line[201];
            memcpy(line, g_shm->log[log_r++ % 16], 200);
            line[200] = 0;
            L("%s", line);
        }
    }
    InterlockedExchange(&g_shm->shutdown, 1); // helper pauses, restores the mixer, then exits
    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hProcess);
    unmap_shared();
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

void spotify_set_available(bool spotify, bool apple)
{
    {
        std::lock_guard<std::mutex> lk(g_service_mu);
        g_available = spotify || apple;
        g_capture = spotify;
    }
    g_service_cv.notify_one();
}

void spotify_set_preferences(const std::string& player, bool launch)
{
    g_selection.preferences(player, launch);
}

void spotify_start(LogFn log, const SpotifyConfig& cfg)
{
    if (g_service.joinable()) return;
    g_log = log;
    g_selection.preferences(cfg.player, cfg.launch);
    g_selection.apple_preferences(cfg.apple_player, cfg.apple_launch);
    g_stopping = false;
    // Serialize potentially slow OS startup/teardown away from the tick, including rapid
    // off/on edits. Apple can retain its controller while only Spotify capture stops.
    g_service = std::thread([] {
        std::thread controller;
        bool capture = false;
        for (;;) {
            std::unique_lock<std::mutex> lk(g_service_mu);
            g_service_cv.wait(lk, [&] {
                return g_stopping || g_available != controller.joinable() || g_capture != capture;
            });
            const bool stopping=g_stopping, media=!stopping && g_available, cap=!stopping && g_capture;
            lk.unlock();
            if (!media && controller.joinable()) {
                g_quit = true;
                controller.join();
                std::lock_guard<std::mutex> state(g_mu);
                g_state = {};
                g_cmds.clear();
                g_seek_ms = 0;
            }
            if (cap != capture) {
                if (cap) spotcap_start(g_log); else spotcap_stop();
                capture=cap;
            }
            if (media && !controller.joinable()) { g_quit=false; controller=std::thread(run); }
            if (stopping) return;
        }
    });
}

void spotify_window_closed() { g_quit=true; }

void spotify_stop()
{
    {
        std::lock_guard<std::mutex> lk(g_service_mu);
        g_stopping = true;
    }
    g_service_cv.notify_one();
    if (g_service.joinable()) g_service.join();
    g_selection.select(0);
}

void spotify_set_active(int target) { g_selection.select(target); }
void spotify_set_playing(bool p) { g_want_play = p; }
void spotify_next() { queue(kCmdNext); }
void spotify_prev() { queue(kCmdPrev); }
void spotify_seek_by(int ms) { g_seek_ms += ms; }
void spotify_set_shuffle(bool on) { queue(on ? kCmdShuffleOn : kCmdShuffleOff); }
void spotify_set_volume(float v) { g_volume = v; }

SpotifyState spotify_state()
{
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
    if (!game) return;
    if (!map_shared(pid, false)) { CloseHandle(game); return; }
    g_in_helper = true;
    g_log = &helper_log;
    g_quit = false;
    std::thread worker(run);
    LONG cmd_r = 0;
    while (!InterlockedCompareExchange(&g_shm->shutdown,0,0) && WaitForSingleObject(game, 30) == WAIT_TIMEOUT) {
        g_shm->helper_ms = GetTickCount64();
        g_selection.receive(static_cast<uint32_t>(InterlockedCompareExchange(&g_shm->activation,0,0)));
        g_want_play = g_shm->want_play != 0;
        g_volume = g_shm->volume;
        if (const LONG ms = InterlockedExchange(&g_shm->seek_ms, 0)) g_seek_ms += ms;
        while (cmd_r < g_shm->cmd_w) {
            const LONG c = g_shm->cmds[cmd_r % 16];
            ++cmd_r;
            queue(c);
        }
        InterlockedExchange(&g_shm->cmd_r,cmd_r);
        SpotifyState st;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            st = g_state;
        }
        InterlockedIncrement(&g_shm->state_seq);
        g_shm->found = st.found;
        g_shm->desktop_spotify = st.desktop_spotify;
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
    // run() pauses the player and restores the mixer before returning.
    g_quit = true;
    worker.join();
    unmap_shared();
    CloseHandle(game);
}

namespace fm {

} // namespace fm
