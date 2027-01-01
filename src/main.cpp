#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/highgui.hpp>

#include "blocking_queue.hpp"
#include "camera.hpp"
#include "change_detector.hpp"
#include "config.hpp"
#include "consecutive_failure_guard.hpp"
#include "display_availability.hpp"
#include "frame_history.hpp"
#include "shutdown_flag.hpp"
#include "snapshot_writer.hpp"
#include "state_machine.hpp"

// Phase 3: capture / processing / storage now run on separate threads,
// connected by BlockingQueue<T>. ChangeDetector, StateMachine, and
// FrameHistory move inside the processing thread's own function (rather
// than being constructed in main and shared) so nothing touches them
// from more than one thread -- no locking needed for any of them.
namespace {
// Small on purpose: only the most recent frames are worth processing: if
// processing falls behind, dropping a stale frame is fine.
constexpr std::size_t kFrameQueueCapacity = 4;
// Generous on purpose: commits are rare (at most one per ~2s+ of
// stability) and each one matters, so this should never realistically
// fill up and drop anything.
constexpr std::size_t kCommitQueueCapacity = 64;
// Camera::grab() fails fast (no blocking ioctl succeeds) rather than
// taking the normal blocking-until-a-real-frame path, so a disconnected
// camera or a stuck driver would otherwise spin the capture thread at
// 100% CPU forever with nothing to notice or stop it. The threshold
// itself now comes from config.maxConsecutiveGrabFailures (see its own
// comment in config.hpp); only the retry delay between attempts is
// still fixed here.
constexpr auto kGrabFailureRetryDelay = std::chrono::milliseconds(10);

// Distinguishes "the camera actually failed mid-session" from every
// other way main() exits with the loop having run at all (Esc,
// SIGINT/SIGTERM) -- those are all equally intentional shutdowns and
// keep returning 0, same as before this existed. Without this, a
// supervisor (a systemd unit with Restart=on-failure+SuccessExitStatus,
// a watch script) has no way to tell "the user stopped it on purpose"
// apart from "the camera fell off the bus, this is worth restarting
// for" from the exit code alone -- the exact distinction
// focus-monitor's own kCameraDisconnectedExitCode already makes, just
// never applied here too.
constexpr int kCameraDisconnectedExitCode = 2;
}  // namespace

namespace {
// Shared by the --help path and the argument-error path, so the two
// can't end up listing a different set of flags from each other.
void printUsage(std::ostream& out) {
    out << "Usage: palim [--device PATH] [--width PX] [--height PX] "
           "[--threshold PERCENT] [--stable-ms MS] [--output-dir DIR] "
           "[--frame-history-capacity FRAMES] [--max-commits COUNT] "
           "[--pixel-diff-threshold 0-254] [--blur-kernel-size ODD_PX] "
           "[--ignore-region X,Y,W,H]... "
           "[--max-consecutive-grab-failures COUNT] [--dry-run] [--check] [--headless] [--config PATH] "
           "[--version|-v] [--help|-h]\n";
}
}  // namespace

// Set by CMakeLists.txt's target_compile_definitions on palim_lib (from
// `git rev-parse --short HEAD` at configure time); this fallback only
// matters for some other build of this file that doesn't go through
// this project's own CMakeLists.txt at all.
#ifndef PALIM_GIT_COMMIT
#define PALIM_GIT_COMMIT "unknown"
#endif

