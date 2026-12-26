#include "pad_source.h"

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>
#include <Xinput.h>

#include "awl/input.h"

namespace awl::hle {

namespace {
PadProvider g_provider = nullptr;
void* g_providerUser = nullptr;

std::vector<PadStep> g_script;
bool g_scriptLoaded = false;

// One decimal or hexadecimal number at p, within [lo, hi]; p moves past it.
bool number(const char*& p, int base, long long lo, long long hi, long long& out) {
    const bool negative = *p == '-' && lo < 0;
    if (negative) ++p;
    const char* first = p;
    long long v = 0;
    for (;; ++p) {
        int d = -1;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (base == 16 && *p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
        else if (base == 16 && *p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
        if (d < 0) break;
        v = v * base + d;
        if (v > 0xFFFFFFFFll) return false;
    }
    if (p == first) return false;
    out = negative ? -v : v;
    return out >= lo && out <= hi;
}
}  // namespace

void setPadProvider(PadProvider fn, void* user) {
    g_provider = fn;
    g_providerUser = user;
}

bool parsePadScript(const std::string& text, std::vector<PadStep>& out, std::string& err) {
    std::vector<PadStep> steps;
    const char* const begin = text.c_str();
    const char* p = begin;
    const auto space = [&p] { while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p; };
    const auto take = [&p](char c) { if (*p != c) return false; ++p; return true; };
    for (space(); p != begin + text.size(); space()) {
        const char* const step = p;
        long long from = 0, to = 0, buttons = 0, sx = 0, sy = 0;
        bool ok = number(p, 10, 1, 0xFFFFFFFFll, from) && take('-') && number(p, 10, from, 0xFFFFFFFFll, to) && take('=') &&
                  number(p, 16, 0, 0xFFFF, buttons);
        if (ok && take(',')) {
            ok = number(p, 10, -128, 127, sx);
            if (ok && take(',')) ok = number(p, 10, -128, 127, sy);
        }
        space();
        if (!ok || (p != begin + text.size() && !take(';'))) {
            err = "malformed pad script at character " + std::to_string(step - begin + 1) + " (expected from-to=HEX[,x[,y]];...)";
            return false;
        }
        steps.push_back({static_cast<uint32_t>(from), static_cast<uint32_t>(to), static_cast<uint16_t>(buttons),
                         static_cast<int8_t>(sx), static_cast<int8_t>(sy)});
    }
    out = std::move(steps);
    return true;
}

std::string formatPadScript(const std::vector<PadStep>& steps) {
    std::string text;
    char one[64];
    for (const PadStep& s : steps) {
        std::snprintf(one, sizeof one, "%u-%u=%04X,%d,%d;", s.from, s.to, s.buttons, s.sx, s.sy);
        text += one;
    }
    return text;
}

bool loadPadScript(const char* value, std::string& err) {
    g_scriptLoaded = true;
    g_script.clear();
    if (!value) return true;
    std::string text = value;
    if (!text.empty() && text[0] == '@') {
        std::ifstream in(text.substr(1), std::ios::binary);
        if (!in) { err = "cannot read the pad script file " + text.substr(1); return false; }
        text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return parsePadScript(text, g_script, err);
}

PadReading readPad(PadMode mode) {
    if (g_provider) return g_provider(g_providerUser);
    PadReading out;
    if (mode == PadMode::Neutral) {
        out.connected = true;
        static uint32_t call = 0;
        ++call;
        if (!g_scriptLoaded) {   // hosts load it at start and refuse a bad one; anything else gets no input from it
            std::string err;
            if (!loadPadScript(std::getenv("AWL_PAD_SCRIPT"), err)) std::fprintf(stderr, "AWL_PAD_SCRIPT: %s\n", err.c_str());
        }
        for (const PadStep& s : g_script)
            if (call >= s.from && call <= s.to) { out.buttons = s.buttons; out.stickX = s.sx; out.stickY = s.sy; }
        return out;
    }
    static PadAdapter adapter;
    NativeInputFrame frame;
    XINPUT_STATE state = {};
    if (XInputGetState(0, &state) == ERROR_SUCCESS) {
        frame.focused = true;                       // a console host has no window: a connected controller is the active input
        frame.gamepad.connected = true;
        frame.gamepad.buttons = state.Gamepad.wButtons;
        frame.gamepad.left_trigger = state.Gamepad.bLeftTrigger;
        frame.gamepad.right_trigger = state.Gamepad.bRightTrigger;
        frame.gamepad.left_x = state.Gamepad.sThumbLX;
        frame.gamepad.left_y = state.Gamepad.sThumbLY;
        frame.gamepad.right_x = state.Gamepad.sThumbRX;
        frame.gamepad.right_y = state.Gamepad.sThumbRY;
    }
    adapter.begin_frame(frame);
    const PadSample& s = adapter.frame().sample;
    out.connected = s.connected;
    out.buttons = s.buttons;
    out.stickX = s.stick_x; out.stickY = s.stick_y;
    out.substickX = s.substick_x; out.substickY = s.substick_y;
    out.triggerL = s.trigger_l; out.triggerR = s.trigger_r;
    return out;
}

}  // namespace awl::hle
