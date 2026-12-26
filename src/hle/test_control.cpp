#include "test_control.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <queue>
#include <sstream>
#include <utility>

#include "../world_map_flat_archive.h"

namespace awl::hle {

namespace {

// Traced addresses (NTSC-U GYWEE9), docs/research/test-control.md. r13-relative offsets are subtracted from r13.
constexpr uint32_t kSceneManager = 0x57B8;   // r13: scene manager object
constexpr uint32_t kCamera = 0x5794;         // r13: camera object, +0x1C yaw
constexpr uint32_t kClockOwner = 0x57A8;     // r13: clock owner, +0 raw time
constexpr uint32_t kWeatherObject = 0x57EC;  // r13: weather object, +0x20 weather now
constexpr uint32_t kHeroVtable = 0x8029FF3C;
constexpr uint32_t kHeroBytes = 0x15CC;
constexpr uint32_t kLabelIcons = 0x8024F694;   // one byte per A-button label
constexpr uint32_t kLabelCount = 103;
constexpr uint32_t kDoorTable = 0x80299FB0, kDoorStride = 60, kDoorCount = 107;

constexpr float kPi = 3.14159265358979f;

float f32(const GuestMem& m, uint32_t a) {
    const uint32_t u = m.r32(a);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

float dist(Vec2 a, Vec2 b) { return std::hypot(a.x - b.x, a.z - b.z); }

std::string format(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    return line;
}

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

}  // namespace

// ---- What is read from the guest ------------------------------------------------------------------------------------

GameView readGameView(const GuestMem& m, uint32_t r13) {
    GameView v;
    const uint32_t manager = m.r32(r13 - kSceneManager);
    if (m.valid(manager, 0x80)) {
        v.scene = m.r32(manager + 0x68);
        // The current scene object keeps its hero at +0x24 (world map) or +0x20 (rooms).
        const uint32_t scene = m.r32(manager + 0x4C);
        for (const uint32_t offset : {0x24u, 0x20u}) {
            if (!m.valid(scene, offset + 4)) break;
            const uint32_t hero = m.r32(scene + offset);
            if (!m.valid(hero, kHeroBytes) || m.r32(hero + 0x80) != kHeroVtable || m.r32(hero + 0x14) != hero + 0x15B8) continue;
            v.hero = true;
            v.x = f32(m, hero + 0x4C); v.y = f32(m, hero + 0x50); v.z = f32(m, hero + 0x54);
            v.headX = f32(m, hero + 0x58); v.headZ = f32(m, hero + 0x60);
            v.heroScene = m.r32(hero + 0x64);
            v.heroState = m.r32(hero + 0x1364);
            v.aLabel = m.r32(hero + 0x13C);
            v.aIcon = v.aLabel < kLabelCount ? m.r8(kLabelIcons + v.aLabel) : 0;
            break;
        }
    }
    const uint32_t camera = m.r32(r13 - kCamera);
    if (m.valid(camera, 0x20)) v.cameraYaw = f32(m, camera + 0x1C);
    const uint32_t clock = m.r32(r13 - kClockOwner);
    if (m.valid(clock, 4)) {
        const uint32_t raw = m.r32(clock);
        v.haveClock = true;
        v.day = raw / 864000 + 1;
        v.hour = raw / 36000 % 24;
        v.minute = raw / 600 % 60;
    }
    const uint32_t weather = m.r32(r13 - kWeatherObject);
    if (m.valid(weather, 0x24)) { v.haveWeather = true; v.weather = m.r32(weather + 0x20); }
    return v;
}

std::vector<Door> readDoors(const GuestMem& m) {
    std::vector<Door> doors;
    for (uint32_t i = 0; i < kDoorCount; ++i) {
        const uint32_t a = kDoorTable + i * kDoorStride;
        if (!m.valid(a, kDoorStride)) break;
        Door d;
        d.id = static_cast<int32_t>(m.r32(a));
        d.scene = static_cast<int32_t>(m.r32(a + 4));
        d.at = {f32(m, a + 8), f32(m, a + 16)};
        d.dir = {f32(m, a + 20), f32(m, a + 28)};
        if (d.id >= 0 && d.scene > 0) doors.push_back(d);
    }
    return doors;
}

bool doorInScene(const Door& door, uint32_t scene) {
    // 800239B0: a record of scene 0x25 or 0x26 stands for whichever of the two the calendar phase selects.
    const auto pair = [](uint32_t s) { return s == 0x25 || s == 0x26; };
    const uint32_t s = static_cast<uint32_t>(door.scene);
    return s == scene || (pair(s) && pair(scene));
}

// ---- Paths ----------------------------------------------------------------------------------------------------------

bool parsePathFile(const uint8_t* data, size_t size, PathGraph& out, std::string& err) {
    // Header: magic, node count, link count, one unread word, node offset, link offset. Node (20 bytes): x, z, flags,
    // link count, offset of its links from the link offset. Link (8 bytes): byte offset of the target node, length.
    const auto u = [data](uint64_t at) { return GuestMem::be32(data + at); };
    const auto f = [&u](uint64_t at) { const uint32_t w = u(at); float x; std::memcpy(&x, &w, 4); return x; };
    if (size < 24 || u(0) != 0xF0E1F4E8u) { err = "not a path file"; return false; }
    const uint32_t nodes = u(4), links = u(8), nodesAt = u(16), linksAt = u(20);
    if (nodes == 0 || nodes > 100000 || links > 1000000 || nodesAt + uint64_t(nodes) * 20 > size || linksAt + uint64_t(links) * 8 > size) {
        err = "path file: counts or offsets outside the file";
        return false;
    }
    PathGraph g;
    g.nodes.resize(nodes);
    g.links.resize(nodes);
    for (uint32_t i = 0; i < nodes; ++i) {
        const uint64_t at = nodesAt + uint64_t(i) * 20;
        g.nodes[i] = {f(at), f(at + 4)};
        if (!std::isfinite(g.nodes[i].x) || !std::isfinite(g.nodes[i].z)) { err = "path file: node position is not a number"; return false; }
        const uint32_t count = u(at + 12);
        const uint64_t first = u(at + 16);
        if (first % 8 != 0 || first / 8 + count > links) { err = "path file: node links outside the table"; return false; }
        for (uint32_t k = 0; k < count; ++k) {
            const uint32_t target = u(linksAt + first + uint64_t(k) * 8);
            if (target % 20 != 0 || target / 20 >= nodes) { err = "path file: link to a node that does not exist"; return false; }
            g.links[i].push_back(target / 20);
        }
    }
    out = std::move(g);
    return true;
}

bool parsePathArchive(const std::vector<uint8_t>& archive, const std::string& name, PathGraph& out, std::string& err) {
    std::vector<awl::detail::FlatArchiveEntry> entries;
    if (!awl::detail::parse_flat_archive(archive, &entries)) { err = "not a flat archive"; return false; }
    // The check above bounds every node and name; entry i is node i + 1.
    const uint32_t nodes = awl::detail::archive_be32(archive.data() + 4);
    const size_t names = nodes + (entries.size() + 1) * 12;
    for (size_t i = 0; i < entries.size(); ++i) {
        const uint32_t tag = awl::detail::archive_be32(archive.data() + nodes + (i + 1) * 12);
        if (name != reinterpret_cast<const char*>(archive.data() + names + (tag & 0xFFFFFFu))) continue;
        return parsePathFile(archive.data() + entries[i].offset, entries[i].size, out, err);
    }
    err = name + " is not in the archive";
    return false;
}

bool loadWorldPaths(const std::string& discDir, PathGraph& out, std::string& err) {
    const std::string path = discDir + "/files/PathData.arc";
    std::ifstream in(path, std::ios::binary);
    if (!in) { err = "cannot read " + path; return false; }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parsePathArchive(bytes, "path_WorldMap.pth", out, err);
}

bool planPath(const PathGraph& g, Vec2 from, Vec2 to, std::vector<Vec2>& way) {
    way.clear();
    // A short hop needs no graph.
    if (dist(from, to) <= 4.0f) { way.push_back(to); return true; }
    if (g.nodes.empty()) return false;
    const auto nearest = [&g](Vec2 p) {
        size_t best = 0;
        for (size_t i = 1; i < g.nodes.size(); ++i)
            if (dist(g.nodes[i], p) < dist(g.nodes[best], p)) best = i;
        return best;
    };
    const size_t start = nearest(from), goal = nearest(to);
    std::vector<float> cost(g.nodes.size(), HUGE_VALF);
    std::vector<size_t> prev(g.nodes.size(), g.nodes.size());
    using Item = std::pair<float, size_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
    cost[start] = 0;
    open.push({0.0f, start});
    while (!open.empty()) {
        const auto [c, i] = open.top();
        open.pop();
        if (c > cost[i]) continue;
        if (i == goal) break;
        for (const uint32_t j : g.links[i]) {
            const float next = c + dist(g.nodes[i], g.nodes[j]);
            if (next < cost[j]) { cost[j] = next; prev[j] = i; open.push({next, j}); }
        }
    }
    if (start != goal && prev[goal] == g.nodes.size()) return false;
    for (size_t i = goal;; i = prev[i]) {
        way.push_back(g.nodes[i]);
        if (i == start) break;
    }
    std::reverse(way.begin(), way.end());
    // Do not walk back to the first node when the way already leads past it, nor past the destination at the end.
    if (way.size() > 1 && dist(from, way[1]) < dist(way[0], way[1])) way.erase(way.begin());
    if (way.size() > 1 && dist(to, way[way.size() - 2]) < dist(way.back(), way[way.size() - 2])) way.pop_back();
    way.push_back(to);
    return true;
}

void stickToward(float dx, float dz, float yaw, int8_t& sx, int8_t& sy) {
    const float local = std::atan2(dx, dz) - yaw;
    sx = static_cast<int8_t>(std::lround(80.0f * std::sin(local)));
    sy = static_cast<int8_t>(std::lround(-80.0f * std::cos(local)));
}

// ---- Commands -------------------------------------------------------------------------------------------------------

namespace {

bool parseUint(const std::string& s, uint32_t lo, uint32_t hi, uint32_t& out) {
    if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos) return false;
    const unsigned long v = std::strtoul(s.c_str(), nullptr, 10);
    if (v < lo || v > hi) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

bool parseStick(const std::string& s, int8_t& out) {
    uint32_t v = 0;
    const bool negative = !s.empty() && s[0] == '-';
    if (!parseUint(negative ? s.substr(1) : s, 0, negative ? 128 : 127, v)) return false;
    out = static_cast<int8_t>(negative ? -static_cast<int>(v) : static_cast<int>(v));
    return true;
}

bool parseCoordinate(const std::string& s, float& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtof(s.c_str(), &end);
    return *end == '\0' && std::isfinite(out) && std::fabs(out) <= 100000.0f;
}

// "A", "A+B", "START" or a hex mask written 0x....
bool parseButtons(const std::string& s, uint16_t& out) {
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        if (s.size() > 6 || s.find_first_not_of("0123456789abcdefABCDEF", 2) != std::string::npos) return false;
        out = static_cast<uint16_t>(std::strtoul(s.c_str() + 2, nullptr, 16));
        return out != 0;
    }
    static const struct { const char* name; uint16_t bit; } kNames[] = {
        {"left", 0x0001}, {"right", 0x0002}, {"down", 0x0004}, {"up", 0x0008}, {"z", 0x0010}, {"r", 0x0020}, {"l", 0x0040},
        {"a", 0x0100}, {"b", 0x0200}, {"x", 0x0400}, {"y", 0x0800}, {"start", 0x1000}};
    out = 0;
    size_t at = 0;
    while (at <= s.size()) {
        const size_t plus = s.find('+', at);
        const std::string word = lower(s.substr(at, plus == std::string::npos ? std::string::npos : plus - at));
        uint16_t bit = 0;
        for (const auto& n : kNames)
            if (word == n.name) bit = n.bit;
        if (!bit) return false;
        out = static_cast<uint16_t>(out | bit);
        if (plus == std::string::npos) return true;
        at = plus + 1;
    }
    return false;
}

bool parseLine(const std::vector<std::string>& w, TestCommand& c) {
    const std::string op = lower(w[0]);
    const size_t n = w.size() - 1;
    constexpr uint32_t kMaxCalls = 100000;
    if (op == "press") { c.op = CmdOp::Press; return n == 2 && parseButtons(w[1], c.buttons) && parseUint(w[2], 1, kMaxCalls, c.calls); }
    if (op == "stick") { c.op = CmdOp::Stick; return n == 3 && parseStick(w[1], c.sx) && parseStick(w[2], c.sy) && parseUint(w[3], 1, kMaxCalls, c.calls); }
    if (op == "wait") { c.op = CmdOp::Wait; return n == 1 && parseUint(w[1], 1, kMaxCalls, c.calls); }
    if (op == "walk" || op == "go") {
        c.op = op == "walk" ? CmdOp::Walk : CmdOp::Go;
        return n == 2 && parseCoordinate(w[1], c.to.x) && parseCoordinate(w[2], c.to.z);
    }
    if (op == "door" || op == "enter") {
        c.op = op == "door" ? CmdOp::DoorTo : CmdOp::Enter;
        uint32_t id = 0;
        if (n != 1 || !parseUint(w[1], 0, 100000, id)) return false;
        c.door = static_cast<int32_t>(id);
        return true;
    }
    if (op == "shot") {
        c.op = CmdOp::Shot;
        if (n != 1 || w[1].size() > 64) return false;
        for (const char ch : w[1])
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')) return false;
        c.name = w[1];
        return true;
    }
    if (op == "stop") { c.op = CmdOp::Stop; return n == 0; }
    if (op == "quit") { c.op = CmdOp::Quit; return n == 0; }
    return false;
}

}  // namespace

bool parseCommandFile(const std::string& text, CommandFile& out, std::string& err) {
    out = CommandFile();
    std::istringstream in(text);
    std::string line;
    bool numbered = false;
    uint32_t lineNumber = 0;
    while (std::getline(in, line)) {
        ++lineNumber;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        std::istringstream words(line);
        std::vector<std::string> w;
        for (std::string s; words >> s;) w.push_back(s);
        if (w.empty() || w[0][0] == '#') continue;
        if (!numbered) {
            if (w.size() != 1 || !parseUint(w[0], 0, 999999999, out.number)) { err = "bad command: the first line is not the number of the file"; return false; }
            numbered = true;
            continue;
        }
        TestCommand c;
        if (!parseLine(w, c)) {
            err = format("bad command: line %u: %.200s", lineNumber, line.c_str());
            out.commands.clear();
            return false;
        }
        c.text = line;
        out.commands.push_back(std::move(c));
    }
    if (!numbered) { err = "bad command: empty file"; return false; }
    return true;
}

// ---- The driver ------------------------------------------------------------------------------------------------------

void TestDriver::start(const CommandFile& file) {
    commands_ = file.commands;
    index_ = 0;
    number_ = file.number;
    loaded_ = true;
    failed_ = false;
    result_.clear();
    log_.clear();
    phase_ = Phase::Start;
    calls_ = 0;
    if (commands_.empty()) { result_ = "ok"; changed_ = true; }
}

void TestDriver::reject(uint32_t number, const std::string& why) {
    start(CommandFile{number, {}});
    failed_ = true;
    result_ = "failed: " + why;
}

const char* TestDriver::status() const {
    if (!loaded_) return "idle";
    if (busy()) return "running";
    return failed_ ? "failed" : "ok";
}

std::string TestDriver::current() const { return busy() ? commands_[index_].text : std::string(); }

bool TestDriver::takeChanged() {
    const bool c = changed_;
    changed_ = false;
    return c;
}

void TestDriver::next() {
    ++index_;
    phase_ = Phase::Start;
    calls_ = 0;
    changed_ = true;
    if (!busy() && !failed_) result_ = "ok";
}

void TestDriver::succeed(const GameView& v, const std::string& note) {
    std::string line = format("%zu %s: ok", index_ + 1, commands_[index_].text.c_str());
    if (v.hero) line += format(" at (%.2f, %.2f) scene %u", v.x, v.z, v.heroScene);
    if (!note.empty()) line += ", " + note;
    log_.push_back(line);
    next();
}

void TestDriver::fail(const GameView& v, const std::string& why) {
    std::string line = format("%zu %s: failed: %s", index_ + 1, commands_[index_].text.c_str(), why.c_str());
    if (v.hero) line += format(" at (%.2f, %.2f) scene %u", v.x, v.z, v.heroScene);
    log_.push_back(line);
    failed_ = true;
    result_ = "failed: " + line.substr(line.find(": failed: ") + 10) + " [command " + std::to_string(index_ + 1) + "]";
    index_ = commands_.size();
    phase_ = Phase::Start;
    changed_ = true;
}

std::optional<PadReading> TestDriver::step(const GameView& v) {
    while (busy()) {
        PadReading pad;
        pad.connected = true;
        if (run(commands_[index_], v, pad)) return pad;
    }
    return std::nullopt;
}

bool TestDriver::run(const TestCommand& c, const GameView& v, PadReading& pad) {
    switch (c.op) {
        case CmdOp::Press:
        case CmdOp::Stick:
        case CmdOp::Wait:
            if (calls_ >= c.calls) { succeed(v); return false; }
            ++calls_;
            if (c.op == CmdOp::Press) pad.buttons = c.buttons;
            if (c.op == CmdOp::Stick) { pad.stickX = c.sx; pad.stickY = c.sy; }
            return true;
        case CmdOp::Walk:
        case CmdOp::Go: {
            if (phase_ == Phase::Start) {
                if (!v.hero) { fail(v, "no hero in the current scene"); return false; }
                std::vector<Vec2> way{c.to};
                if (c.op == CmdOp::Go) {
                    if (v.scene != kOutdoorScene) { fail(v, "no path: go is for outdoors, use walk in a room"); return false; }
                    std::string err;
                    const PathGraph* g = hooks_.paths(err);
                    if (!g) { fail(v, "no path: " + err); return false; }
                    if (!planPath(*g, {v.x, v.z}, c.to, way)) { fail(v, "no path"); return false; }
                }
                beginWalk(v, std::move(way), 0.5f);
                phase_ = Phase::Walking;
            }
            const Nav nav = walk(v, pad);
            if (nav == Nav::Going) return true;
            if (nav == Nav::Arrived) succeed(v);
            else walkFailed(nav, v);
            return false;
        }
        case CmdOp::DoorTo:
        case CmdOp::Enter:
            return runDoor(c, v, pad);
        case CmdOp::Shot: {
            if (phase_ == Phase::Start) {
                hooks_.requestShot(c.name);
                phase_ = Phase::Waiting;
            }
            const long long frame = hooks_.shotFrame();
            if (frame >= 0) { succeed(v, c.name + ".bmp is presented frame " + std::to_string(frame)); return false; }
            if (frame == kShotFailed) { fail(v, "the picture could not be written"); return false; }
            if (++calls_ > 300) { fail(v, "timeout: no picture was presented"); return false; }
            return true;
        }
        case CmdOp::Stop:
            succeed(v);
            return false;
        case CmdOp::Quit:
            quit_ = true;
            succeed(v);
            return false;
    }
    return false;
}

void TestDriver::beginWalk(const GameView& v, std::vector<Vec2> way, float tolerance) {
    walk_ = Walk();
    walk_.way = std::move(way);
    walk_.tolerance = tolerance;
    walk_.scene = v.scene;
    float length = 0;
    Vec2 at{v.x, v.z};
    for (const Vec2& p : walk_.way) { length += dist(at, p); at = p; }
    // The hero runs about 0.14 units per call: four times that, plus a fixed allowance.
    walk_.limit = 900 + static_cast<uint32_t>(std::min(length, 20000.0f) * 30.0f);
    walk_.best = HUGE_VALF;
}

TestDriver::Nav TestDriver::walk(const GameView& v, PadReading& pad) {
    Walk& w = walk_;
    if (v.scene != w.scene) return Nav::SceneChanged;
    if (!v.hero) return ++w.noHero > 30 ? Nav::NoHero : Nav::Going;
    w.noHero = 0;
    const Vec2 here{v.x, v.z};
    if (w.haveLast && dist(here, w.last) > 8.0f) return Nav::SceneChanged;   // the game moved the hero
    if (++w.calls > w.limit) return Nav::Timeout;
    if (v.heroState != kHeroStateFree) {   // a short hold (landing from a door) is waited out
        w.haveLast = false;
        w.still = w.sinceBest = 0;
        return ++w.held > 90 ? Nav::Held : Nav::Going;
    }
    w.held = 0;

    while (w.at < w.way.size()) {
        const float tol = w.at + 1 == w.way.size() ? w.tolerance : 1.0f;
        if (dist(here, w.way[w.at]) > tol) break;
        ++w.at;
        w.best = HUGE_VALF;
        w.sinceBest = 0;
    }
    if (w.at == w.way.size()) return Nav::Arrived;
    const Vec2 target = w.way[w.at];
    const float d = dist(here, target);
    w.still = w.haveLast && dist(here, w.last) < 0.01f ? w.still + 1 : 0;
    w.last = here;
    w.haveLast = true;

    if (w.sideLeft == 0) {
        if (d < w.best - 0.2f) { w.best = d; w.sinceBest = 0; }
        else ++w.sinceBest;
        if (w.still > 15 || w.sinceBest > 60) {   // something holds the hero: a bounded number of side steps
            if (w.detours >= 12) return Nav::Blocked;
            ++w.detours;
            if (w.detours % 4 == 0) w.side = -w.side;
            w.sideHeading = std::atan2(target.x - here.x, target.z - here.z) + static_cast<float>(w.side) * 100.0f * kPi / 180.0f;   // a little away from it
            w.sideLeft = 14 + 6 * (w.detours / 2);
            w.sideStart = here;
            w.still = w.sinceBest = 0;
        }
    }
    if (w.sideLeft) {
        stickToward(std::sin(w.sideHeading), std::cos(w.sideHeading), v.cameraYaw, pad.stickX, pad.stickY);
        if (--w.sideLeft == 0) {
            if (dist(here, w.sideStart) < 0.5f) w.side = -w.side;   // that side is a wall too
            w.best = d;
            w.still = 0;
        }
        return Nav::Going;
    }
    stickToward(target.x - here.x, target.z - here.z, v.cameraYaw, pad.stickX, pad.stickY);
    return Nav::Going;
}

void TestDriver::walkFailed(Nav nav, const GameView& v) {
    switch (nav) {
        case Nav::Blocked: fail(v, "blocked"); break;
        case Nav::Timeout: fail(v, "timeout"); break;
        case Nav::SceneChanged: fail(v, "scene changed"); break;
        case Nav::Held: fail(v, format("blocked: the hero is held (state %u)", v.heroState)); break;
        case Nav::NoHero: fail(v, "no hero in the current scene"); break;
        case Nav::Going:
        case Nav::Arrived: break;
    }
}

// door ID: go to the record's arrival point, then push toward the door (opposite to the way the record faces) until the
// game shows "Door" on the A button; if it does not, try the other side once (the mansion's door lies that way).
// enter ID: the same, then A, then wait for the new scene and for the hero to be placed.
bool TestDriver::runDoor(const TestCommand& c, const GameView& v, PadReading& pad) {
    constexpr uint32_t kPushCalls = 40, kSettleCalls = 10, kPressCalls = 6;
    const bool prompt = v.hero && v.heroState == kHeroStateFree && v.aIcon == kDoorIcon;
    if (phase_ == Phase::Start) {
        if (!v.hero || v.heroState != kHeroStateFree) {
            if (++calls_ > 90) { fail(v, v.hero ? format("blocked: the hero is held (state %u)", v.heroState) : std::string("no hero in the current scene")); return false; }
            return true;
        }
        const std::vector<Door> doors = hooks_.doors();
        const auto found = std::find_if(doors.begin(), doors.end(), [&](const Door& d) { return d.id == c.door && doorInScene(d, v.scene); });
        if (found == doors.end()) { fail(v, format("no such door: %d in scene %u", c.door, v.scene)); return false; }
        door_ = *found;
        scene_ = v.scene;
        otherSide_ = false;
        presses_ = settles_ = 0;
        std::vector<Vec2> way{door_.at};
        if (v.scene == kOutdoorScene) {
            std::string err;
            const PathGraph* g = hooks_.paths(err);
            if (!g) { fail(v, "no path: " + err); return false; }
            if (!planPath(*g, {v.x, v.z}, door_.at, way)) { fail(v, "no path"); return false; }
        }
        beginWalk(v, std::move(way), 0.4f);
        phase_ = Phase::Walking;
        calls_ = 0;
    }
    // Until the A button has been pressed, leaving the scene is a failure.
    if ((phase_ == Phase::Walking || phase_ == Phase::Facing || phase_ == Phase::Settling) && v.scene != scene_) { fail(v, "scene changed"); return false; }

    if (phase_ == Phase::Walking) {
        const Nav nav = walk(v, pad);
        if (nav == Nav::Going) return true;
        if (nav != Nav::Arrived) { walkFailed(nav, v); return false; }
        phase_ = Phase::Facing;
        calls_ = 0;
    }
    if (phase_ == Phase::Facing) {
        if (prompt) {
            phase_ = Phase::Settling;
            calls_ = 0;
        } else if (calls_ < kPushCalls) {
            ++calls_;
            const float sign = otherSide_ ? 1.0f : -1.0f;
            stickToward(sign * door_.dir.x, sign * door_.dir.z, v.cameraYaw, pad.stickX, pad.stickY);
            return true;
        } else if (!otherSide_) {
            otherSide_ = true;
            beginWalk(v, {door_.at}, 0.4f);
            phase_ = Phase::Walking;
            return true;   // one neutral call, then walk back
        } else {
            fail(v, format("no transition: no Door prompt at door %d", c.door));
            return false;
        }
    }
    if (phase_ == Phase::Settling) {
        if (calls_ < kSettleCalls) { ++calls_; return true; }
        if (!prompt) {
            if (++settles_ > 3) { fail(v, format("no transition: the Door prompt does not stay at door %d", c.door)); return false; }
            phase_ = Phase::Facing;
            calls_ = 0;
            return true;
        }
        if (c.op == CmdOp::DoorTo) { succeed(v, otherSide_ ? "facing the door (the far side of the arrival point)" : "facing the door"); return false; }
        phase_ = Phase::Pressing;
        calls_ = 0;
    }
    if (phase_ == Phase::Pressing) {
        if (calls_ < kPressCalls) {
            ++calls_;
            pad.buttons = 0x0100;
            return true;
        }
        ++presses_;
        phase_ = Phase::Waiting;
        wait_ = idle_ = message_ = 0;
    }
    if (phase_ == Phase::Waiting) {
        if (v.scene != scene_) {
            phase_ = Phase::Arriving;
            wait_ = stable_ = message_ = 0;
        } else {
            if (++wait_ > 1800) { fail(v, format("timeout: no new scene (hero state %u)", v.heroState)); return false; }
            if (v.heroState == kHeroStateMessage) {
                idle_ = 0;
                if (++message_ > 45) { fail(v, "locked: the door only shows a message"); return false; }
            } else if (v.heroState == kHeroStateFree) {
                if (++idle_ > 45) {   // the press had no effect
                    if (presses_ >= 3 || !prompt) { fail(v, format("no transition after %u presses of A", presses_)); return false; }
                    phase_ = Phase::Pressing;
                    calls_ = 0;
                }
            } else {
                idle_ = 0;
            }
            return true;
        }
    }
    if (phase_ == Phase::Arriving) {
        const bool placed = v.hero && v.heroScene == v.scene && v.heroState == kHeroStateFree;
        if (placed && dist({v.x, v.z}, last_) < 0.01f) ++stable_;
        else stable_ = 0;
        last_ = {v.x, v.z};
        if (stable_ >= 20) { succeed(v); return false; }
        message_ = v.hero && v.heroState == kHeroStateMessage ? message_ + 1 : 0;
        if (message_ > 90) { fail(v, "held: a new scene was entered and a message or story scene holds the hero"); return false; }
        if (++wait_ > 3600) { fail(v, format("timeout: the hero was not placed in scene %u (state %u)", v.scene, v.heroState)); return false; }
        return true;
    }
    return true;
}

// ---- Record ----------------------------------------------------------------------------------------------------------

void addToRecord(std::vector<PadStep>& record, uint32_t call, const PadReading& pad) {
    if (!pad.buttons && !pad.stickX && !pad.stickY) return;
    if (!record.empty() && record.back().to + 1 == call && record.back().buttons == pad.buttons && record.back().sx == pad.stickX &&
        record.back().sy == pad.stickY) {
        record.back().to = call;
        return;
    }
    record.push_back({call, call, pad.buttons, pad.stickX, pad.stickY});
}

// ---- Start-up --------------------------------------------------------------------------------------------------------

bool isOwnerCard(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    // The same file as the card in this folder's saves, by whatever name (links, short names, other spellings).
    if (fs::equivalent(fs::path(path), fs::path("saves") / "memcard_a.raw", ec)) return true;
    // A card of that name in a folder named saves, from wherever the host runs, also before it exists.
    fs::path full = fs::weakly_canonical(fs::absolute(fs::path(path), ec), ec);
    if (ec || full.empty()) full = fs::path(path).lexically_normal();
    std::string name = lower(full.filename().string()), folder = lower(full.parent_path().filename().string());
    const size_t stream = name.find(':');   // memcard_a.raw::$DATA is the same data
    if (stream != std::string::npos) name.erase(stream);
    const auto trim = [](std::string& s) { while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back(); };
    trim(name);
    trim(folder);
    return name == "memcard_a.raw" && folder == "saves";
}

bool checkTestControlStart(const TestControlStart& s, std::string& err) {
    std::error_code ec;
    if (s.dir.empty()) err = "--test-control needs a folder";
    else if (!std::filesystem::is_directory(s.dir, ec)) err = "--test-control: " + s.dir + " is not a folder";
    else if (!s.memcardGiven) err = "--test-control needs an explicit --memcard (a copy of a test card, or none)";
    else if (!s.memcard.empty() && s.memcard != "none" && isOwnerCard(s.memcard)) err = "--test-control refuses the owner's card saves/memcard_a.raw";
    else if (s.padXInput) err = "--test-control cannot be combined with --pad xinput";
    else if (s.padScript) err = "--test-control cannot be combined with AWL_PAD_SCRIPT";
    else if (s.bench) err = "--test-control cannot be combined with --bench";
    else return true;
    return false;
}

// ---- Host side -------------------------------------------------------------------------------------------------------

namespace {

bool readWhole(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

// Writes a temporary file and renames it over the target, so the client never reads half a file. False when the target
// is open elsewhere; the caller tries again later.
bool replaceFile(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out || !out.write(text.data(), static_cast<std::streamsize>(text.size()))) return false;
    }
    return MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

}  // namespace

TestControl::TestControl(Setup setup)
    : s_(std::move(setup)),
      driver_(TestDriver::Hooks{
          [this] { return readDoors(GuestMem(s_.mem)); },
          [this](std::string& err) -> const PathGraph* {
              if (!pathsLoaded_) pathsLoaded_ = loadWorldPaths(s_.discDir, paths_, err);
              return pathsLoaded_ ? &paths_ : nullptr;
          },
          [this](const std::string& name) { s_.requestShot(s_.dir + "/" + name + ".bmp"); },
          [this] { return s_.shotFrame(); }}) {
    // A command file or record of an earlier run must not be taken for this one.
    for (const char* name : {"/cmd.txt", "/state.txt", "/record.pad"}) DeleteFileA((s_.dir + name).c_str());
    writeState(view());   // ready: a command file written from now on is read
}

GameView TestControl::view() const { return readGameView(GuestMem(s_.mem), *s_.r13); }

bool TestControl::take(bool onlyUrgent) {
    const std::string cmd = s_.dir + "/cmd.txt", taken = s_.dir + "/cmd.taken";
    if (GetFileAttributesA(cmd.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    std::string text, err;
    CommandFile file;
    if (onlyUrgent) {   // while commands run, only a file that begins with stop or quit is taken
        if (!readWhole(cmd, text) || !parseCommandFile(text, file, err) || file.commands.empty()) return false;
        const CmdOp first = file.commands.front().op;
        if (first != CmdOp::Stop && first != CmdOp::Quit) return false;
    }
    if (!MoveFileExA(cmd.c_str(), taken.c_str(), MOVEFILE_REPLACE_EXISTING) || !readWhole(taken, text)) return false;
    DeleteFileA(taken.c_str());
    lowestSpeed_ = -1;
    sampleSpeed();   // the lowest since this file started begins with the speed now
    if (parseCommandFile(text, file, err)) driver_.start(file);
    else driver_.reject(file.number, err);
    stateDirty_ = true;
    return true;
}

std::string TestControl::stateText(const GameView& v) const {
    std::string t;
    t += format("command=%u\nstatus=%s\nresult=%s\n", driver_.number(), driver_.status(), driver_.result().c_str());
    t += "running=" + driver_.current() + "\n";
    for (const std::string& line : driver_.log()) t += "done=" + line + "\n";
    t += format("call=%u\nframe=%llu\nscene=%u\n", call_, static_cast<unsigned long long>(s_.presented()), v.scene);
    if (v.hero) {
        float heading = std::atan2(v.headX, v.headZ) * 180.0f / kPi;
        if (heading < 0) heading += 360.0f;
        t += format("hero=%.2f %.2f %.2f\nheading=%.0f\nhero_scene=%u\nhero_state=%u\n", v.x, v.y, v.z, heading, v.heroScene, v.heroState);
        t += format("a_button=%u icon %u%s\n", v.aLabel, v.aIcon, v.aIcon == kDoorIcon ? " Door" : "");
    } else {
        t += "hero=none\n";
    }
    if (v.hero) {   // the door numbers of this scene, nearest first, with their distance
        std::vector<std::pair<float, int32_t>> nearby;
        for (const Door& d : readDoors(GuestMem(s_.mem)))
            if (doorInScene(d, v.scene)) nearby.push_back({dist({v.x, v.z}, d.at), d.id});
        std::sort(nearby.begin(), nearby.end());
        nearby.erase(std::unique(nearby.begin(), nearby.end()), nearby.end());
        t += "doors=";
        for (size_t i = 0; i < nearby.size() && i < 40; ++i) t += format("%s%d:%.1f", i ? " " : "", nearby[i].second, nearby[i].first);
        t += "\n";
    }
    if (v.haveClock) t += format("day=%u\nclock=%02u:%02u\n", v.day, v.hour, v.minute);
    if (v.haveWeather) t += format("weather=%u\n", v.weather);
    if (s_.window) {
        t += format("speed=%d\nspeed_low=%d\n", s_.speedPercent(), lowestSpeed_);
        t += paused_ ? "paused=minimized (the game does not run)\n" : "paused=no\n";
    }
    if (!ended_.empty()) t += "ended=" + ended_ + "\n";
    return t;
}

void TestControl::writeState(const GameView& v) {
    stateDirty_ = !replaceFile(s_.dir + "/state.txt", stateText(v));
    stateAt_ = GetTickCount64();
}

void TestControl::writeRecord() {
    recordAt_ = GetTickCount64();
    const uint32_t to = record_.empty() ? 0 : record_.back().to;
    if (record_.size() == recordedSteps_ && to == recordedTo_) return;
    if (replaceFile(s_.dir + "/record.pad", formatPadScript(record_))) { recordedSteps_ = record_.size(); recordedTo_ = to; }
}

void TestControl::sampleSpeed() {
    if (!s_.window) return;
    const int speed = s_.speedPercent();
    if (speed >= 0 && (lowestSpeed_ < 0 || speed < lowestSpeed_)) lowestSpeed_ = speed;
}

PadReading TestControl::padRead() {
    ++call_;
    sampleSpeed();
    const GameView v = view();
    PadReading pad;
    pad.connected = true;
    take(driver_.busy());
    for (;;) {
        const std::optional<PadReading> out = driver_.step(v);
        if (driver_.takeChanged()) {
            writeState(v);
            writeRecord();
        }
        if (driver_.quitRequested()) {
            finish("quit");
            s_.quit();
            return pad;
        }
        if (out) { pad = *out; break; }
        if (s_.window) break;   // never holds the game: neutral until the next command
        // Without a window the game waits here for the next command file.
        writeRecord();
        writeState(v);
        while (!take(false)) {
            Sleep(20);
            if (stateDirty_) writeState(v);
        }
    }
    addToRecord(record_, call_, pad);
    const uint64_t now = GetTickCount64();
    if (stateDirty_ || now - stateAt_ >= 500) writeState(v);
    if (now - recordAt_ >= 1000) writeRecord();
    return pad;
}

void TestControl::onPause(bool paused) {
    paused_ = paused;
    writeState(view());
}

void TestControl::finish(const std::string& how) {
    if (!ended_.empty()) return;
    ended_ = how;
    writeRecord();
    writeState(view());
    for (int i = 0; i < 50 && stateDirty_; ++i) { Sleep(20); writeState(view()); }
}

}  // namespace awl::hle
