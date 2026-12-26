// Tests of awl-host --test-control: command files, path planning, steering, door choice and the named failures, the record
// that replays as a pad script, the start-up refusals and the file channel. No game files: the doors, paths and guest memory
// are small synthetic ones laid out as docs/research/test-control.md describes, and the game is a little model of what was
// observed in it (the stick is camera-relative and "down" walks toward +z at yaw 0, the hero covers about 0.14 units per
// call, the A button shows "Door" when the hero faces a door, a locked door holds the hero with a message).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include "pad_source.h"
#include "test_control.h"

namespace awl::rt {
// The runtime references the generated function table; these tests execute no recompiled code.
static void dummyFn(Ctx&) {}
const FnEntry kFunctions[] = {{0x80000000, dummyFn}};
const uint32_t kFunctionCount = 1;
}  // namespace awl::rt

using namespace awl;
using namespace awl::hle;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

bool starts(const std::string& s, const char* head) { return s.rfind(head, 0) == 0; }
bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
float apart(Vec2 a, Vec2 b) { return std::hypot(a.x - b.x, a.z - b.z); }

CommandFile commands(const char* text) {
    CommandFile f;
    std::string err;
    if (!parseCommandFile(text, f, err)) std::fprintf(stderr, "test command file refused: %s\n", err.c_str());
    return f;
}

// ---- command files -------------------------------------------------------------------------------------------------
void testParse() {
    CommandFile f;
    std::string err;
    CHECK(parseCommandFile("17\r\n# a comment\n\npress A+B 3\r\nstick -80 127 4\nwait 5\nwalk 1.5 -2\ngo 100 200\ndoor 20\n"
                           "enter 16\nshot bar_front-1\nstop\nquit\n", f, err));
    CHECK(f.number == 17 && f.commands.size() == 10);
    CHECK(f.commands[0].op == CmdOp::Press && f.commands[0].buttons == 0x0300 && f.commands[0].calls == 3);
    CHECK(f.commands[1].op == CmdOp::Stick && f.commands[1].sx == -80 && f.commands[1].sy == 127 && f.commands[1].calls == 4);
    CHECK(f.commands[2].op == CmdOp::Wait && f.commands[2].calls == 5);
    CHECK(f.commands[3].op == CmdOp::Walk && f.commands[3].to.x == 1.5f && f.commands[3].to.z == -2.0f);
    CHECK(f.commands[4].op == CmdOp::Go && f.commands[5].op == CmdOp::DoorTo && f.commands[5].door == 20);
    CHECK(f.commands[6].op == CmdOp::Enter && f.commands[6].door == 16);
    CHECK(f.commands[7].op == CmdOp::Shot && f.commands[7].name == "bar_front-1");
    CHECK(f.commands[8].op == CmdOp::Stop && f.commands[9].op == CmdOp::Quit);
    // the SDK's button bits
    CHECK(parseCommandFile("1\npress start 1\npress 0x0010 1\npress up+Left 1\n", f, err));
    CHECK(f.commands[0].buttons == 0x1000 && f.commands[1].buttons == 0x0010 && f.commands[2].buttons == 0x0009);
    // one bad line refuses the whole file, and the file keeps its number for the report
    for (const char* bad : {"jump 1", "press C 3", "press A 0", "press 0x0000 1", "stick 200 0 1", "stick 0 -129 1", "wait", "wait -1",
                            "walk 1", "walk a b", "walk nan 0", "enter x", "enter 1 2", "shot ..\\x", "shot a/b", "stop now"}) {
        CHECK(!parseCommandFile(std::string("7\nwait 1\n") + bad + "\n", f, err));
        CHECK(f.number == 7 && f.commands.empty() && starts(err, "bad command: line 3:"));
    }
    CHECK(!parseCommandFile("", f, err) && starts(err, "bad command"));
    CHECK(!parseCommandFile("wait 1\n", f, err) && starts(err, "bad command"));
}

// ---- steering and paths --------------------------------------------------------------------------------------------
void testStick() {
    int8_t x = 1, y = 1;
    stickToward(0, 1, 0, x, y);
    CHECK(x == 0 && y == -80);
    stickToward(0, -1, 0, x, y);
    CHECK(x == 0 && y == 80);
    stickToward(1, 0, 0, x, y);
    CHECK(x == 80 && y == 0);
    stickToward(1, 0, 1.5707964f, x, y);   // the camera turned a quarter: the same world direction is now "down"
    CHECK(x == 0 && y == -80);
}

