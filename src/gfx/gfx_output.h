// VideoOutput: what the host does at every guest retrace. Pumps the window, applies the focus-loss pause and the
// real-time pacing, and presents / captures the framebuffer the VI latched. The host (src/hle/host_main.cpp) owns one;
// nothing here depends on the platform runtime, so it is testable with fake frames.
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "gfx/gfx_blit.h"
#include "gfx/gfx_device.h"
#include "gfx/gfx_image.h"
#include "gfx/gfx_input.h"
#include "gfx/gfx_pacing.h"
#include "gfx/gfx_window.h"

namespace awl::gfx {

// The picture the VI shows from this retrace on (decoded from the VI registers by src/hle/dev_vi.cpp).
struct FrameDesc {
    uint32_t xfbAddr = 0;          // physical address of the top-field framebuffer
    uint32_t width = 0;            // pixels per line (VI width register)
    uint32_t height = 0;           // lines per frame (active video lines; both fields when interlaced)
    uint32_t strideBytes = 0;      // bytes between lines in memory
    bool interlaced = true;
    uint64_t latchIndex = 0;       // 1-based count of framebuffer latches
};

// Produces the picture for a latched framebuffer. The GX renderer implements this with the image its EFB copy wrote
// for the XFB address; until then DiagnosticSource shows a marker.
class FrameSource {
public:
    virtual ~FrameSource() = default;
    virtual bool produce(const FrameDesc& frame, Image& out, std::string& err) = 0;
    // Called after the frame was presented or captured: the window and the blitter used the device context in the meantime.
    virtual void afterPresent() {}
};

class DiagnosticSource : public FrameSource {
public:
    bool produce(const FrameDesc& frame, Image& out, std::string& err) override;
};

struct OutputOptions {
    bool window = false;            // open the game window and present into it
    bool pace = false;              // real-time pacing of retraces (implied by window)
    uint32_t captureFrames = 0;     // write BMPs of N presented frames, starting at presented frame captureFrom (names carry the presented index)
    uint32_t captureFrom = 0, captureEvery = 1;   // only every captureEvery-th presented frame from captureFrom on
    std::string captureDir;         // folder for the captures (under build/)
    bool forceWarp = false;         // software device for byte-reproducible captures on any machine
    bool bench = false;             // speed measurement: device and renderer offscreen, no window, no pacing, no capture files
    uint32_t benchFrom = 0;         // retrace number (1-based) the measurement starts at
    bool offscreen = false;         // device and renderer without a window or captures (test control without a window)
    std::function<void(bool paused)> onPause;   // window: the game stopped (focus lost or minimized) or goes on
    WindowOptions windowOptions;    // noFocus (test control): runs without the focus, and the window's input is ignored
};

// The window's decisions that test control (WindowOptions::noFocus) changes. Pure, so they are tested without a window.
bool windowPauses(const WindowOptions& window, bool focused, bool minimized);
bool windowInputFeedsPad(const WindowOptions& window);

// The picture shown while the game is paused: `last` dimmed to half brightness with "PAUSED" and "CLICK THIS WINDOW TO CONTINUE" panels
// centred on it (a black 640 x 448 picture when there is no last picture yet).
Image makePausedImage(const Image& last);

enum class RetraceAction { Continue, Quit };

class VideoOutput {
public:
    ~VideoOutput();
    bool init(const OutputOptions& opts, std::string& err);
    void setSource(FrameSource* source) { source_ = source; }

    // Called at every guest retrace, with the frame the VI latched since the previous retrace (null if none).
    RetraceAction onRetrace(const FrameDesc* frame);

    // Controller state for the PAD replacement (window mode only; null otherwise, and when the window's input is ignored).
    WindowInput* input() { return window_ && windowInputFeedsPad(opts_.windowOptions) ? &input_ : nullptr; }

    // Writes the next presented picture, without the help text, to a BMP (test control). shotFrame(): -2 until then,
    // -1 if it could not be written, else the presented index of the picture.
    void requestShot(const std::string& path) { shotPath_ = path; shotFrame_ = -2; }
    long long shotFrame() const { return shotFrame_; }
    int speedPercent() const { return speedPercent_; }   // the last reading, -1 while unknown

    uint64_t presented() const { return presented_; }
    uint64_t captured() const { return captured_; }
    uint64_t reanchors() const { return pacer_.reanchors(); }
    const std::string& error() const { return error_; }
    bool usingWarp() const { return device_.isWarp(); }
    Device& device() { return device_; }
    bool haveDevice() const { return haveDevice_; }
    const std::string& adapterName() const { return device_.adapterName(); }

    // Bench mode: "speed: retraces A-B, game X s, wall Y s, Z% of real time", measured from retrace benchFrom to the last retrace seen
    // (empty when the run ended before benchFrom).
    std::string benchReport() const;

    // Shows a message over the window (window mode); otherwise does nothing.
    void notify(const std::string& title, const std::string& text) { if (window_) window_->showMessage(title, text); }

    // One frame through the device path without the window: render `img` 1:1 into an offscreen target and read it back.
    bool renderOffscreen(const Image& img, Image& out, std::string& err);

private:
    void waitUntil(int64_t deadline);
    // Shows `img` in the window (or `shown`, the same picture with the help text, when given) and writes a capture if one is due.
    bool presentImage(const Image& img, const Image* shown);
    // The paused notice over the last picture (window mode).
    bool presentPaused();

    OutputOptions opts_;
    Device device_;
    bool haveDevice_ = false;
    std::unique_ptr<GameWindow> window_;
    WindowInput input_;
    Blitter blitter_;
    bool haveBlitter_ = false;
    OffscreenTarget target_;
    ImageTexture tex_;
    RetracePacer pacer_{hostClockFrequency()};
    SpeedMeter speed_{hostClockFrequency()};
    int speedPercent_ = -1;      // last speed reading (-1 = none yet)
    std::string shotPath_;       // a picture is asked for
    long long shotFrame_ = -2;
    bool overlay_ = true;        // help text over the picture (F1)
    bool f1Down_ = false;
    DiagnosticSource diagnostic_;
    FrameSource* source_ = &diagnostic_;
    Image lastFrame_;            // the last picture shown in the window, for the paused screen
    uint64_t presented_ = 0, captured_ = 0;
    uint64_t retraces_ = 0;      // calls of onRetrace so far (guest retraces, 1-based)
    uint64_t benchStartRetrace_ = 0, benchLastRetrace_ = 0;
    int64_t benchStartClock_ = 0, benchLastClock_ = 0;
    std::string error_;
    bool timerPeriod_ = false;   // timeBeginPeriod(1) is active
};

}  // namespace awl::gfx
