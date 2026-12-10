#pragma once

#include "radio_engine.hpp"

#include <cstdint>

namespace fm {

inline constexpr uint32_t kCustomHash = 0xF60CF1EAu;   // joaat("VIP_RADIO_CUSTOM"), same as PS5

// Extra Custom stations: joaat("VIP_RADIO_CUSTOM2") .. joaat("VIP_RADIO_CUSTOM6"). Five, so each one can have a
// picture of its own (custom_logo.hpp has five logo slots for them).
inline constexpr int kMaxExtraStations = 5;
inline constexpr uint32_t kExtraStationHash[kMaxExtraStations] = {0x8422CC64u, 0x33E8ABF1u, 0x689D1559u, 0x965EF0DCu,
                                                                  0xCB0A5A32u};

// Adds the Custom station to the radio wheel (no-op if it is already there). Logs every step.
bool wheel_inject(LogFn log);
bool wheel_custom_on_wheel();
// 0 = default donor logo, N = use the logo of wheel station N (1-based). Applies on next inject.
void wheel_set_icon_slot(int slot);
// Empty the clone's copied track lists so the game plays nothing on Custom (default on).
void wheel_set_silence(bool on);
// World mix: the game genre Custom carries ("hip_hop", "country", ...; "none" = no genre, so only the
// player ever tunes to it). Set before wheel_inject.
void wheel_set_world_genre(const char* name);
// Puts Custom's genre back if the game changed it (cheap; the plugin calls it every 2 seconds).
void wheel_keep_genre(LogFn log);
// Text label for Custom's name on the wheel.
void wheel_set_label(uint32_t label);
bool wheel_custom_is_current();
uintptr_t wheel_clone();
// One of the extra stations of ours (separate stations), as a station object.
bool wheel_is_extra(uintptr_t st);
// Custom's RadioStationSettings copy (what the game resolves the Custom hash to), or null.
void* wheel_custom_settings();

// Extra Custom stations (0..kMaxExtraStations), added after Custom on the next inject.
void wheel_set_extra_count(int n);
// Extra station i's name label on the wheel (0 = the same label as Custom). Set before it is added.
void wheel_set_extra_label(int i, uint32_t label);
// Extra station i's logo on the wheel: a texture code (0 = the same logo as Custom). Set before it is added.
void wheel_set_extra_logo(int i, uint64_t code);
int wheel_extra_count();
// Custom and every wanted extra station are on the wheel.
bool wheel_all_on_wheel();
// Extra station i's RadioStationSettings copy, or null; index for a hash (-1 = not an extra station).
void* wheel_extra_settings(int i);
int wheel_extra_index(uint32_t hash);

} // namespace fm