// A corridor shaped like an L: (0,0) - (10,0) - (20,0) - (20,10) - (20,20), and one node on its own far away.
PathGraph corner() {
    PathGraph g;
    g.nodes = {{0, 0}, {10, 0}, {20, 0}, {20, 10}, {20, 20}, {200, 200}};
    g.links = {{1}, {0, 2}, {1, 3}, {2, 4}, {3}, {}};
    return g;
}

void testPlan() {
    const PathGraph g = corner();
    std::vector<Vec2> way;
    CHECK(planPath(g, {0, 1}, {21, 19}, way));
    CHECK(way.size() >= 4 && apart(way.back(), {21, 19}) == 0);
    bool turns = false;
    for (const Vec2& p : way) turns = turns || apart(p, {20, 0}) == 0;
    CHECK(turns);
    // starting between two nodes, the way does not first go back
    CHECK(planPath(g, {8, 0}, {20, 10}, way));
    CHECK(!way.empty() && way.front().x >= 8);
    CHECK(planPath(g, {1, 1}, {3, 1}, way) && way.size() == 1);   // a short hop
    CHECK(!planPath(g, {0, 0}, {201, 201}, way));                 // not connected
    CHECK(!planPath(PathGraph(), {0, 0}, {50, 50}, way));
}

void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
    b[at] = uint8_t(v >> 24); b[at + 1] = uint8_t(v >> 16); b[at + 2] = uint8_t(v >> 8); b[at + 3] = uint8_t(v);
}
void putF(std::vector<uint8_t>& b, size_t at, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    put32(b, at, v);
}

// Two nodes linked both ways: header, 2 nodes of 20 bytes from 24, 2 links of 8 bytes from 64.
std::vector<uint8_t> pathFile() {
    std::vector<uint8_t> b(80, 0);
    put32(b, 0, 0xF0E1F4E8u); put32(b, 4, 2); put32(b, 8, 2); put32(b, 16, 24); put32(b, 20, 64);
    putF(b, 24, 1.0f); putF(b, 28, 2.0f); put32(b, 36, 1); put32(b, 40, 0);
    putF(b, 44, 3.0f); putF(b, 48, 4.0f); put32(b, 56, 1); put32(b, 60, 8);
    put32(b, 64, 20); putF(b, 68, 2.8f);
    put32(b, 72, 0); putF(b, 76, 2.8f);
    return b;
}

void testPathFile() {
    std::vector<uint8_t> b = pathFile();
    PathGraph g;
    std::string err;
    CHECK(parsePathFile(b.data(), b.size(), g, err));
    CHECK(g.nodes.size() == 2 && g.nodes[1].x == 3.0f && g.nodes[1].z == 4.0f);
    CHECK(g.links.size() == 2 && g.links[0] == std::vector<uint32_t>{1} && g.links[1] == std::vector<uint32_t>{0});
    CHECK(!parsePathFile(b.data(), b.size() - 1, g, err));          // cut short
    CHECK(!parsePathFile(b.data(), 20, g, err));
    auto broken = [&](size_t at, uint32_t value) {
        std::vector<uint8_t> c = pathFile();
        put32(c, at, value);
        PathGraph out;
        return !parsePathFile(c.data(), c.size(), out, err) && !err.empty();
    };
    CHECK(broken(0, 0));                 // not a path file
    CHECK(broken(4, 0xFFFFFFFFu));       // node count
    CHECK(broken(8, 1000));              // link count
    CHECK(broken(16, 0xFFFFFFF0u));      // node offset
    CHECK(broken(36, 3));                // more links than there are
    CHECK(broken(40, 4));                // link offset not on a link
    CHECK(broken(64, 40));               // link to a third node
    CHECK(broken(64, 21));               // link into the middle of a node

    // the flat archive around it: header, root node, one file node, names, data
    std::vector<uint8_t> a(0x60 + b.size(), 0);
    const std::string names = std::string("\0path_WorldMap.pth\0", 19);
    put32(a, 0, 0x55AA382Du); put32(a, 4, 0x20); put32(a, 8, 24 + 19); put32(a, 12, 0x60);
    put32(a, 0x20, 0x01000000u); put32(a, 0x28, 2);
    put32(a, 0x2C, 1); put32(a, 0x30, 0x60); put32(a, 0x34, static_cast<uint32_t>(b.size()));
    std::memcpy(a.data() + 0x38, names.data(), names.size());
    std::memcpy(a.data() + 0x60, b.data(), b.size());
    CHECK(parsePathArchive(a, "path_WorldMap.pth", g, err) && g.nodes.size() == 2);
    CHECK(!parsePathArchive(a, "other.pth", g, err));
    a.resize(0x40);
    CHECK(!parsePathArchive(a, "path_WorldMap.pth", g, err));
}

