// radio_engine.cpp  --  GTA6 Custom Radio: decoding + playback thread.
//
// PS5 -> PC changes: the PS5 build decoded in a separate payload and pushed PCM over UDP
// to a ShellUI audio stub. Here the plugin already lives in the game process, so it simply
// opens a waveOut device at the source's own sample rate (no resampler needed) and plays.
// Streams use WinHTTP, so both http:// and https:// station URLs work.

#include "radio_engine.hpp"
#include "tags.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <winhttp.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>

extern "C" {
#include "../third_party/dr_flac.h"
#include "../third_party/dr_mp3.h"
#include "../third_party/dr_wav.h"
}
#define STB_VORBIS_HEADER_ONLY
#include "../third_party/stb_vorbis.c"

namespace fm {
namespace {

std::string narrow(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring lower(std::wstring s)
{
    for (auto& c : s)
        c = (wchar_t)towlower(c);
    return s;
}

// ------------------------------------------------------------------------------------------
// Sources
// ------------------------------------------------------------------------------------------
struct Source {
    virtual ~Source() = default;
    unsigned channels = 0;
    unsigned rate = 0;
    std::string title;          // now-playing text (stream metadata or file name)
    std::string song;           // title alone (tag title, or the file name)
    std::string artist;         // artist tag; empty when unknown
    bool title_changed = false;
    // Returns frames written (interleaved s16). 0 = end of source / error.
    virtual size_t read(int16_t* out, size_t frames) = 0;
    // Live radio: length in frames (0 = unknown, e.g. a stream) and jumping to a frame.
    // prepare() does any one-off work that makes both cheap; call it right after opening.
    virtual void prepare() {}
    virtual uint64_t length() { return 0; }
    virtual bool seek(uint64_t) { return false; }
};

struct Mp3File : Source {
    drmp3 mp3{};
    bool ok = false;
    std::vector<drmp3_seek_point> seek_points;
    uint64_t frames = 0;
    explicit Mp3File(const std::wstring& p)
    {
        ok = drmp3_init_file_w(&mp3, p.c_str(), nullptr) != 0;
        if (ok) { channels = mp3.channels; rate = mp3.sampleRate; }
    }
    ~Mp3File() override { if (ok) drmp3_uninit(&mp3); }
    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drmp3_read_pcm_frames_s16(&mp3, f, o) : 0; }
    // Without a seek table dr_mp3 seeks by decoding everything up to the target. Building the table
    // only parses frame headers, and is cheapest at the start of the file (it seeks back afterwards).
    void prepare() override
    {
        if (!ok || !seek_points.empty()) return;
        drmp3_uint32 n = 256;
        seek_points.resize(n);
        if (drmp3_calculate_seek_points(&mp3, &n, seek_points.data()) && n > 0) {
            seek_points.resize(n);
            drmp3_bind_seek_table(&mp3, n, seek_points.data());
        } else {
            seek_points.clear();
        }
        frames = drmp3_get_pcm_frame_count(&mp3);
    }
    uint64_t length() override { prepare(); return frames; }
    bool seek(uint64_t f) override { return ok && drmp3_seek_to_pcm_frame(&mp3, f); }
};

struct FlacFile : Source {
    drflac* fl = nullptr;
    explicit FlacFile(const std::wstring& p)
    {
        fl = drflac_open_file_w(p.c_str(), nullptr);
        if (fl) { channels = fl->channels; rate = fl->sampleRate; }
    }
    ~FlacFile() override { if (fl) drflac_close(fl); }
    size_t read(int16_t* o, size_t f) override { return fl ? (size_t)drflac_read_pcm_frames_s16(fl, f, o) : 0; }
    uint64_t length() override { return fl ? fl->totalPCMFrameCount : 0; }
    bool seek(uint64_t f) override { return fl && drflac_seek_to_pcm_frame(fl, f); }
};

struct WavFile : Source {
    drwav wav{};
    bool ok = false;
    explicit WavFile(const std::wstring& p)
    {
        ok = drwav_init_file_w(&wav, p.c_str(), nullptr) != 0;
        if (ok) { channels = wav.channels; rate = wav.sampleRate; }
    }
    ~WavFile() override { if (ok) drwav_uninit(&wav); }
    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drwav_read_pcm_frames_s16(&wav, f, o) : 0; }
    uint64_t length() override { return ok ? wav.totalPCMFrameCount : 0; }
    bool seek(uint64_t f) override { return ok && drwav_seek_to_pcm_frame(&wav, f); }
};

struct OggFile : Source {
    stb_vorbis* v = nullptr;
    explicit OggFile(const std::wstring& p)
    {
        FILE* fp = _wfopen(p.c_str(), L"rb");
        if (!fp)
            return;
        int err = 0;
        v = stb_vorbis_open_file(fp, 1, &err, nullptr);   // closes fp on stb_vorbis_close
        if (!v) { fclose(fp); return; }
        const stb_vorbis_info info = stb_vorbis_get_info(v);
        channels = (unsigned)info.channels;
        rate = info.sample_rate;
    }
    ~OggFile() override { if (v) stb_vorbis_close(v); }
    size_t read(int16_t* o, size_t f) override
    {
        if (!v) return 0;
        return (size_t)stb_vorbis_get_samples_short_interleaved(v, (int)channels, o, (int)(f * channels));
    }
    uint64_t length() override { return v ? (uint64_t)stb_vorbis_stream_length_in_samples(v) : 0; }
    bool seek(uint64_t f) override { return v && f <= 0xFFFFFFFFull && stb_vorbis_seek(v, (unsigned)f) != 0; }
};

std::unique_ptr<Source> open_file(const std::wstring& path, bool live)
{
    const std::wstring l = lower(path);
    auto ends = [&](const wchar_t* e) { const size_t n = wcslen(e); return l.size() >= n && l.compare(l.size() - n, n, e) == 0; };
    std::unique_ptr<Source> s;
    if (ends(L".mp3")) s = std::make_unique<Mp3File>(path);
    else if (ends(L".flac")) s = std::make_unique<FlacFile>(path);
    else if (ends(L".wav")) s = std::make_unique<WavFile>(path);
    else if (ends(L".ogg")) s = std::make_unique<OggFile>(path);
    if (!s || s->channels == 0 || s->channels > 2 || s->rate == 0)
        return nullptr;
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) name.resize(dot);
    // Title / artist from the file's tags; the file name when it has none.
    TrackTags tags;
    if (FILE* tf = _wfopen(path.c_str(), L"rb")) {
        read_tags(tf, tags);
        fclose(tf);
    }
    s->title = format_track(tags, narrow(name));
    s->song = tags.title.empty() ? narrow(name) : tags.title;
    s->artist = tags.title.empty() ? std::string() : tags.artist;
    s->title_changed = true;
    if (live) s->prepare();
    return s;
}

