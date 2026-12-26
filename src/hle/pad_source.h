// Controller input for the PAD replacement. Neutral input is the deterministic default; the XInput mode reads the first
// controller through the project's PadAdapter (src/input.cpp), which maps it to SDK-compatible button bits and 8-bit sticks.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace awl::hle {

struct PadReading {
    bool connected = false;
    uint16_t buttons = 0;          // SDK PAD button bits
    int8_t stickX = 0, stickY = 0, substickX = 0, substickY = 0;
    uint8_t triggerL = 0, triggerR = 0;
};

enum class PadMode { Neutral, XInput };

// A host that owns a window supplies channel 0 itself (keyboard and focus-gated controller): while a provider is set, readPad
// returns what it returns whatever the mode. Neutral stays the default when no provider is set. One provider per process.
using PadProvider = PadReading (*)(void* user);
void setPadProvider(PadProvider fn, void* user);   // null removes it

// AWL_PAD_SCRIPT (debug, headless Neutral mode only): "from-to=HEXBUTTONS[,stickX[,stickY]];..." sets channel 0 for the
// PADRead calls numbered from..to (1-based, one call per game main-loop pass); calls no step mentions are neutral and a
// later step wins over an earlier one. "@FILE" reads the script from a file (long walks do not fit in a variable).
struct PadStep {
    uint32_t from = 0, to = 0;
    uint16_t buttons = 0;
    int8_t sx = 0, sy = 0;
};
// The whole text or nothing: a malformed script is refused, never used in part. White space between steps is allowed.
bool parsePadScript(const std::string& text, std::vector<PadStep>& out, std::string& err);
std::string formatPadScript(const std::vector<PadStep>& steps);
// Loads what AWL_PAD_SCRIPT says (`value` null = unset, an empty script) into the script readPad follows.
bool loadPadScript(const char* value, std::string& err);

// Channel 0 only. In XInput mode every call polls the controller and advances the adapter by one frame.
PadReading readPad(PadMode mode);

}  // namespace awl::hle
