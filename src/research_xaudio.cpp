// research_xaudio.cpp  --  research build: what the game hands to XAudio2 (the sound you actually hear).
// The decoder trace (game_audio.cpp) shows when a song's packets are decoded; this shows when the sound is
// queued for playback, on which voice, at what volume, and keeps the sound itself for a few seconds around
// each change of Custom's hidden song (research-xaudio-N.bin). Every source voice in the process shares
// xaudio2_9.dll's vtable, so a few vtable entries are wrapped: Start, Stop, SubmitSourceBuffer,
// FlushSourceBuffers, SetVolume, DestroyVoice, and IXAudio2::CreateSourceVoice.
#include "research.hpp"

#include <windows.h>
#include <xaudio2.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fm {
namespace {

using CreateFn = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
using CreateVerFn = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR, DWORD);
using StartFn = HRESULT(STDMETHODCALLTYPE*)(IXAudio2SourceVoice*, UINT32, UINT32);
using SubmitFn = HRESULT(STDMETHODCALLTYPE*)(IXAudio2SourceVoice*, const XAUDIO2_BUFFER*, const XAUDIO2_BUFFER_WMA*);
using FlushFn = HRESULT(STDMETHODCALLTYPE*)(IXAudio2SourceVoice*);
using VolFn = HRESULT(STDMETHODCALLTYPE*)(IXAudio2SourceVoice*, float, UINT32);
using DestroyFn = void(STDMETHODCALLTYPE*)(IXAudio2SourceVoice*);
using DetailsFn = void(STDMETHODCALLTYPE*)(IXAudio2SourceVoice*, XAUDIO2_VOICE_DETAILS*);
using CreateVoiceFn = HRESULT(STDMETHODCALLTYPE*)(IXAudio2*, IXAudio2SourceVoice**, const WAVEFORMATEX*, UINT32, float,
                                                  IXAudio2VoiceCallback*, const XAUDIO2_VOICE_SENDS*,
                                                  const XAUDIO2_EFFECT_CHAIN*);

// Source voice vtable (IXAudio2Voice first): 0 GetVoiceDetails, 12 SetVolume, 18 DestroyVoice, 19 Start,
// 20 Stop, 21 SubmitSourceBuffer, 22 FlushSourceBuffers. IXAudio2: 5 CreateSourceVoice.
constexpr int kDetails = 0, kSetVolume = 12, kDestroy = 18, kStart = 19, kStop = 20, kSubmit = 21, kFlush = 22;
constexpr int kCreateVoice = 5;

void** g_vt = nullptr;      // source voice vtable
void** g_xvt = nullptr;     // IXAudio2 vtable
StartFn o_start = nullptr, o_stop = nullptr;   // Stop has Start's signature
SubmitFn o_submit = nullptr;
FlushFn o_flush = nullptr;
VolFn o_vol = nullptr;
DestroyFn o_destroy = nullptr;
DetailsFn o_details = nullptr;
CreateVoiceFn o_create = nullptr;
std::atomic<bool> g_on{false};

enum : uint32_t { kEvSubmit = 1, kEvStart = 2, kEvStop = 3, kEvFlush = 4, kEvVolume = 5, kEvDestroy = 6, kEvCreate = 7,
                  kEvWasapi = 8, kEvWStart = 9, kEvWStop = 10 };
struct XEv {
    uint64_t us, voice;
    uint32_t kind, bytes, tid, flags;
    float value;
    uint32_t data_len;     // bytes kept in the data ring (0: none)
    uint64_t data_at;      // position in the data ring (total bytes written before it)
};
struct Voice {
    uint32_t tag = 0, ch = 0, rate = 0, bits = 0;   // from CreateSourceVoice (0: created before the hook)
    uint32_t dch = 0, drate = 0;                    // from GetVoiceDetails
    uint64_t submits = 0, bytes = 0, last_submits = 0;
    float volume = -1.0f;
    int vol_notes = 0;
};
std::mutex g_mu;
constexpr size_t kEvRing = 1u << 18;
std::vector<XEv> g_ev;
uint64_t g_ev_n = 0;
constexpr size_t kDataRing = 96u << 20;      // 96 MB of the most recent sound
std::vector<uint8_t> g_data;
uint64_t g_data_n = 0;
std::unordered_map<uint64_t, Voice> g_voices;
struct Cap { uint64_t from = 0, to = 0; int n = 0; };
Cap g_cap;
int g_caps = 0;
constexpr int kMaxCaps = 20;
constexpr uint64_t kSide = 5000000;           // 5 s each side of a song change
std::atomic<int> g_notes{400};

