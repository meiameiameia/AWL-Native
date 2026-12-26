// awl-host: console game host. Loads the DOL, builds the boot environment, registers the platform handlers and models,
// runs the recompiled entry point and reports where it stops. Deterministic: time is derived from retired instructions.
//   awl-host --dol rom/main.dol [--disc disc] [--trace build/boot-trace.log] [--retraces N] [--limit N] [--pad neutral|xinput]
//            [--calls DEPTH] [--dump-boot FILE] [--dump-mem FILE] [--realtime]
//            [--window] [--realtime-pace] [--capture-frames N DIR [--capture-from F [--capture-every K]]] [--gfx-warp] [--no-copy-filter]
//            [--bench RETRACE] [--memcard FILE|none] [--test-control DIR]
// --memcard FILE: the raw memory card image in slot A (default saves/memcard_a.raw; a missing file is created blank, 2 MiB, 251 blocks;
// an existing one is only changed by the game's own writes); --memcard none = no card (the game reports "No Memory Card inserted").
// --bench RETRACE: speed measurement without a window: the DX11 device and renderer run offscreen (no pacing, no capture files) and at the end
// one line reports the speed from that retrace (59.94 Hz fields) to the last one: "speed: retraces A-B, game X s, wall Y s, Z% of real time".
// --calls DEPTH (default 0 = off) records the calls of the functions in capture_parse.h (to DEPTH) as "call" trace lines, for awl-capture-compare
// (the capture-comparison workflow passes --calls 16);
// --dump-boot writes MEM1 as the game program starts, --dump-mem writes MEM1 when the run ends (use --limit to stop at an instruction).
// P2 video (src/gfx): --window opens the game window and runs until it is closed (Esc, close button, Alt+F4) unless --retraces or --limit
// is given; --realtime-pace sleeps so guest retraces happen at 59.94 Hz of wall time (implied by --window; it never changes what the guest
// computes); --capture-frames N DIR writes BMPs of the first N presented frames (headless or windowed; DIR belongs under build/);
// --gfx-warp forces the software Direct3D device. In window mode the keyboard and XInput controller 0 feed PADRead while the window has focus. Without these options the host is the deterministic console host.
// --test-control DIR (test tool, needs --memcard): input comes from command files in DIR, and the run reports there and lasts
// until "quit" or the window is closed. A window opens without the focus and keeps running without it (test_control.h).
// Test tool, off unless set: AWL_DEBUG_WEATHER=<0-5>@<frame> sets the game's weather once at that presented frame (debug_weather.h).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "boot.h"
#include "capture_parse.h"
#include "debug_weather.h"
#include "dev_efb.h"
#include "dev_vi.h"
#include "devices.h"
#include "image.h"
#include "memcard.h"
#include "pad_source.h"
#include "test_control.h"
#ifdef AWL_HAVE_GFX
#include "gfx/gfx_output.h"
#include "gfx/gfx_renderer.h"
#include "gx/gx_record.h"
#endif

using namespace awl;
using namespace awl::hle;
using namespace awl::rt;