// ---- guest memory --------------------------------------------------------------------------------------------------
constexpr uint32_t kR13 = 0x8034E9C0;

struct Guest {
    std::vector<uint8_t> mem = std::vector<uint8_t>(rt::kMem1Size, 0);
    GuestMem g{mem.data()};
    uint32_t r13 = kR13;
    void wf(uint32_t a, float f) {
        uint32_t v;
        std::memcpy(&v, &f, 4);
        g.w32(a, v);
    }
    void door(uint32_t index, int32_t id, int32_t scene, float x, float z, float dx, float dz) {
        const uint32_t a = 0x80299FB0 + index * 60;
        g.w32(a, static_cast<uint32_t>(id));
        g.w32(a + 4, static_cast<uint32_t>(scene));
        wf(a + 8, x); wf(a + 16, z); wf(a + 20, dx); wf(a + 28, dz);
    }
    // A hero in a room (scene object +0x20) or on the world map (+0x24).
    void hero(uint32_t slot, uint32_t scene) {
        const uint32_t manager = 0x80400000, object = 0x80410000, h = 0x80420000;
        g.w32(r13 - 0x57B8, manager);
        g.w32(manager + 0x4C, object);
        g.w32(manager + 0x68, scene);
        g.w32(object + 0x20, 0); g.w32(object + 0x24, 0);
        g.w32(object + slot, h);
        g.w32(h + 0x80, 0x8029FF3C);
        g.w32(h + 0x14, h + 0x15B8);
        wf(h + 0x4C, 1.5f); wf(h + 0x50, 0.25f); wf(h + 0x54, -2.0f);
        wf(h + 0x58, 1.0f); wf(h + 0x60, 0.0f);
        g.w32(h + 0x64, scene);
        g.w32(h + 0x1364, 1);
        g.w32(h + 0x13C, 51);
        g.w8(0x8024F694 + 51, 2);
    }
};

void testGameView() {
    Guest m;
    GameView none = readGameView(m.g, m.r13);
    CHECK(!none.hero && !none.haveClock && !none.haveWeather);
    for (const uint32_t slot : {0x20u, 0x24u}) {
        m.hero(slot, slot == 0x20 ? 3 : 1);
        const GameView v = readGameView(m.g, m.r13);
        CHECK(v.hero && v.x == 1.5f && v.y == 0.25f && v.z == -2.0f && v.headX == 1.0f);
        CHECK(v.scene == (slot == 0x20 ? 3u : 1u) && v.heroScene == v.scene && v.heroState == 1);
        CHECK(v.aLabel == 51 && v.aIcon == 2);
    }
    m.g.w32(0x80420000 + 0x80, 0);   // not the hero's class: no hero rather than a wrong position
    CHECK(!readGameView(m.g, m.r13).hero);

    m.g.w32(m.r13 - 0x57A8, 0x80430000);
    m.g.w32(0x80430000, 1 * 864000 + 15 * 36000 + 34 * 600);   // second day, 3:34 PM
    m.g.w32(m.r13 - 0x57EC, 0x80440000);
    m.g.w32(0x80440000 + 0x20, 2);
    m.g.w32(m.r13 - 0x5794, 0x80450000);
    m.wf(0x80450000 + 0x1C, 0.5f);
    const GameView v = readGameView(m.g, m.r13);
    CHECK(v.haveClock && v.day == 2 && v.hour == 15 && v.minute == 34);
    CHECK(v.haveWeather && v.weather == 2 && v.cameraYaw == 0.5f);

    m.door(0, 20, 1, 10, 20, 0, 1);
    m.door(1, -1, 1, 0, 0, 0, 0);        // placeholder
    m.door(2, 85, 0x25, 1, -1, 1, 0);
    m.door(106, 7, 3, 4, 5, 0, -1);
    const std::vector<Door> doors = readDoors(m.g);
    CHECK(doors.size() == 3 && doors[0].id == 20 && doors[0].at.z == 20 && doors[0].dir.z == 1 && doors[2].id == 7);
    CHECK(doorInScene(doors[0], 1) && !doorInScene(doors[0], 3));
    CHECK(doorInScene(doors[1], 0x25) && doorInScene(doors[1], 0x26) && !doorInScene(doors[1], 1));   // the calendar pair
}