// Copies into the ring; false if the game's buffer could not be read. (No C++ objects here: __try.)
bool ring_copy(uint8_t* ring, size_t ring_size, uint64_t at, const void* data, size_t bytes)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t off = (size_t)(at % ring_size), left = bytes;
    __try {
        while (left) {
            const size_t n = left < ring_size - off ? left : ring_size - off;
            memcpy(ring + off, p, n);
            p += n; left -= n; off = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

void push(uint32_t kind, IXAudio2SourceVoice* v, uint32_t bytes, uint32_t flags, float value, const void* data)
{
    XEv e{research_us(), (uint64_t)(uintptr_t)v, kind, bytes, (uint32_t)GetCurrentThreadId(), flags, value, 0, 0};
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_ev.empty()) { g_ev.resize(kEvRing); g_data.resize(kDataRing); }
    if (data && bytes && bytes <= (1u << 20)) {
        e.data_at = g_data_n;
        e.data_len = bytes;
        if (!ring_copy(g_data.data(), kDataRing, g_data_n, data, bytes)) e.data_len = 0;
        g_data_n += bytes;
    }
    g_ev[g_ev_n++ % kEvRing] = e;
}

Voice& voice(IXAudio2SourceVoice* v)
{
    Voice& x = g_voices[(uint64_t)(uintptr_t)v];
    if (!x.drate && o_details) {
        XAUDIO2_VOICE_DETAILS d{};
        o_details(v, &d);
        x.dch = d.InputChannels;
        x.drate = d.InputSampleRate;
        if (!x.drate) x.drate = 1;
    }
    return x;
}

HRESULT STDMETHODCALLTYPE h_submit(IXAudio2SourceVoice* v, const XAUDIO2_BUFFER* b, const XAUDIO2_BUFFER_WMA* w)
{
    if (g_on.load() && b) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            Voice& x = voice(v);
            ++x.submits;
            x.bytes += b->AudioBytes;
        }
        push(kEvSubmit, v, b->AudioBytes, b->Flags, (float)b->PlayLength, b->pAudioData);
    }
    return o_submit(v, b, w);
}

void note(const char* what, IXAudio2SourceVoice* v, float value)
{
    if (g_notes.fetch_sub(1) > 0)
        rlog("xaudio: %s voice %p (%g); from %s", what, (void*)v, value, research_stack(3).c_str());
}

HRESULT STDMETHODCALLTYPE h_start(IXAudio2SourceVoice* v, UINT32 f, UINT32 op)
{
    if (g_on.load()) { push(kEvStart, v, 0, f, (float)op, nullptr); note("start", v, (float)op); }
    return o_start(v, f, op);
}
HRESULT STDMETHODCALLTYPE h_stop(IXAudio2SourceVoice* v, UINT32 f, UINT32 op)
{
    if (g_on.load()) { push(kEvStop, v, 0, f, (float)op, nullptr); note("stop", v, (float)f); }
    return o_stop(v, f, op);
}
HRESULT STDMETHODCALLTYPE h_flush(IXAudio2SourceVoice* v)
{
    if (g_on.load()) { push(kEvFlush, v, 0, 0, 0, nullptr); note("flush", v, 0); }
    return o_flush(v);
}
HRESULT STDMETHODCALLTYPE h_vol(IXAudio2SourceVoice* v, float vol, UINT32 op)
{
    if (g_on.load()) {
        bool changed;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            Voice& x = voice(v);
            changed = std::fabs(x.volume - vol) > 0.001f;
            x.volume = vol;
        }
        if (changed) push(kEvVolume, v, 0, op, vol, nullptr);
    }
    return o_vol(v, vol, op);
}
void STDMETHODCALLTYPE h_destroy(IXAudio2SourceVoice* v)
{
    if (g_on.load()) { push(kEvDestroy, v, 0, 0, 0, nullptr); note("destroy", v, 0); }
    o_destroy(v);
}
HRESULT STDMETHODCALLTYPE h_create(IXAudio2* x, IXAudio2SourceVoice** pv, const WAVEFORMATEX* f, UINT32 flags, float ratio,
                                   IXAudio2VoiceCallback* cb, const XAUDIO2_VOICE_SENDS* sends, const XAUDIO2_EFFECT_CHAIN* fx)
{
    const HRESULT hr = o_create(x, pv, f, flags, ratio, cb, sends, fx);
    if (g_on.load() && SUCCEEDED(hr) && pv && *pv && f) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            Voice& v = g_voices[(uint64_t)(uintptr_t)*pv];
            v.tag = f->wFormatTag;
            v.ch = f->nChannels;
            v.rate = f->nSamplesPerSec;
            v.bits = f->wBitsPerSample;
        }
        push(kEvCreate, *pv, 0, flags, ratio, nullptr);
        if (g_notes.fetch_sub(1) > 0)
            rlog("xaudio: new voice %p: format %u, %u ch, %lu Hz, %u bits, flags %X, callback %p; from %s", (void*)*pv,
                 f->wFormatTag, f->nChannels, f->nSamplesPerSec, f->wBitsPerSample, flags, (void*)cb, research_stack(2).c_str());
    }
    return hr;
}

