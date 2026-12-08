#pragma once

#include "radio_engine.hpp"

#include <cstdint>
#include <string>

namespace fm {

// Text label used only by the Custom station's wheel entry (joaat("VIP_RADIO_CUSTOM")).
inline constexpr uint32_t kCustomLabel = 0xF60CF1EAu;

// Hooks the game's text dictionary lookup. template_label = a real label whose text object is
// copied as the model for Custom's (it is only read, never changed).
bool text_hook_install(LogFn log, uint32_t template_label);
bool text_hook_have_template();
// Builds Custom's text object once a template has been seen. Returns true when Custom has a name.
bool text_hook_build(LogFn log, const std::string& name);
bool text_hook_ready();
// Changes Custom's label text after text_hook_build succeeded (game thread). The game may keep
// showing the old text until the radio wheel is opened again.
bool text_hook_set(const std::string& text);
// Stop answering Custom's label (falls back to the game's normal lookup).
void text_hook_disable();

} // namespace fm