// ---- internet radio (WinHTTP, http + https, Shoutcast/Icecast ICY metadata) --------------
class HttpConn {
public:
    ~HttpConn() { close(); }

    void close()
    {
        if (req_) WinHttpCloseHandle(req_);
        if (con_) WinHttpCloseHandle(con_);
        if (ses_) WinHttpCloseHandle(ses_);
        req_ = con_ = ses_ = nullptr;
    }

    // Opens the URL and receives the response headers. Returns HTTP status (0 = failure).
    DWORD open(const std::wstring& url, LogFn log)
    {
        close();
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host[256] = {}, path[2048] = {};
        uc.lpszHostName = host; uc.dwHostNameLength = 255;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
        wchar_t extra[2048] = {};
        uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
            log("custom-radio: bad station URL '%s'", narrow(url).c_str());
            return 0;
        }
        std::wstring full_path = std::wstring(path) + extra;
        if (full_path.empty()) full_path = L"/";

        ses_ = WinHttpOpen(L"GTA6-Custom-Radio/1.0 (VISE)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses_)
            ses_ = WinHttpOpen(L"GTA6-Custom-Radio/1.0 (VISE)", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses_) return 0;
        WinHttpSetTimeouts(ses_, 8000, 8000, 8000, 10000);
        con_ = WinHttpConnect(ses_, host, uc.nPort, 0);
        if (!con_) return 0;
        const DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
        req_ = WinHttpOpenRequest(con_, L"GET", full_path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!req_) return 0;
        const wchar_t* hdr = L"Icy-MetaData: 1\r\n";
        if (!WinHttpSendRequest(req_, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req_, nullptr)) {
            log("custom-radio: connect failed for '%s' (error %lu)", narrow(url).c_str(), GetLastError());
            return 0;
        }
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &sz, WINHTTP_NO_HEADER_INDEX);
        return status;
    }

    std::wstring header(const wchar_t* name)
    {
        wchar_t buf[512] = {};
        DWORD sz = sizeof(buf);
        if (!WinHttpQueryHeaders(req_, WINHTTP_QUERY_CUSTOM, name, buf, &sz, WINHTTP_NO_HEADER_INDEX))
            return {};
        return buf;
    }

    std::wstring content_type()
    {
        wchar_t buf[256] = {};
        DWORD sz = sizeof(buf);
        if (!WinHttpQueryHeaders(req_, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, buf, &sz,
                                 WINHTTP_NO_HEADER_INDEX))
            return {};
        return lower(buf);
    }

    // Blocking read of up to n bytes. 0 = closed/error.
    size_t read(void* dst, size_t n)
    {
        DWORD got = 0;
        if (!req_ || !WinHttpReadData(req_, dst, (DWORD)n, &got))
            return 0;
        return got;
    }

