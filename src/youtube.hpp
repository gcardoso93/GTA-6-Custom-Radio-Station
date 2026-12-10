// youtube.hpp  --  YouTube / YouTube Music playlists for the Custom station (no game code here).
//
// Uses three free tools the mod downloads on first use into plugins\gta6-custom-radio\tools:
//   yt-dlp  (lists playlists, finds a song's audio)   github.com/yt-dlp/yt-dlp
//   deno    (JavaScript runtime yt-dlp needs for YouTube)   github.com/denoland/deno
//   ffmpeg  (decodes the audio to PCM for the player)   github.com/yt-dlp/FFmpeg-Builds
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

struct YtTrack {
    std::string id;        // YouTube video id
    std::string title;
    std::string artist;    // channel, without " - Topic"
    double duration = 0;   // seconds, 0 = unknown
};

struct YtConfig {
    std::wstring dir;           // plugins\gta6-custom-radio
    bool auto_download = true;  // fetch missing tools
    bool auto_update = true;    // run yt-dlp -U once per start
    int cache_mb = 2048;        // song cache size limit (0 = don't cache)
};

// Starts a background thread: makes sure the tools are there, then lists every link and calls
// on_list(index, tracks) for each (an empty list = the link failed; see radio.log).
void yt_start(LogFn log, const YtConfig& cfg, std::vector<std::string> urls,
              std::function<void(int, std::vector<YtTrack>)> on_list);
void yt_stop();

bool yt_tools_ready();
// A finished cached copy of the song, if there is one.
bool yt_cached(const std::string& id, std::wstring& path);
// The song's direct audio URL (runs yt-dlp; takes a few seconds). Empty on failure.
std::string yt_resolve(const std::string& id);
// Queue songs for the disk cache (the current one first). Ignored when caching is off.
void yt_prefetch(const std::vector<std::string>& ids);

// ffmpeg decoding a file or URL to 48 kHz stereo s16 PCM on a pipe.
class PcmProcess {
public:
    ~PcmProcess() { stop(); }
    bool start(const std::string& input, double start_seconds, bool is_url);
    size_t read(int16_t* out, size_t frames);   // 0 = ended / failed
    void stop();

private:
    void* proc_ = nullptr;
    void* pipe_ = nullptr;
};

} // namespace fm
