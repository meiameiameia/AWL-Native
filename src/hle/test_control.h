// Test control of the game (awl-host --test-control DIR). Test tool, not a feature: off unless the option is given.
// A client writes commands to DIR\cmd.txt; the host turns them into controller input, one step per PADRead call, and
// reports in DIR\state.txt. It only gives input: guest memory is read, never written. Every input is recorded in
// DIR\record.pad in AWL_PAD_SCRIPT form, so a run replays without the option.
// Commands, state and the traced addresses: docs/research/test-control.md.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "hle_common.h"
#include "pad_source.h"

namespace awl::hle {

struct Vec2 { float x = 0, z = 0; };   // the ground plane of the game's world

// ---- What is read from the guest ------------------------------------------------------------------------------------
constexpr uint32_t kHeroStateFree = 1;       // standing or walking
constexpr uint32_t kHeroStateMessage = 96;   // a message box holds the hero ("It's locked.")
constexpr uint32_t kDoorIcon = 2;            // the A button picture "Door" (labels 51-96, 99, 100)
constexpr uint32_t kOutdoorScene = 1;

struct GameView {
    bool hero = false;          // the current scene has a hero object
    float x = 0, y = 0, z = 0;
    float headX = 0, headZ = 0;
    uint32_t scene = 0;         // the scene manager's current scene number
    uint32_t heroScene = 0;     // the scene number the hero stands in (differs while a scene loads)
    uint32_t heroState = 0;
    uint32_t aLabel = 0;        // what the A button would do
    uint32_t aIcon = 0;         // its picture, from the game's label table
    float cameraYaw = 0;        // the stick is relative to the camera
    bool haveClock = false;
    uint32_t day = 0, hour = 0, minute = 0;
    bool haveWeather = false;
    uint32_t weather = 0;
};
GameView readGameView(const GuestMem& mem, uint32_t r13);

// One record of the game's table of entry points: where the hero appears when coming through a door, and the way the
// hero then faces (away from the door). `id` is the door number of the commands.
struct Door {
    int32_t id = 0;
    int32_t scene = 0;
    Vec2 at, dir;
};
std::vector<Door> readDoors(const GuestMem& mem);   // placeholder records (id -1) left out
bool doorInScene(const Door& door, uint32_t scene);

// ---- Paths ----------------------------------------------------------------------------------------------------------
// The villagers' path graph (disc file PathData.arc, path_WorldMap.pth).
struct PathGraph {
    std::vector<Vec2> nodes;
    std::vector<std::vector<uint32_t>> links;   // per node: indices of the neighbours
};
bool parsePathFile(const uint8_t* data, size_t size, PathGraph& out, std::string& err);
bool parsePathArchive(const std::vector<uint8_t>& archive, const std::string& name, PathGraph& out, std::string& err);
bool loadWorldPaths(const std::string& discDir, PathGraph& out, std::string& err);
// Waypoints from `from` to `to`: along the graph, then straight to `to` (the last entry). False when the graph does not
// connect the two ends.
bool planPath(const PathGraph& graph, Vec2 from, Vec2 to, std::vector<Vec2>& way);

// Main stick (-80..80) that walks in the world direction (dx, dz) with the camera turned by `yaw`.
void stickToward(float dx, float dz, float yaw, int8_t& sx, int8_t& sy);

// ---- Commands -------------------------------------------------------------------------------------------------------
enum class CmdOp { Press, Stick, Wait, Walk, Go, DoorTo, Enter, Shot, Stop, Quit };

struct TestCommand {
    CmdOp op = CmdOp::Wait;
    uint16_t buttons = 0;
    int8_t sx = 0, sy = 0;
    uint32_t calls = 0;
    Vec2 to;
    int32_t door = 0;
    std::string name;           // shot
    std::string text;           // the line as written, for the report
};

struct CommandFile {
    uint32_t number = 0;
    std::vector<TestCommand> commands;
};
// First line: the number of the file. Then one command per line; blank lines and lines starting with '#' are skipped.
// Any bad line rejects the whole file. `out.number` is set when the first line could be read.
bool parseCommandFile(const std::string& text, CommandFile& out, std::string& err);

// ---- The driver: commands to input, one PADRead call at a time --------------------------------------------------------
class TestDriver {
public:
    struct Hooks {
        std::function<std::vector<Door>()> doors;
        std::function<const PathGraph*(std::string& err)> paths;   // null with the reason when there are none
        std::function<void(const std::string& name)> requestShot;  // the next presented picture
        std::function<long long()> shotFrame;                      // kShotPending, kShotFailed or the presented index written
    };
    static constexpr long long kShotPending = -2, kShotFailed = -1;
    explicit TestDriver(Hooks hooks) : hooks_(std::move(hooks)) {}

    void start(const CommandFile& file);                    // replaces whatever is queued
    void reject(uint32_t number, const std::string& why);   // a file that could not be read
    // One PADRead call. Empty when nothing is queued (the call has not been used).
    std::optional<PadReading> step(const GameView& view);

