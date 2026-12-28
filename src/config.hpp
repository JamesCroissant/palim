#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

namespace palim {

// Runtime-configurable knobs for `palim`'s main loop. Every field here
// was previously a hardcoded constant or literal in main.cpp, even
// though the classes that consume them (Camera, StateMachine,
// SnapshotWriter) already accepted these as constructor arguments --
// main.cpp just never exposed a way to set them without recompiling.
struct Config {
    // Set when the command line contained --help/-h. parseArgs() checks
    // for this before anything else, so it wins over an otherwise-
    // invalid flag elsewhere in argv rather than first throwing on that
    // -- the same priority --help gets in every other command-line
    // tool. Every other field is left at its default when this is set;
    // main.cpp checks this before acting on any of them.
    bool helpRequested = false;
    // Set when the command line contained --version/-v (and --help
    // wasn't also given -- see parseArgs's own comment on the order the
    // two are checked in). Same immediate-priority treatment as
    // helpRequested, just one step below it.
    bool versionRequested = false;
    std::string devicePath = "/dev/video0";
    int width = 1280;
    int height = 720;
    double changeThresholdPercent = 5.0;
    std::chrono::milliseconds stableDuration{2000};
    std::string outputDir = "commits";
    // How many recent frames FrameHistory keeps (~30fps * 3s of headroom
    // at the default), so a commit can pick the sharpest one from a time
    // window instead of whatever frame happened to be current the instant
    // the state machine fired. Also the one place a zero-or-negative
    // value would be a real bug, not just a bad setting: RingBuffer's
    // wraparound indexing divides by its capacity, so a capacity of 0
    // would be a modulo-by-zero on the very first frame -- caught here,
    // at the CLI boundary, rather than inside that general-purpose class.
    int frameHistoryCapacity = 90;
    // Caps how many commits/NNN directories SnapshotWriter ever keeps at
    // once -- see its own comment for why. 0 (the default) means
    // unlimited, matching this project's behavior before this existed.
    int maxCommits = 0;
    // ChangeDetector's own two constructor arguments -- minimum per-pixel
    // intensity difference (0-255) to count as "changed" after blurring,
    // and the Gaussian blur kernel size that filters sensor noise before
    // that comparison. Both were already constructor arguments on
    // ChangeDetector itself, same as every other field above was already
    // a constructor argument on *its* class before main.cpp exposed it --
    // just never carried through to Config, so a camera with more sensor
    // noise or a dimmer room had no way to retune either one without
    // recompiling.
    int pixelDiffThreshold = 25;
    int blurKernelSize = 21;
    // ChangeDetector's own third constructor argument -- one rectangle
    // per --ignore-region flag (in frame pixel coordinates) to exclude
    // from both the changed-% count and the bounding box, for a part of
    // the frame that changes on its own and would otherwise read as
    // permanent "changing" noise no amount of retuning
    // pixelDiffThreshold/blurKernelSize can filter out, since both
    // already apply uniformly across the whole frame: a second monitor,
    // a blinking status LED, a wall clock -- and a real desk shot can
    // have more than one of those at once, so unlike every other flag
    // above, --ignore-region is repeatable and each occurrence adds to
    // this list rather than overwriting the last (see parseArgs's own
    // comment). Empty (the default) excludes nothing, matching this
    // project's behavior before --ignore-region existed. Not
    // bounds-checked against width/height at parse time -- the real
    // frame size isn't known yet at that point (a camera can report a
    // different resolution than requested), and ChangeDetector itself
    // already clips each region to whatever frame it's actually given.
    std::vector<cv::Rect> ignoreRegions;
    // How many consecutive failed grabs the capture thread tolerates
    // (each retried after a short delay) before giving up and treating
    // the camera as actually disconnected, rather than a transient
    // blip (see ConsecutiveFailureGuard, main.cpp's capture thread).
    // Same gap as every other field above: already a hardcoded
    // constant in main.cpp (kMaxConsecutiveGrabFailures) even though
    // the right value is just as environment-dependent as pixel-diff-
    // threshold/blur-kernel-size's own sensor-noise tuning above -- a
    // camera on a slower or shared USB bus may need more tolerance for
    // transient grab failures than one on a dedicated host controller,
    // and there was no way to adjust it without recompiling.
    int maxConsecutiveGrabFailures = 30;
    // When set, the full pipeline still runs -- camera, change
    // detection, the live preview window, and the "changed: X%"/"CHANGE
    // DETECTED" console output main.cpp's processing thread already
    // prints unconditionally -- but the storage thread never
    // constructs a SnapshotWriter and never touches disk: no
    // --output-dir directory created, no commits/NNN written. Lets
    // someone tune --threshold/--pixel-diff-threshold/--blur-kernel-size
    // against a real camera and room first, the exact workflow those
    // flags exist to support, without a stream of real (and, until
    // tuning settles, probably wrong) commits accumulating on disk
    // while they do it.
    bool dryRun = false;
    // When set, main() only confirms the camera actually opens (and
    // closes it again), then exits -- never calling cv::namedWindow(),
    // never starting the capture/processing/storage threads. Distinct
    // from --dry-run above, which still runs the full pipeline
    // (including the live preview window) just without writing to
    // disk: --check doesn't even need a display, since it skips the
    // window entirely, so it's the one way to confirm --device/--width/
    // --height actually work from a plain SSH session with no X
    // forwarding, or as a systemd ExecStartPre health check -- --dry-run
    // can't do either, since it still needs DISPLAY/WAYLAND_DISPLAY set
    // for its own preview window.
    bool check = false;
    // When set, the real pipeline runs exactly as it would otherwise
    // (camera, change detection, commits actually written to disk) but
    // main() never calls cv::namedWindow()/cv::imshow()/cv::waitKey() --
    // so, unlike every mode above, this one needs no display at all.
    // Until now the display check right before the camera opens (see
    // display_availability.hpp's own comment) meant palim simply
    // couldn't run its real detection/commit loop at all on a machine
    // with no graphical session ever running -- a camera-equipped,
    // always-on box with no desktop environment, not --check's one-shot
    // "does the camera open" confirmation (which never runs the
    // pipeline) and not --dry-run's tuning aid (which still needs a
    // display for its own live preview window, just skips writing to
    // disk). The exact same gap, and the exact same fix, as the sibling
    // focus-monitor project's own --headless.
    bool headless = false;
};

// Parses palim's CLI flags into a Config, starting from the defaults
// above. Throws std::invalid_argument (with a human-readable message)
// on an unrecognized flag, a missing value, a value that fails to parse
// as the expected type, a value that parses but is out of range
// (--width/--height/--frame-history-capacity <= 0, --max-commits < 0
// (0 itself is accepted -- the same "unlimited" sentinel
// Config::maxCommits already defaults to, not a value this parser
// should refuse the one explicit way to request), --stable-ms < 0,
// --threshold non-finite or negative, --pixel-diff-threshold outside
// 0-254, --blur-kernel-size not a positive odd integer, --ignore-region
// not exactly 4 comma-separated integers or with a non-positive width/
// height -- see config.cpp's parseIntAtLeast/
// parseNonNegativeFiniteDouble/parseIntInRange/parsePositiveOddInt/
// parseRect), or a --config path that can't be opened.
//
// Supported flags: --device <path>, --width <px>, --height <px>,
// --threshold <percent>, --stable-ms <ms>, --output-dir <path>,
// --frame-history-capacity <frames>, --max-commits <count>,
// --pixel-diff-threshold <0-254>, --blur-kernel-size <odd px>,
// --ignore-region <x,y,w,h> (repeatable), --max-consecutive-grab-failures
// <count>, --dry-run, --check, --headless, --config <path>, --version/-v,
// --help/-h.
//
// --config PATH reads that file (one flag, and its value if any, per
// non-blank/non-comment line -- see config.cpp's readConfigFileArgs)
// and merges its tokens in before the rest of `args`, so every flag it
// sets behaves exactly as if it had been typed on the real command line
// at that position. Since a repeated flag already just overwrites its
// earlier value as the main loop below scans left to right, any of the
// same flags that actually appear later in `args` (i.e. on the real
// command line, not inside the file) silently take priority over the
// file's own setting, with no separate override mechanism needed.
// --ignore-region is the one exception to that "repeated flag
// overwrites" rule: every occurrence, file and command line alike, adds
// its own region to Config::ignoreRegions rather than replacing
// whichever came before, so a --config file's own regions and the real
// command line's can both apply at once -- see Config::ignoreRegions's
// own comment for why only this one flag needs that.
//
// `homeDir` (typically std::getenv("HOME"), see main.cpp's own call
// site) is used only when `args` has no --config at all: parseArgs then
// looks for homeDir/kDefaultConfigFileName (".palim.conf") and, if that
// file actually exists, loads it exactly the way an explicit --config
// PATH would -- the same "~/.<toolname>rc"-style convention many CLI
// tools use so a persistent preference never has to be typed out on
// every run. Unlike an explicit --config, this default file's mere
// absence isn't an error (there's often no config set up at all yet);
// only a default file that exists but can't actually be read goes
// through the same real-error treatment an explicit --config already
// gets. Pass `homeDir == nullptr` (the default) or an empty string to
// skip this lookup entirely, which every test that doesn't care about
// it already does implicitly.
//
// `homeDir` is also used to expand a leading "~" (bare, or followed by
// "/...") to the real home directory in --device, --output-dir, and
// --config's own PATH value -- see config.cpp's expandHomeDirTilde for
// why: a value typed directly on a real interactive shell's command
// line already gets this from the shell itself before parseArgs ever
// sees it, but a value read back out of a --config file, or this whole
// program launched from a context with no shell at all (a systemd
// unit's plain ExecStart=), never would otherwise.
//
// --help/-h anywhere in `args` short-circuits all of the above: returns
// immediately with Config::helpRequested == true, without validating
// (or even looking at) anything else in `args` -- including --config or
// the default-config lookup -- and without ever throwing, regardless of
// what else is present. --version/-v gets the same treatment
// (Config::versionRequested == true, nothing else inspected), checked
// in its own pass right after --help's so --help still wins if both are
// somehow passed together.
Config parseArgs(const std::vector<std::string>& args, const char* homeDir = nullptr);

}  // namespace palim