private:
    HINTERNET ses_ = nullptr, con_ = nullptr, req_ = nullptr;
};

struct Mp3Stream : Source {
    HttpConn http;
    drmp3 mp3{};
    bool ok = false;
    int metaint = 0;
    int until_meta = 0;
    const std::atomic<int>* gen = nullptr;
    int my_gen = 0;

    // Raw body bytes with ICY metadata blocks removed.
    size_t raw_read(uint8_t* out, size_t n)
    {
        size_t total = 0;
        while (total < n) {
            if (gen && gen->load() != my_gen)
                return total;   // station changed: let the decoder bail out
            if (metaint > 0 && until_meta == 0) {
                uint8_t len = 0;
                if (http.read(&len, 1) != 1) return total;
                const size_t mlen = (size_t)len * 16;
                std::string meta(mlen, '\0');
                size_t got = 0;
                while (got < mlen) {
                    const size_t r = http.read(meta.data() + got, mlen - got);
                    if (!r) return total;
                    got += r;
                }
                parse_meta(meta);
                until_meta = metaint;
                continue;
            }
            size_t want = n - total;
            if (metaint > 0 && want > (size_t)until_meta) want = (size_t)until_meta;
            const size_t r = http.read(out + total, want);
            if (!r) return total;
            total += r;
            if (metaint > 0) until_meta -= (int)r;
        }
        return total;
    }

    void parse_meta(const std::string& m)
    {
        const size_t a = m.find("StreamTitle='");
        if (a == std::string::npos) return;
        const size_t b = m.find("';", a + 13);
        std::string t = m.substr(a + 13, b == std::string::npos ? std::string::npos : b - (a + 13));
        if (!t.empty() && t != title) { title = t; title_changed = true; }
    }

    static size_t on_read(void* user, void* out, size_t n)
    {
        return static_cast<Mp3Stream*>(user)->raw_read(static_cast<uint8_t*>(out), n);
    }

    ~Mp3Stream() override { if (ok) drmp3_uninit(&mp3); }

    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drmp3_read_pcm_frames_s16(&mp3, f, o) : 0; }
};

// Pulls the first stream URL out of an .m3u / .pls playlist body.
std::string playlist_first_url(const std::string& body)
{
    size_t pos = 0;
    while (pos < body.size()) {
        size_t e = body.find_first_of("\r\n", pos);
        if (e == std::string::npos) e = body.size();
        std::string line = body.substr(pos, e - pos);
        pos = e + 1;
        const size_t eq = line.find('=');
        if (line.rfind("File", 0) == 0 && eq != std::string::npos) line = line.substr(eq + 1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.rfind("http://", 0) == 0 || line.rfind("https://", 0) == 0) return line;
    }
    return {};
}

