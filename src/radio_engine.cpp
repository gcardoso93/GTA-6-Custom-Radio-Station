// radio_engine.cpp  --  GTA6 Custom Radio: decoding + playback thread.
//
// PS5 -> PC changes: the PS5 build decoded in a separate payload and pushed PCM over UDP
// to a ShellUI audio stub. Here the plugin already lives in the game process, so it simply
// opens a waveOut device at the source's own sample rate (no resampler needed) and plays.
// Streams use WinHTTP, so both http:// and https:// station URLs work.

#include "radio_engine.hpp"
#include "tags.hpp"
#include "spotify.hpp"
#include "game_audio.hpp"
#include "spotify_capture.hpp"
#include "level.hpp"
#include "loudness.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <winhttp.h>
#include <objbase.h>

#include <algorithm>
#include <cmath>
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
    // Jump to a PCM frame (local files only). Length in frames, 0 = unknown.
    virtual bool seek(uint64_t) { return false; }
    virtual uint64_t length() { return 0; }
    // True while the sound hasn't started yet (a YouTube song downloading): don't wait in read().
    virtual bool waiting() { return false; }
    std::string level_key;      // for evening out loudness (level.hpp); empty = not leveled (streams)
    TrackTags tags;             // a file's tags (ReplayGain values)
    bool has_tags = false;
};

struct Mp3File : Source {
    drmp3 mp3{};
    bool ok = false;
    explicit Mp3File(const std::wstring& p)
    {
        ok = drmp3_init_file_w(&mp3, p.c_str(), nullptr) != 0;
        if (ok) { channels = mp3.channels; rate = mp3.sampleRate; }
    }
    ~Mp3File() override { if (ok) drmp3_uninit(&mp3); }
    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drmp3_read_pcm_frames_s16(&mp3, f, o) : 0; }
    std::vector<drmp3_seek_point> points;
    uint64_t len = 0;
    bool indexed = false;
    void index()
    {
        // Built on first seek: lets later jumps go straight to the right spot instead of decoding from the start.
        if (indexed || !ok) return;
        indexed = true;
        const drmp3_uint64 cur = mp3.currentPCMFrame;
        len = drmp3_get_pcm_frame_count(&mp3);
        points.resize(1024);
        drmp3_uint32 n = (drmp3_uint32)points.size();
        if (drmp3_calculate_seek_points(&mp3, &n, points.data())) {
            points.resize(n);
            drmp3_bind_seek_table(&mp3, n, points.data());
        }
        drmp3_seek_to_pcm_frame(&mp3, cur);
    }
    bool seek(uint64_t f) override { index(); return ok && drmp3_seek_to_pcm_frame(&mp3, f); }
    uint64_t length() override { index(); return len; }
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
    bool seek(uint64_t f) override { return fl && drflac_seek_to_pcm_frame(fl, f); }
    uint64_t length() override { return fl ? fl->totalPCMFrameCount : 0; }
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
    bool seek(uint64_t f) override { return ok && drwav_seek_to_pcm_frame(&wav, f); }
    uint64_t length() override { return ok ? wav.totalPCMFrameCount : 0; }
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
    bool seek(uint64_t f) override { return v && stb_vorbis_seek(v, (unsigned)f); }
    uint64_t length() override { return v ? stb_vorbis_stream_length_in_samples(v) : 0; }
    size_t read(int16_t* o, size_t f) override
    {
        if (!v) return 0;
        return (size_t)stb_vorbis_get_samples_short_interleaved(v, (int)channels, o, (int)(f * channels));
    }
};