bool set_entry(void** vt, int i, void* fn, void** old)
{
    DWORD prot = 0;
    if (!VirtualProtect(&vt[i], sizeof(void*), PAGE_READWRITE, &prot)) return false;
    *old = InterlockedExchangePointer(&vt[i], fn);
    DWORD ignored;
    VirtualProtect(&vt[i], sizeof(void*), prot, &ignored);
    return true;
}

// ---- WASAPI: the sound the game (or its runner) hands to Windows, after all mixing ----
// IAudioRenderClient: 3 GetBuffer, 4 ReleaseBuffer. IAudioClient: 3 Initialize, 10 Start, 11 Stop, 14 GetService.
using GetBufFn = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, BYTE**);
using RelBufFn = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, DWORD);
using InitFn = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME,
                                           const WAVEFORMATEX*, LPCGUID);
using ClientFn = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
using ServiceFn = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, REFIID, void**);
void** g_rvt = nullptr;   // render client vtable
void** g_cvt = nullptr;   // audio client vtable
GetBufFn o_getbuf = nullptr;
RelBufFn o_relbuf = nullptr;
InitFn o_init = nullptr;
ClientFn o_cstart = nullptr, o_cstop = nullptr;
ServiceFn o_service = nullptr;
std::atomic<bool> g_won{false};
struct Fmt { uint32_t tag = 0, ch = 0, rate = 0, bits = 0, block = 0; };
Fmt g_mix;                                            // the device's mix format (clients made before the hook)
std::unordered_map<uint64_t, Fmt> g_client_fmt;       // IAudioClient -> its format (under g_mu)
std::unordered_map<uint64_t, uint64_t> g_render_client;   // IAudioRenderClient -> IAudioClient
std::unordered_map<uint64_t, BYTE*> g_wbuf;            // IAudioRenderClient -> buffer from GetBuffer

Fmt fmt_of(const WAVEFORMATEX* f)
{
    Fmt r;
    if (!f) return r;
    r.tag = f->wFormatTag;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22)
        r.tag = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f)->SubFormat.Data1;   // 1 = PCM, 3 = float
    r.ch = f->nChannels;
    r.rate = f->nSamplesPerSec;
    r.bits = f->wBitsPerSample;
    r.block = f->nBlockAlign;
    return r;
}

HRESULT STDMETHODCALLTYPE h_getbuf(IAudioRenderClient* rc, UINT32 frames, BYTE** data)
{
    const HRESULT hr = o_getbuf(rc, frames, data);
    if (g_won.load() && SUCCEEDED(hr) && data) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_wbuf[(uint64_t)(uintptr_t)rc] = *data;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE h_relbuf(IAudioRenderClient* rc, UINT32 frames, DWORD flags)
{
    if (g_won.load() && frames) {
        BYTE* p = nullptr;
        uint32_t block = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            const uint64_t k = (uint64_t)(uintptr_t)rc;
            p = g_wbuf[k];
            Fmt f = g_mix;
            if (auto c = g_render_client.find(k); c != g_render_client.end())
                if (auto cf = g_client_fmt.find(c->second); cf != g_client_fmt.end()) f = cf->second;
            block = f.block;
            Voice& v = g_voices[k];
            if (!v.rate) { v.tag = f.tag; v.ch = f.ch; v.rate = f.rate; v.bits = f.bits; v.dch = f.block; v.drate = 2; }
            ++v.submits;
            v.bytes += (uint64_t)frames * block;
        }
        const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
        push(kEvWasapi, reinterpret_cast<IXAudio2SourceVoice*>(rc), frames * block, flags, (float)frames,
             silent || !block ? nullptr : p);
    }
    return o_relbuf(rc, frames, flags);
}

