// radio_engine.hpp  --  GTA6 Custom Radio: audio side (no game code here).
//
// Owns one worker thread that decodes the current station and feeds it to the
// Windows waveOut device. The game thread only sends commands through the
// thread-safe methods below; nothing here touches game memory.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

struct Station {
    std::wstring name;   // shown in the log
    std::string  url;    // empty = local music station
};

struct NowPlaying {
    std::string text;     // "Artist - Title" (or the title / file name / stream title alone)
    std::string title;    // song title alone
    std::string artist;   // empty when the file has no artist tag
};

class RadioEngine {
public:
    void start(LogFn log, std::vector<Station> stations, std::vector<std::wstring> local_files,
               bool shuffle, int volume, int start_station);
    void stop();

    // Commands (any thread).
    void set_playing(bool playing);   // false = paused (device paused, stream dropped after a while)
    void next_station();
    void prev_station();
    void next_track();                // local music: next file; stream: next station
    void prev_track();                // local music: previous file (restart if >3 s in); stream: previous station
    void change_volume(int delta);
    void set_shuffle(bool on) { shuffle_ = on; reshuffle_req_ = true; }
    // Live radio: Custom behaves like a real station. The first song joins in the middle, and
    // skip_ahead() tells the engine how long nobody listened; it catches up when playback resumes.
    void set_live(bool on) { live_ = on; }
    void skip_ahead(double seconds) { if (seconds > 0) skip_ms_ += (long long)(seconds * 1000.0); }
    void heartbeat();                 // called every game tick; audio pauses if ticks stop (game paused)

    int          volume() const { return volume_.load(); }
    int          station_index() const { return station_.load(); }
    size_t       station_count() const { return stations_.size(); }
    std::wstring station_name(int i) const;

    // Now playing, from the file's tags (or the file name / stream title).
    // now_playing_seq() changes every time it changes, so callers can poll cheaply.
    NowPlaying   now_playing() const;
    unsigned     now_playing_seq() const { return title_seq_.load(); }

private:
    void worker();
    void publish_title(const std::string& text, const std::string& song, const std::string& artist);

    mutable std::mutex title_mx_;
    NowPlaying np_;
    std::atomic<unsigned> title_seq_{0};

    LogFn log_ = nullptr;
    std::vector<Station> stations_;
    std::vector<std::wstring> files_;
    std::atomic<bool> shuffle_{true};
    std::atomic<bool> reshuffle_req_{false};

    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::atomic<bool> playing_{false};
    std::atomic<int>  volume_{35};
    std::atomic<int>  station_{0};
    std::atomic<int>  station_gen_{0};   // bumped on station change / skip
    std::atomic<unsigned long long> hb_ms_{0};
    std::atomic<int>  track_cmd_{0};     // 0 = next file, 2 = previous file
    std::atomic<bool> live_{false};
    std::atomic<long long> skip_ms_{0};  // live radio: time to catch up on at the next resume
    bool is_stream(int i) const { return i >= 0 && i < (int)stations_.size() && !stations_[i].url.empty(); }
};

} // namespace fm