    bool busy() const { return index_ < commands_.size(); }
    uint32_t number() const { return number_; }
    const char* status() const;                             // "idle", "running", "ok" or "failed"
    const std::string& result() const { return result_; }   // of the file, once it ended
    std::string current() const;                            // the running command, or empty
    const std::vector<std::string>& log() const { return log_; }   // one line per ended command of this file
    bool takeChanged();                                     // true once after a command or a file ended
    bool quitRequested() const { return quit_; }

private:
    enum class Nav { Going, Arrived, Blocked, Timeout, SceneChanged, Held, NoHero };
    struct Walk {
        std::vector<Vec2> way;
        size_t at = 0;
        float tolerance = 0.5f;
        uint32_t scene = 0;
        uint32_t calls = 0, limit = 0;
        uint32_t still = 0, sinceBest = 0, held = 0, noHero = 0;
        float best = 0;
        Vec2 last;
        bool haveLast = false;
        uint32_t detours = 0, sideLeft = 0;
        int side = 1;
        float sideHeading = 0;
        Vec2 sideStart;
    };
    enum class Phase { Start, Walking, Facing, Settling, Pressing, Waiting, Arriving };

    bool run(const TestCommand& c, const GameView& v, PadReading& pad);    // true when this call was used
    bool runDoor(const TestCommand& c, const GameView& v, PadReading& pad);
    void beginWalk(const GameView& v, std::vector<Vec2> way, float tolerance);
    Nav walk(const GameView& v, PadReading& pad);
    void walkFailed(Nav nav, const GameView& v);
    void succeed(const GameView& v, const std::string& note = std::string());
    void fail(const GameView& v, const std::string& why);
    void next();

    Hooks hooks_;
    std::vector<TestCommand> commands_;
    size_t index_ = 0;
    uint32_t number_ = 0;
    bool loaded_ = false, failed_ = false, changed_ = false, quit_ = false;
    std::string result_;
    std::vector<std::string> log_;

    // state of the running command
    Phase phase_ = Phase::Start;
    Walk walk_;
    Door door_;
    uint32_t scene_ = 0;                    // the scene the command started in
    uint32_t calls_ = 0, wait_ = 0, idle_ = 0, message_ = 0, stable_ = 0, held_ = 0;
    uint32_t presses_ = 0, settles_ = 0;
    bool otherSide_ = false;
    Vec2 last_;
};

// The record of the input given, in AWL_PAD_SCRIPT form: adds the input of PADRead call `call` (neutral input is left out,
// which is what a script does for a call it does not mention).
void addToRecord(std::vector<PadStep>& record, uint32_t call, const PadReading& pad);

// ---- Start-up -------------------------------------------------------------------------------------------------------
struct TestControlStart {
    std::string dir;                // --test-control
    std::string memcard;            // --memcard as given
    bool memcardGiven = false;
    bool padXInput = false, padScript = false, bench = false;
};
// The option's refusals (exit 2). The owner's card saves/memcard_a.raw is refused under any spelling of its path.
bool checkTestControlStart(const TestControlStart& start, std::string& err);
bool isOwnerCard(const std::string& path);

// ---- The host's side: files, state and record -------------------------------------------------------------------------
class TestControl {
public:
    struct Setup {
        std::string dir, discDir;
        bool window = false;                     // window: never hold the game; without: hold it between commands
        uint8_t* mem = nullptr;
        const uint32_t* r13 = nullptr;           // the game's small data base register
        std::function<uint64_t()> presented;     // presented frames so far
        std::function<int()> speedPercent;       // window: the speed now, -1 while unknown
        std::function<void(const std::string& path)> requestShot;
        std::function<long long()> shotFrame;     // as TestDriver::Hooks
        std::function<void()> quit;              // ends the run; does not return when called from guest code
    };
    explicit TestControl(Setup setup);

    PadReading padRead();                        // the pad provider: one PADRead call
    static PadReading provide(void* self) { return static_cast<TestControl*>(self)->padRead(); }
    void onPause(bool paused);                   // window mode: the game stopped (minimized) or goes on
    void finish(const std::string& how);         // the run ended: final state and record

    uint32_t calls() const { return call_; }
    const TestDriver& driver() const { return driver_; }

private:
    bool take(bool onlyUrgent);                  // reads and starts a new cmd.txt
    std::string stateText(const GameView& v) const;
    GameView view() const;
    void writeState(const GameView& v);
    void writeRecord();
    void sampleSpeed();

    Setup s_;
    TestDriver driver_;
    PathGraph paths_;
    bool pathsLoaded_ = false;
    std::vector<PadStep> record_;
    uint32_t call_ = 0;
    int lowestSpeed_ = -1;
    bool paused_ = false;
    std::string ended_;
    uint64_t stateAt_ = 0, recordAt_ = 0;        // host milliseconds of the last write
    bool stateDirty_ = true;
    size_t recordedSteps_ = 0;
    uint32_t recordedTo_ = 0;
};

}  // namespace awl::hle