HRESULT STDMETHODCALLTYPE h_init(IAudioClient* c, AUDCLNT_SHAREMODE mode, DWORD sflags, REFERENCE_TIME dur, REFERENCE_TIME per,
                                 const WAVEFORMATEX* f, LPCGUID guid)
{
    const HRESULT hr = o_init(c, mode, sflags, dur, per, f, guid);
    if (g_won.load() && SUCCEEDED(hr) && f) {
        const Fmt x = fmt_of(f);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_client_fmt[(uint64_t)(uintptr_t)c] = x;
        }
        rlog("wasapi: audio client %p initialized: mode %d, flags %lX, buffer %.1f ms, format %u, %u ch, %u Hz, %u bits; from %s",
             (void*)c, (int)mode, sflags, dur / 10000.0, x.tag, x.ch, x.rate, x.bits, research_stack(2).c_str());
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE h_service(IAudioClient* c, REFIID iid, void** out)
{
    const HRESULT hr = o_service(c, iid, out);
    if (g_won.load() && SUCCEEDED(hr) && out && *out && iid == __uuidof(IAudioRenderClient)) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_render_client[(uint64_t)(uintptr_t)*out] = (uint64_t)(uintptr_t)c;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE h_cstart(IAudioClient* c)
{
    if (g_won.load()) { push(kEvWStart, reinterpret_cast<IXAudio2SourceVoice*>(c), 0, 0, 0, nullptr); rlog("wasapi: client %p start; from %s", (void*)c, research_stack(2).c_str()); }
    return o_cstart(c);
}
HRESULT STDMETHODCALLTYPE h_cstop(IAudioClient* c)
{
    if (g_won.load()) { push(kEvWStop, reinterpret_cast<IXAudio2SourceVoice*>(c), 0, 0, 0, nullptr); rlog("wasapi: client %p stop; from %s", (void*)c, research_stack(2).c_str()); }
    return o_cstop(c);
}

// Finds the vtables with an audio client of our own (on its own thread, for COM), then wraps them.
void wasapi_setup()
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* ac = nullptr;
    IAudioRenderClient* rc = nullptr;
    WAVEFORMATEX* mix = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en);
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac);
    if (SUCCEEDED(hr)) hr = ac->GetMixFormat(&mix);
    if (SUCCEEDED(hr)) hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mix, nullptr);
    if (SUCCEEDED(hr)) hr = ac->GetService(__uuidof(IAudioRenderClient), (void**)&rc);
    if (SUCCEEDED(hr) && rc && ac) {
        g_mix = fmt_of(mix);
        g_rvt = *reinterpret_cast<void***>(rc);
        g_cvt = *reinterpret_cast<void***>(ac);
        void* old = nullptr;
        bool ok = set_entry(g_rvt, 3, (void*)&h_getbuf, &old); if (ok) o_getbuf = (GetBufFn)old;
        ok = ok && set_entry(g_rvt, 4, (void*)&h_relbuf, &old); if (ok) o_relbuf = (RelBufFn)old;
        ok = ok && set_entry(g_cvt, 3, (void*)&h_init, &old); if (ok) o_init = (InitFn)old;
        ok = ok && set_entry(g_cvt, 10, (void*)&h_cstart, &old); if (ok) o_cstart = (ClientFn)old;
        ok = ok && set_entry(g_cvt, 11, (void*)&h_cstop, &old); if (ok) o_cstop = (ClientFn)old;
        ok = ok && set_entry(g_cvt, 14, (void*)&h_service, &old); if (ok) o_service = (ServiceFn)old;
        g_won = ok;
        rlog("wasapi: %s (render client vtable %s, client vtable %s); mix format %u, %u ch, %u Hz, %u bits",
             ok ? "watching what every audio client sends to Windows" : "could not wrap the audio client functions",
             research_where(g_rvt).c_str(), research_where(g_cvt).c_str(), g_mix.tag, g_mix.ch, g_mix.rate, g_mix.bits);
    } else {
        rlog("wasapi: own audio client failed (%08lX); not watched", (unsigned long)hr);
    }
    // Our own client is released before the hooks see any use of it (it never started).
    if (rc) rc->Release();
    if (ac) ac->Release();
    if (mix) CoTaskMemFree(mix);
    if (dev) dev->Release();
    if (en) en->Release();
    if (SUCCEEDED(co)) CoUninitialize();
}

} // namespace