// A YouTube song: ffmpeg decodes the cached file, or what yt-dlp downloads, to 48 kHz stereo.
struct YtSource : Source {
    PcmProcess proc;
    std::string id, input;
    bool is_page = false;
    double duration = 0;
    bool ok = false;
    uint64_t pos = 0;    // frames given out (or skipped) so far
    uint64_t skip = 0;   // frames still to skip (a jump ahead while the song downloads)
    YtSource(std::string vid, std::string in, bool page, double dur)
        : id(std::move(vid)), input(std::move(in)), is_page(page), duration(dur)
    {
        channels = 2;
        rate = 48000;
        ok = proc.start(input, 0, is_page);
    }
    size_t read(int16_t* o, size_t f) override
    {
        const size_t n = ok ? proc.read(o, f) : 0;
        pos += n;
        return n;
    }
    bool seek(uint64_t f) override
    {
        // Downloaded meanwhile: jump inside the file (at once).
        std::wstring cached;
        if (is_page && yt_cached(id, cached)) {
            input = narrow(cached);
            is_page = false;
        }
        // Still downloading: a jump ahead skips the sound as it arrives (much faster than starting
        // the download again). A jump back starts it again from there.
        if (is_page && f >= pos) {
            skip = f - pos;
            pos = f;
            return true;
        }
        skip = 0;
        ok = proc.start(input, (double)f / rate, is_page);
        pos = f;
        return ok;
    }
    uint64_t length() override { return (uint64_t)(duration * rate); }
    bool waiting() override
    {
        if (!ok) return false;
        if (skip) {
            if (!proc.discard(skip)) skip = 0;   // ended: read() says so
            return skip > 0;
        }
        return !proc.ready();
    }
};

std::unique_ptr<Source> open_youtube(const YtTrack& t)
{
    std::wstring cached;
    std::unique_ptr<YtSource> s;
    if (yt_cached(t.id, cached))
        s = std::make_unique<YtSource>(t.id, narrow(cached), false, t.duration);
    else   // not cached yet: yt-dlp downloads it while it plays (a few seconds before it starts)
        s = std::make_unique<YtSource>(t.id, "https://www.youtube.com/watch?v=" + t.id, true, t.duration);
    if (!s->ok) return nullptr;
    s->song = t.title;
    s->artist = t.artist;
    s->title = t.artist.empty() ? t.title : t.artist + " - " + t.title;
    s->title_changed = true;
    s->level_key = level_key_youtube(t.id);
    return s;
}

std::unique_ptr<Source> open_file(const std::wstring& path)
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
    s->level_key = level_key_file(path);
    s->tags = tags;
    s->has_tags = true;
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
        game_feed_flush();              // the game's copy too: play the new audio at once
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

    void submit(size_t frames, int volume, float extra = 1.0f, const SpatialParams& sp = {})
    {
        if (!cur_) return;
        // Perceptual curve: volume 0..100 -> gain 0..1 squared; extra is ramped across the buffer.
        const float g = (volume / 100.0f) * (volume / 100.0f);
        const size_t n = frames * ch_;
        const float from = last_extra_, step = frames ? (extra - from) / (float)frames : 0.f;
        auto gain_at = [&](size_t f) { return g * (from + step * (float)f); };
        if (ch_ == 2) {
            dsp_.prepare(rate_);
            dsp_.process(cur_->data.data(), frames, sp, gain_at);
        } else {
            for (size_t f = 0; f < frames; ++f)
                for (unsigned c = 0; c < ch_; ++c) cur_->data[f * ch_ + c] = (int16_t)(cur_->data[f * ch_ + c] * gain_at(f));
        }
        last_extra_ = extra;
        cur_->hdr.dwBufferLength = (DWORD)(n * 2);
        cur_->hdr.dwFlags &= ~WHDR_DONE;
        waveOutWrite(dev_, &cur_->hdr, sizeof(WAVEHDR));
        cur_ = nullptr;
    }

private:
    float last_extra_ = 1.0f;
    SpatialDsp dsp_;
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

