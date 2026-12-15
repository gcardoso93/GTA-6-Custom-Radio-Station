// research_xaudio.cpp  --  research build: records what Windows plays (loopback of the default output, like
// OBS or Audacity's "what you hear"), and saves the seconds around each change of Custom's hidden song as
// research-loopback-N.wav. Nothing in the game is hooked: the game's own sound path (XAudio2 voices, or
// Windows spatial audio) didn't show up in the earlier hooks, but everything that reaches the speakers is
// here. The research clock time of the first sample of each file is in research.txt.
#include "research.hpp"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fm {
namespace {

constexpr unsigned kRate = 48000;
constexpr size_t kRingFrames = kRate * 40;     // the last 40 s, stereo float
std::vector<float> g_ring;                     // under g_mu
uint64_t g_frames = 0;                         // frames written so far
struct Stamp { uint64_t frame, us; };          // a captured packet: its first frame and its time
std::vector<Stamp> g_stamps;                   // the last few thousand, under g_mu
std::mutex g_mu;
std::thread g_thread;
std::atomic<bool> g_stop{false}, g_on{false};
unsigned g_rate = 0;

struct Cap { uint64_t from = 0, to = 0; int n = 0; };
Cap g_cap;                                      // under g_mu
int g_caps = 0;
constexpr int kMaxCaps = 60;
constexpr uint64_t kSide = 5000000;             // 5 s each side of a song change

uint64_t qpc_100ns()
{
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)(t.QuadPart * (10000000.0 / f.QuadPart));
}

void capture_loop()
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* ac = nullptr;
    IAudioCaptureClient* cc = nullptr;
    WAVEFORMATEX* mix = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en);
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac);
    if (SUCCEEDED(hr)) hr = ac->GetMixFormat(&mix);
    bool is_float = false;
    if (SUCCEEDED(hr)) {
        is_float = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                   (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                    reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->SubFormat.Data1 == 3 && mix->wBitsPerSample == 32);
        if (!is_float || mix->nChannels < 1) hr = E_FAIL;
    }
    if (SUCCEEDED(hr)) hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, mix, nullptr);
    if (SUCCEEDED(hr)) hr = ac->GetService(__uuidof(IAudioCaptureClient), (void**)&cc);
    if (SUCCEEDED(hr)) hr = ac->Start();
    if (FAILED(hr)) {
        rlog("loopback: could not record what Windows plays (%08lX%s); not recorded", (unsigned long)hr,
             mix && !is_float ? ", the output isn't 32-bit float" : "");
    } else {
        g_rate = mix->nSamplesPerSec;
        const unsigned ch = mix->nChannels;
        rlog("loopback: recording what Windows plays: %u ch, %lu Hz (the first two channels are kept)", ch, mix->nSamplesPerSec);
        g_on = true;
        long discont = 0;
        while (!g_stop.load()) {
            Sleep(5);
            UINT32 n = 0;
            while (SUCCEEDED(cc->GetNextPacketSize(&n)) && n) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 devpos = 0, qpcpos = 0;
                if (FAILED(cc->GetBuffer(&data, &frames, &flags, &devpos, &qpcpos))) break;
                // The packet's time on the research clock: now, minus how long ago its first frame was taken.
                const uint64_t now100 = qpc_100ns();
                const uint64_t ago_us = qpcpos && now100 > qpcpos ? (now100 - qpcpos) / 10 : 0;
                const uint64_t ru = research_us();
                const uint64_t at = ru > ago_us ? ru - ago_us : 0;
                if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) ++discont;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    g_stamps.push_back({g_frames, at});
                    if (g_stamps.size() > 20000) g_stamps.erase(g_stamps.begin(), g_stamps.begin() + 10000);
                    const float* f = reinterpret_cast<const float*>(data);
                    for (UINT32 i = 0; i < frames; ++i) {
                        const size_t k = (size_t)(g_frames % kRingFrames) * 2;
                        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) { g_ring[k] = 0; g_ring[k + 1] = 0; }
                        else { g_ring[k] = f[i * ch]; g_ring[k + 1] = ch > 1 ? f[i * ch + 1] : f[i * ch]; }
                        ++g_frames;
                    }
                }
                cc->ReleaseBuffer(frames);
            }
        }
        ac->Stop();
        rlog("loopback: stopped (%ld discontinuities while recording)", discont);
    }
    if (cc) cc->Release();
    if (ac) ac->Release();
    if (mix) CoTaskMemFree(mix);
    if (dev) dev->Release();
    if (en) en->Release();
    if (SUCCEEDED(co)) CoUninitialize();
}