void research_xaudio_start()
{
    std::thread(wasapi_setup).join();
    HMODULE m = GetModuleHandleW(L"xaudio2_9.dll");
    if (!m) { rlog("xaudio: xaudio2_9.dll is not loaded in the game; not watched"); return; }
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(m, "XAudio2Create"));
    auto create_ver = reinterpret_cast<CreateVerFn>(GetProcAddress(m, "XAudio2CreateWithVersionInfo"));
    if (!create && !create_ver) { rlog("xaudio: XAudio2Create not found; not watched"); return; }
    // A throwaway engine and voice of our own, only to find the vtables every voice in the process uses.
    IXAudio2* x = nullptr;
    HRESULT hr = create ? create(&x, 0, XAUDIO2_DEFAULT_PROCESSOR) : create_ver(&x, 0, XAUDIO2_DEFAULT_PROCESSOR, 0x0A000000);
    if (FAILED(hr) || !x) { rlog("xaudio: own engine failed (%08lX); not watched", (unsigned long)hr); return; }
    IXAudio2MasteringVoice* mv = nullptr;
    IXAudio2SourceVoice* sv = nullptr;
    WAVEFORMATEX wf{WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
    hr = x->CreateMasteringVoice(&mv);
    if (SUCCEEDED(hr)) hr = x->CreateSourceVoice(&sv, &wf);
    if (FAILED(hr) || !sv) {
        rlog("xaudio: own test voice failed (%08lX); not watched", (unsigned long)hr);
        if (mv) mv->DestroyVoice();
        x->Release();
        return;
    }
    g_vt = *reinterpret_cast<void***>(sv);
    g_xvt = *reinterpret_cast<void***>(x);
    sv->DestroyVoice();
    mv->DestroyVoice();
    void* old = nullptr;
    o_details = reinterpret_cast<DetailsFn>(g_vt[kDetails]);
    bool ok = set_entry(g_vt, kSubmit, (void*)&h_submit, &old); o_submit = (SubmitFn)old;
    ok = ok && set_entry(g_vt, kStart, (void*)&h_start, &old); if (ok) o_start = (StartFn)old;
    ok = ok && set_entry(g_vt, kStop, (void*)&h_stop, &old); if (ok) o_stop = (StartFn)old;
    ok = ok && set_entry(g_vt, kFlush, (void*)&h_flush, &old); if (ok) o_flush = (FlushFn)old;
    ok = ok && set_entry(g_vt, kSetVolume, (void*)&h_vol, &old); if (ok) o_vol = (VolFn)old;
    ok = ok && set_entry(g_vt, kDestroy, (void*)&h_destroy, &old); if (ok) o_destroy = (DestroyFn)old;
    ok = ok && set_entry(g_xvt, kCreateVoice, (void*)&h_create, &old); if (ok) o_create = (CreateVoiceFn)old;
    x->Release();
    g_on = ok;
    rlog("xaudio: %s (source voice vtable %s, engine vtable %s)", ok ? "watching every source voice" : "could not wrap the voice functions",
         research_where(g_vt).c_str(), research_where(g_xvt).c_str());
}

void research_xaudio_stop()
{
    if (g_rvt) {
        g_won = false;
        void* old = nullptr;
        if (o_getbuf) set_entry(g_rvt, 3, (void*)o_getbuf, &old);
        if (o_relbuf) set_entry(g_rvt, 4, (void*)o_relbuf, &old);
        if (o_init) set_entry(g_cvt, 3, (void*)o_init, &old);
        if (o_cstart) set_entry(g_cvt, 10, (void*)o_cstart, &old);
        if (o_cstop) set_entry(g_cvt, 11, (void*)o_cstop, &old);
        if (o_service) set_entry(g_cvt, 14, (void*)o_service, &old);
        g_rvt = nullptr;
    }
    if (!g_vt) return;
    g_on = false;
    void* old = nullptr;
    if (o_submit) set_entry(g_vt, kSubmit, (void*)o_submit, &old);
    if (o_start) set_entry(g_vt, kStart, (void*)o_start, &old);
    if (o_stop) set_entry(g_vt, kStop, (void*)o_stop, &old);
    if (o_flush) set_entry(g_vt, kFlush, (void*)o_flush, &old);
    if (o_vol) set_entry(g_vt, kSetVolume, (void*)o_vol, &old);
    if (o_destroy) set_entry(g_vt, kDestroy, (void*)o_destroy, &old);
    if (o_create) set_entry(g_xvt, kCreateVoice, (void*)o_create, &old);
    g_vt = nullptr;
}