// ---- the driver against a model of the game ------------------------------------------------------------------------
enum class Lock { Opens, Locked, Deaf, Stuck, Story };

struct World {
    Vec2 at{5, 5};
    uint32_t scene = 3, state = 1;
    float headX = 0, headZ = 1;
    float yaw = 0.7f, speed = 0.14f;
    bool hero = true;
    std::vector<Door> doors{{4, 3, {0, 0}, {0, 1}}, {7, 9, {30, 30}, {0, 1}}};
    float doorSide = -1;                 // the door lies at -dir of the arrival point; the mansion's at +dir
    bool prompts = true;
    Lock lock = Lock::Opens;
    std::function<bool(Vec2)> wall = [](Vec2) { return false; };
    PathGraph graph;
    bool havePaths = true;

    int presses = 0;                     // separate presses of A
    bool aHeld = false;
    int transition = 0;
    long long shot = TestDriver::kShotPending;
    std::string shotName;
    std::vector<Vec2> trail;
    int calls = 0;

    TestDriver driver{TestDriver::Hooks{
        [this] { return doors; },
        [this](std::string& err) -> const PathGraph* {
            if (!havePaths) { err = "cannot read it"; return nullptr; }
            return &graph;
        },
        [this](const std::string& name) { shotName = name; },
        [this] { return shot; }}};

    bool facingDoor() const {
        const Door& d = doors[0];
        return prompts && scene == 3 && state == 1 && apart(at, d.at) < 1.5f && (headX * d.dir.x + headZ * d.dir.z) * doorSide > 0.7f;
    }

    GameView view() const {
        GameView v;
        v.hero = hero;
        v.x = at.x; v.z = at.z;
        v.headX = headX; v.headZ = headZ;
        v.scene = scene; v.heroScene = scene;
        v.heroState = state;
        v.aIcon = facingDoor() ? kDoorIcon : 0;
        v.cameraYaw = yaw;
        return v;
    }

    void advance(const PadReading& pad) {
        ++calls;
        const bool a = (pad.buttons & 0x0100) != 0;
        if (a && !aHeld) {
            ++presses;
            if (facingDoor() && lock != Lock::Deaf) {
                state = lock == Lock::Locked ? kHeroStateMessage : 51;
                transition = 30;
            }
        }
        aHeld = a;
        if (state == 51 && lock != Lock::Stuck && --transition == 0) {
            scene = 18; state = 41; transition = 12; at = {-1.9f, -1.0f};
        } else if (state == 41 && --transition == 0) {
            state = lock == Lock::Story ? kHeroStateMessage : 1;
        }
        if (state != 1 || (!pad.stickX && !pad.stickY)) return;
        const float heading = std::atan2(static_cast<float>(pad.stickX), static_cast<float>(-pad.stickY)) + yaw;
        headX = std::sin(heading); headZ = std::cos(heading);
        const Vec2 to{at.x + speed * headX, at.z + speed * headZ};
        if (!wall(to)) at = to;
        trail.push_back(at);
    }

    // Runs a command file to its end.
    void run(const char* text) {
        driver.start(commands(text));
        for (int i = 0; i < 20000; ++i) {
            const auto pad = driver.step(view());
            if (!pad) return;
            advance(*pad);
        }
        CHECK(!"the command file did not end");
    }
    const std::string& result() const { return driver.result(); }
};

