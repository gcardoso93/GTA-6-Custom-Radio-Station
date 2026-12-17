#pragma once

// PROTOTYPE: Custom as a real station (an external stream sound the plugin feeds). See real_station.cpp.

#include "radio_engine.hpp"

namespace fm {

// Hooks the radio sound create for Custom. False (and logs why) if the game is not the expected version.
bool real_station_install(LogFn log, bool long_show, bool full_volume);

} // namespace fm