void research_xaudio_mark(uint64_t now)
{
    if (!g_on.load() && !g_won.load()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_cap.n) { g_cap.to = (std::min)((std::max)(g_cap.to, now + kSide), g_cap.from + 4 * kSide); return; }
    if (g_caps >= kMaxCaps) return;
    g_cap = {now > kSide ? now - kSide : 0, now + kSide, ++g_caps};
}

void research_xaudio_flush(bool final)
{
    if (!g_vt && !g_rvt && !final) return;
    static unsigned long long next_report = 0;
    if (GetTickCount64() >= next_report || final) {
        next_report = GetTickCount64() + 10000;
        std::vector<std::pair<uint64_t, Voice>> vs;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            for (auto& kv : g_voices) {
                if (kv.second.submits != kv.second.last_submits) vs.push_back(kv);
                kv.second.last_submits = kv.second.submits;
            }
        }
        rlog("xaudio: %zu voices got sound in the last 10 s", vs.size());
        for (auto& kv : vs)
            if (kv.second.submits - kv.second.last_submits > 0 || final)
                rlog("xaudio:   voice %p: %llu buffers (+%llu), %llu bytes, format %u %u ch %u Hz %u bits, details %u ch %u Hz, volume %g",
                     (void*)kv.first, (unsigned long long)kv.second.submits,
                     (unsigned long long)(kv.second.submits - kv.second.last_submits), (unsigned long long)kv.second.bytes,
                     kv.second.tag, kv.second.ch, kv.second.rate, kv.second.bits, kv.second.dch, kv.second.drate, kv.second.volume);
    }
    Cap c;
    std::vector<XEv> evs;
    std::vector<std::pair<uint64_t, Voice>> voices;
    std::vector<uint8_t> data;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_cap.n || (!final && research_us() < g_cap.to)) return;
        c = g_cap;
        g_cap = {};
        const uint64_t lo = g_ev_n > kEvRing ? g_ev_n - kEvRing : 0;
        for (uint64_t i = lo; i < g_ev_n; ++i) {
            const XEv& e = g_ev[i % kEvRing];
            if (e.us >= c.from && e.us <= c.to) evs.push_back(e);
        }
        voices.assign(g_voices.begin(), g_voices.end());
    }
    // The sound is copied a few buffers at a time, so the game's audio threads never wait long; a buffer
    // already overwritten in the ring is left out.
    for (size_t i = 0; i < evs.size();) {
        std::lock_guard<std::mutex> lk(g_mu);
        const uint64_t oldest = g_data_n > kDataRing ? g_data_n - kDataRing : 0;
        for (size_t k = 0; k < 64 && i < evs.size(); ++k, ++i) {
            XEv& e = evs[i];
            if (!e.data_len || e.data_at < oldest) { e.data_len = 0; continue; }
            const size_t at = data.size();
            data.resize(at + e.data_len);
            size_t off = (size_t)(e.data_at % kDataRing), left = e.data_len, o = at;
            while (left) {
                const size_t n = (std::min)(left, kDataRing - off);
                memcpy(&data[o], &g_data[off], n);
                o += n; left -= n; off = 0;
            }
            e.data_at = at;
        }
    }
    wchar_t name[64];
    swprintf(name, 64, L"\\research-xaudio-%d.bin", c.n);
    if (FILE* f = _wfopen((research_dir() + name).c_str(), L"wb")) {
        const char magic[8] = {'G', 'C', 'R', 'X', 'A', '1', 0, 0};
        fwrite(magic, 1, 8, f);
        uint64_t n = voices.size();
        fwrite(&n, 8, 1, f);
        for (auto& kv : voices) {
            const uint32_t v[7] = {kv.second.tag, kv.second.ch, kv.second.rate, kv.second.bits, kv.second.dch, kv.second.drate, 0};
            fwrite(&kv.first, 8, 1, f);
            fwrite(v, 4, 7, f);
        }
        n = evs.size();
        fwrite(&n, 8, 1, f);
        fwrite(evs.data(), sizeof(XEv), evs.size(), f);
        n = data.size();
        fwrite(&n, 8, 1, f);
        fwrite(data.data(), 1, data.size(), f);
        fclose(f);
    }
    rlog("xaudio: research-xaudio-%d.bin saved: %zu events, %zu bytes of sound, %.3f to %.3f s", c.n, evs.size(), data.size(),
         c.from / 1e6, c.to / 1e6);
}

} // namespace fm