void testDoors() {
    {
        World w;
        w.run("3\nenter 4\nwait 2\n");
        CHECK(w.result() == "ok" && std::string(w.driver.status()) == "ok" && w.driver.number() == 3);
        CHECK(w.scene == 18 && w.state == 1 && w.presses == 1);
        CHECK(w.driver.log().size() == 2 && starts(w.driver.log()[0], "1 enter 4: ok at (") && has(w.driver.log()[0], "scene 18"));
    }
    {
        World w;                       // the door on the other side of the arrival point
        w.doorSide = 1;
        w.run("1\nenter 4\n");
        CHECK(w.result() == "ok" && w.scene == 18);
    }
    {
        World w;                       // "door" only goes there
        w.run("1\ndoor 4\n");
        CHECK(w.result() == "ok" && w.scene == 3 && w.presses == 0 && w.facingDoor() && apart(w.at, {0, 0}) < 1.5f);
    }
    {
        World w;
        w.lock = Lock::Locked;
        w.run("1\nenter 4\nwait 2\n");
        CHECK(starts(w.result(), "failed: locked") && std::string(w.driver.status()) == "failed");
        CHECK(w.scene == 3 && w.driver.log().size() == 1);   // the rest of the file is dropped
    }
    {
        World w;                       // unknown number, and a number that belongs to another scene
        w.run("1\nenter 999\nwait 2\n");
        CHECK(starts(w.result(), "failed: no such door: 999 in scene 3") && w.calls == 0 && w.driver.log().size() == 1);
        w.run("2\ndoor 7\n");
        CHECK(starts(w.result(), "failed: no such door: 7 in scene 3"));
    }
    {
        World w;
        w.lock = Lock::Deaf;
        w.run("1\nenter 4\n");
        CHECK(starts(w.result(), "failed: no transition after 3 presses of A") && w.presses == 3 && w.scene == 3);
    }
    {
        World w;
        w.prompts = false;
        w.run("1\nenter 4\n");
        CHECK(starts(w.result(), "failed: no transition: no Door prompt at door 4") && w.presses == 0);
    }
    {
        World w;                       // the door starts to open and nothing follows
        w.lock = Lock::Stuck;
        w.run("1\nenter 4\n");
        CHECK(starts(w.result(), "failed: timeout: no new scene"));
    }
    {
        World w;                       // the new scene opens with a message or story scene: not reported as arrived
        w.lock = Lock::Story;
        w.run("1\nenter 4\n");
        CHECK(starts(w.result(), "failed: held") && w.scene == 18);
    }
}

void testWalk() {
    {
        World w;
        w.run("1\nwalk -6 -3\n");
        CHECK(w.result() == "ok" && apart(w.at, {-6, -3}) <= 0.5f);
    }
    {
        World w;                       // a post in the way: a side step gets round it
        w.wall = [](Vec2 p) { return apart(p, {0, 5}) < 0.8f; };
        w.run("1\nwalk -5 5\n");
        CHECK(w.result() == "ok" && apart(w.at, {-5, 5}) <= 0.5f);
    }
    {
        World w;
        w.wall = [](Vec2 p) { return apart(p, {5, 5}) > 1.0f; };   // shut in
        w.run("1\nwalk -6 -3\nwait 1\n");
        CHECK(starts(w.result(), "failed: blocked") && w.driver.log().size() == 1 && has(w.driver.log()[0], "at (") && w.calls < 3000);
    }
    {
        World w;
        w.speed = 0.011f;              // it gets nearer all the time, but far too slowly
        w.run("1\nwalk 65 5\n");
        CHECK(starts(w.result(), "failed: timeout"));
    }
    {
        World w;
        w.driver.start(commands("1\nwalk -6 -3\n"));
        for (int i = 0; i < 20; ++i) w.advance(*w.driver.step(w.view()));
        w.scene = 1;
        CHECK(!w.driver.step(w.view()) && starts(w.result(), "failed: scene changed"));
    }
    {
        World w;
        w.state = kHeroStateMessage;
        w.run("1\nwalk -6 -3\n");
        CHECK(starts(w.result(), "failed: blocked: the hero is held"));
    }
    {
        World w;
        w.hero = false;
        w.run("1\nwalk -6 -3\n");
        CHECK(starts(w.result(), "failed: no hero"));
    }
}