// Evens out how loud songs are (level.hpp): the song's gain glides to its target (a measurement can
// arrive while it plays), and a limiter keeps a raised quiet song from clipping. Stereo 16-bit in place.
struct Leveler {
    bool on = false;
    float target = 1.0f, cur = 1.0f, lim = 1.0f;
    unsigned rate = 48000;
    void start(float db, unsigned r)
    {
        on = true;
        rate = r ? r : 48000;
        target = cur = std::pow(10.0f, db / 20.0f);
        lim = 1.0f;
    }
    void change(float db) { target = std::pow(10.0f, db / 20.0f); }
    void process(int16_t* b, size_t frames)
    {
        if (!on) return;
        const float glide = 1.0f - std::exp(-1.0f / (0.2f * rate));     // ~200 ms to a new gain
        const float release = 1.0f - std::exp(-1.0f / (0.25f * rate));  // limiter lets go in ~250 ms
        const float ceiling = 0.95f * 32767.0f;
        for (size_t f = 0; f < frames; ++f) {
            cur += (target - cur) * glide;
            const float l = b[f * 2] * cur, r = b[f * 2 + 1] * cur;
            const float pk = std::max(std::fabs(l), std::fabs(r));
            if (pk * lim > ceiling) lim = ceiling / pk;
            else lim += (1.0f - lim) * release;
            b[f * 2] = (int16_t)std::clamp(l * lim, -32768.0f, 32767.0f);
            b[f * 2 + 1] = (int16_t)std::clamp(r * lim, -32768.0f, 32767.0f);
        }
    }
};

} // namespace

bool level_measure_song(const std::string& key, double* lufs, double* peak, const std::atomic<bool>& stop)
{
    std::unique_ptr<Source> s;
    if (key.rfind("f:", 0) == 0) {
        s = open_file(widen(key.substr(2)));
    } else if (key.rfind("yt:", 0) == 0) {
        std::wstring path;
        const std::string id = key.substr(3);
        if (!yt_cached(id, path)) return false;
        auto y = std::make_unique<YtSource>(id, narrow(path), false, 0.0);
        if (!y->ok) return false;
        s = std::move(y);
    }
    if (!s || !s->rate || !s->channels) return false;
    LoudnessMeter m;
    m.reset(s->rate, s->channels);
    std::vector<int16_t> buf(4096 * 2);
    for (;;) {
        if (stop) return false;
        const size_t n = s->read(buf.data(), 4096);
        if (!n) break;
        m.add(buf.data(), n);
    }
    if (m.seconds() < 1.0) return false;
    *lufs = m.integrated();
    *peak = m.peak();
    return true;
}

// ------------------------------------------------------------------------------------------
// RadioEngine
// ------------------------------------------------------------------------------------------
void RadioEngine::start(LogFn log, std::vector<Station> stations, std::vector<std::wstring> local_files,
                        bool shuffle, int volume, int start_station)
{
    log_ = log;
    stations_ = std::move(stations);
    files_ = std::move(local_files);
    for (Station& s : stations_)   // local stations without their own folder play the main music folder
        if (s.url.empty() && !s.youtube && s.media == 0 && s.files.empty()) s.files = files_;
    shuffle_ = shuffle;
    volume_ = std::clamp(volume, 0, 100);
    if (start_station < 0 || start_station >= (int)stations_.size()) start_station = 0;
    station_ = start_station;
    {
        std::lock_guard<std::mutex> lk(yt_mu_);
        yt_.assign(stations_.size(), {});
        yt_state_.assign(stations_.size(), 0);
    }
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

void RadioEngine::select_station(int i)
{
    if (i < 0 || i >= (int)stations_.size() || i == station_.load()) return;
    station_ = i;
    station_gen_++;
}

void RadioEngine::prev_station()
{
    if (stations_.empty()) return;
    const int n = (int)stations_.size();
    station_ = (station_.load() + n - 1) % n;
    station_gen_++;
}

void RadioEngine::set_shuffle(bool on)
{
    shuffle_ = on;
    reshuffle_req_ = true;
    if (is_spotify(station_.load())) spotify_set_shuffle(on);
}

void RadioEngine::next_track()
{
    if (is_spotify(station_.load())) { spotify_next(); return; }
    if (is_stream(station_.load())) { next_station(); return; }
    track_cmd_ = 0;
    station_gen_++;
}

void RadioEngine::prev_track()
{
    if (is_spotify(station_.load())) { spotify_prev(); return; }
    if (is_stream(station_.load())) { prev_station(); return; }
    track_cmd_ = 2;
    station_gen_++;
}

void RadioEngine::heartbeat() { hb_ms_ = GetTickCount64(); }

void RadioEngine::set_tracks(int station, std::vector<YtTrack> tracks)
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    if (station < 0 || station >= (int)yt_.size()) return;
    yt_state_[station] = tracks.empty() ? 2 : 1;
    // Download one song now, so the station has one ready to start at once the first time too.
    if (!tracks.empty()) yt_prefetch({tracks[shuffle_ ? (size_t)(GetTickCount64() % tracks.size()) : 0].id});
    std::vector<std::string> ids;
    for (const YtTrack& t : tracks) ids.push_back(t.id);
    level_note_youtube(ids);
    yt_[station] = std::move(tracks);
    reshuffle_req_ = true;
}

