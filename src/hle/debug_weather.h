// Test tool, not a feature: AWL_DEBUG_WEATHER=<0-5>@<frame> makes awl-host set the game's weather once, at that presented
// frame, so that weather a test save cannot reach (snow, storm) can be drawn. It writes what the game's own setter 800158B4
// writes and nothing else; drawing stays the game's. Off unless the variable is set. docs/research/weather.md.
#pragma once

#include <cstdint>
#include <string>

#include "hle_common.h"

namespace awl::hle {

struct DebugWeather {
    uint32_t value = 0;   // 0-2 dry, 3 rain, 4 snow, 5 storm
    uint32_t frame = 0;   // presented frame, 1-based
};

// "<0-5>@<frame>", decimal, nothing else. False with the reason in err.
bool parseDebugWeather(const char* text, DebugWeather& out, std::string& err);

// The setter 800158B4 on the weather object whose pointer is at r13-0x57EC: +0x24 and +0x20 = value, the three change
// times +0x04, +0x0C and +0x14 = 0xFFFFFFFF. False (nothing written) while the object does not exist.
bool applyDebugWeather(const GuestMem& mem, uint32_t r13, uint32_t value, std::string& err);

}  // namespace awl::hle