void testGo() {
    World w;
    w.scene = 1;
    w.at = {0, 1};
    w.graph = corner();
    // the L's inside is a house: only the corridor can be walked
    w.wall = [](Vec2 p) { return p.x < 18 && p.z > 2; };
    w.run("1\ngo 21 19\n");
    CHECK(w.result() == "ok" && apart(w.at, {21, 19}) <= 0.5f);
    bool throughCorner = false;
    for (const Vec2& p : w.trail) throughCorner = throughCorner || apart(p, {20, 0}) <= 1.0f;
    CHECK(throughCorner);
    w.run("2\ngo 201 201\n");
    CHECK(starts(w.result(), "failed: no path"));
    w.havePaths = false;
    w.run("3\ngo 0 0\n");
    CHECK(starts(w.result(), "failed: no path: cannot read it"));
    w.scene = 3;
    w.run("4\ngo 0 0\n");
    CHECK(starts(w.result(), "failed: no path: go is for outdoors"));
}

void testSimpleCommands() {
    World w;
    w.driver.start(commands("1\npress A 3\nstick 10 -20 2\nwait 2\n"));
    CHECK(std::string(w.driver.status()) == "running" && w.driver.current() == "press A 3");
    std::vector<PadReading> got;
    while (auto pad = w.driver.step(w.view())) got.push_back(*pad);
    CHECK(got.size() == 7);
    CHECK(got[0].buttons == 0x0100 && got[2].buttons == 0x0100 && got[3].buttons == 0 && got[3].stickX == 10 && got[4].stickY == -20);
    CHECK(got[5].buttons == 0 && got[5].stickX == 0 && got[5].connected);
    CHECK(w.result() == "ok" && w.driver.takeChanged() && !w.driver.takeChanged());

    // stop drops what is queued
    w.driver.start(commands("2\nwait 100\nwait 100\n"));
    CHECK(w.driver.step(w.view()));
    w.driver.start(commands("3\nstop\n"));
    CHECK(!w.driver.step(w.view()) && w.result() == "ok" && w.driver.number() == 3 && !w.driver.quitRequested());

    w.driver.reject(4, "bad command: line 2: fly");
    CHECK(std::string(w.driver.status()) == "failed" && w.result() == "failed: bad command: line 2: fly" && w.driver.number() == 4);

    w.driver.start(commands("5\nshot one\nwait 1\n"));
    CHECK(w.driver.step(w.view()) && w.shotName == "one");
    w.shot = 1234;
    CHECK(w.driver.step(w.view()));   // the shot is done; this call is the wait's
    CHECK(has(w.driver.log()[0], "one.bmp is presented frame 1234"));
    w.shot = TestDriver::kShotFailed;
    w.run("6\nshot two\n");
    CHECK(starts(w.result(), "failed: the picture could not be written"));
    w.shot = TestDriver::kShotPending;
    w.run("7\nshot three\n");
    CHECK(starts(w.result(), "failed: timeout: no picture"));

    w.run("8\nquit\nwait 5\n");
    CHECK(w.driver.quitRequested());
}

// ---- the record and the pad script ----------------------------------------------------------------------------------
void testRecord() {
    std::vector<PadStep> record;
    std::vector<PadReading> given(400);
    for (size_t i = 10; i < 20; ++i) given[i].buttons = 0x0100;
    for (size_t i = 20; i < 200; ++i) { given[i].stickX = static_cast<int8_t>(i % 3 ? 80 : -128); given[i].stickY = -80; }
    given[399].buttons = 0x1000;
    for (size_t i = 0; i < given.size(); ++i) addToRecord(record, static_cast<uint32_t>(i + 1), given[i]);
    CHECK(record.front().from == 11 && record.front().to == 20 && record.front().buttons == 0x0100);
    CHECK(record.back().from == 400 && record.back().to == 400);

    // what is written replays call for call
    const std::string text = formatPadScript(record);
    std::vector<PadStep> back;
    std::string err;
    CHECK(parsePadScript(text, back, err) && back.size() == record.size());
    for (size_t i = 0; i < given.size(); ++i) {
        PadReading r;
        for (const PadStep& s : back)
            if (i + 1 >= s.from && i + 1 <= s.to) { r.buttons = s.buttons; r.stickX = s.sx; r.stickY = s.sy; }
        if (r.buttons != given[i].buttons || r.stickX != given[i].stickX || r.stickY != given[i].stickY) {
            CHECK(!"the script does not give the recorded input");
            break;
        }
    }
    CHECK(text.size() > 1000);
    // the forms already in use
    CHECK(parsePadScript("2000-2030=0000,0,-80;2100-2110=0100", back, err) && back.size() == 2 && back[0].sy == -80 && back[1].buttons == 0x100);
    CHECK(parsePadScript(" 1-2=0100;\r\n3-4=0200,5; \n", back, err) && back.size() == 2 && back[1].sx == 5);
    CHECK(parsePadScript("", back, err) && back.empty());
    // a malformed script is refused whole
    for (const char* bad : {"1-2", "1-2=", "x", "1-2=0100;3-4", "1-2=0100;;", "2-1=0100", "0-1=0100", "1-2=10000", "1-2=0100,200",
                            "1-2=0100,1,-129", "1-2=0100 3-4=0200", "1-2=0100,"}) {
        back = {{9, 9, 9, 9, 9}};
        CHECK(!parsePadScript(bad, back, err) && has(err, "malformed pad script") && back.size() == 1);
    }
}

