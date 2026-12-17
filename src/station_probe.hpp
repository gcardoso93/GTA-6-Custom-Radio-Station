#pragma once

// RESEARCH BUILD ONLY: logs how the game plays its radio tracks to station-probe.log. Changes nothing.

#include "radio_engine.hpp"

#include <string>

namespace fm {

void station_probe_install(LogFn log, const std::wstring& dir);

} // namespace fm