std::unique_ptr<Source> open_stream(std::string url, LogFn log, const std::atomic<int>* gen, int my_gen)
{
    for (int hop = 0; hop < 2; ++hop) {
        auto s = std::make_unique<Mp3Stream>();
        const DWORD status = s->http.open(widen(url), log);
        if (status == 0) return nullptr;
        if (status >= 400) {
            log("custom-radio: station returned HTTP %lu: %s", status, url.c_str());
            return nullptr;
        }
        const std::wstring ct = s->http.content_type();
        const bool is_playlist = ct.find(L"mpegurl") != std::wstring::npos || ct.find(L"scpls") != std::wstring::npos ||
                                 ct.find(L"x-pls") != std::wstring::npos;
        if (is_playlist) {
            std::string body;
            char buf[4096];
            size_t r;
            while (body.size() < 65536 && (r = s->http.read(buf, sizeof buf)) > 0) body.append(buf, r);
            const std::string next = playlist_first_url(body);
            if (next.empty()) { log("custom-radio: playlist had no stream URL: %s", url.c_str()); return nullptr; }
            log("custom-radio: playlist -> %s", next.c_str());
            url = next;
            continue;
        }
        if (ct.find(L"ogg") != std::wstring::npos || ct.find(L"aac") != std::wstring::npos ||
            ct.find(L"mp4") != std::wstring::npos) {
            log("custom-radio: unsupported stream format '%s' (MP3 streams only): %s", narrow(ct).c_str(), url.c_str());
            return nullptr;
        }
        const std::wstring mi = s->http.header(L"icy-metaint");
        s->metaint = mi.empty() ? 0 : _wtoi(mi.c_str());
        s->until_meta = s->metaint;
        s->gen = gen;
        s->my_gen = my_gen;
        const std::wstring icy_name = s->http.header(L"icy-name");
        if (!drmp3_init(&s->mp3, &Mp3Stream::on_read, nullptr, nullptr, nullptr, s.get(), nullptr)) {
            log("custom-radio: could not decode stream (not MP3?): %s", url.c_str());
            return nullptr;
        }
        s->ok = true;
        s->channels = s->mp3.channels;
        s->rate = s->mp3.sampleRate;
        if (s->channels == 0 || s->channels > 2 || s->rate == 0) return nullptr;
        if (s->title.empty() && !icy_name.empty()) { s->title = narrow(icy_name); s->title_changed = true; }
        log("custom-radio: stream connected (%u Hz, %u ch, metaint %d): %s", s->rate, s->channels, s->metaint, url.c_str());
        return s;
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------
// waveOut output
// ------------------------------------------------------------------------------------------
class Output {
public:
    static constexpr int kBuffers = 6;

    ~Output() { close(); }

    bool matches(unsigned ch, unsigned rate) const { return dev_ && ch == ch_ && rate == rate_; }

    bool open(unsigned ch, unsigned rate)
    {
        close();
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)ch;
        wf.nSamplesPerSec = rate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(ch * 2);
        wf.nAvgBytesPerSec = rate * wf.nBlockAlign;
        if (waveOutOpen(&dev_, WAVE_MAPPER, &wf, (DWORD_PTR)event_, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
            dev_ = nullptr;
            return false;
        }
        ch_ = ch;
        rate_ = rate;
        frames_per_buf_ = rate / 20;   // 50 ms per buffer, ~300 ms queued
        for (auto& b : bufs_) {
            b.data.assign((size_t)frames_per_buf_ * ch, 0);
            b.hdr = WAVEHDR{};
            b.hdr.lpData = reinterpret_cast<LPSTR>(b.data.data());
            b.hdr.dwBufferLength = (DWORD)(b.data.size() * 2);
            waveOutPrepareHeader(dev_, &b.hdr, sizeof(WAVEHDR));
            b.hdr.dwFlags |= WHDR_DONE;   // free
        }
        paused_ = false;
        return true;
    }

    void close()
    {
        if (dev_) {
            waveOutReset(dev_);
            for (auto& b : bufs_) waveOutUnprepareHeader(dev_, &b.hdr, sizeof(WAVEHDR));
            waveOutClose(dev_);
            dev_ = nullptr;
        }
        if (event_) { CloseHandle(event_); event_ = nullptr; }
    }

    void pause()
    {
        if (dev_ && !paused_) { waveOutPause(dev_); paused_ = true; }
    }
    void resume()
    {
        if (dev_ && paused_) { waveOutRestart(dev_); paused_ = false; }
    }
    void flush()
    {
        if (dev_) waveOutReset(dev_);   // marks all queued buffers done
    }

    // Returns a free buffer's sample pointer, or nullptr after waiting up to wait_ms.
    int16_t* acquire(int wait_ms, size_t* frames)
    {
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (auto& b : bufs_) {
                if (b.hdr.dwFlags & WHDR_DONE) {
                    cur_ = &b;
                    *frames = frames_per_buf_;
                    return b.data.data();
                }
            }
            if (attempt == 0) WaitForSingleObject(event_, (DWORD)wait_ms);
        }
        return nullptr;
    }

    void submit(size_t frames, int volume)
    {
        if (!cur_) return;
        // Perceptual curve: volume 0..100 -> gain 0..1 squared.
        const float g = (volume / 100.0f) * (volume / 100.0f);
        const size_t n = frames * ch_;
        for (size_t i = 0; i < n; ++i) cur_->data[i] = (int16_t)(cur_->data[i] * g);
        cur_->hdr.dwBufferLength = (DWORD)(n * 2);
        cur_->hdr.dwFlags &= ~WHDR_DONE;
        waveOutWrite(dev_, &cur_->hdr, sizeof(WAVEHDR));
        cur_ = nullptr;
    }

private:
    struct Buf {
        std::vector<int16_t> data;
        WAVEHDR hdr{};
    };
    HWAVEOUT dev_ = nullptr;
    HANDLE event_ = nullptr;
    unsigned ch_ = 0, rate_ = 0;
    size_t frames_per_buf_ = 0;
    Buf bufs_[kBuffers];
    Buf* cur_ = nullptr;
    bool paused_ = false;
};

} // namespace