// ---- refusals and the file channel ----------------------------------------------------------------------------------
void write(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }
std::string read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Runs in a folder of its own with its own saves/memcard_a.raw: the real one is never looked at.
void testRefusals() {
    fs::create_directories("saves");
    write("saves/memcard_a.raw", "owner");
    write("saves/memcard_a_teste4.raw", "test");
    fs::create_directories("out");
    CHECK(isOwnerCard("saves/memcard_a.raw") && isOwnerCard("saves\\MEMCARD_A.RAW") && isOwnerCard("./saves/../saves/memcard_a.raw"));
    CHECK(isOwnerCard((fs::current_path() / "saves" / "memcard_a.raw").string()));
    CHECK(isOwnerCard("saves/memcard_a.raw::$DATA") && isOwnerCard("saves./memcard_a.raw.") && isOwnerCard("saves/memcard_a.raw "));
    std::error_code ec;
    fs::create_hard_link("saves/memcard_a.raw", "out/card.raw", ec);
    CHECK(!ec && isOwnerCard("out/card.raw"));                 // the same data under another name
    CHECK(isOwnerCard("elsewhere/saves/memcard_a.raw"));       // a card of that name in a saves folder, existing or not
    CHECK(!isOwnerCard("saves/memcard_a_teste4.raw") && !isOwnerCard("out/memcard_a.raw"));

    std::string err;
    TestControlStart ok;
    ok.dir = "out";
    ok.memcard = "saves/memcard_a_teste4.raw";
    ok.memcardGiven = true;
    CHECK(checkTestControlStart(ok, err));
    TestControlStart none = ok;
    none.memcard = "none";
    CHECK(checkTestControlStart(none, err));
    auto refused = [&](const std::function<void(TestControlStart&)>& change, const char* why) {
        TestControlStart s = ok;
        change(s);
        err.clear();
        return !checkTestControlStart(s, err) && has(err, why);
    };
    CHECK(refused([](TestControlStart& s) { s.dir.clear(); }, "needs a folder"));
    CHECK(refused([](TestControlStart& s) { s.dir = "missing"; }, "is not a folder"));
    CHECK(refused([](TestControlStart& s) { s.memcardGiven = false; }, "explicit --memcard"));
    CHECK(refused([](TestControlStart& s) { s.memcard = "saves/memcard_a.raw"; }, "owner's card"));
    CHECK(refused([](TestControlStart& s) { s.padXInput = true; }, "--pad xinput"));
    CHECK(refused([](TestControlStart& s) { s.padScript = true; }, "AWL_PAD_SCRIPT"));
    CHECK(refused([](TestControlStart& s) { s.bench = true; }, "--bench"));
    CHECK(read("saves/memcard_a.raw") == "owner");

    // AWL_PAD_SCRIPT=@FILE
    write("out/walk.pad", "5-9=0100;\n10-20=0000,0,-80;\n");
    CHECK(loadPadScript("@out/walk.pad", err));
    CHECK(!loadPadScript("@out/none.pad", err) && has(err, "cannot read"));
    write("out/bad.pad", "5-9=0100;10-");
    CHECK(!loadPadScript("@out/bad.pad", err) && has(err, "malformed"));
    CHECK(loadPadScript(nullptr, err));
}