void RadioEngine::seek_by(int ms)
{
    if (is_spotify(station_.load())) spotify_seek_by(ms);
    else seek_ms_ += ms;
}


void RadioEngine::change_volume(int d) { volume_ = std::clamp(volume_.load() + d, 0, 100); }

std::wstring RadioEngine::station_name(int i) const
{
    return (i >= 0 && i < (int)stations_.size()) ? stations_[i].name : L"";
}

void RadioEngine::publish_title(const std::string& text, const std::string& song, const std::string& artist, int station)
{
    std::lock_guard<std::mutex> lk(title_mx_);
    if (text == np_.text && song == np_.title && artist == np_.artist && station == np_.station) return;
    np_.station = station;
    // Streams only send one line ("Artist - Title" usually): it becomes the title.
    np_.text = text;
    np_.title = song.empty() ? text : song;
    np_.artist = artist;
    title_seq_++;
}

NowPlaying RadioEngine::now_playing() const
{
    NowPlaying n;
    {
        std::lock_guard<std::mutex> lk(title_mx_);
        n = np_;
    }
    if (const unsigned r = np_rate_.load()) {
        // ~300 ms of audio is queued in the device ahead of what is heard.
        n.pos_s = std::max(0.0, (double)np_pos_.load() / r - 0.3);
        n.len_s = (double)np_len_.load() / r;
    }
    return n;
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
    int order_station = -1;
    auto track_count = [&](int st) -> size_t {
        if (st < 0 || st >= (int)stations_.size()) return 0;
        if (!stations_[st].youtube) return stations_[st].files.size();
        std::lock_guard<std::mutex> lk(yt_mu_);
        return yt_[st].size();
    };
    auto reshuffle = [&] {
        order_station = station_.load();
        order.resize(track_count(order_station));
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        if (shuffle_) std::shuffle(order.begin(), order.end(), rng);
        order_pos = 0;
        // A YouTube station starts on a song that is already downloaded, if there is one, so it
        // plays at once (the rest download while it plays).
        if (shuffle_ && order_station >= 0 && order_station < (int)stations_.size() && stations_[order_station].youtube) {
            std::lock_guard<std::mutex> lk(yt_mu_);
            const std::vector<YtTrack>& tr = yt_[order_station];
            std::wstring path;
            for (size_t k = 0; k < order.size() && k < 2000; ++k)
                if (order[k] < tr.size() && yt_cached(tr[order[k]].id, path)) {
                    std::swap(order[0], order[k]);
                    break;
                }
        }
    };
    reshuffle();
    // Each station keeps its play order and the song it was on, so switching stations and back
    // carries on where it left off (no new shuffle).
    struct Saved { std::vector<size_t> order; size_t cur_pos = 0; uint64_t played = 0; bool valid = false; };
    std::vector<Saved> saved(stations_.size());
    auto remember = [&] {   // the station being left: its order and the song now playing
        if (order_station < 0 || order_station >= (int)saved.size()) return;
        Saved& sv = saved[order_station];
        sv.valid = src && src_station == order_station && !order.empty();
        sv.order = order;
        sv.cur_pos = cur_pos;
        sv.played = sv.valid ? played : 0;
    };

    auto paused_since = std::chrono::steady_clock::now();
    bool was_playing = false;
    int fail_streak = 0;
    int yt_fails = 0;   // YouTube songs in a row that gave no sound

    unsigned spot_song = 0;
    int spot_media = 0;
    Leveler lev;
    bool lev_known = true;                // the playing song's gain is known (or it isn't leveled)
    unsigned long long lev_poll = 0;
    while (!quit_) {
        if (stations_.empty()) { Sleep(200); continue; }

        // Spotify plays its own audio: the engine only steers it and reports its song.
        const int cur_st = station_.load();
        const bool spot = is_spotify(cur_st);
        const int media = spot ? stations_[cur_st].media : 0;
        spotify_set_active(media);
        if (media != spot_media) { spot_media = media; spot_song = 0; }   // coming back shows its song again
        if (!spot) spotcap_set(false, 0.0f);
        if (spot) {
            if (src) {
                remember();
                order_station = cur_st;
                src.reset(); out.flush(); src_gen = -1; src_station = -1;
            }
            if (was_playing) { out.pause(); was_playing = false; }
            spotify_set_playing(playing_ && GetTickCount64() - hb_ms_.load() <= 300);
            const float v = volume_.load() / 100.0f;
            // Through the game: Spotify's sound is recorded and fed to Custom like local music, and the app
            // itself is turned down so it isn't heard directly. If recording doesn't work, it plays directly.
            const bool feed = game_feed_.load() && media == 1;   // only the Spotify app can be recorded
            spotcap_set(feed, v * v);
            spotify_set_volume(feed && !spotcap_failed() ? kSpotifyQuietVolume : v * v * gain_.load());
            const SpotifyState sp = spotify_state();
            const char* app = media == 2 ? "Apple Music" : "Spotify";
            if (sp.target != media) {
                // The controller hasn't switched over yet: don't show the last app's song.
                np_len_ = 0; np_pos_ = 0; seek_ms_ = 0;
                Sleep(50);
                continue;
            }
            if (!sp.found && spot_song != ~0u) {
                spot_song = ~0u;
                publish_title(app, app, std::string("Open ") + app + " to play", cur_st);
            }
            if (sp.found && sp.song_id != spot_song) {
                spot_song = sp.song_id;
                if (sp.title.empty()) {
                    log_("custom-radio: [%s] nothing loaded in the player yet", app);
                    publish_title(app, app, std::string("Play a song in ") + app, cur_st);
                } else {
                    const std::string text = sp.artist.empty() ? sp.title : sp.artist + " - " + sp.title;
                    log_("custom-radio: [%s] %s", app, text.c_str());
                    publish_title(text, sp.title, sp.artist, cur_st);
                }
            }
            np_rate_ = 1000;
            np_len_ = (unsigned long long)(sp.len_s * 1000);
            np_pos_ = (unsigned long long)(sp.pos_s * 1000) + 300;   // now_playing() takes the output delay off
            seek_ms_ = 0;
            Sleep(50);
            continue;
        }

        if (!playing_ || GetTickCount64() - hb_ms_.load() > 300) {
            if (was_playing) { out.pause(); paused_since = std::chrono::steady_clock::now(); was_playing = false; }
            // Live streams can't really pause: drop the connection after 3 s and reconnect on resume.
            if (src && is_stream(src_station) &&
                std::chrono::steady_clock::now() - paused_since > std::chrono::seconds(3)) {
                src.reset();
                out.flush();
            }
            Sleep(30);
            continue;
        }

        const int gen = station_gen_.load();
        const int st = station_.load();
        uint64_t resume_at = 0;
        const bool reshuffle_now = reshuffle_req_.exchange(false);
        if (st != order_station) {
            remember();
            Saved& nv = saved[st];
            if (!reshuffle_now && nv.valid && nv.order.size() == track_count(st) && nv.cur_pos < nv.order.size()) {
                order = nv.order;
                order_station = st;
                cur_pos = order_pos = nv.cur_pos;
                resume_at = nv.played;
                nv.valid = false;
            } else {
                reshuffle();
            }
        } else if (reshuffle_now) {
            reshuffle();
        }
        if (!src || gen != src_gen || st != src_station) {
            const bool user_change = src && (gen != src_gen || st != src_station);
            src.reset();
            if (user_change) out.flush();
            const Station& s = stations_[st];
            if (s.youtube) {
                int state;
                {
                    std::lock_guard<std::mutex> lk(yt_mu_);
                    state = yt_state_[st];
                }
                if (state != 1) {   // still loading the playlist (or it failed): wait, don't spin
                    for (int i = 0; i < 20 && !quit_ && station_gen_.load() == gen && station_.load() == st; ++i) Sleep(50);
                    src_gen = -1;
                    continue;
                }
                if (track_cmd_.exchange(0) == 2 && st == src_station) {
                    const bool restart = cur_rate_ && played > (uint64_t)cur_rate_ * 3;
                    order_pos = restart ? cur_pos : (cur_pos > 0 ? cur_pos - 1 : 0);
                }
                for (size_t tries = 0; tries < std::min<size_t>(order.size(), 5) && !src && !quit_; ++tries) {
                    if (order_pos >= order.size()) reshuffle();
                    if (order.empty()) break;
                    cur_pos = order_pos;
                    YtTrack t, next;
                    bool stale = false;   // the list changed under the play order
                    {
                        std::lock_guard<std::mutex> lk(yt_mu_);
                        if (order[order_pos] >= yt_[st].size()) {
                            stale = true;
                        } else {
                            t = yt_[st][order[order_pos]];
                            if (order_pos + 1 < order.size() && order[order_pos + 1] < yt_[st].size())
                                next = yt_[st][order[order_pos + 1]];
                        }
                    }
                    if (stale) { reshuffle(); continue; }   // reshuffle() takes yt_mu_ itself
                    ++order_pos;
                    yt_prefetch({t.id, next.id});
                    src = open_youtube(t);
                    if (!src) { log_("custom-radio: skipped %s (couldn't play it)", t.title.c_str()); continue; }
                    np_len_ = src->length();
                    np_rate_ = src->rate;
                    np_pos_ = 0;
                }
            } else if (s.url.empty()) {
                // "Previous": restart the current file if it has played > 3 s, else step back one.
                if (track_cmd_.exchange(0) == 2 && st == src_station) {
                    const bool restart = cur_rate_ && played > (uint64_t)cur_rate_ * 3;
                    order_pos = restart ? cur_pos : (cur_pos > 0 ? cur_pos - 1 : 0);
                }
                // Local music: next file in the play order; skip unreadable files.
                const std::vector<std::wstring>& lf = s.files;
                for (size_t tries = 0; tries < lf.size() && !src; ++tries) {
                    if (order_pos >= order.size()) reshuffle();
                    if (order_pos >= order.size() || order[order_pos] >= lf.size()) break;
                    cur_pos = order_pos;
                    const std::wstring& f = lf[order[order_pos++]];
                    src = open_file(f);
                    if (!src) { log_("custom-radio: skipped unreadable file %s", narrow(f).c_str()); continue; }
                    np_len_ = src->length();
                    np_rate_ = src->rate;
                    np_pos_ = 0;
                }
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
            played = 0;
            cur_rate_ = src->rate;
            // Back on a local or YouTube station: the same song, from where it was left.
            // YouTube songs too: by then the song is usually cached, so the jump is instant.
            if (resume_at && (s.youtube || (s.url.empty() && s.media == 0)) && src->seek(resume_at)) {
                played = resume_at;
                np_pos_ = resume_at;
                const unsigned p = src->rate ? (unsigned)(resume_at / src->rate) : 0;
                log_("custom-radio: [%s] resumed at %u:%02u", narrow(s.name).c_str(), p / 60, p % 60);
            }
            lev.on = false;
            lev_known = true;
            if (level_on() && !src->level_key.empty()) {
                float db = 0.0f;
                std::string why;
                lev_known = level_gain(src->level_key, src->has_tags ? &src->tags : nullptr, &db, &why);
                lev.start(lev_known ? db : 0.0f, src->rate);
                lev_poll = GetTickCount64();
                if (lev_known) log_("level: %s: %s, gain %+.1f dB", src->title.c_str(), why.c_str(), db);
                else log_("level: %s: %s", src->title.c_str(), why.c_str());
            }
            log_("custom-radio: [%s] %s", narrow(s.name).c_str(), src->title.c_str());
            src->title_changed = false;
            publish_title(src->title, src->song, src->artist, src_station);
            if (!out.matches(2, src->rate) && !out.open(2, src->rate)) {
                log_("custom-radio: could not open audio output (%u Hz, %u ch)", src->rate, src->channels);
                src.reset();
                Sleep(1000);
                continue;
            }
        }

        // A YouTube song still starting: check again shortly, so switching station still works at once.
        if (src->waiting()) {
            Sleep(20);
            continue;
        }

        if (!was_playing) { out.resume(); was_playing = true; }

        // Scrubbing: move through the current song (local files).
        if (const int ms = seek_ms_.exchange(0); ms != 0 && !is_stream(src_station) && src->rate) {
            const int64_t step = (int64_t)ms * src->rate / 1000;
            const int64_t target = std::max<int64_t>(0, (int64_t)played + step);
            const uint64_t len = src->length();
            if (len && (uint64_t)target >= len) {
                src.reset();            // past the end: next song
                out.flush();
                continue;
            }
            if (src->seek((uint64_t)target)) {
                out.flush();
                played = (uint64_t)target;
                np_pos_ = played;
                const unsigned pos = (unsigned)(played / src->rate), tot = (unsigned)(len / src->rate);
                log_("custom-radio: %s to %u:%02u / %u:%02u", ms > 0 ? "forward" : "back", pos / 60, pos % 60, tot / 60,
                     tot % 60);
            }
        }

        size_t frames = 0;
        int16_t* buf = out.acquire(100, &frames);
        if (!buf) continue;
        size_t got = 0;
        while (got < frames) {
            const size_t r = src->read(buf + got * src->channels, frames - got);
            if (r == 0) break;
            got += r;
        }
        // The device is always stereo (so the sound can be placed left/right): widen a mono source.
        if (src->channels == 1)
            for (size_t f = got; f-- > 0;) buf[f * 2] = buf[f * 2 + 1] = buf[f];
        // Loudness: a measurement that arrives while the song plays glides in.
        if (!lev_known && GetTickCount64() - lev_poll > 500) {
            lev_poll = GetTickCount64();
            float db = 0.0f;
            std::string why;
            if (level_gain(src->level_key, src->has_tags ? &src->tags : nullptr, &db, &why)) {
                lev_known = true;
                lev.change(db);
                log_("level: %s: %s, gain now %+.1f dB", src->title.c_str(), why.c_str(), db);
            }
        }
        lev.process(buf, got);
        if (src->title_changed) {
            src->title_changed = false;
            log_("custom-radio: [%s] %s", narrow(stations_[src_station].name).c_str(), src->title.c_str());
            publish_title(src->title, src->song, src->artist, src_station);
        }
        if (got > 0) {
            if (game_feed_.load()) {
                const float v = volume_.load() / 100.0f;
                game_feed_push(buf, got, src->rate, v * v);
                out.submit(got, 0, 0.0f);   // silent: the output only keeps time
            } else {
                out.submit(got, volume_.load(), gain_.load(), spatial());
            }
            played += got;
            np_pos_ = played;
        }
        if (got < frames && station_gen_.load() == src_gen) {
            // A YouTube song that gave no sound at all: say so, and don't race through the playlist.
            if (stations_[src_station].youtube && played == 0) {
                log_("custom-radio: [%s] %s didn't play (YouTube refused it, or it's unavailable)",
                     narrow(stations_[src_station].name).c_str(), src->title.c_str());
                if (++yt_fails % 5 == 0) {
                    log_("custom-radio: %d YouTube songs in a row didn't play; waiting 10 s", yt_fails);
                    for (int i = 0; i < 200 && !quit_ && station_gen_.load() == src_gen && station_.load() == src_station; ++i)
                        Sleep(50);
                }
            } else if (played > 0) {
                yt_fails = 0;
            }
            // Track finished (local) or stream dropped: open the next one.
            if (is_stream(src_station)) {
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