// ------------------------------------------------------------------------------------------
// RadioEngine
// ------------------------------------------------------------------------------------------
void RadioEngine::start(LogFn log, std::vector<Station> stations, std::vector<std::wstring> local_files,
                        bool shuffle, int volume, int start_station)
{
    log_ = log;
    stations_ = std::move(stations);
    files_ = std::move(local_files);
    shuffle_ = shuffle;
    volume_ = std::clamp(volume, 0, 100);
    if (start_station < 0 || start_station >= (int)stations_.size()) start_station = 0;
    station_ = start_station;
    quit_ = false;
    thread_ = std::thread([this] { worker(); });
}

void RadioEngine::stop()
{
    quit_ = true;
    station_gen_++;
    if (thread_.joinable()) thread_.join();
}

void RadioEngine::set_playing(bool p) { playing_ = p; }

void RadioEngine::next_station()
{
    if (stations_.empty()) return;
    station_ = (station_.load() + 1) % (int)stations_.size();
    station_gen_++;
}

void RadioEngine::prev_station()
{
    if (stations_.empty()) return;
    const int n = (int)stations_.size();
    station_ = (station_.load() + n - 1) % n;
    station_gen_++;
}

void RadioEngine::next_track()
{
    if (is_stream(station_.load())) { next_station(); return; }
    track_cmd_ = 0;
    station_gen_++;
}

void RadioEngine::prev_track()
{
    if (is_stream(station_.load())) { prev_station(); return; }
    track_cmd_ = 2;
    station_gen_++;
}

void RadioEngine::heartbeat() { hb_ms_ = GetTickCount64(); }