void testChannel(bool window) {
    Guest m;
    m.hero(0x20, 3);
    m.door(0, 4, 3, 1.5f, -2.0f, 0, 1);
    const std::string dir = window ? "window" : "headless";
    fs::create_directories(dir);
    write(dir + "/cmd.txt", "99\nquit\n");   // left from an earlier run: must not be obeyed
    int quits = 0, speed = 100;
    TestControl::Setup s;
    s.dir = dir;
    s.window = window;
    s.mem = m.mem.data();
    s.r13 = &m.r13;
    s.presented = [] { return uint64_t{42}; };
    s.speedPercent = [&speed] { return speed; };
    s.requestShot = [](const std::string&) {};
    s.shotFrame = [] { return 0ll; };
    s.quit = [&quits] { ++quits; };
    TestControl t(s);
    CHECK(!fs::exists(dir + "/cmd.txt"));
    auto state = [&] { return read(dir + "/state.txt"); };
    CHECK(has(state(), "command=0\n") && has(state(), "status=idle\n"));   // ready for commands

    if (window) {   // never holds the game: neutral input while there is nothing to do
        const PadReading idle = t.padRead();
        CHECK(idle.connected && !idle.buttons && !idle.stickX && !idle.stickY);
        CHECK(has(state(), "status=idle\n") && has(state(), "speed=100\n") && has(state(), "paused=no\n"));
        t.onPause(true);
        CHECK(has(state(), "paused=minimized"));
        t.onPause(false);
    }
    write(dir + "/cmd.txt", "1\nwait 2\n");
    CHECK(!t.padRead().buttons);
    CHECK(!fs::exists(dir + "/cmd.txt"));
    speed = 87;
    write(dir + "/cmd.txt", "2\npress a 1\n");   // waits its turn while the first file runs
    CHECK(!t.padRead().buttons);
    CHECK(fs::exists(dir + "/cmd.txt") || t.driver().number() == 1);
    if (window) CHECK(!t.padRead().buttons);   // the call that finds the first file ended gives neutral input
    CHECK(t.padRead().buttons == 0x0100);
    CHECK(t.driver().number() == 2);
    write(dir + "/cmd.txt", "3\nwait 1000\n");
    if (window) t.padRead();   // again the call between two files
    t.padRead();
    CHECK(t.driver().number() == 3 && has(state(), "status=running\n"));
    if (window) {
        write(dir + "/cmd.txt", "4\nstop\n");   // stop is taken at once
        const PadReading r = t.padRead();
        CHECK(!r.buttons && t.driver().number() == 4 && std::string(t.driver().status()) == "ok");
        CHECK(has(state(), "command=4\n") && has(state(), "result=ok\n") && has(state(), "speed_low=87\n"));
        write(dir + "/cmd.txt", "5\nenter 999\n");
        t.padRead();
        const std::string st = state();
        CHECK(has(st, "command=5\n") && has(st, "status=failed\n") && has(st, "result=failed: no such door: 999 in scene 3"));
        CHECK(has(st, "scene=3\n") && has(st, "hero=1.50 0.25 -2.00\n") && has(st, "doors=4:0.0\n") && has(st, "frame=42\n"));
        CHECK(has(st, "a_button=51 icon 2 Door\n"));
    } else {
        // Without a window a call with nothing queued waits for the next file, so every file here leaves input to give.
        write(dir + "/cmd.txt", "4\nstop\npress b 1\n");
        CHECK(t.padRead().buttons == 0x0200 && t.driver().number() == 4);
    }
    write(dir + "/cmd.txt", "6\nquit\n");
    t.padRead();
    CHECK(quits == 1 && has(state(), "ended=quit\n"));
    // the record: exactly the input that was given, by PADRead call
    std::vector<PadStep> record;
    std::string err;
    CHECK(parsePadScript(read(dir + "/record.pad"), record, err));
    CHECK(!record.empty() && record[0].buttons == 0x0100 && record[0].from == record[0].to && record[0].from == (window ? 5u : 3u));
}

}  // namespace

int main() {
    const fs::path home = fs::current_path();
    const fs::path work = fs::temp_directory_path() / "awl-test-control-tests";
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work);
    fs::current_path(work);

    testParse();
    testStick();
    testPlan();
    testPathFile();
    testGameView();
    testDoors();
    testWalk();
    testGo();
    testSimpleCommands();
    testRecord();
    testRefusals();
    testChannel(true);
    testChannel(false);

    fs::current_path(home);
    fs::remove_all(work, ec);
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