int main(int argc, char** argv) {
    palim::Config config;
    try {
        // HOME, not a hardcoded path -- see parseArgs's own comment on
        // kDefaultConfigFileName for why an unset HOME (homeDir ==
        // nullptr) simply skips the default-config lookup rather than
        // being an error.
        config = palim::parseArgs(std::vector<std::string>(argv + 1, argv + argc), std::getenv("HOME"));
    } catch (const std::invalid_argument& e) {
        std::cerr << "Argument error: " << e.what() << "\n";
        printUsage(std::cerr);
        return 1;
    }

    if (config.helpRequested) {
        // Requesting help is not an error -- stdout and exit 0, not
        // stderr and exit 1, matching how every other command-line
        // tool treats --help rather than looking like a failure.
        printUsage(std::cout);
        return 0;
    }

    if (config.versionRequested) {
        // The exact commit this binary was built from, not an invented
        // semantic version -- same stdout/exit-0 treatment as --help
        // just above, for the same reason: a version query is a request
        // this program can always answer, not an error.
        std::cout << "palim " << PALIM_GIT_COMMIT << "\n";
        return 0;
    }

    // Checked before opening the camera at all: cv::namedWindow()
    // (further down, in the main thread's own GUI loop) doesn't fail
    // with a catchable C++ exception when no display is reachable --
    // OpenCV's Qt/GTK backend aborts the whole process instead (see
    // display_availability.hpp's own comment). Failing here means a
    // headless run (systemd, SSH without `-X`) never opens the camera,
    // starts the three worker threads, or streams a single frame, only
    // to crash out from under them moments later with none of their own
    // clean-shutdown handling able to run.
    //
    // Skipped entirely for --check: it never calls cv::namedWindow() or
    // starts any of the three worker threads either (see the check right
    // after the camera opens below), so there's nothing for this check
    // to protect against in that mode -- that's the whole reason --check
    // exists, letting a camera/device-path problem be confirmed from a
    // plain SSH session with no X forwarding, unlike --dry-run, which
    // still runs the full pipeline (including the live preview window).
    // Skipped for --headless for the same underlying reason, just for a
    // real session instead of a one-shot check -- see Config::headless's
    // own comment for why requiring a display at all was a real gap, not
    // just a --check-specific one.
    if (!config.check && !config.headless &&
        !palim::displayAvailable(std::getenv("DISPLAY"), std::getenv("WAYLAND_DISPLAY"))) {
        std::cerr << "Error: no display available (DISPLAY and WAYLAND_DISPLAY are both unset). "
                     "palim needs a GUI session to show its preview window.\n";
        return 1;
    }

    // Before anything else starts: Ctrl-C/SIGTERM used to just kill the
    // process, abandoning whichever thread was mid-flight -- most
    // importantly the storage thread, possibly mid-SnapshotWriter::write(),
    // which would leave a half-written commits/NNN/ directory behind.
    // ShutdownFlag::requested() now drives every loop below the same way
    // Esc already did, so a signal joins all three threads cleanly
    // instead of corrupting whatever commit was in progress. Installed
    // even for --check, which has no loop of its own to protect, for the
    // same reason it's unconditional for --dry-run too: simpler to
    // install once, unconditionally, than to special-case every mode
    // that doesn't strictly need it.
    palim::installShutdownSignalHandlers();

    palim::Camera camera(config.devicePath, config.width, config.height);
    if (!camera.isOpened()) {
        std::cerr << "Failed to open camera at " << config.devicePath << "\n";
        return 1;
    }

    // Everything --check exists to confirm already happened above: the
    // camera opened. Returning here means cv::namedWindow() and the
    // three worker threads below never run at all -- camera's own
    // destructor (its stack frame ends right here) closes the device
    // the same way the real run's camera.release()-equivalent cleanup
    // eventually would.
    if (config.check) {
        std::cout << "[check] OK: camera opened at " << config.devicePath << " (" << config.width << "x"
                   << config.height << ").\n";
        return 0;
    }

    palim::BlockingQueue<palim::FrameSample> frameQueue(kFrameQueueCapacity);
    palim::BlockingQueue<palim::CommitEvent> commitQueue(kCommitQueueCapacity);

    // Shared only with the main thread, only for the preview window.
    // The mutex isn't protecting the pixel buffer (cv::Mat's refcounting
    // already makes sharing that safely between threads fine, since
    // nothing here ever mutates a frame's pixels in place) -- it's
    // protecting the cv::Mat *header* itself: assigning a new value into
    // displayFrame touches several of its fields, non-atomically, and a
    // concurrent reader could otherwise see a half-updated header.
    std::mutex displayMutex;
    cv::Mat displayFrame;

    // Set by the capture thread right before it requests shutdown over
    // a disconnected camera, read by main() only after every thread has
    // joined -- that join is itself a happens-before edge, but this is
    // still std::atomic (not a plain bool) for the same reason
    // ShutdownFlag is: making the cross-thread intent unambiguous rather
    // than relying on a guarantee that's easy to reason past later.
    std::atomic<bool> cameraDisconnected{false};

    // Same shape as cameraDisconnected above, for the other unrecoverable
    // startup failure that can only be discovered once the storage
    // thread actually runs: --output-dir pointing somewhere
    // create_directories can't turn into a directory (a regular file
    // already at that path, a read-only parent, a permissions problem).
    std::atomic<bool> outputDirFailed{false};

    // --- Capture thread: the only thread that touches `camera`.
    // "camera = std::move(camera)" move-captures the outer `camera` into
    // a same-named variable local to the lambda; `mutable` is needed
    // because grab() is non-const and lambda captures are const by
    // default.
    std::thread captureThread([&, camera = std::move(camera)]() mutable {
        palim::ConsecutiveFailureGuard grabFailureGuard(config.maxConsecutiveGrabFailures);
        while (!palim::ShutdownFlag::instance().requested()) {
            auto frame = camera.grab();
            if (!frame) {
                if (grabFailureGuard.recordFailure()) {
                    std::cerr << "Camera: " << config.maxConsecutiveGrabFailures
                              << " consecutive failed grabs -- giving up\n";
                    cameraDisconnected.store(true, std::memory_order_relaxed);
                    palim::ShutdownFlag::instance().request();
                    break;
                }
                std::this_thread::sleep_for(kGrabFailureRetryDelay);
                continue;
            }
            grabFailureGuard.recordSuccess();
            const auto timestamp = std::chrono::steady_clock::now();
            const auto settings = camera.currentSettings();

            {
                std::lock_guard<std::mutex> lock(displayMutex);
                displayFrame = *frame;
            }
            frameQueue.push(palim::FrameSample{timestamp, std::move(*frame), settings});
        }
        // No more frames coming: let the processing thread know so it
        // can drain what's left and exit instead of blocking forever.
        frameQueue.shutdown();
    });

    // --- Processing thread: everything stateful about "has the desk
    // changed" lives here, and only here.
    std::thread processingThread([&] {
        palim::ChangeDetector detector(config.pixelDiffThreshold, config.blurKernelSize, config.ignoreRegions);
        palim::StateMachine stateMachine(config.changeThresholdPercent, config.stableDuration);
        palim::FrameHistory frameHistory(static_cast<std::size_t>(config.frameHistoryCapacity));
        std::optional<cv::Mat> prevFrame;

        while (true) {
            auto sample = frameQueue.waitAndPop();
            if (!sample) {
                break;  // capture thread shut the queue down
            }

            frameHistory.push(sample->frame, sample->timestamp);

            if (prevFrame) {
                const auto changeResult = detector.compareWithRegion(*prevFrame, sample->frame);
                std::cout << "changed: " << changeResult.changedPercent << "%\n";
                if (changeResult.changedPercent > config.changeThresholdPercent) {
                    std::cout << "CHANGE DETECTED\n";
                }

                // Use the frame's own capture timestamp, not "now" -- the
                // queue between capture and here can add latency, and
                // stability should be measured against when things
                // actually happened on the desk.
                auto commit = stateMachine.update(changeResult.changedPercent, changeResult.changedRegion,
                                                   sample->frame, sample->timestamp, sample->settings);
                if (commit) {
                    if (auto best =
                            frameHistory.bestFrameInRange(commit->stableWindowStart, commit->stableWindowEnd)) {
                        commit->after = *best;
                    }
                    commitQueue.push(std::move(*commit));
                }
            }
            prevFrame = sample->frame;
        }
        commitQueue.shutdown();
    });

    // --- Storage thread: the only thread that touches disk. In
    // --dry-run mode it never even constructs a SnapshotWriter (which
    // itself creates --output-dir via create_directories the moment it
    // exists -- a side effect "don't touch disk" has to avoid too, not
    // just skipping the actual write() calls), so std::optional defers
    // that until we know dryRun is false.
    std::thread storageThread([&] {
        std::optional<palim::SnapshotWriter> snapshotWriter;
        if (!config.dryRun) {
            // SnapshotWriter's constructor calls create_directories on
            // --output-dir, which throws std::filesystem::filesystem_error
            // if that path can't actually become a directory (a regular
            // file already sitting there, a read-only parent, a
            // permissions problem) -- the exact same hazard write()'s own
            // create_directories call already had until Phase 27 guarded
            // it, just one level up and never covered by that fix, since
            // the constructor only ever ran against a plain temp
            // directory in every test written since. Left uncaught here,
            // this would throw straight out of a std::thread's entry
            // function with nothing above it to catch it -- not merely
            // crashing the storage thread, but calling std::terminate()
            // on the whole process, taking the still-running capture and
            // processing threads down with it mid-session. Caught here
            // and turned into the same clean, already-established
            // shutdown path every other unrecoverable startup failure in
            // this function uses (see cameraDisconnected above):
            // outputDirFailed is read by main() only after every thread
            // has joined, same as cameraDisconnected.
            try {
                snapshotWriter.emplace(config.outputDir, config.maxCommits);
            } catch (const std::filesystem::filesystem_error& e) {
                std::cerr << "Failed to create --output-dir " << config.outputDir << ": " << e.what()
                          << "\n";
                outputDirFailed.store(true, std::memory_order_relaxed);
                palim::ShutdownFlag::instance().request();
                return;
            }
        }
        while (true) {
            auto commit = commitQueue.waitAndPop();
            if (!commit) {
                break;  // processing thread shut the queue down
            }
            if (config.dryRun) {
                std::cout << "[dry-run] commit detected, not written\n";
                continue;
            }
            if (snapshotWriter->write(*commit)) {
                std::cout << "COMMIT saved\n";
            }
            // write() already warns on stderr itself (with the specific
            // commit directory and reason) when it fails, so there's
            // nothing more to do here than skip the success message --
            // the storage thread keeps running either way, the same
            // best-effort spirit as every other best-effort failure path
            // in this project (Camera::getControl, GitInfo).
        }
    });

    // --- Main thread: owns the GUI. OpenCV's highgui isn't guaranteed
    // thread-safe across backends, so window creation / imshow / waitKey
    // all stay here rather than moving into captureThread.
    //
    // --headless never creates windowName, reads displayFrame, or reads
    // a key back -- there's no window for any of the three to mean
    // anything to (the capture thread still updates displayFrame
    // unconditionally; the cost of that one cv::Mat header assignment
    // per frame isn't worth a second code path in a different thread
    // just to skip it). Exit for a headless session comes from the same
    // two places a real run's own Esc already shares with: Ctrl-C/
    // SIGTERM (ShutdownFlag) or a camera disconnect (captureThread's own
    // ConsecutiveFailureGuard, which also requests shutdown) -- just
    // never from a keypress, since there's no window to read one from
    // either.
    const std::string windowName = "palim";
    if (!config.headless) {
        cv::namedWindow(windowName, cv::WINDOW_AUTOSIZE);
    }

    while (!palim::ShutdownFlag::instance().requested()) {
        if (config.headless) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            continue;
        }
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(displayMutex);
            frame = displayFrame;
        }
        if (!frame.empty()) {
            cv::imshow(windowName, frame);
        }

        // waitKey also pumps the GUI event loop; without it no window
        // draws. 30ms caps the display refresh rate instead of spinning
        // as fast as possible.
        if (cv::waitKey(30) == 27) {  // Esc
            palim::ShutdownFlag::instance().request();
        }
    }

    // Every other resource this function owns is torn down explicitly
    // and deterministically once its owning thread is done with it --
    // captureThread's Camera via its own destructor, the three threads
    // themselves via the join()s just below -- specifically so shutdown
    // never depends on "whatever the OS does by default" (see this
    // function's own opening comment on installShutdownSignalHandlers).
    // The preview window was the one exception: created via
    // namedWindow() above but never torn down again, left to however
    // the OS/window manager happens to handle a process that exits with
    // a window still open on an OpenCV highgui backend still active.
    // Verified directly under Xvfb that namedWindow/imshow/waitKey/
    // destroyAllWindows all work as expected in this environment, so
    // this isn't just a theoretical gap to close for symmetry.
    // --headless never created a window in the first place -- skipping
    // this call entirely, not just trusting it to be a harmless no-op,
    // is the same caution displayAvailable()'s own comment already gives
    // cv::namedWindow() itself: nothing here has verified that any
    // highgui call is safe to make without a display actually reachable.
    if (!config.headless) {
        cv::destroyAllWindows();
    }

    captureThread.join();
    processingThread.join();
    storageThread.join();
    // outputDirFailed takes priority: it's the same kind of unretryable
    // startup error every other --output-dir-adjacent problem in this
    // function already reports via exit code 1 (an unknown flag, a bad
    // --output-dir in a --config file), just discovered later than those
    // because create_directories only runs once the storage thread
    // actually starts -- not the "retry me, something external changed"
    // signal kCameraDisconnectedExitCode exists for. The two can't both
    // be true in practice (the camera is checked and opened long before
    // the storage thread ever runs), but even if they somehow were, the
    // one Restart=on-failure should never retry wins.
    if (outputDirFailed.load(std::memory_order_relaxed)) {
        return 1;
    }
    return cameraDisconnected.load(std::memory_order_relaxed) ? kCameraDisconnectedExitCode : 0;
}
