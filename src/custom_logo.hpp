#pragma once

#include "radio_engine.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace fm {

// Custom's own logo picture. Custom borrows the logo slot of Thrillbilly Mud Club Radio, a hidden
// station that is not on the wheel (station_icon = -1). The game reads that logo's texture (256x256
// BC7) with DirectStorage; the plugin hands that read the user's picture instead.
// Nothing on disk is changed. The read is recognised by its place in ttdb_ui.ttpf (GTA VI 1.0.2.1); if
// it does not come, the wheel shows the Thrillbilly logo.
bool custom_logo_start(LogFn log, const std::wstring& image_path);
void custom_logo_stop();

// Logo slots for pictures of your own: 0 = Thrillbilly Mud Club's logo (Custom), 1..5 = the logos of
// five hidden stations that the game loads with the radio but never shows on the wheel (the extra
// stations). The game reads the logos once when a save loads; each slot's read gets its picture.
inline constexpr int kLogoSlots = 6;
// The texture code a wheel record uses to show slot `slot`.
uint64_t custom_logo_slot_code(int slot);
// paths[i] = the picture for slot i (empty = the slot is left alone). Starts once.
bool custom_logo_start_slots(LogFn log, const std::vector<std::wstring>& paths);

// The picture (any format Windows decodes: PNG, JPG, BMP, GIF, TIFF, ...) scaled to 256x256 and
// encoded as the game stores the texture: BC7, tiled. 65536 bytes; empty on failure (`error` says why).
std::vector<uint8_t> custom_logo_encode(const std::wstring& image_path, std::string& error);

} // namespace fm