namespace {

#ifdef AWL_HAVE_GFX
// EFB peeks and pokes of the CPU, answered from the renderer's framebuffer. Depth peeks read the GPU depth buffer (24 bits);
// colour peeks and pokes are not modelled yet and stop loudly like the default provider.
class RendererEfb : public EfbAccess {
public:
    explicit RendererEfb(gfx::Renderer& r) : r_(r) {}
    uint32_t peek(Ctx& c, EfbKind kind, uint32_t x, uint32_t y) override {
        if (kind != EfbKind::Depth) stopHw(c, kEfbWindowBase, "EFB colour peek is not modelled yet");
        uint32_t z = 0;
        std::string err;
        if (!r_.peekDepth(x, y, z, err)) { msg_ = "EFB depth peek: " + err; stopHw(c, kEfbWindowBase, msg_.c_str()); }
        return z;
    }
    void poke(Ctx& c, EfbKind, uint32_t, uint32_t, uint32_t) override { stopHw(c, kEfbWindowBase, "EFB poke is not modelled yet"); }
private:
    gfx::Renderer& r_;
    std::string msg_;
};
#endif

const char* kindName(StopKind k) {
    switch (k) {
        case StopKind::Platform: return "PLATFORM BOUNDARY";
        case StopKind::Mmio: return "HARDWARE REGISTER ACCESS";
        case StopKind::Privileged: return "PRIVILEGED INSTRUCTION";
        case StopKind::UnresolvedJump: return "UNRESOLVED bctr";
        case StopKind::BadIndirect: return "INDIRECT TARGET NOT RECOMPILED";
        case StopKind::BadReturn: return "NON-LOCAL RETURN";
        case StopKind::Fault: return "MEMORY FAULT";
        case StopKind::Unimplemented: return "UNTRANSLATED CODE";
        case StopKind::DepthExceeded: return "CALL DEPTH";
        case StopKind::InstructionLimit: return "INSTRUCTION LIMIT";
        case StopKind::HleUnregistered: return "HLE FUNCTION WITHOUT HANDLER";
        case StopKind::Contract: return "RUNTIME CONTRACT VIOLATION";
    }
    return "?";
}

bool writeMemory(const std::string& path, const std::vector<uint8_t>& mem) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "cannot write %s (does the folder exist?)\n", path.c_str());
        return false;
    }
    const bool ok = std::fwrite(mem.data(), 1, mem.size(), f) == mem.size();
    const bool closed = std::fclose(f) == 0;
    if (!ok || !closed) std::fprintf(stderr, "short write to %s\n", path.c_str());
    return ok && closed;
}

// Call lines for awl-capture-compare: the listed functions in execution order, plus the instruction count at which OSInit
// has returned (the next call of the same caller), which is where capture A's second dump is taken.
void writeCallTrace(const Machine& m) {
    const std::vector<TraceHit>& t = m.trace;
    uint32_t osInitDepth = ~0u;
    size_t osInitAt = t.size();
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].callee == 0x801B0DE0 && t[i].depth < osInitDepth) { osInitDepth = t[i].depth; osInitAt = i; }
    for (size_t i = osInitAt + 1; i < t.size(); ++i)
        if (t[i].depth <= osInitDepth) { trace().line("boot.after-osinit icount=%llu", static_cast<unsigned long long>(t[i].icount)); break; }
    for (const TraceHit& h : t)
        if (capture::watchedName(h.callee))
            trace().line("call %08X site=%08X depth=%u icount=%llu r3=%08X r4=%08X r5=%08X r6=%08X", h.callee, h.site, h.depth,
                         static_cast<unsigned long long>(h.icount), h.args[0], h.args[1], h.args[2], h.args[3]);
}

}  // namespace

