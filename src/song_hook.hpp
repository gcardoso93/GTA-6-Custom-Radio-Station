#pragma once

#include "radio_engine.hpp"

#include <cstdint>

namespace fm {

// The radio wheel's song title / artist lines for Custom (see song_hook.cpp).
bool song_hook_install(LogFn log);
// The vehicle whose radio is playing Custom right now (the 16-byte entity handle), or 0, 0 for none.
void song_hook_set_vehicle(uint64_t lo, uint64_t hi);
// Diagnostics for the tick: logs (once per change) which vehicles the wheel asked about.
void song_hook_report(LogFn log);

} // namespace fm
