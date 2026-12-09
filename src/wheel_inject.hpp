#pragma once

#include "radio_engine.hpp"

#include <cstdint>

namespace fm {

inline constexpr uint32_t kCustomHash = 0xF60CF1EAu;   // joaat("VIP_RADIO_CUSTOM"), same as PS5

// Adds the Custom station to the radio wheel (no-op if it is already there). Logs every step.
bool wheel_inject(LogFn log);
bool wheel_custom_on_wheel();
// 0 = default donor logo, N = use the logo of wheel station N (1-based). Applies on next inject.
void wheel_set_icon_slot(int slot);
// Empty the clone's copied track lists so the game plays nothing on Custom (default on).
void wheel_set_silence(bool on);
// Text label for Custom's name on the wheel.
void wheel_set_label(uint32_t label);
bool wheel_custom_is_current();
uintptr_t wheel_clone();
// Custom's RadioStationSettings copy (what the game resolves the Custom hash to), or null.
void* wheel_custom_settings();

} // namespace fm
