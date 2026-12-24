#include "debug_weather.h"

#include <cstdio>

namespace awl::hle {

bool parseDebugWeather(const char* text, DebugWeather& out, std::string& err) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const char* p = text;
    const bool shape = p && digit(p[0]) && p[1] == '@' && digit(p[2]);
    uint64_t frame = 0;
    if (shape)
        for (p += 2; digit(*p) && frame <= 0xFFFFFFFFull; ++p) frame = frame * 10 + static_cast<uint64_t>(*p - '0');
    if (!shape || *p != '\0' || text[0] > '5' || frame == 0 || frame > 0xFFFFFFFFull) {
        err = "expected <weather 0-5>@<presented frame, from 1>";
        return false;
    }
    out.value = static_cast<uint32_t>(text[0] - '0');
    out.frame = static_cast<uint32_t>(frame);
    return true;
}

bool applyDebugWeather(const GuestMem& mem, uint32_t r13, uint32_t value, std::string& err) {
    const uint32_t object = mem.r32(r13 - 0x57ECu);
    if (!mem.valid(object, 0x28)) {
        char line[96];
        std::snprintf(line, sizeof line, "no weather object yet (pointer 0x%08X at r13-0x57EC)", object);
        err = line;
        return false;
    }
    mem.w32(object + 0x24, value);
    mem.w32(object + 0x20, value);
    for (const uint32_t offset : {0x04u, 0x0Cu, 0x14u}) mem.w32(object + offset, 0xFFFFFFFFu);
    return true;
}

}  // namespace awl::hle
