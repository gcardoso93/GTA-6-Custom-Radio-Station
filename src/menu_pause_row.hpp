#pragma once
#include "radio_engine.hpp"
#include "menu_native.hpp"

namespace fm::pause_row {
void install(LogFn log,const menu::Actions&);
void shutdown();
bool active();
void editor_controls(bool active, bool keyboard, bool pad, bool submitted=false);
bool service(menu::NativePane&,const menu::Actions&,bool paused,bool focused);
bool publish(const menu::NativePane&);
}
