#pragma once

#include "radio_engine.hpp"

#include <cstdint>
#include <vector>

namespace fm {

struct ProbeInput {
    uint32_t cur_hash = 0;               // AUDIO::_GET_PLAYER_RADIO_STATION_HASH
    int32_t cur_index = -1;              // AUDIO::GET_PLAYER_RADIO_STATION_INDEX
    bool radio_on = false;               // AUDIO::_GET_LOCAL_PLAYER_RADIO_IS_ON
    int32_t unlocked = 0;                // AUDIO::GET_NUM_UNLOCKED_RADIO_STATIONS
    std::vector<uint32_t> hashes;        // AUDIO::GET_RADIO_STATION_NAME(0..unlocked-1)
};

// Game image base (found by signature), or nullptr.
uint8_t* find_game_base();

// Read-only: logs where the PS5 radio-wheel fields live in the PC build.
void run_wheel_probe(const ProbeInput& in, LogFn log);

// Read-only: searches the current station object, and the memory it points to (3 levels deep),
// for each u32 value, and logs every place one is found as a path of offsets from the station.
void probe_search_values(const std::vector<uint32_t>& values, LogFn log);

} // namespace fm