int main(int argc, char** argv) {
    std::string dolPath = std::getenv("AWL_RECOMP_DOL") ? std::getenv("AWL_RECOMP_DOL") : "";
    std::string tracePath = "build/boot-trace.log";
    Config cfg;
    uint64_t limit = 4000000000ull;     // instruction budget; --limit 0 removes it
    uint32_t callDepth = 0;             // --calls: deepest call level recorded for the capture comparison (0 = off, the default; the record grows for the whole run)
    std::string dumpBoot, dumpMem;
    bool optNoCopyFilter = false, optWindow = false, optPace = false, optWarp = false, retracesGiven = false, limitGiven = false, optBench = false;
    uint32_t benchFrom = 0;
    uint32_t captureFrames = 0, captureFrom = 0, captureEvery = 1;
    std::string captureDir;
    cfg.memcardPath = "saves/memcard_a.raw";
    bool optTestControl = false;
    TestControlStart testStart;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--dol" && i + 1 < argc) dolPath = argv[++i];
        else if (a == "--disc" && i + 1 < argc) cfg.discDir = argv[++i];
        else if (a == "--trace" && i + 1 < argc) tracePath = argv[++i];
        else if (a == "--pad" && i + 1 < argc) { const std::string v = argv[++i]; cfg.padXInput = v == "xinput"; if (v != "xinput" && v != "neutral") { std::fprintf(stderr, "--pad takes neutral or xinput\n"); return 2; } }
        else if (a == "--retraces" && i + 1 < argc) { cfg.mainLoopRetraces = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0)); retracesGiven = true; }
        else if (a == "--limit" && i + 1 < argc) { limit = std::strtoull(argv[++i], nullptr, 0); limitGiven = true; }
        else if (a == "--memcard" && i + 1 < argc) { cfg.memcardPath = argv[++i]; testStart.memcard = cfg.memcardPath; testStart.memcardGiven = true; if (cfg.memcardPath == "none") cfg.memcardPath.clear(); }
        else if (a == "--test-control") { optTestControl = true; if (i + 1 < argc && argv[i + 1][0] != '-') testStart.dir = argv[++i]; }
        else if (a == "--no-idle-skip") cfg.idleSkip = false;      // execute the scheduler idle spin instead of fast-forwarding it (same result, slower)
        else if (a == "--window") optWindow = true;
        else if (a == "--bench" && i + 1 < argc) { optBench = true; benchFrom = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0)); }
        else if (a == "--realtime-pace") optPace = true;
        else if (a == "--gfx-warp") optWarp = true;
        else if (a == "--no-copy-filter") optNoCopyFilter = true;
        else if (a == "--capture-from" && i + 1 < argc) captureFrom = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (a == "--capture-every" && i + 1 < argc) captureEvery = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (a == "--capture-frames" && i + 2 < argc) { captureFrames = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0)); captureDir = argv[++i]; }
        else if (a == "--realtime") cfg.rtcSeconds = hostRtcSeconds();     // clock from the host: not deterministic
        else if (a == "--calls" && i + 1 < argc) callDepth = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (a == "--dump-boot" && i + 1 < argc) dumpBoot = argv[++i];
        else if (a == "--dump-mem" && i + 1 < argc) dumpMem = argv[++i];
    }
    if (limit == 0) limit = ~0ull;
    if (optBench && (optWindow || optPace || captureFrames != 0)) { std::fprintf(stderr, "--bench cannot be combined with --window, --realtime-pace or --capture-frames\n"); return 2; }
    std::string err;
    if (optTestControl) {   // refused before anything is opened: the owner's card is never touched by it
        testStart.padXInput = cfg.padXInput;
        testStart.padScript = std::getenv("AWL_PAD_SCRIPT") != nullptr;
        testStart.bench = optBench;
        if (!checkTestControlStart(testStart, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
    }
    if (!loadPadScript(std::getenv("AWL_PAD_SCRIPT"), err)) { std::fprintf(stderr, "AWL_PAD_SCRIPT: %s\n", err.c_str()); return 2; }
    const bool useVideo = optWindow || optPace || captureFrames != 0 || optBench || optTestControl;
#ifndef AWL_HAVE_GFX
    if (useVideo) { std::fprintf(stderr, "this build has no video support (awl_gfx)\n"); return 2; }
#endif
    if (optWindow || optTestControl) {   // a window or a test control runs until it is ended, not until the main-loop criterion
        if (!retracesGiven) cfg.mainLoopRetraces = ~0u;
        if (!limitGiven) limit = ~0ull;
    }
    DebugWeather debugWeather;          // frame 0 = not requested
    if (const char* w = std::getenv("AWL_DEBUG_WEATHER")) {
        std::string why;
        if (!parseDebugWeather(w, debugWeather, why)) { std::fprintf(stderr, "AWL_DEBUG_WEATHER=%s: %s\n", w, why.c_str()); return 2; }
    }
    if (dolPath.empty()) {
        std::fprintf(stderr, "usage: awl-host --dol <main.dol> [--disc disc] [--trace file] [--retraces N] [--limit N] [--pad neutral|xinput]\n"
                             "                [--calls DEPTH] [--dump-boot FILE] [--dump-mem FILE] [--realtime] [--bench RETRACE] [--memcard FILE|none]\n"
                             "                [--test-control DIR]\n");
        return 2;
    }
    recomp::DolImage dol;
    if (!cfg.memcardPath.empty() && !memcardPrepare(cfg.memcardPath, err)) {   // creates a missing image, never touches an existing one
        std::fprintf(stderr, "memory card: %s\n(use --memcard none to run without a card)\n", err.c_str());
        return 2;
    }
    if (!recomp::loadDol(dolPath, dol, err)) {
        std::fprintf(stderr, "DOL: %s\n", err.c_str());
        return 1;
    }

    std::vector<uint8_t> mem(kMem1Size), lc(kLockedCacheSize);
    Machine machine;
    machine.mem = mem.data();
    machine.lc = lc.data();
    machine.setLimit(limit);
    Platform& plat = Platform::get();
    ViRetraceHook videoHook;
    trace().open(tracePath);
    plat.attach(machine, cfg);
    BootLayout layout;
    if (!buildBootEnvironment(machine, dol, cfg.discDir, layout, err)) {
        std::fprintf(stderr, "boot environment: %s\n", err.c_str());
        return 1;
    }
    plat.installHandlers();
    if (!dumpBoot.empty() && !writeMemory(dumpBoot, mem)) return 1;
    machine.traceMaxDepth = callDepth;

#ifdef AWL_HAVE_GFX
    std::unique_ptr<gfx::VideoOutput> video;
    std::unique_ptr<gfx::Renderer> renderer;
    std::unique_ptr<gfx::RendererSource> rendererSource;
    std::unique_ptr<RendererEfb> rendererEfb;
    std::unique_ptr<TestControl> testControl;
    if (useVideo) {
        gfx::OutputOptions go;
        go.window = optWindow;
        go.pace = optPace;
        go.captureFrames = captureFrames;
        go.captureFrom = captureFrom;
        go.captureEvery = captureEvery;
        go.captureDir = captureDir;
        go.forceWarp = optWarp;
        go.bench = optBench;
        go.benchFrom = benchFrom;
        go.offscreen = optTestControl;
        if (optTestControl) {
            go.windowOptions.noFocus = true;
            go.onPause = [&testControl](bool paused) { if (testControl) testControl->onPause(paused); };
        }
        video = std::make_unique<gfx::VideoOutput>();
        if (!video->init(go, err)) {
            std::fprintf(stderr, "video: %s\n", err.c_str());
            if (optWindow && !optTestControl) gfx::showMessageBox("awl-host cannot open the window", "Video start-up failed:\n\n" + err);
            return 1;
        }
        std::printf("awl-host: video %s%s%s, Direct3D device %s%s\n", optWindow ? "window" : "headless", optPace || optWindow ? " paced at 59.94 Hz" : "",
                    captureFrames ? " with frame capture" : "", video->adapterName().empty() ? "(none needed)" : video->adapterName().c_str(),
                    video->usingWarp() ? " (WARP)" : "");
        gfx::VideoOutput* v = video.get();
        if (v->haveDevice()) {   // window or capture: the DX11 renderer draws the GX core's commands
            renderer = std::make_unique<gfx::Renderer>();
            if (!renderer->init(v->device(), err)) {
                std::fprintf(stderr, "renderer: %s\n", err.c_str());
                if (optWindow && !optTestControl) gfx::showMessageBox("awl-host cannot start the renderer", "Renderer start-up failed:\n\n" + err);
                return 1;
            }
            if (const char* occ = std::getenv("AWL_GFX_OCCLUSION")) { unsigned a = 0, b = 0; if (std::sscanf(occ, "%u,%u", &a, &b) == 2) renderer->setOcclusionDebug(a, b); }
            renderer->setCopyFilter(!optNoCopyFilter);
            rendererSource = std::make_unique<gfx::RendererSource>(*renderer);
            rendererEfb = std::make_unique<RendererEfb>(*renderer);
            v->setSource(rendererSource.get());
            gx::backendHub().add(renderer.get());
            setEfbAccess(rendererEfb.get());
        }
        if (v->input()) {   // window mode: keyboard and the controller, only while the window has focus
            setPadProvider(
                [](void* user) {
                    const PadSample& s = static_cast<gfx::VideoOutput*>(user)->input()->sample();
                    PadReading r;
                    r.connected = s.connected; r.buttons = s.buttons;
                    r.stickX = s.stick_x; r.stickY = s.stick_y; r.substickX = s.substick_x; r.substickY = s.substick_y;
                    r.triggerL = s.trigger_l; r.triggerR = s.trigger_r;
                    return r;
                },
                v);
        }
        videoHook = [v, &plat](const ViFrameInfo* f) {
            gfx::FrameDesc d;
            if (f) {
                d.xfbAddr = f->xfbAddr; d.width = f->width; d.height = f->height; d.strideBytes = f->strideBytes;
                d.interlaced = f->interlaced; d.latchIndex = f->latchIndex;
            }
            if (v->onRetrace(f ? &d : nullptr) == gfx::RetraceAction::Quit) plat.requestExit(v->error().empty() ? "window closed" : "video output failed");
        };
    }
#endif

    auto ctx = std::make_unique<Ctx>(machine);
    ctx->msr = bootValues().entryMsr;
    setFpscr(*ctx, 0);
    if (!lookupFunction(machine, dol.entry)) {
        std::fprintf(stderr, "entry 0x%08X is not a recompiled function\n", dol.entry);
        return 1;
    }
    std::printf("awl-host: %u recompiled functions, entry 0x%08X, trace %s\n", machine.functionCount, dol.entry, tracePath.c_str());

#ifdef AWL_HAVE_GFX
    if (optTestControl) {   // the only source of input: the window's keyboard and controller are not read
        TestControl::Setup setup;
        setup.dir = testStart.dir;
        setup.discDir = cfg.discDir;
        setup.window = optWindow;
        setup.mem = mem.data();
        setup.r13 = &ctx->r[13];
        gfx::VideoOutput* v = video.get();
        setup.presented = [v] { return v->presented(); };
        setup.speedPercent = [v] { return v->speedPercent(); };
        setup.requestShot = [v](const std::string& path) { v->requestShot(path); };
        setup.shotFrame = [v] { return v->shotFrame(); };
        setup.quit = [&plat] { plat.requestExit("test control quit"); };
        testControl = std::make_unique<TestControl>(std::move(setup));
        setPadProvider(&TestControl::provide, testControl.get());
        std::printf("awl-host: test control in %s%s\n", testStart.dir.c_str(),
                    optWindow ? ", window without focus" : ", the game waits for commands");
        std::fflush(stdout);
    }
#endif

    uint64_t presentedFrames = 0;       // retraces that show a new framebuffer: the numbering of --capture-frames
    if (debugWeather.frame) {
        std::printf("awl-host: AWL_DEBUG_WEATHER is set (test tool): weather %u at presented frame %u\n", debugWeather.value, debugWeather.frame);
        setViRetraceHook([&, c = ctx.get()](const ViFrameInfo* f) {
            if (f && ++presentedFrames == debugWeather.frame) {
                std::string why;
                const GuestMem guest(mem.data());
                if (applyDebugWeather(guest, c->r[13], debugWeather.value, why)) {
                    std::printf("awl-host: AWL_DEBUG_WEATHER: weather set to %u at frame %u\n", debugWeather.value, debugWeather.frame);
                    trace().line("debug-weather value=%u frame=%u", debugWeather.value, debugWeather.frame);
                } else {
                    std::fprintf(stderr, "awl-host: AWL_DEBUG_WEATHER: %s\n", why.c_str());
                    plat.requestExit("AWL_DEBUG_WEATHER could not be applied");
                }
            }
            if (videoHook) videoHook(f);
        });
    } else if (videoHook) {
        setViRetraceHook(videoHook);
    }

    const bool ok = plat.run(*ctx, dol.entry);
    const StopReport& r = plat.report();
    int rc = 0;
    if (r.stopped) {
        const Stop& s = r.stop;
        std::printf("\nSTOP: %s\n  guest pc             0x%08X\n", kindName(s.kind), s.pc);
        if (s.addr) std::printf("  address involved     0x%08X\n", s.addr);
        if (s.name) std::printf("  function name        %s\n", s.name);
        std::printf("  detail               %s\n", s.what);
        if (r.ctx) std::printf("  MSR                  0x%08X\n", r.ctx->msr);
        std::printf("  instructions retired %llu\n  thread               %u\n", static_cast<unsigned long long>(machine.icount), r.threadId);
        if (r.ctx) {
            std::printf("  call trace (innermost first; function <- call site):\n");
            for (uint32_t k = r.ctx->sp; k-- > 0;) {
                const uint32_t caller = k == 0 ? dol.entry : r.ctx->cs[k - 1].callee;
                std::printf("    #%-3u 0x%08X <- 0x%08X (in 0x%08X)\n", r.ctx->sp - 1 - k, r.ctx->cs[k].callee, r.ctx->cs[k].site, caller);
            }
        }
        trace().line("STOP %s pc=%08X addr=%08X %s", kindName(s.kind), s.pc, s.addr, s.what);
        rc = 3;
    } else if (!plat.exitReason().empty()) {
        std::printf("\nEXIT: %s after %llu instructions\n", plat.exitReason().c_str(), static_cast<unsigned long long>(machine.icount));
        trace().line("EXIT %s icount=%llu", plat.exitReason().c_str(), static_cast<unsigned long long>(machine.icount));
        rc = plat.exitReason() == "main loop reached" || plat.exitReason() == "window closed" || plat.exitReason() == "test control quit" ? 0 : 4;
    } else if (ok) {
        std::printf("\nentry function returned after %llu instructions\n", static_cast<unsigned long long>(machine.icount));
    }
#ifdef AWL_HAVE_GFX
    if (testControl) {
        const std::string how = r.stopped ? std::string("STOP: ") + kindName(r.stop.kind) + ": " + r.stop.what
                                : !plat.exitReason().empty() ? plat.exitReason() : "the game's entry function returned";
        testControl->finish(how);
    }
    // Window mode: anything but the owner closing the window gets a message box with the reason (the window would just vanish otherwise).
    // Not with test control: a box would take the focus and hold the run; the reason is in state.txt and on the console.
    if (video && optWindow && !optTestControl && (r.stopped || (plat.exitReason() != "window closed" && plat.exitReason() != "main loop reached"))) {
        std::string text;
        if (r.stopped) {
            char where[128];
            std::snprintf(where, sizeof where, "%s, guest pc 0x%08X", kindName(r.stop.kind), r.stop.pc);
            text = std::string("The game stopped: ") + where + (r.stop.name ? std::string(", function ") + r.stop.name : std::string()) + "\n\n" + r.stop.what +
                   "\n\nThe console window has the full report.";
        } else if (!plat.exitReason().empty()) {
            text = "The run ended: " + plat.exitReason();
        } else {
            text = ok ? "The game's entry function returned: the program ended by itself." : "The run ended without a reason (see the console window).";
        }
        if (!video->error().empty()) text += "\n\n" + video->error();
        video->notify("awl-host stopped", text);
    }
#endif
#ifdef AWL_HAVE_GFX
    if (renderer) renderer->printSummary();
    if (video) std::printf("video: %llu frames presented, %llu captured, %llu pacing re-anchors\n", static_cast<unsigned long long>(video->presented()),
                           static_cast<unsigned long long>(video->captured()), static_cast<unsigned long long>(video->reanchors()));
    if (video && optBench) {
        const std::string line = video->benchReport();
        std::printf("%s\n", line.empty() ? "speed: the run ended before the bench start retrace" : line.c_str());
    }
#endif
    if (std::getenv("AWL_IDLE_STATS"))
        std::printf("idle skip: %llu probes, %llu skips, %llu instructions fast-forwarded of %llu retired\n", (unsigned long long)plat.idle.probes,
                    (unsigned long long)plat.idle.skips, (unsigned long long)plat.idle.instructionsSkipped, (unsigned long long)machine.icount);
    if (!plat.pcProfile.empty()) {
        std::vector<std::pair<uint64_t, uint32_t>> top;
        for (const auto& e : plat.pcProfile) top.push_back({e.second, e.first});
        std::sort(top.rbegin(), top.rend());
        for (size_t i = 0; i < top.size() && i < 25; ++i)
            std::printf("pc profile %08X %5.1f%%\n", top[i].second, 100.0 * double(top[i].first) / double(plat.idle.probes));
    }
    plat.flushDevices();   // the memory card image, if the game changed it
    if (machine.traceMaxDepth) writeCallTrace(machine);
    if (!dumpMem.empty() && !writeMemory(dumpMem, mem)) rc = 1;
    const auto& k = plat.counters;
    std::printf("retraces %llu, framebuffer latches %llu, EFB copies %llu, tokens %llu, finishes %llu\n", static_cast<unsigned long long>(k.retraces),
                static_cast<unsigned long long>(k.fbLatches), static_cast<unsigned long long>(k.efbCopies), static_cast<unsigned long long>(k.tokens),
                static_cast<unsigned long long>(k.finishes));
    trace().line("END icount=%llu tick=%llu retraces=%llu", static_cast<unsigned long long>(machine.icount), static_cast<unsigned long long>(plat.now()),
                 static_cast<unsigned long long>(k.retraces));
    trace().close();
    return rc;
}