// The frame recorded at research time `us` (from the packet stamps), or false if none is kept.
bool frame_at(uint64_t us, uint64_t* frame)
{
    if (g_stamps.empty()) return false;
    const Stamp* best = &g_stamps.front();
    for (const auto& s : g_stamps) {
        if (s.us > us) break;
        best = &s;
    }
    const double rate = g_rate ? g_rate : kRate;
    const int64_t f = (int64_t)best->frame + (int64_t)(((double)us - (double)best->us) * rate / 1e6);
    *frame = f < 0 ? 0 : (uint64_t)f;
    return true;
}

void write_wav(const std::wstring& path, const std::vector<float>& s, unsigned rate)
{
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    const uint32_t data = (uint32_t)(s.size() * 4), riff = 36 + data, fmt = 16, byte_rate = rate * 8;
    const uint16_t tag = 3, ch = 2, align = 8, bits = 32;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmt, 4, 1, f);
    fwrite(&tag, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f);
    fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    fwrite(s.data(), 4, s.size(), f);
    fclose(f);
}

} // namespace

void research_xaudio_start()
{
    g_ring.assign(kRingFrames * 2, 0.0f);
    g_stop = false;
    g_thread = std::thread(capture_loop);
}

void research_xaudio_stop()
{
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
}

void research_xaudio_mark(uint64_t now)
{
    if (!g_on.load()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_cap.n) { g_cap.to = (std::min)((std::max)(g_cap.to, now + kSide), g_cap.from + 4 * kSide); return; }
    if (g_caps >= kMaxCaps) return;
    g_cap = {now > kSide ? now - kSide : 0, now + kSide, ++g_caps};
}

void research_xaudio_flush(bool final)
{
    std::vector<float> out;
    Cap c;
    uint64_t f0 = 0;
    const unsigned rate = g_rate ? g_rate : kRate;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        // Written half a second after the window ends, so the sound played by then is in the ring.
        if (!g_cap.n || (!final && research_us() < g_cap.to + 500000)) return;
        c = g_cap;
        g_cap = {};
        uint64_t f1 = 0;
        const uint64_t oldest = g_frames > kRingFrames ? g_frames - kRingFrames : 0;
        if (!frame_at(c.from, &f0) || !frame_at(c.to, &f1)) return;
        if (f0 < oldest) f0 = oldest;
        if (f1 > g_frames) f1 = g_frames;
        out.reserve((size_t)(f1 > f0 ? f1 - f0 : 0) * 2);
        for (uint64_t i = f0; i < f1; ++i) {
            const size_t k = (size_t)(i % kRingFrames) * 2;
            out.push_back(g_ring[k]);
            out.push_back(g_ring[k + 1]);
        }
        // The research time of the file's first frame, from the nearest packet stamp at or before it.
        for (const auto& s : g_stamps) {
            if (s.frame > f0) break;
            c.from = s.us + (uint64_t)((f0 - s.frame) * 1e6 / rate);
        }
    }
    wchar_t name[64];
    swprintf(name, 64, L"\\research-loopback-%d.wav", c.n);
    write_wav(research_dir() + name, out, rate);
    rlog("loopback: research-loopback-%d.wav saved: %.2f s of what Windows played, first sample at %.3f s (research clock)",
         c.n, out.size() / 2.0 / rate, c.from / 1e6);
}

} // namespace fm
