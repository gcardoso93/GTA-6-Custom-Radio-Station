// research.hpp  --  research build: records how the game plays Custom's hidden songs, to find the cause of
// the short stutter at each hidden-song change. Only while research=1 in radio.ini. Writes into
// plugins\gta6-custom-radio\research\ (research.txt, research-stations.txt, research-trace-N.bin, ...).
#pragma once

#include "radio_engine.hpp"

#include <cstdint>
#include <string>

namespace fm {

bool research_on();
// Opens the research folder, starts the writer thread, lists the game's modules and imports, and counts
// the calls to every xapu.dll function the game imports. Call after game_audio_install.
void research_start(LogFn log, const std::wstring& data_dir);
void research_stop();
const std::wstring& research_dir();

// Microseconds since research_start (the clock used in every research file).
uint64_t research_us();
// One timestamped line in research.txt (written by the writer thread; never blocks on the disk).
void rlog(const char* fmt, ...);
// Module+offset (or memory region) of an address, for stack traces.
std::string research_where(const void* a);
std::string research_hex(const uint8_t* p, size_t n);
// Stack of the calling thread as "module+off < module+off ...".
std::string research_stack(int skip = 1);

// Something happened around Custom's hidden song: keep the full stream trace of the seconds around it.
void research_mark(const char* why);

// From the script thread about every 100 ms: the game's view of Custom (and the station you hear).
struct ResearchNatives {
    uint32_t custom_track = 0;      // GET_CURRENT_TRACK_SOUND_NAME(Custom)
    float custom_len = 0, custom_left = 0, custom_time = 0;
    uint32_t player_station = 0;    // _GET_PLAYER_RADIO_STATION_HASH
    uint32_t heard_track = 0;
    float heard_len = 0, heard_left = 0;
    bool custom_here = false, in_vehicle = false, custom_heard = false;
    int custom_time_i = 0;
};
void research_natives(const ResearchNatives& n);
// Custom's station object in the game's radio memory: changes are written to research.txt.
void research_station_tick();

// research_xaudio.cpp: every XAudio2 source voice in the game (what is queued for playback, when, at what
// volume), and the sound itself for 5 s around each change of Custom's hidden song (research-xaudio-N.bin).
void research_xaudio_start();
void research_xaudio_stop();
void research_xaudio_mark(uint64_t now_us);
void research_xaudio_flush(bool final);

} // namespace fm