void RadioEngine::change_volume(int d) { volume_ = std::clamp(volume_.load() + d, 0, 100); }

std::wstring RadioEngine::station_name(int i) const
{
    return (i >= 0 && i < (int)stations_.size()) ? stations_[i].name : L"";
}

void RadioEngine::publish_title(const std::string& text, const std::string& song, const std::string& artist)
{
    std::lock_guard<std::mutex> lk(title_mx_);
    if (text == np_.text && song == np_.title && artist == np_.artist) return;
    // Streams only send one line ("Artist - Title" usually): it becomes the title.
    np_.text = text;
    np_.title = song.empty() ? text : song;
    np_.artist = artist;
    title_seq_++;
}

NowPlaying RadioEngine::now_playing() const
{
    std::lock_guard<std::mutex> lk(title_mx_);
    return np_;
}

void RadioEngine::worker()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Output out;
    std::unique_ptr<Source> src;
    int src_gen = -1;
    int src_station = -1;
    unsigned cur_rate_ = 0;

    std::mt19937 rng((unsigned)GetTickCount64());
    std::vector<size_t> order;
    size_t order_pos = 0;
    size_t cur_pos = 0;          // order index of the file now playing
    uint64_t played = 0;         // frames of the current file sent to the device
    auto reshuffle = [&] {
        order.resize(files_.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        if (shuffle_) std::shuffle(order.begin(), order.end(), rng);
        order_pos = 0;
    };
    reshuffle();

    auto paused_since = std::chrono::steady_clock::now();
    bool was_playing = false;
    int fail_streak = 0;
    bool live_joined = false;    // live radio: the first song starts somewhere in the middle

    // Local music: the next file in the play order (unreadable files are skipped).
    auto open_next_local = [&] {
        for (size_t tries = 0; tries < files_.size() && !src; ++tries) {
            if (order_pos >= order.size()) reshuffle();
            cur_pos = order_pos;
            const std::wstring& f = files_[order[order_pos++]];
            src = open_file(f, live_.load());
            if (!src) log_("custom-radio: skipped unreadable file %s", narrow(f).c_str());
        }
    };
    // A new source starts: log it, publish its title, make sure the output matches its format.
    auto begin_source = [&](const Station& s) -> bool {
        played = 0;
        cur_rate_ = src->rate;
        log_("custom-radio: [%s] %s", narrow(s.name).c_str(), src->title.c_str());
        src->title_changed = false;
        publish_title(src->title, src->song, src->artist);
        if (!out.matches(src->channels, src->rate) && !out.open(src->channels, src->rate)) {
            log_("custom-radio: could not open audio output (%u Hz, %u ch)", src->rate, src->channels);
            src.reset();
            return false;
        }
        return true;
    };
    // Live radio: the station kept playing while nobody listened. Move ahead by skip_ms through the
    // current song and, past its end, the following ones (at most 40; then a random spot in the next).
    auto catch_up = [&](const Station& s, long long skip_ms) {
        const auto t0 = std::chrono::steady_clock::now();
        const long long asked = skip_ms;
        int songs = 0;
        out.flush();   // the ~0.3 s queued before the pause is old news
        while (skip_ms > 0 && src) {
            const uint64_t len = src->length();
            if (!len || !src->rate) break;   // length unknown: carry on where it was
            const uint64_t skip_f = (uint64_t)skip_ms * src->rate / 1000;
            if (played + skip_f < len) {
                if (src->seek(played + skip_f)) played += skip_f;
                skip_ms = 0;
                break;
            }
            skip_ms -= (long long)((len - std::min(played, len)) * 1000 / src->rate);
            src.reset();
            if (++songs > 40) break;
            open_next_local();
            played = 0;
        }
        if (!src) open_next_local();
        if (src && songs > 40) {   // a long time away: somewhere in this song
            const uint64_t len = src->length();
            if (len > 10) {
                const uint64_t f = (uint64_t)(rng() % (len * 8 / 10));
                if (src->seek(f)) played = f;
            }
        }
        if (src && songs > 0) {
            const uint64_t pos = played;
            if (!begin_source(s)) return;
            played = pos;
        }
        log_("custom-radio: live radio: %lld s passed, %d song(s) on (%lld ms)", asked / 1000, songs,
             (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    };

    while (!quit_) {
        if (stations_.empty()) { Sleep(200); continue; }

        if (!playing_ || GetTickCount64() - hb_ms_.load() > 300) {
            if (was_playing) { out.pause(); paused_since = std::chrono::steady_clock::now(); was_playing = false; }
            // Live streams can't really pause: drop the connection after 3 s and reconnect on resume.
            if (src && src_station >= 0 && !stations_[src_station].url.empty() &&
                std::chrono::steady_clock::now() - paused_since > std::chrono::seconds(3)) {
                src.reset();
                out.flush();
            }
            Sleep(30);
            continue;
        }

        const int gen = station_gen_.load();
        const int st = station_.load();
        if (reshuffle_req_.exchange(false)) reshuffle();
        if (!src || gen != src_gen || st != src_station) {
            const bool user_change = src && (gen != src_gen || st != src_station);
            src.reset();
            if (user_change) out.flush();
            const Station& s = stations_[st];
            if (s.url.empty()) {
                // "Previous": restart the current file if it has played > 3 s, else step back one.
                if (track_cmd_.exchange(0) == 2 && st == src_station) {
                    const bool restart = cur_rate_ && played > (uint64_t)cur_rate_ * 3;
                    order_pos = restart ? cur_pos : (cur_pos > 0 ? cur_pos - 1 : 0);
                }
                open_next_local();
            } else {
                src = open_stream(s.url, log_, &station_gen_, gen);
            }
            src_gen = gen;
            src_station = st;
            if (!src) {
                ++fail_streak;
                if (fail_streak == 1 || fail_streak % 10 == 0)
                    log_("custom-radio: station '%s' unavailable, retrying", narrow(s.name).c_str());
                for (int i = 0; i < 60 && !quit_ && station_gen_.load() == gen && station_.load() == st; ++i) Sleep(50);
                src_gen = -1;
                continue;
            }
            fail_streak = 0;
            if (!begin_source(s)) {
                Sleep(1000);
                continue;
            }
            // Live radio: tuning in for the first time joins a song already in progress.
            if (live_.load() && s.url.empty() && !live_joined) {
                live_joined = true;
                skip_ms_ = 0;   // nothing to catch up on yet
                const uint64_t len = src->length();
                if (len > 10) {
                    const uint64_t f = (uint64_t)(rng() % (len * 8 / 10));
                    if (src->seek(f)) {
                        played = f;
                        log_("custom-radio: live radio: joined at %llu s", (unsigned long long)(f / src->rate));
                    }
                }
            }
        }

        // Live radio: catch up on the time that passed while nobody was listening.
        if (live_.load() && src && stations_[src_station].url.empty()) {
            const long long skip = skip_ms_.exchange(0);
            if (skip > 0) catch_up(stations_[src_station], skip);
            if (!src) continue;
        }

        if (!was_playing) { out.resume(); was_playing = true; }

        size_t frames = 0;
        int16_t* buf = out.acquire(100, &frames);
        if (!buf) continue;
        size_t got = 0;
        while (got < frames) {
            const size_t r = src->read(buf + got * src->channels, frames - got);
            if (r == 0) break;
            got += r;
        }
        if (src->title_changed) {
            src->title_changed = false;
            log_("custom-radio: [%s] %s", narrow(stations_[src_station].name).c_str(), src->title.c_str());
            publish_title(src->title, src->song, src->artist);
        }
        if (got > 0) { out.submit(got, volume_.load()); played += got; }
        if (got < frames && station_gen_.load() == src_gen) {
            // Track finished (local) or stream dropped: open the next one.
            if (!stations_[src_station].url.empty()) {
                log_("custom-radio: stream ended, reconnecting");
                Sleep(500);
            }
            src.reset();
        }
    }
    src.reset();
    out.close();
    CoUninitialize();
}

} // namespace fm
