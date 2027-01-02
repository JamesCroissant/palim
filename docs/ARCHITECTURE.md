# palim — Phase 1 MVP Architecture

Status: Phase 1 (Steps 1–5), Phase 1.5 (ring buffer + best-frame
selection), Phase 2 (raw V4L2 capture), Phase 3 (multithreading),
Phase 4 (Git integration), Phase 5 (V4L2 control metadata),
Phase 6 (timeline CLI), Phase 6.1 (software-side "what changed?"
diffing), and Phase 7 (GTest suite) are implemented. This document
exists to agree on the
shape of the system *before* writing code, per the project's own philosophy
of understanding each layer (camera → kernel → V4L2 → buffer → OpenCV →
processing → event → storage) rather than hiding it behind a library.

## Goal of Phase 1

Prove the smallest possible loop:

> physical state change on the desk → automatically detected → before/after
> frames saved with metadata

No Git integration, no timeline UI. Those are named explicitly in later
phases below so it's clear they're deferred, not forgotten. Ring buffer
+ best-frame selection (Phase 1.5), raw V4L2 capture (Phase 2), and
capture/processing/storage threading (Phase 3) *are* now implemented,
since each turned out to be a small, self-contained addition once the
pieces it builds on existed.

## Directory structure

```
palim/
├── CMakeLists.txt
├── README.md
├── LICENSE
├── .gitignore
├── docs/
│   └── ARCHITECTURE.md
├── src/
│   ├── main.cpp              # spawns capture/processing/storage threads + GUI loop
│   ├── timeline_main.cpp     # palim-timeline: reads commits/ and prints a summary
│   ├── camera.hpp/.cpp       # Camera: raw V4L2 (open/ioctl/mmap)
│   ├── camera_settings.hpp   # CameraSettings: exposure/gain/white-balance snapshot
│   ├── change_detector.hpp/.cpp   # ChangeDetector: frame diff → changed %
│   ├── state_machine.hpp/.cpp     # StateMachine: STABLE/CHANGING/WAIT_FOR_STABLE
│   ├── snapshot_writer.hpp/.cpp   # SnapshotWriter: before/after jpg + metadata.json
│   ├── frame_quality.hpp/.cpp     # computeSharpness(): shared by SnapshotWriter + FrameHistory
│   ├── ring_buffer.hpp            # RingBuffer<T>: generic fixed-capacity circular buffer
│   ├── frame_history.hpp/.cpp     # FrameHistory: recent-frames window + best-frame-in-range
│   ├── blocking_queue.hpp         # BlockingQueue<T>: thread-safe producer/consumer queue
│   ├── git_info.hpp/.cpp          # captureGitInfo(): git rev-parse/status via popen
│   └── commit_metadata.hpp/.cpp   # reads metadata.json back into a struct (for palim-timeline)
├── tests/                    # GTest suite, see "Testing" below
└── commits/                  # runtime output, gitignored
    └── 001/
        ├── before.jpg
        ├── after.jpg
        └── metadata.json
```

Flat `src/` on purpose — the file count still doesn't justify
`capture/`/`processing/`/`state/` subfolders. We'll split it out if it
ever actually gets unwieldy.

All of the above except `main.cpp` and `timeline_main.cpp` builds into a
static library, `palim_lib`, that both executables and the test suite
link against — see "Testing" below.

## Class responsibilities

- **Camera** — talks to a V4L2 device directly (`open` + `ioctl` + `mmap`,
  see Phase 2 below), and exposes one method: `grab() ->
  std::optional<cv::Mat>`. Nothing else. It doesn't know about change
  detection or storage, and its public interface hasn't changed since
  Phase 1 even though its entire implementation has.

- **ChangeDetector** — pure function object. Takes two `cv::Mat` frames,
  returns a `double` (percentage of pixels that changed), using
  grayscale → GaussianBlur → absdiff → threshold → count nonzero. Stateless
  across calls; the caller decides what to do with the number.

- **StateMachine** — the only place that holds "what is currently
  happening". States: `STABLE`, `CHANGING`, `WAIT_FOR_STABLE`. Given a
  changed-% reading and a timestamp each frame, it decides whether to stay,
  transition, or emit a `CommitEvent` (carrying the before-frame and
  after-frame). This is the piece from section 8 of the spec — everything
  else is a straight pipe, this is where the actual logic lives.

- **SnapshotWriter** — given a `CommitEvent` (before/after `cv::Mat` +
  metadata), creates `commits/NNN/`, writes `before.jpg`/`after.jpg` via
  `cv::imwrite`, and writes `metadata.json`.

- **RingBuffer\<T\>** — generic fixed-capacity circular buffer, written by
  hand (not `std::deque`) so the wraparound indexing is visible rather than
  hidden. Knows nothing about frames or time.

- **FrameHistory** — wraps a `RingBuffer<FrameSample>` (frame + steady_clock
  timestamp). Two jobs: keep the last few seconds of frames, and answer
  "what's the sharpest frame between these two timestamps?" via
  `bestFrameInRange`. Clones every frame it stores (see note below).

- **BlockingQueue\<T\>** — thread-safe producer/consumer queue (mutex +
  condition_variable). `push()` never blocks (drops the oldest item if
  full); `waitAndPop()` blocks until an item arrives or `shutdown()` is
  called. The only synchronization primitive Phase 3 needed.

- **main.cpp** — no longer a single loop. It spawns capture / processing
  / storage threads (see Phase 3 below) connected by two
  `BlockingQueue`s, and itself keeps only the GUI loop. Still no
  "Pipeline" class — the thread bodies keep the data flow visible rather
  than hiding it behind an abstraction.

## Data flow (as of Phase 3)

```
[capture thread]                     [processing thread]                [storage thread]
Camera::grab()
      │ cv::Mat frame, timestamp
      ├──► displayMutex-guarded          (nothing shared with
      │    displayFrame, for              other threads: detector,
      │    [main thread]'s GUI            stateMachine, frameHistory
      │                                   all live here alone)
      ▼
BlockingQueue<FrameSample>
  ::push()  ───────────────────►  ::waitAndPop()
                                          │
                                          ▼
                                   FrameHistory::push(frame, timestamp)
                                          ▼
                                   ChangeDetector::compare(prevFrame, frame)
                                          │ double changedPercent
                                          ▼
                                   StateMachine::update(changedPercent,
                                                         frame, timestamp)
                                          │ occasionally: CommitEvent
                                          ▼
                                   FrameHistory::bestFrameInRange(...)
                                          │ overwrites event.after if sharper
                                          ▼
                                   BlockingQueue<CommitEvent>
                                     ::push()  ──────────────────►  ::waitAndPop()
                                                                            │
                                                                            ▼
                                                                     SnapshotWriter::write()
                                                                            ▼
                                                    commits/NNN/{before.jpg, after.jpg, metadata.json}
```

Each thread body is still a straight synchronous pipe internally — one
frame in, one decision out — same as Phase 1. Threading only changed how
the stages are *connected*, not what happens inside each one.

**Note on `.clone()`:** *(superseded by Phase 37 below — kept here for
the project's own history, not as a description of current behavior)*
`FrameHistory::push` used to deep-copy every frame it stores, since
`cv::VideoCapture` backends can reuse an internal scratch buffer across
`read()` calls — a documented OpenCV gotcha — and keeping a frame around
past the next `grab()` needed its own memory, not just another reference
to the same buffer. That stopped being true once Phase 2 replaced
`cv::VideoCapture` with raw V4L2 capture that already allocates a fresh
buffer per `grab()`; see Phase 37.

## Minimum dependencies

- C++17
- CMake ≥ 3.16
- OpenCV (`core`, `imgproc`, `highgui`, `imgcodecs` — no `videoio` since
  Phase 2: Camera no longer uses `cv::VideoCapture`)
- Linux V4L2 headers (`linux/videodev2.h`, part of `linux-libc-dev` /
  shipped with the kernel headers most distros already have)
- pthreads (`std::thread`, `CMakeLists.txt` links `Threads::Threads`)
- No JSON library yet — `metadata.json` in Step 5 is small and fixed-shape
  enough to write by hand with `std::ofstream`. We can pull in
  `nlohmann/json` later if the schema grows; not worth a dependency for
  five fields.

## Mapping to the Step 1–5 walkthrough

| Step | Adds | Touches |
|---|---|---|
| 1 | Camera, display loop | `camera.hpp/.cpp`, `main.cpp` |
| 2 | print changed-% per frame pair | `change_detector.hpp/.cpp` |
| 3 | threshold → `CHANGE DETECTED` | `main.cpp` (still no class yet) |
| 4 | 2s-stable → save before/after jpg | `state_machine.hpp/.cpp`, `snapshot_writer.hpp/.cpp` |
| 5 | write `metadata.json` (timestamp, change score, sharpness score) | `snapshot_writer.hpp/.cpp` |

Sharpness score for Step 5 uses `cv::Laplacian` variance (now factored
into the shared `frame_quality` module, since Phase 1.5 needs the same
computation to *choose between* candidates, not just report a number).

## Phase 1.5: ring buffer + best-frame selection

Adds `RingBuffer<T>`, `FrameHistory`, and `frame_quality`. `StateMachine`'s
`CommitEvent` gained `stableWindowStart`/`stableWindowEnd` (the span during
which the desk held still) so `main.cpp` can ask `FrameHistory` for the
sharpest frame in that window instead of settling for whichever frame was
current the instant `WAIT_FOR_STABLE` completed. `before` selection is
untouched — it's already the last frame from well before any change
started, so it isn't subject to the same motion-blur/autofocus risk that
motivated this for `after` (spec section 9).

## Phase 2: raw V4L2 capture

`Camera` no longer uses `cv::VideoCapture`. It speaks V4L2 directly:
`open()` the device node, `VIDIOC_QUERYCAP` to confirm it can stream,
`VIDIOC_S_FMT` to request YUYV at the desired resolution (and read back
whatever the driver actually granted), `VIDIOC_REQBUFS` +
`VIDIOC_QUERYBUF` + `mmap()` to get 4 kernel buffers mapped into our
address space, `VIDIOC_QBUF` to queue them all, then `VIDIOC_STREAMON`.

Each `grab()` is `VIDIOC_DQBUF` (blocks until the driver fills a buffer)
→ convert that buffer's YUYV bytes to BGR via `cv::cvtColor` (this is
also where the data gets copied into memory we own) → `VIDIOC_QBUF` to
hand the buffer back. The convert-before-requeue ordering matters: once
requeued, the driver can overwrite that buffer with the next frame at
any time — the same ownership rule as `FrameHistory::push`'s `.clone()`,
one layer closer to the kernel.

The public `Camera` interface (`grab() -> std::optional<cv::Mat>`) is
identical to Phase 1's; nothing downstream of `Camera` changed.

## Phase 3: multithreading

`main.cpp` now spawns three threads instead of running one loop:

- **Capture thread** owns the moved-in `Camera` exclusively. Each frame
  goes two places: a mutex-guarded `displayFrame` (for the GUI) and
  `BlockingQueue<FrameSample>` (for processing).
- **Processing thread** owns `ChangeDetector`, `StateMachine`, and
  `FrameHistory` — constructed *inside* the thread's own function, so
  nothing outside ever touches them and no locking is needed for any of
  the three. Pops frames, runs the same detect → state machine →
  best-frame pipeline as before, and pushes any resulting `CommitEvent`
  onto a second queue.
- **Storage thread** owns `SnapshotWriter` exclusively. Pops
  `CommitEvent`s and writes them to disk.
- **Main thread** keeps the GUI (`cv::namedWindow`/`imshow`/`waitKey`),
  since OpenCV's highgui isn't guaranteed thread-safe across backends.

The general principle: state that only one thread ever touches needs no
synchronization at all. The two `BlockingQueue`s and the display
`std::mutex` are the *only* three things actually shared between
threads — everything else (`Camera`, `ChangeDetector`, `StateMachine`,
`FrameHistory`, `SnapshotWriter`) is exclusively owned by exactly one
thread, unchanged from earlier phases.

**Shutdown** cascades in one direction: pressing Esc sets an
`std::atomic<bool> running` to false → the capture thread's loop exits
and calls `frameQueue.shutdown()` → the processing thread's
`waitAndPop()` drains what's left, returns `nullopt`, and the thread
exits after calling `commitQueue.shutdown()` → the storage thread drains
and exits the same way → `main` joins all three.

**Timestamps**: `StateMachine::update` now uses each frame's own capture
timestamp (recorded in the capture thread) rather than "now" at
processing time, since the queue between the two threads can add
latency — stability should be measured against when things actually
happened on the desk, not when the processing thread got around to it.

Verified with unit tests (FIFO order, drop-oldest-when-full,
consumer-actually-blocks, shutdown unblocks a waiting consumer, 20,000
items through a concurrent producer/consumer with zero loss) run both
normally and under ThreadSanitizer — no data races reported.

## Phase 4: Git integration

`SnapshotWriter::write` now also runs `git rev-parse HEAD` and
`git status --porcelain` as subprocesses (via `popen`, in `git_info.cpp`)
in the process's current working directory, and records the result in
`metadata.json`:

```json
"git": {
  "available": true,
  "commit": "a91e32f...",
  "dirty_files": ["src/camera.hpp", "src/main.cpp"]
}
```

No `libgit2` dependency — this only runs once per commit (at most every
few seconds), so a subprocess call isn't worth a library for. If the
working directory isn't a Git repo, or `git` isn't installed, both
commands exit non-zero and `captureGitInfo()` returns
`available: false` with nothing else populated — this is supplementary
metadata the rest of the pipeline never depends on, so it fails quietly
rather than treating a missing Git repo as an error.

Verified `captureGitInfo()` directly: run from inside the `palim` repo
(returns the real HEAD commit and the actual dirty files at the time),
and from `/tmp` (a non-repo directory, correctly returns
`available: false`). Also verified the full `metadata.json` output is
valid JSON in both cases.

## Phase 5: V4L2 control metadata

`Camera::currentSettings()` reads `exposure_auto`, `exposure_absolute`,
`gain`, `white_balance_auto`, and `white_balance_temperature` via
`VIDIOC_G_CTRL`, one control at a time, alongside the frame's resolution.
Each control is `std::optional<int>`: a device that doesn't support a
given control (many UVC webcams don't support all of these) leaves it as
`std::nullopt` rather than failing the whole read, and `SnapshotWriter`
renders a missing value as JSON `null`:

```json
"camera": {
  "width": 1280,
  "height": 720,
  "exposure_auto": 1,
  "exposure_absolute": 220,
  "gain": 32,
  "white_balance_auto": 1,
  "white_balance_temperature": 4600
}
```

`Camera` is exclusively owned by the capture thread (Phase 3), so
storage/processing threads can't query it directly. Settings ride along
with each frame instead: `FrameSample` (already carrying a frame and a
timestamp) gained a `CameraSettings settings` field, populated once per
`grab()` in the capture thread, and `StateMachine::update` copies it
straight into the `CommitEvent` it emits. No new synchronization
primitive was needed — this is the same pattern the timestamp already
used.

One simplification: `settings` reflects the frame that triggered the
commit, not necessarily the exact frame Phase 1.5's best-frame selection
later swaps in for `after`. This is fine in practice — exposure/gain/white
balance change far more slowly than frame-to-frame, so re-querying per
candidate during selection wouldn't add meaningful accuracy.

Verified: `currentSettings()` on an unopened `Camera` (no device present)
returns all-`nullopt` controls without crashing; `SnapshotWriter` output
was checked with both a fully-populated `CameraSettings` and an
all-`nullopt` one, confirming valid JSON (with `null` literals, not
missing keys) in both cases.

## Phase 6: timeline CLI (section 16)

The spec itself says the timeline view can start as a CLI — no GUI
framework needed yet. `palim-timeline` is a second, separate executable
(no OpenCV dependency at all) that reads `commits/NNN/metadata.json` and
prints a chronological summary:

```
Experiment Timeline

#001  2026-09-16T00:52:13
  change: 12.3%   sharpness: 0
  camera: 1280x720  exposure=400  gain=16  wb=4600K
  git: 331e6ed (4 dirty files)

        |
        exposure: 400 -> 220
        v

#002  ...
```

Between consecutive commits it also calls out any camera setting that
changed (exposure, gain, white balance) — the "Exposure: 400 → 220"
style annotation from the spec's own example.

`commit_metadata.hpp/.cpp` parses `metadata.json` back into a
`CommitMetadata` struct. This is deliberately *not* a general JSON
parser: it works by searching for each field's unique key name
(`"exposure_absolute":`, `"dirty_files":`, etc.) directly in the file
text, which is only safe because every key `SnapshotWriter` emits is
unique across the whole document — there's no need to track which
nested object (`camera`, `git`) a key belongs to. This is intentionally
narrow: it reads back exactly the shape `SnapshotWriter` produces,
nothing more general.

Verified: generated a synthetic `commits/` directory (via
`SnapshotWriter` directly) with camera settings changing across three
commits, and confirmed `palim-timeline` both displays each commit's data
correctly and detects the between-commit setting changes accurately;
also confirmed the empty-directory and missing-directory cases print a
clear message instead of crashing or printing nothing.

## Phase 6.1: "what changed?" — software side (spec section 4)

`palim-timeline` also diffs consecutive commits' Git state: if the
commit hash moved, it prints `git: <short a> -> <short b>`; if any file
became dirty that wasn't in the previous commit's `dirty_files`, it's
listed under `newly modified`. This is pure comparison of two already-
recorded `metadata.json` snapshots — no `git diff` or other command is
re-run, and there's no attempt to guess *why* something changed (the
spec's "possible cause" idea is real future work, not attempted here).

Physical-side "what changed?" (inferring *what* changed about the desk
itself, not just that the frame differs) stays deferred — it needs
either object detection or a human looking at `before.jpg`/`after.jpg`,
neither of which this phase adds.

Verified: two synthetic `metadata.json` pairs — one with a different
commit hash and a newly-dirty file (confirms the diff renders exactly
those two things), and one that's identical (confirms it correctly
prints nothing rather than a false-positive diff).

## Phase 7: GTest suite (section 19)

Every scratch/ad-hoc test used to verify earlier phases (frame-diff math,
`StateMachine` transitions, `RingBuffer` wraparound, `FrameHistory`
best-frame selection, `BlockingQueue` concurrency, `GitInfo`,
`commit_metadata` parsing, `Camera`'s failure paths) has been ported
into a permanent GTest suite under `tests/`, built as `palim_tests` and
registered with CTest via `gtest_discover_tests`.

This required one structural change: `main.cpp` and `timeline_main.cpp`
used to each list every `.cpp` file they needed directly. Now all of
that logic (everything except the two `main()`s) lives in a static
library, `palim_lib`, that `palim`, `palim-timeline`, and `palim_tests`
all link against — so the same code isn't compiled three times, and
tests exercise the exact objects the real binaries ship.

Notable test design points:

- `BlockingQueue` tests include real concurrency (a consumer thread that
  genuinely blocks until `push()`, a 5000-item concurrent
  producer/consumer with an ordering + no-loss check) — passing both
  normally and under ThreadSanitizer.
- `GitInfo` tests change the process's working directory (`git` runs
  against cwd) and restore it via an RAII guard, so a failed assertion
  can't leave a later test running from the wrong directory.
- `Camera` tests only cover failure paths (no device, a non-V4L2 device)
  since no physical camera is available in this environment;
  `Camera::grab()` against real hardware is explicitly *not* covered
  here and needs manual verification once real hardware is available.

`-DPALIM_BUILD_TESTS=OFF` skips building the suite (and its GTest
dependency) entirely, for anyone who just wants the two runtime
binaries.

## Phase 8: changed-region localization — physical side, step one (spec section 4)

Phase 6.1 diffed the *software* side (Git state) between commits. The
physical side was left fully deferred because "what changed on the
desk" sounds like it needs object recognition. It doesn't, not for a
useful first step: `ChangeDetector` already computes a per-pixel diff
mask to get its percentage — it was just throwing away *where* those
pixels were. `cv::boundingRect()` on that same mask gives a bounding
box around the changed area for free, no new model or dependency.

`ChangeDetector` gained `compareWithRegion()` alongside the existing
`compare()` (which keeps its original signature and behavior
unchanged — nothing that called `compare()` needed to change). Both
share a new private `changedMask()` helper that factors out the
preprocess → absdiff → threshold steps `compare()` already did.
`compareWithRegion()` additionally returns the mask's `boundingRect()`
as `std::optional<cv::Rect>`, left unset when nothing crossed the
threshold (an all-zero mask's bounding rect is the meaningless
`Rect(0,0,0,0)`).

The region flows through the rest of the pipeline the same way the
change percentage already did: `main.cpp`'s processing loop now calls
`compareWithRegion()` and passes the resulting region into
`StateMachine::update()`, which stores it on the `CommitEvent` it
eventually emits — specifically, the region from the exact tick whose
stable-window wait completes and triggers the commit, not an earlier
or later one. `SnapshotWriter` writes it into `metadata.json` as a
`changed_region` object (`region_x`/`region_y`/`region_w`/`region_h`,
or `null` when there wasn't one) and, when present, also writes
`after_annotated.jpg` — the "after" frame with the region drawn on it
in red, so a human can see at a glance where `palim` thinks the change
was without opening an image viewer and comparing two files by eye.

The `region_*` key names are deliberate, not cosmetic: `commit_metadata`'s
JSON reader finds `"key":` anywhere in the whole document text rather
than tracking which object it's nested in, so reusing `x`/`y`/`width`/
`height` here would collide with the `camera` block's own `width`/
`height`. `commit_metadata.hpp` represents a parsed region as a plain
`ChangedRegion{x, y, width, height}` struct rather than `cv::Rect`,
keeping `commit_metadata`/`palim-timeline` free of an OpenCV dependency
they've never needed. `palim-timeline` prints the region (position and
size) under each commit that has one.

Older `metadata.json` files written before this phase have no
`changed_region` key at all; the parser treats a missing key exactly
like an explicit `null` — both become `std::nullopt` — so existing
commit histories keep reading correctly.

Verified: `ChangeDetectorRegion` tests cover identical frames (no
region), a region-less frame reporting the same percentage
`compare()` would, and a change confined to one corner producing a
tight bounding box close to that corner rather than the whole frame.
`StateMachineTest` confirms a `CommitEvent` carries the region from its
*triggering* tick specifically, not an earlier changing-phase tick.
`CommitMetadataTest` covers a populated region, an explicit `null`,
and a missing key, the last guarding backward compatibility with
pre-Phase-8 commits. All passed; deliberately breaking
`compareWithRegion()`'s region assignment (disabling it unconditionally)
caused exactly `ChangeDetectorRegion.LocalizedChangeReportsATightBoundingBox`
to fail, confirming the test is actually exercising the new code path,
not passing vacuously.

This is a bounding box, not object recognition — it answers "roughly
where" but not "what" the changed object is. That's still future work;
see below.

## Phase 9: CLI configurability

Every tunable `main()` actually had — camera device path, capture
resolution, the change-threshold percentage, the stable-duration
window, the commits output directory, and (as of this phase's third
round, below) `FrameHistory`'s capacity — was a hardcoded constant or
literal, even though every class involved (`Camera`, `StateMachine`,
`SnapshotWriter`, `FrameHistory`) already took these as constructor
parameters. Changing any of them meant editing `main.cpp` and
recompiling.

A new `Config` struct (`src/config.hpp`/`.cpp`) holds all six fields
with their previous hardcoded values as defaults, and a free function
`parseArgs(const std::vector<std::string>&)` builds one from CLI
arguments: `--device`, `--width`, `--height`, `--threshold`,
`--stable-ms`, `--output-dir`, `--frame-history-capacity`. It depends
on neither OpenCV nor any other `palim` header, so it's just as
cheaply unit-testable as `commit_metadata`. `main()` calls it on
`argv` before touching the camera, camera/state-machine/snapshot-
writer/frame-history construction all read from the resulting
`Config`, and an invalid argument (unrecognized flag, missing value,
a value that doesn't fully parse as a number, or one that parses but
is out of range) prints a usage message and exits instead of letting
an uncaught exception propagate, silently misparsing the value, or
silently accepting a value that would misbehave later.

That "fully parse" qualifier matters: `std::stoi`/`std::stod` silently
accept a numeric prefix and ignore trailing garbage (`"640x480"` ->
`640`) unless the caller checks how many characters were actually
consumed. `parseArgs` checks this for every numeric flag.

"Out of range" isn't just pickiness, either — a second round on this
phase added `parseIntAtLeast()` (used for `--width`/`--height` with a
minimum of 1, `--stable-ms` with a minimum of 0, and
`--frame-history-capacity` with a minimum of 1) and
`parseNonNegativeFiniteDouble()` (used for `--threshold`), because
each flag's naive parse let through a value that was syntactically
fine but semantically dangerous: a non-positive `--width`/`--height`
would get cast to a huge unsigned value in `Camera::setFormat`'s
V4L2 request; a non-positive `--frame-history-capacity` would reach
`RingBuffer`'s wraparound indexing, which divides by its own capacity
— a modulo-by-zero on the very first frame pushed, not a theoretical
concern; a negative `--stable-ms` would make `StateMachine`'s
`now - stableSince_ >= stableDuration_` check true almost immediately,
committing on essentially the next tick instead of waiting for real
stability; and `std::stod` happily parses `"nan"`/`"inf"`/`"-inf"` (and
a plain negative number) as `--threshold`, none of which mean anything
as a change-percentage.

Verified: `ParseArgs` tests cover the all-defaults case, each flag
individually, all flags together, an unrecognized flag, a flag missing
its value, a non-numeric value, a numeric value with trailing garbage
(`"640x480"`, `"5percent"`) to guard the `std::stoi`/`std::stod`
partial-parse trap above, and each flag's own invalid-range values
(non-positive width/height/frame-history-capacity, negative
stable-ms, non-finite or negative threshold) alongside the boundary
itself staying accepted (`--stable-ms 0`, `--threshold 0`). All
passed; deliberately removing the consumed-length check on the integer
parser caused exactly `ParseArgs.TrailingGarbageAfterNumberThrows` to
fail, and separately removing `parseIntAtLeast`'s bound caused exactly
its own dependent tests (width/height, stable-ms, frame-history-
capacity) to fail — confirming each test actually exercises its own
check rather than passing vacuously.

## Phase 10: clean shutdown on SIGINT/SIGTERM

`main()`'s three threads (capture, processing, storage) already shut
down cleanly on their own `running`-flag protocol — but the only way
to set that flag was pressing Esc in the preview window. Ctrl-C
(`SIGINT`) or a plain `kill` (`SIGTERM`) hit the default handler
instead, which just terminates the process immediately. For most
programs that's a minor inconvenience; for this one specifically it's
a correctness problem, because the storage thread can be mid-
`SnapshotWriter::write()` at any moment — `before.jpg` written,
`after.jpg` not yet, `metadata.json` not yet either. A signal landing
there would leave that exact half-written `commits/NNN/` directory
behind: a corrupted commit in a tool whose entire point is that a
commit, once written, is a trustworthy record.

`src/shutdown_flag.hpp` adds `ShutdownFlag`, a process-wide singleton
around one `std::atomic<bool>`, and `installShutdownSignalHandlers()`,
which registers a handler for `SIGINT`/`SIGTERM` that calls its
`request()`. The handler itself does nothing but that one atomic
store — a signal handler can only safely call a small, fixed set of
library functions, and a relaxed store/load on an already-lock-free
atomic is one of the few operations actually guaranteed safe inside
one. `main()`'s old local `running` flag is gone; every loop that used
to read it (`captureThread`'s grab loop, the main thread's display
loop) now reads `ShutdownFlag::instance().requested()` instead, and
the Esc-key path calls `request()` instead of storing into a local —
otherwise the shutdown sequence (capture stops → `frameQueue.shutdown()`
→ processing drains and stops → `commitQueue.shutdown()` → storage
drains and stops → all three threads joined) is exactly what it always
was.

Verified: `ShutdownFlag` tests cover `request()`/`requested()`
directly, and — the pair that actually matters — installing the real
handler and calling `raise(SIGINT)`/`raise(SIGTERM)` (not just calling
`request()` directly) to confirm the flag ends up set through the
full signal-delivery path, the same path `main()` itself relies on.
All passed; temporarily making the handler a no-op caused exactly
those two signal-delivery tests to fail (the two direct-call tests
still passed, as expected), confirming they actually exercise signal
delivery rather than passing vacuously. Restored, full suite (64
tests) green again.

## Phase 11: `SnapshotWriter` resumes numbering instead of overwriting old commits

`SnapshotWriter` numbered commits sequentially starting from 1 every
time it was constructed — fine for a single run, but it had no memory
of what a *previous* run already wrote. Restarting `palim` against the
same `commits/` directory (after a crash, a planned restart, anything)
started counting from 1 again and silently overwrote `commits/001/`,
`002/`, and so on with brand-new before/after/metadata — destroying
whatever physical-change history was already recorded there. For a
tool whose entire premise is that a written commit is a trustworthy
record, this was the most damaging bug found so far: not a narrow
race window like Phases 9-10's fixes, but a plain, 100%-reproducible
data-loss path on the single most ordinary event this program will
ever see — being restarted.

Added `findNextAvailableId()` (`src/snapshot_writer.cpp`): scans
`outputDir` for existing subdirectories whose name is entirely digits
(what this class itself ever creates, e.g. `"007"` — anything else,
a stray file or a directory a human added, is ignored rather than
treated as a parse error) and returns one past the highest ID found,
or `1` if none exist. The constructor now calls this instead of always
starting at `1`, so a second `SnapshotWriter` built against a
directory that already holds commits 1-3 resumes at 4.

This was also `SnapshotWriter`'s first real test coverage at all —
previously exercised only indirectly through `main.cpp`, which no test
here touches. `tests/test_snapshot_writer.cpp` builds synthetic
`CommitEvent`s (plain solid-color frames, no camera needed) and
covers: a fresh directory starting at `001`; several commits in one
run incrementing sequentially; the actual bug this phase fixes —
writing 1-3, marking commit `002` with a sentinel file, constructing a
*second* `SnapshotWriter` against the same directory, writing again,
and confirming the new commit lands at `004` while `002`'s sentinel
file is untouched; and a non-numeric subdirectory being ignored rather
than breaking the scan.

**Verified**: all four new tests passed. Temporarily hardcoding
`findNextAvailableId()` to always return `1` (restoring the original
bug) caused exactly the two tests that depend on resumption
(`ResumingInAnExistingDirectoryDoesNotOverwritePriorCommits`,
`IgnoresNonNumericSubdirectories`) to fail, while the two single-run
tests kept passing (as expected, since they never restart a writer) —
confirming the new tests actually exercise the fix rather than passing
vacuously. Restored, full suite (68 tests) green again.

## Phase 12: the capture thread gives up instead of busy-spinning on a dead camera

The capture thread's loop was `auto frame = camera.grab(); if (!frame)
{ continue; }`. On the success path that's fine — `grab()` blocks on
`VIDIOC_DQBUF` until the driver has a real frame ready, so the loop
naturally paces itself at the camera's own frame rate. On the failure
path there's no such blocking: a V4L2 ioctl that's going to fail
typically fails immediately, so a disconnected camera or a stuck
driver turned this `continue` into an unthrottled busy loop, spinning
one CPU core at 100% forever with no error message and no way for the
rest of the program (or the user) to notice anything was wrong short
of the preview window visibly going stale.

Added `src/consecutive_failure_guard.hpp`: `ConsecutiveFailureGuard`
tracks consecutive failures of some operation and reports (via
`recordFailure()`'s return value) once enough of them have happened in
a row, with no `recordSuccess()` in between, to treat the condition as
permanent rather than a transient blip. Pure counting logic, no OpenCV
or camera dependency, so it's unit-testable the same way
`commit_metadata`/`Config` already are.

The capture thread now wraps `camera.grab()` with one
(`kMaxConsecutiveGrabFailures = 30`): a failed grab sleeps 10ms (bounds
the spin to a sane rate instead of pegging the CPU, even during the
~300ms it takes to reach the threshold) and retries; reaching the
threshold logs why and calls `ShutdownFlag::instance().request()` —
the same clean-shutdown path Phase 10 already wired up for `SIGINT`/
`SIGTERM` — instead of spinning forever. A single dropped frame still
costs nothing but one 10ms sleep, matching the project's own
established tolerance for occasional frame drops elsewhere (the frame
queue's own bounded-drop behavior, Phase 3).

Verified: `ConsecutiveFailureGuard` tests cover not giving up before
the threshold, giving up exactly at it, a success resetting the count,
a threshold of 1 giving up on the very first failure, and staying
given up on further failures past that point. All passed; temporarily
making `recordFailure()` always return `false` (never giving up)
caused exactly the four tests that depend on the threshold actually
firing to fail, while the one test that never expects `true`
(`DoesNotGiveUpBeforeThreshold`) kept passing — confirming the others
actually exercise the threshold logic rather than passing vacuously.
Restored, full suite (73 tests) green again. The capture-thread wiring
itself can't be exercised live in this headless container (no real
camera to disconnect) — verified by code review, the same limitation
`Camera::grab()`'s own tests already have.

## Phase 13: `commit_metadata.cpp`'s JSON reader now counts escapes correctly

`extractRawValue`'s and `extractStringArray`'s string-value parsing
found a closing quote by searching for the next `"` and bailing out if
the single character right before it was a backslash — on the theory
that a backslash immediately before a quote means that quote is
escaped (`\"`, part of the string's content, not the delimiter). That
theory breaks for a value ending in a literal backslash: `commit`,
`available`, and each entry of `dirty_files` are strings
`SnapshotWriter::jsonEscape()` wrote, and it escapes a literal `\` the
same way standard JSON does, by doubling it to `\\`. A dirty file path
ending in one literal backslash is written as `...\\"` — two
backslashes, then the real closing quote — and the old single-character
check saw that second backslash and wrongly concluded the quote right
after it was escaped too, sending the search past the string's actual
end and into whatever came next in the document (the next array entry,
or the next key entirely). Separately, neither function ever reversed
`jsonEscape()`'s escaping on the way out, so even a value whose closing
quote *was* found correctly would come back with stray backslashes
still embedded in front of every `"` or `\` it ever contained.

Added two helpers: `findClosingQuote()` counts the full run of
consecutive backslashes immediately before each candidate closing
quote rather than just the one before it — an odd count means the
quote is escaped (keep searching), an even count (including zero)
means it's the real delimiter — and `jsonUnescape()` reverses exactly
the two escapes `jsonEscape()` ever writes (`\"` and `\\`) so a
round-tripped value comes back exactly as it went in. Both
`extractRawValue`'s string branch and `extractStringArray`'s inner
loop now go through these instead of the old naive check.

Verified: added `DirtyFileEndingInLiteralBackslashDoesNotCorruptParsing`
(a `dirty_files` array with an entry ending in a literal backslash,
followed by a second ordinary entry) and
`DirtyFileWithEmbeddedQuoteIsUnescaped` (an entry containing a literal
`"`) to `tests/test_commit_metadata.cpp`. Temporarily reverting
`findClosingQuote()` to the old single-character check reproduced the
bug exactly as described — the backslash test failed with
`dirtyFiles` showing the parse having run straight through the array's
real end into the raw bytes of the next field — while the quote test
still passed (that one exercises `jsonUnescape()`, which the revert
didn't touch) and the rest of the suite was unaffected. Restored, full
suite (75 tests) green again.

## Phase 14: `changeScore`/`changedRegion` now actually reflect the change that triggered the commit

`CommitEvent::changeScore`'s own field comment has said "the changed-%
reading that triggered CHANGING" since the very first commit that
introduced it (Phase 3) — but `StateMachine::update()` never actually
read that value off the `Stable -> Changing` transition. It built the
`CommitEvent` out of whichever `changedPercent`/`changedRegion` were
passed to the *final*, stability-confirming tick instead — the one
where `now - stableSince_ >= stableDuration_` finally holds. That tick
is stable by definition, so its `changedPercent` is always at or below
`changeThresholdPercent_` — meaning every `change_score` this project
has ever written to a `metadata.json` understated the actual change
that happened, usually down near zero, regardless of whether the
desk's change was tiny or dramatic. README's own example metadata
(`"change_score": 42.5`) only makes sense under the comment's original
intent; the actual value in a fresh commit's own `metadata.json` would
never look like that.

The regression hid for two reasons. First, there was nothing to notice
it against: `change_score` has no consumer that validates it (`palim-
timeline` just prints whatever number is there), so a wrong-but-
plausible-looking small number never looked broken. Second, Phase 8
(changed-region localization) extended the same pattern to
`changedRegion` and its own journal entry even describes it as
deliberate — "the region from the exact tick whose stable-window wait
completes and triggers the commit, not an earlier or later one" — which
reads as a design choice, not as "matches changeScore's pre-existing
bug." But the same reasoning applies: a stable tick's own changed
pixels, when there are any, are incidental sensor noise around the
threshold, not the region of the actual physical change — so
`after_annotated.jpg`'s whole point (showing a human at a glance where
`palim` thinks the desk changed) was being undermined by the same gap,
silently, on every single annotated commit.

Fixed by capturing both values once, at the same `Stable -> Changing`
transition that already captures `beforeFrame_` (`triggerChangeScore_`/
`triggerChangedRegion_` in `state_machine.hpp`), and building the
eventual `CommitEvent` from those instead of the final tick's
parameters. Motion resuming mid-`WaitForStable` (back to `Changing`,
without passing back through `Stable`) doesn't re-capture them, for the
same reason it doesn't overwrite `beforeFrame_` either: both describe
the change that originally opened this commit cycle, not whichever
tick happens to eventually confirm it settled down.

Verified: `CommitsOnceStableDurationElapsesAfterChange` previously
asserted `changeScore == 0.0` (the stable tick's own reading) — updated
to assert the real trigger value, `20.0`.
`CommitEventReflectsARegionOnTheExactTriggeringTick` previously passed
its test region on the *final* tick and called that "the triggering
tick" (the bug's own framing); renamed to
`CommitEventReflectsTheRegionFromTheTriggeringTick` and rewritten to
pass the region on the actual `Stable -> Changing` tick instead, with
the final tick carrying none. Added
`ResumedMotionDoesNotOverwriteTheOriginalTrigger`, mirroring the
existing `beforeFrame_`-preservation coverage for both new fields
together. All three pass. Temporarily reverting `update()` to build
the `CommitEvent` from `changedPercent`/`changedRegion` directly (the
original bug) reproduced it exactly: those same three tests failed
with the predicted wrong values (`changeScore` reading `0` instead of
`20`, both region checks reading `nullopt`), while the rest of the
suite was unaffected. Restored, full suite (76 tests) green again.

## Phase 15: corrected `BlockingQueue`'s own stale comment about the commit queue

A documentation-only fix this time, found while re-reading every file
for a genuine change and turning up nothing in the code itself.
`BlockingQueue`'s class comment (`src/blocking_queue.hpp`, present
since the very commit that introduced both this class and `main.cpp`'s
three-thread pipeline) said passing capacity `0` for an unbounded queue
is "used for the commit queue, where items are rare and none should
ever be dropped." `main.cpp` has never actually done that: its commit
queue (`kCommitQueueCapacity`) has always been a generous but finite
`64`, not `0` — a real difference, since a capacity of `64` *can* still
drop an item under a sufficiently pathological stall (a storage thread
stuck long enough for 64 commits to queue up behind it), which capacity
`0` structurally cannot.

Reworded the comment to describe what `main.cpp` actually does for the
commit queue — a large finite capacity, generous enough to never
realistically fill, rather than the unbounded option — instead of
misdescribing it as the thing the queue's own `0`-capacity option is
for. The `0`-capacity mechanism itself was already correct and already
tested (`tests/test_blocking_queue.cpp`'s capacity-`0` cases); only the
comment's claim about where it's actually used was wrong.

Verified: comment-only change, so no new test — rebuilt clean and ran
the full suite (76 tests) to confirm nothing else was affected.

## Phase 16: `StateMachine`'s very first tick could crash the storage thread

A genuine crash this time, not a narrow preemption race: `StateMachine`
remembers the previous frame it was shown (`lastFrame_`) so that, when
a `Stable -> Changing` transition fires, `beforeFrame_` can be set to
"whatever the desk looked like just before this change started."
`lastFrame_` starts out as a default-constructed, empty `cv::Mat`, and
nothing stopped the *very first* call to `update()` — before
`lastFrame_` has ever been assigned a real frame — from reading as
`changing` and capturing that empty Mat as `beforeFrame_` anyway.
Every test in `tests/test_state_machine.cpp` happened to call `tick()`
with a non-changing percentage first (mirroring ordinary operation,
where the first couple of frames are rarely already wildly different),
so none of them ever exercised the one call where it actually matters.

This is concretely reachable, not theoretical: a camera's auto-
exposure or auto-white-balance can still be settling across its first
few real frames, producing a frame-to-frame difference large enough to
cross `changeThresholdPercent_` before anything has genuinely "changed"
on the desk — and if the desk already has something moving in frame
the moment `palim` starts, the first real comparison can exceed the
threshold outright. Either way, once that cycle eventually stabilizes
and commits, `SnapshotWriter::write()` calls `cv::imwrite()` on an
empty `before` Mat, which throws — uncaught inside the storage
thread's own lambda, so it takes the whole process down via
`std::terminate()`.

Fixed with one additional condition: `haveBaseline` (`!lastFrame_.empty()`),
checked alongside `changing` before allowing a `Stable -> Changing`
transition at all. The very first call, with no real baseline yet,
is now absorbed as pure initialization — `lastFrame_` gets set to a
real frame at the end of the function either way — and can't start a
commit cycle no matter how large its own `changedPercent` reads. Every
call from the second one onward behaves exactly as before.

Verified: added `FirstEverTickCannotStartAChangeCycleWithNoBaselineFrame`
(first tick already "changing," confirmed via the fixture's single
shared `cv::Mat` that a commit would otherwise carry an empty `before`)
to `tests/test_state_machine.cpp`. Before the fix, this test failed
exactly as predicted — a commit fired from that first tick's cycle.
Temporarily reverting the `haveBaseline &&` check reproduced the
failure again, isolated to this one test; the rest of the suite was
unaffected either way. Restored, full suite (77 tests) green again.

## Phase 17: `--max-commits` bounds disk usage instead of growing forever

Every genuinely similar tool — timelapse cameras, motion-triggered
security recorders, 3D-printer watch-and-log utilities — has some form
of retention policy, because the one thing they all have in common
with `palim` is running unattended, potentially for days or weeks, each
commit writing two JPEGs (plus an optional third, `after_annotated.jpg`)
to disk. `palim` had no such thing: `commits/` only ever grew, with
nothing to stop an unattended run from eventually filling the disk.
Phase 11 made restarting safe (resuming numbering instead of
overwriting); this is the complementary problem — making *staying up
indefinitely* safe too.

Added `SnapshotWriter`'s `maxCommits` constructor parameter (default
`0`, meaning unlimited — this project's exact behavior before this
phase) and a matching `--max-commits COUNT` CLI flag
(`Config::maxCommits`, validated the same way `--frame-history-capacity`
already is: `parseIntAtLeast(..., 1)`, since `0`'s meaning is reserved
for the default rather than something a user passes explicitly).
`write()` now calls a new `pruneOldCommits()` after every commit: if
more than `maxCommits` commit directories exist, it deletes the
oldest (lowest-numbered) ones — via `std::filesystem::remove_all()`,
so a pruned commit's `before.jpg`/`after.jpg`/`metadata.json` are
actually gone, not an orphaned empty directory — until back at the
cap. A no-op, as cheaply as a single size comparison, whenever the cap
isn't set or hasn't been reached yet.

`findNextAvailableId()`'s own directory scan (Phase 11) and this new
pruning both need the same thing — every numeric-named subdirectory,
sorted by ID — so that scan was factored out into a shared
`listCommitDirs()` returning `(id, path)` pairs ascending (oldest
first): `findNextAvailableId()` reads the last entry for the highest
ID, `pruneOldCommits()` deletes however many of the first entries are
over the cap. Lowering the cap against a directory that already has
more commits than the new limit (e.g. a backlog from an earlier,
unlimited run) isn't trimmed retroactively on construction — only the
*next* `write()` triggers `pruneOldCommits()`, which then deletes
however many it takes to reach the cap in that one pass, not one
write() at a time. Numbering itself is never affected by pruning:
`nextId_` only ever increments, so the ID sequence stays the true
count of commits ever written, regardless of how many of the earlier
ones have since been deleted.

Verified: added `DefaultMaxCommitsOfZeroNeverPrunes`,
`WritingPastMaxCommitsDeletesTheOldestFirst`,
`LoweringTheCapTrimsAnExistingBacklogOnTheNextWrite`,
`PruningActuallyRemovesTheDirectoryContents`, and
`PruningDoesNotResetTheIdSequence` to `tests/test_snapshot_writer.cpp`,
plus `ParseArgs` cases for `--max-commits`' override and its
non-positive rejection. Temporarily short-circuiting
`pruneOldCommits()` to always return early reproduced the predicted
failures exactly — all four pruning-dependent tests failed, while the
unlimited-default test and all four pre-existing (pre-Phase-17)
`SnapshotWriterTest` cases stayed green — confirming the new tests
actually exercise pruning rather than passing vacuously. Restored,
full suite (84 tests) green again.

## Phase 18: `git status --porcelain` parsing is now unit-tested against synthetic input

Not a bug, not a feature — a real gap in test coverage, found while
re-reading every file for something genuine. Phase 4's own `GitInfo`
tests (`tests/test_git_info.cpp`) only ever ran `captureGitInfo()`
against the real filesystem: once from inside this actual repo
(asserting only that `available` is true and the commit hash is 40
hex characters — never anything about `dirtyFiles`' actual content)
and once from `/tmp` (asserting the all-empty "not a repo" case). The
line-parsing logic that turns `git status --porcelain`'s raw text into
`dirtyFiles` — skip the 2-character status code and the space after
it, one entry per line — had no test exercising it with controlled
input at all. Whatever this repo's own working tree happened to look
like at test time was the only input it was ever checked against.

Pulled that parsing out of `captureGitInfo()`'s body into its own
function, `parseDirtyFiles(const std::string& porcelainOutput)`
(declared in `git_info.hpp`, so it's reachable from tests the same way
`ChangeDetector`/`StateMachine`/`commit_metadata`'s own pure logic
already is) — a plain string-in, `vector<string>`-out function with no
subprocess, no filesystem, and no real Git repository involved.
`captureGitInfo()` now just calls it on whatever `git status
--porcelain` actually returned.

Added `tests/test_git_info.cpp` cases covering: empty output; ordinary
modified/added/untracked lines (` M`, `A `, `??` — the same 2-character-
code-plus-space shape); a rename line (`R  old -> new`), confirming it
comes through as one combined `"old -> new"` string rather than being
split into two paths (documenting the current behavior precisely,
not claiming it's the only sensible one — splitting renames into two
entries is a separate, deliberate design decision for another day, not
something to silently change while just adding coverage); a trailing
`\r` being stripped; and lines too short to contain a path being
skipped rather than producing a bogus empty or truncated entry.

Verified: all five new tests pass against the real implementation.
Two independent, deliberately narrow breaks each reproduced exactly
one predicted failure and nothing else: removing the `rstrip()` call
(keeping the length guard) failed only `StripsATrailingCarriageReturn`;
separately replacing the length guard with an unconditional, bounds-safe
substring (so every line — including the too-short ones — produced an
entry) failed only `SkipsLinesTooShortToContainAPath`. Both reverted,
full suite (89 tests) green again.

## Phase 19: `palim-timeline`'s own output formatting is now unit-tested

The biggest remaining test-coverage gap, found the same way Phase 18's
was: `timeline_main.cpp` had no test file at all, for any of it.
Phase 6's own "Verified" paragraph describes generating a synthetic
`commits/` directory and checking `palim-timeline`'s output *by eye*
("confirmed `palim-timeline` both displays each commit's data correctly
and detects the between-commit setting changes accurately") — real
verification at the time, but never captured as a repeatable test.
Every formatting decision since (what `?` means for an unsupported
camera control, exactly which characters a hash gets truncated to,
that a file going from dirty back to clean is deliberately *not*
reported) existed only as prose in a comment, not as something a
future change could accidentally break without anyone noticing.

The obstacle was structural: `shortHash()`, `printOptionalIntChange()`,
`printGitChange()`, and `printCommit()` all lived in `timeline_main.cpp`,
printing straight to `std::cout` — and that file also defines `int
main()`, so nothing in it can be linked into `palim_tests` without a
duplicate-`main` clash.

Moved all four into a new `src/timeline_format.hpp`/`.cpp` (added to
`palim_lib`, the same static library every other testable piece of
logic already lives in), renamed to the `format*` verb to match their
new return-a-string shape (`formatShortHash`, `formatOptionalIntChange`,
`formatGitChange`, `formatCommit`), and converted from printing
directly to building an `std::ostringstream` and returning its `.str()`.
`timeline_main.cpp` now does nothing but call `listCommits()` and
`std::cout <<` each function's result in the same order as before — a
pure refactor, not a rewrite: verified by capturing `palim-timeline`'s
real output against a synthetic two-commit directory (differing
exposure, a moved Git commit, a newly-dirty file) both before and
after the change and diffing them — byte-for-byte identical.

Added `tests/test_timeline_format.cpp`: `formatShortHash` truncating
correctly, including hashes already short enough; `formatOptionalIntChange`
being empty when nothing changed and using `?` for a `std::nullopt`
side; `formatGitChange` being empty with no Git on either side or an
identical commit and dirty-file list, reporting a moved commit hash,
reporting a newly-dirty file, and — the one behavior worth pinning
down precisely — *not* reporting a file that went from dirty back to
clean, since this is deliberately a one-directional "what got worse"
diff, not a symmetric one; and `formatCommit` covering the region line,
optional camera controls appearing only when present, and the Git
summary line appearing only when available.

Verified: all 16 new tests pass. Temporarily changed `formatGitChange`'s
newly-dirty computation to `after.dirtyFiles` directly (as if every
file in the *after* list were newly dirty) and confirmed exactly the
two tests depending on that distinction —
`ReportsNewlyDirtyFiles` and `DoesNotReportFilesThatBecameClean` —
failed, while every other test (including the Git-availability and
identical-state cases) stayed green. Restored, full suite (105 tests)
green again, and `palim-timeline`'s real output re-confirmed
byte-for-byte identical to the pre-refactor baseline once more.

## Phase 20: `computeSharpness` gets its own direct tests

Another gap found the same way Phases 18 and 19's were: `frame_quality.cpp`
has exactly one function, `computeSharpness` — Laplacian variance, used
by both `SnapshotWriter` (records the number in `metadata.json`) and
`FrameHistory` (picks the sharpest of several candidate frames) — and it
had no test file of its own. `FrameHistoryTest` exercises it, but only
*relatively*: every candidate frame there has random noise added (even
the "sharpest" index), so those tests only ever check that one noisy
frame scores higher than another, never the function's own documented
contract in isolation ("variance = sharpness score", "higher means more
in-focus").

Added `tests/test_frame_quality.cpp`: a perfectly uniform frame (no
noise at all) scores exactly `0.0` — the one input where the expected
answer isn't "some number bigger/smaller than some other number" but a
precise value, since a constant image's Laplacian is zero everywhere;
this held at both ends of the shade range (`0` and `255`), not just one
arbitrary value. A frame with real edge content (a black/white split)
scores strictly above `0`. Blurring that same edge frame with
`cv::GaussianBlur` — softening the exact feature this score is meant to
detect — lowers its score below the unblurred original's.

Verified: temporarily changed the return value to the Laplacian's mean
magnitude instead of its variance (`std::abs(mean[0])` instead of
`stddev[0] * stddev[0]`) — still zero for a perfectly flat region (a
constant image's Laplacian mean is also zero, so the uniform-frame tests
stayed green, as predicted), but a sharp edge's positive and negative
Laplacian responses mostly cancel out in the mean, so both the
positive-sharpness and the blur-lowers-sharpness tests failed exactly as
expected, with nothing else affected. Restored, full suite (109 tests)
green again.

## Phase 21: `palim-timeline` listed commits out of order past #999

`SnapshotWriter::write()` names each commit directory with
`std::setw(3)` zero-padding ("001", "002", ...) — but `setw` only sets
a *minimum* field width; it doesn't truncate or widen the padding once
an ID genuinely needs more digits than that. "1000" is 4 characters,
not "1000" re-padded to stay ahead of "999". `commit_metadata.cpp`'s
`listCommits()` sorted those directory names with plain
`std::sort(dirs.begin(), dirs.end())` — lexicographic path comparison
— relying on a comment's own assumption ("zero-padded names ->
lexicographic == numeric") that only holds while every ID shares the
same width. Past 999 commits, it doesn't: `"1000" < "999"` as strings
(`'1' < '9'`), the opposite of their actual numeric order.

Concretely reachable, not a theoretical edge case: this is exactly the
"left running unattended" scenario `--max-commits` (Phase 17) exists
for. Without that flag set, commits accumulate without bound, and a
long enough run crosses the 999 boundary — at which point every commit
from #1000 onward would display *before* #998/#999 in
`palim-timeline`'s listing, scrambling the very timeline this tool
exists to produce.

Confirmed before fixing it: built a synthetic `commits/` directory with
`998`, `999`, `1000`, `1001` and called `listCommits()` directly — it
returned `1000, 1001, 998, 999`, not `998, 999, 1000, 1001`.

Added `parseCommitId()` (the same digit-only-name-to-int parsing
`SnapshotWriter`'s own `listCommitDirs()` already does, for the same
reason) and changed the sort to compare by parsed numeric ID when both
sides have one, falling back to path comparison only for whatever
doesn't parse (a stray non-numeric directory) so the sort stays a
strict ordering either way. This is correct no matter how many digits
a commit ID ever grows to, not just safe up to some larger but still
eventually-reachable padding width.

Verified: added `ReturnsCommitsInNumericOrderAcrossDifferentIdWidths`
(the same 998/999/1000/1001 case). Temporarily reverted the sort to
plain lexicographic path comparison — confirmed exactly this test
failed, reproducing the predicted `1000, 1001, 998, 999` order, while
the pre-existing same-width `ReturnsCommitsInNumericOrder` test (which
never exercises the width mismatch) stayed green. Restored, full suite
(111 tests) green again, and re-ran the real `palim-timeline` binary
against the same synthetic 998/999/1000/1001 directory: output now
lists `#998`, `#999`, `#1000`, `#1001` in that order.

## Phase 22: `--help`/`-h` instead of an "unrecognized argument" error

Found by checking `palim` against the exact gap `focus-monitor` (the
project this account also maintains) had just been found to have:
`parseArgs()` had no case for `--help`/`-h` at all, so it fell through
to the catch-all `throw std::invalid_argument("unrecognized argument:
--help")`, which `main()` reported as `Argument error: unrecognized
argument: --help` on stderr with exit code `1` — the single most
common thing a new user types, treated as a failure rather than the
always-available, non-error request every other command-line tool
treats it as.

Added `Config::helpRequested` (default `false`) and a scan for
`--help`/`-h` at the very start of `parseArgs()`, before any other
argument is even looked at — set and return immediately when found,
so `--help` wins regardless of what else is on the command line (an
otherwise-invalid flag like a bare `--width` with no value no longer
matters once `--help` is also present, in either order). `main()`
checks `config.helpRequested` right after `parseArgs()` returns, ahead
of its existing error-handling path, and prints the usage to stdout
with exit `0` instead of stderr with exit `1`. The usage string itself
moved into a small `printUsage()` so the error path and the help path
can never list a different set of flags from each other.

Verified: confirmed against the real binary first — `palim --help`,
`palim -h`, and `palim --width --help` (an otherwise-incomplete flag
alongside `--help`) all now print the usage and exit `0`, where the
first two previously printed an argument error and exited `1`. Added
`LongHelpFlagSetsHelpRequested`, `ShortHelpFlagSetsHelpRequested`, and
`HelpFlagTakesPriorityOverAnInvalidFlag`. Temporarily made the scan
recognize only `"--help"`, not `"-h"` — confirmed exactly
`ShortHelpFlagSetsHelpRequested` failed (nothing else), restored it,
confirmed the full suite (114 tests) passes again.

## Phase 23: a missing display crashed `palim` instead of exiting cleanly

Found checking `palim` against the same class of gap `focus-monitor`
(the project this account also maintains) had just turned up: its
`main.cpp` calls `cv::namedWindow()`/`cv::imshow()` for its own live
preview, and OpenCV's Qt/GTK highgui backend doesn't fail that call
with a catchable C++ exception when no display is reachable. Confirmed
directly (same OpenCV/Qt installation, same call): it aborts the whole
process via Qt's `qFatal`, which calls `abort()` -- a signal, not a
throw, so nothing in `main()` could ever have caught it.

Worse here than a bare crash would be on its own: `main()` already
does real cleanup work on shutdown (Phase 10's `ShutdownFlag`, joining
the capture/processing/storage threads so a commit never gets caught
mid-write) -- but `abort()` bypasses all of that, the same
"half-written commit" failure mode Phase 10 exists to prevent, just
reached through the one path (the main thread's own GUI loop) nothing
had guarded against it. Concretely reachable, not theoretical: a
systemd unit with no desktop session attached, or a plain SSH session
without `-X`, with a real camera plugged in (so the existing
`Camera::isOpened()` check doesn't stop it first) -- that combination
starts the camera and all three worker threads, streams real frames,
and only then crashes out from under them the instant the main thread
reaches `cv::namedWindow()`.

Added `src/display_availability.hpp`'s `displayAvailable()`, a pure
function over `DISPLAY`/`WAYLAND_DISPLAY`'s values (not read
internally, so the decision itself stays unit-testable without
touching the real environment) -- the exact same fix, independently
applied, as `focus-monitor`'s own `DisplayAvailable()`. `main()` checks
it right after the `--help` path (which still works with no display,
since it returns before this) and before `Camera` is ever constructed,
printing a clear error and returning `1` instead of touching the
camera or starting any thread.

Added `tests/test_display_availability.cpp` (5 cases, including that
an explicitly-empty `DISPLAY=""` counts as unset, same as the pointer
being null). Verified against the real binary: with
`DISPLAY`/`WAYLAND_DISPLAY` both unset, `palim` now prints the new
error and exits `1` instead of reaching the camera at all; `--help`
is unaffected (it returns before this check); setting `DISPLAY` falls
through to the existing camera-open failure exactly as before (no real
`/dev/video0` in this environment). Verified the new test actually
exercises the OR logic: temporarily dropped the `WAYLAND_DISPLAY` half
of the check, confirmed exactly `WaylandDisplayAloneIsAvailable` failed
(nothing else, including `BothSetIsAvailable`, which still has
`DISPLAY` set), restored it, confirmed the full suite (119 tests)
passes again.

## Phase 24: no CI at all

Found stepping back from individual bugs to ask what, structurally,
was still missing: `focus-monitor` (the project this account also
maintains) has had a GitHub Actions workflow building and running its
test suite on every push since early on. `palim` never did -- no
`.github/workflows/` directory existed at all. Every one of the 23
phases before this one landed with only this account's own local
`ctest` run as evidence, never anything that would catch a regression
introduced by a change this account *didn't* make, or verify that the
repository still builds cleanly from a fresh checkout rather than
whatever incrementally-updated `build/` directory happened to be
lying around locally.

Added `.github/workflows/build-and-test.yml`: on push or pull request,
installs the exact dependency line from this README's own Building
section (`libopencv-dev cmake build-essential linux-libc-dev
libgtest-dev`), then configures, builds, and runs `ctest
--output-on-failure` -- the same three commands this README already
tells a human contributor to run, now run automatically instead of
only on trust.

Verified: ran the exact same sequence locally against a from-scratch
checkout (`rm -rf build` first, so nothing from a prior local build
could paper over a real configure/build failure) -- OpenCV, GTest,
and V4L2 headers resolve correctly and the full suite (119 tests)
passes clean, the same outcome CI itself will see on its own fresh
runner (which, like this verification, has no camera -- exactly why
`Camera::grab()` against real hardware stays out of scope for both).

## Phase 25: `main()` always returned `0`, even when the camera disconnected

Found checking `palim` against its own README's framing of itself: a
tool meant to be "left running unattended" (the exact phrase Phase 17's
`--max-commits` exists to support), with a capture thread that already
detects the camera disconnecting mid-session and shuts everything down
cleanly for it. But `main()`'s own final `return 0;` ran no matter
*why* the shutdown happened -- Esc, `Ctrl-C`/`kill`, or the camera
falling off the bus all returned the identical exit code. A supervisor
(a systemd unit with `Restart=on-failure`, a watch script) had no way
to tell "the user stopped this on purpose" apart from "the camera
disconnected, this is worth restarting for" from the exit code alone --
exactly the distinction `focus-monitor`'s own
`kCameraDisconnectedExitCode` already makes, just never applied here,
even though palim's own multi-threaded capture loop already has a
clearer "the camera is gone" signal than focus-monitor's single-
threaded one does (`ConsecutiveFailureGuard::recordFailure()` returning
`true`).

Added a `kCameraDisconnectedExitCode` constant (`2`, matching
`focus-monitor`'s own) and a `std::atomic<bool> cameraDisconnected`
local to `main()`, captured by reference into the capture thread's
lambda alongside everything else it already captures by reference.
Set right next to the existing `ShutdownFlag::instance().request()`
call in the "giving up" branch -- same condition, same place, just
also recording *why* this time. `main()`'s final `return` now checks
it after all three threads have joined (itself a happens-before edge,
though the flag is still `std::atomic`, not a plain `bool`, for the
same reason `ShutdownFlag` is: making the cross-thread intent
unambiguous rather than relying on a guarantee that's easy to reason
past later) and returns `kCameraDisconnectedExitCode` instead of `0`
only when it fired.

Verified: confirmed the two paths this change could have broken are
unaffected -- `palim --help` still prints usage and exits `0`; a
bare `palim` with no display still prints the existing error and
exits `1` (both return before the camera is ever opened, let alone
before the new flag is ever touched). Full suite (119 tests)
unaffected, since this logic lives only in `main.cpp`, not
`palim_lib`. The actual camera-disconnected path itself can't be
exercised live in this headless container (no real camera to
disconnect) -- the same category of thing already acknowledged
elsewhere in this project as untestable here (`Camera::grab()`
against real hardware); verified by careful code review instead:
`ConsecutiveFailureGuard`'s own threshold logic and `ShutdownFlag`'s
cross-thread signaling are both already unit-tested in isolation, and
the new flag's capture-by-reference lifetime is sound because `main()`
never returns until after `captureThread.join()`, well past every
point the capture thread could still be writing to it.

## Explicitly deferred (not forgotten — see spec for full detail)

- Physical-side "what" something changed, beyond *where* it changed (object recognition/classification — see Phase 8 above for the "where" step already done) (spec section 4)
- "Possible cause" debugging suggestions (spec section 4)

## Phase 26: `ChangeDetector`'s own two knobs were never exposed as flags

Found rereading `Config`'s own doc comment fresh: "every field here was
previously a hardcoded constant or literal in `main.cpp`, even though
the classes that consume them (`Camera`, `StateMachine`,
`SnapshotWriter`) already accepted these as constructor arguments --
`main.cpp` just never exposed a way to set them without recompiling."
That comment's own list left out a fourth class matching exactly the
same description: `ChangeDetector`'s constructor has taken
`pixelDiffThreshold` (minimum per-pixel intensity difference to count
as "changed") and `blurKernelSize` (the Gaussian blur applied before
that comparison, to filter sensor noise) since Phase 1 -- but
`main.cpp`'s processing thread has always constructed it with
`palim::ChangeDetector detector;`, bare defaults, no way to retune
either one for a noisier camera or a dimmer room without recompiling.
Every other per-frame tuning knob this project has (`--threshold`,
`--stable-ms`, resolution) already went through exactly this
Config-and-flag treatment; these two never did.

Added `Config::pixelDiffThreshold` (default `25`) and
`Config::blurKernelSize` (default `21`), plus `--pixel-diff-threshold`
and `--blur-kernel-size` flags parsed the same way every other numeric
flag already is. `--pixel-diff-threshold` is validated to `[0, 254]`,
not just non-negative: an 8-bit `absdiff` can never exceed `255`, so a
threshold of `255` or above would make `cv::threshold`'s `src > thresh`
never hold, silently disabling change detection instead of failing
loudly at the CLI boundary the way an out-of-range value for every
other flag already does. `--blur-kernel-size` is validated to be a
positive odd integer -- `cv::GaussianBlur` requires exactly that (or a
kernel size of `0`, not applicable here since `ChangeDetector` always
passes sigma `0` too), so anything else would otherwise surface as an
uncaught `cv::Exception` assertion failure out of
`ChangeDetector::preprocess` the first time a frame is processed,
rather than a clear error before the camera is ever opened. The
processing thread now constructs `ChangeDetector` from both config
values instead of the bare default constructor.

Verified against the real binary: `palim --help` lists both new flags;
`palim --pixel-diff-threshold 255` and `palim --blur-kernel-size 10`
both print a clear argument error and exit `1`, instead of either
silently doing nothing (the first case) or crashing well past argument
parsing (the second, had it not been validated at all). Added
`OverridesPixelDiffThreshold`, `ZeroPixelDiffThresholdIsAccepted`,
`PixelDiffThresholdOutOfRangeThrows`, `OverridesBlurKernelSize`, and
`NonPositiveOrEvenBlurKernelSizeThrows`. Verified the odd-kernel-size
check is actually load-bearing, not just plausible-looking: temporarily
replaced it with `if (false)`, confirmed exactly
`NonPositiveOrEvenBlurKernelSizeThrows` failed (nothing else), restored
it, confirmed the full suite (124 tests) passes again.

## Phase 27: a commit that failed to write still reported `COMMIT saved`

Found reading `SnapshotWriter::write()` fresh: it returned `void`, and
every `cv::imwrite()`/`std::ofstream` call inside it went unchecked.
`cv::imwrite()` doesn't throw on an ordinary I/O failure (a full disk,
a permissions problem, a missing directory) -- it returns `false`
silently, the same shape of thing `AppendSessionSummary` in this
account's other project (`focus-monitor`) already exists to handle for
its own file write. Here, nothing checked that return value at all, so
a failed write and a successful one looked identical to every caller:
`main.cpp`'s storage thread printed `COMMIT saved` either way, `nextId_`
still advanced, and `pruneOldCommits()` still ran -- a commit could
silently vanish (no images, no metadata, on disk) while the terminal
output claimed otherwise, with no way for anyone watching the log to
tell. Concretely reachable the way this project is actually meant to
run (`README.md`'s own framing: "a tool that watches a desk ... left
running unattended"): the one scenario a long-running, unattended
capture tool is most exposed to over days or weeks is exactly "ran out
of disk" or "permissions changed under it."

Worse, `std::filesystem::create_directories()` -- called unconditionally
at the top of `write()`, before any `cv::imwrite()` -- doesn't share
that silent-`false` behavior: reproduced directly that it instead
*throws* `std::filesystem::filesystem_error` when the path it needs to
become a directory already exists as something else, e.g. a stray
regular file sitting at the exact `commits/NNN` path a future commit ID
needs. That exception had nothing catching it anywhere between
`write()` and the storage thread's own lambda in `main.cpp`, so it
would have propagated out and terminated the whole process mid-session
-- taking the still-running capture and processing threads' own
in-flight work down with it, over what should only ever have cost this
one commit.

Changed `SnapshotWriter::write()` to return `bool`: `true` only if
`before.jpg`, `after.jpg`, `after_annotated.jpg` (when a changed region
exists), and `metadata.json` all wrote successfully. Wrapped the whole
body in `try`/`catch (const std::exception&)` so a thrown
`filesystem_error` (or any other exception from this path) is caught,
reported once on `stderr` with the specific commit directory and
reason, and turned into a `false` return instead of crashing -- the
same best-effort philosophy this project already applies to
`Camera::getControl()` and `GitInfo`'s own git-subprocess failures,
just not yet applied to the one place actually writing the commit a
whole session exists to produce. Pulled the metadata-writing code out
into a new private `writeMetadata()` so its own `ofstream` could be
checked (`static_cast<bool>(meta)`) and folded into the same overall
`ok` the two `cv::imwrite()` calls already feed. `main.cpp`'s storage
thread now only prints `COMMIT saved` when `write()` returns `true`;
`write()` itself already warns on `stderr` with the specifics, so
there's nothing more for the caller to add on failure, and the storage
thread keeps running either way -- one bad commit no longer threatens
any of the others.

Added `WriteReturnsFalseInsteadOfCrashingWhenTheCommitDirectoryCannotBeCreated`:
blocks the next commit ID with a regular file (reproducing the
`create_directories` throw case directly, the same way the real bug was
first confirmed with a standalone repro program) and checks `write()`
returns `false` rather than crashing, that no half-written artifacts
land anywhere claiming to be that commit, and that the writer is still
usable for the next commit afterward. Verified this is genuinely
load-bearing: temporarily reverted the `try`/`catch` back to the
original unguarded code (keeping the `bool` return for compile parity)
and confirmed the test failed with an uncaught `filesystem_error`
propagating out of the test body -- exactly the crash this change
exists to prevent -- while every other `SnapshotWriterTest` case stayed
green. Restored the real fix, rebuilt, and confirmed the full suite
(125 tests) passes again.

## Phase 28: `palim-timeline` had no `--help` -- Phase 22 only ever reached `palim` itself

Found rereading `timeline_main.cpp` fresh against the same question
Phase 22 already asked of `palim`'s own `main.cpp`: this project ships
*two* executables built from user-facing argv (`palim` and
`palim-timeline`), and Phase 22's `--help`/`-h` fix only ever touched
the first. `timeline_main.cpp` had no argument parsing at all beyond
"`argv[1]`, if present, is the commits directory" -- so `palim-timeline
--help` silently treated `--help` as that directory and printed `No
commits found in "--help"`, not any actual help text. Confirmed
directly against the real binary before changing anything.

Added `TimelineArgs` (`helpRequested`, `commitsDir`, defaulting to
`"commits"` the same way `--output-dir` already does for `palim`
itself) and `parseTimelineArgs()` to `timeline_format.hpp`/`.cpp` --
the same file every other piece of `palim-timeline`-specific logic
already lives in, for the same reason its own top comment already
gives (`timeline_main.cpp` has `int main()`, so nothing in it links
into a test binary without a duplicate-symbol clash). `--help`/`-h` is
scanned for first, before the positional argument is even looked at --
the identical priority Phase 22 gave `palim`'s own `--help` -- and any
further positional arguments beyond the first stay silently ignored,
matching this project's pre-existing behavior (only `argv[1]` was ever
read). `timeline_main.cpp` now calls `parseTimelineArgs()` and checks
`helpRequested` before ever touching `listCommits()`, printing usage to
stdout with exit `0` via a small `printUsage()`, the same shape as
`palim`'s own help path.

Verified against the real binary: `palim-timeline --help` and
`palim-timeline -h` now print `Usage: palim-timeline [commits_dir]
[--help]` and exit `0`, where before they printed the wrong "no
commits found" message; a real commits directory argument is
unaffected. Added `DefaultsToCommitsDirWithNoArguments`,
`PositionalArgumentOverridesTheCommitsDir`,
`LongHelpFlagSetsHelpRequested`, `ShortHelpFlagSetsHelpRequested`,
`HelpFlagIsNotMistakenForACommitsDirectory`, and
`HelpFlagTakesPriorityOverAPositionalArgument` to
`tests/test_timeline_format.cpp`. Verified these are load-bearing:
temporarily replaced the `--help`/`-h` comparison with `if (false)`,
rebuilt, and confirmed exactly the four help-related tests failed
(`DefaultsToCommitsDirWithNoArguments` and
`PositionalArgumentOverridesTheCommitsDir` stayed green, since neither
exercises the help path) while the rest of the suite was unaffected;
restored the real check, rebuilt, and confirmed the full suite
(131 tests) passes again.

## Phase 29: `listCommits`'s own sort comparator wasn't a strict weak ordering

Found while reviewing `commit_metadata.cpp`'s `listCommits` fresh: the
comment above its `std::sort` call claimed falling back to plain path
comparison "keeps the sort a strict ordering" whenever either side of
a comparison lacked a parsed numeric ID -- but that's not true once a
non-numeric directory (a stray entry, exactly the kind this same
comment already anticipated: a backup directory, anything a human
created in `commits/`) sits alongside IDs that have crossed a
digit-width boundary (the exact scenario `ReturnsCommitsInNumericOrder
AcrossDifferentIdWidths`, added for Phase 21's `cdddd99`, already
establishes happens on a long-running session). With `"999"`,
`"1000"`, and a stray `"5_quarantine"`: the old comparator said
`"1000" < "5_quarantine"` and `"5_quarantine" < "999"` (both fall back
to raw path comparison, and `'1' < '5' < '9'`), which by transitivity
would require `"1000" < "999"` -- but the numeric branch, correctly,
says 1000 is *not* less than 999. That's a strict-weak-ordering
contract violation, `std::sort`'s own documented requirement for its
comparator, not just an unlucky-looking edge case.

Reproduced directly with a standalone repro before touching anything:
confirmed `comp(1000, 5_quarantine)` and `comp(5_quarantine, 999)` both
true while `comp(1000, 999)` is false under the old logic -- the exact
A<B, B<C, but not A<C shape a valid comparator must never produce.
Also checked whether this visibly misorders `listCommits`'s actual
output with the current `libstdc++`: across dozens of shuffled inputs
up to 2000+ entries, `std::sort`'s result still happened to satisfy
`std::is_sorted` under the same (broken) comparator every time --
undefined behavior that doesn't reliably manifest as visibly wrong
output isn't the same as safe, the same lesson the project's INT_MIN/
stack-alignment-class fixes in its sibling projects already established,
just encountered here instead of there.

Pulled the comparator out of `listCommits`'s own lambda into a named,
exported `commitDirectoryLessThan(a, b)` (declared in
`commit_metadata.hpp`, matching `parseTimelineArgs`/`BuildNotifySendCommand`-
style "pull the one part that actually needs checking into its own
function" precedent elsewhere in this account's projects) specifically
so its pairwise contract can be tested directly, independent of
whatever comparison pattern `std::sort` happens to use for a given
input size. Fixed by always ranking a directory with a parsed numeric
ID before one without, rather than only privileging the numeric
comparison when *both* sides have one: group membership (has an ID or
not) is now itself consistent and totally ordered, so there's no path
left for an A<B<C<A-style cycle between a numeric and a non-numeric
entry. Also corrected `listCommits`'s own header comment, which still
described the pre-Phase-21 "zero-padded, so lexicographic == numeric
order" behavior rather than the numeric-ID sort Phase 21 actually put
in place.

Added `CommitDirectoryLessThan.NumericIdSortsBeforeNonNumericEntry
EvenAcrossDigitWidths` (the direct, deterministic pairwise check --
this is the one that's actually load-bearing) and `ListCommits.NumericIds
SortBeforeAStrayNonNumericEntryEvenAcrossDigitWidths` (the end-to-end
companion, pinning down the real user-visible order). Verified the
first is genuinely load-bearing exactly the way this project always
does: temporarily reverted `commitDirectoryLessThan` to the old
fallback-to-path logic, rebuilt, and confirmed the pairwise test failed
on exactly the predicted assertion while the end-to-end `ListCommits`
test -- as the investigation above already found -- stayed green even
with the real bug present, confirming that test alone would *not* have
caught this; restored the fix, rebuilt, and confirmed the full suite
(133 tests) passes again.

## Phase 30: a failed buffer requeue was logged and ignored, not treated as a failure

Found reading `Camera::grab()` fresh. Its capture cycle is
`VIDIOC_DQBUF` (driver hands over a filled buffer) -> convert YUYV to
BGR (copying into a `cv::Mat` this code owns) -> `VIDIOC_QBUF` (hand
the now-empty buffer back to the driver so it can be filled again).
`VIDIOC_DQBUF` failing already returns `std::nullopt`, correctly
feeding `main.cpp`'s `ConsecutiveFailureGuard` the same way a
disconnected camera does. `VIDIOC_QBUF` failing -- the requeue step --
only ever logged the error and still returned the successfully
captured frame.

That's not a cosmetic difference between the two failure paths: once
`VIDIOC_QBUF` fails, that specific buffer is gone from the driver's
queue for good -- nothing later ever retries requeuing it, and
`grab()` has no path that would. Returning the frame anyway reports
success to `main.cpp`, which calls `recordSuccess()` on the exact same
`ConsecutiveFailureGuard` a real disconnect needs 30 consecutive
*failures* to trip -- so a requeue failure not only goes unreported,
it actively resets whatever failure count had been accumulating from
anything else. Repeated failures of this kind permanently shrink the
usable buffer pool (`requestBuffers()` asks for 4, but the driver can
grant as few as 2) with every one of them silently "succeeding." Once
every buffer has been lost this way, the next `VIDIOC_DQBUF` has
nothing left to dequeue and blocks forever -- a silent, unrecoverable
hang that `ConsecutiveFailureGuard` could never catch, since `grab()`
would never return again to update it either way.

Changed the `VIDIOC_QBUF` failure branch to return `std::nullopt`
instead of the already-captured `bgr`, discarding that one frame --
the same outcome `VIDIOC_DQBUF` failing already produces, and exactly
what feeds a requeue failure into the same consecutive-failure
counting a real disconnect relies on. A driver that keeps failing to
requeue is now caught and reported as a disconnect after enough
consecutive failures, the same way a truly unplugged camera already
is, instead of degrading silently toward an unexplained hang.

`Camera::grab()` against a real V4L2 device can't be exercised in this
headless container (no `/dev/video0`, as `tests/test_camera.cpp`'s own
comment already states) -- this environment has no way to make a real
`VIDIOC_QBUF` call fail on demand to add a direct regression test for
it, the same documented limitation this file's own `## Testing` story
already carries for every other `Camera::grab()` behavior. Verified by
code review instead: traced every call site between the old `return
bgr;` (now gated behind the new `return std::nullopt;`) and confirmed
`main.cpp`'s capture-thread lambda already treats any `nullopt` from
`grab()` identically regardless of *why* it happened (DQBUF failing or
QBUF failing) -- `recordFailure()`, then either retry after a short
delay or give up and report a disconnect once the threshold is hit --
so this change needed no new branch anywhere outside `Camera` itself.
Rebuilt and confirmed the full suite (133 tests) still passes
unaffected, as expected for a change confined entirely to a code path
this suite has never been able to exercise.

## Phase 31: the timeline's own "what changed?" diff silently skipped two camera settings

Phase 6's own description of `palim-timeline` promises it "calls out
any camera setting that changed (exposure, gain, white balance)"
between consecutive commits. `CommitMetadata` has carried
`exposureAuto`/`whiteBalanceAuto` (V4L2's own auto-exposure/auto-white-
balance mode controls, read via `VIDIOC_G_CTRL` and round-tripped
through `metadata.json` the same as every other camera setting) since
Phase 5 -- but `timeline_main.cpp`'s between-commit diff block only
ever called `formatOptionalIntChange()` for `exposureAbsolute`, `gain`,
and `whiteBalanceTemperature`. A camera switching from auto-exposure to
manual (or back) between two commits -- a genuinely meaningful,
deliberate-feeling change, arguably more so than the absolute exposure
value drifting on its own while still in auto mode -- was silently
never reported, even though the exact same diffing mechanism already
existed and was already wired up for the other three fields.

Added two more `formatOptionalIntChange()` calls in `timeline_main.cpp`
-- `exposure_auto` and `white_balance_auto` -- right alongside the
existing three, using the exact same function with no changes needed
to `timeline_format.hpp/.cpp` itself: `formatOptionalIntChange` was
already fully generic over any `std::optional<int>` pair, this was
purely a case of two fields nobody had ever wired into the call site
that uses it.

`timeline_main.cpp` has `int main()`, so nothing in it links into the
test binary (the same reason `timeline_format.cpp` was split out of it
in the first place) -- verified instead the same way Phase 6's own
"Verified" paragraph did, against the real binary: built a synthetic
two-commit `commits/` directory by hand with `exposure_auto`/
`white_balance_auto` flipping from `1` to `0` between them, confirmed
the unmodified binary printed an empty `|` -> `v` block with the change
silently missing, then rebuilt with the fix and confirmed it now
prints `exposure_auto: 1 -> 0` and `white_balance_auto: 1 -> 0`.
Confirmed the full suite (133 tests) is unaffected either way, as
expected for a change confined to `timeline_main.cpp`'s own wiring.

## Phase 32: dirty-file paths with a quote or backslash were recorded garbled

`parseDirtyFiles` takes each `git status --porcelain` line, skips its
2-character status code and the space after it, and keeps the rest as
the dirty file's path -- reasonable, since an ordinary path is exactly
that substring. But `git status --porcelain` doesn't emit a path
verbatim once it contains a character core considers "unusual": a
literal double quote or backslash, a control character, or (since
`core.quotePath` defaults to true) any non-ASCII byte. Instead it wraps
the *entire* path in double quotes and C-escapes every such byte
inside it. Confirmed directly against a real repository, not assumed:
a file named `weird"quote.txt` shows up in porcelain output as the
18-character literal `"weird\"quote.txt"`, and a file named
`back\slash.txt` as `"back\\slash.txt"` -- `parseDirtyFiles` was taking
that literal quoted-and-escaped text as the path, rather than the real
15- and 14-character filenames. Every consumer downstream --
`metadata.json`'s `dirty_files` array, `palim-timeline`'s "newly dirty
files" diff -- inherited the same garbled text, for any dirty file
whose name happened to be unusual enough to trigger this.

Added `unquoteGitPath(path)`: returns `path` unchanged unless it's
quoted over its *entire* length (the common case -- an ordinary
filename never gets this treatment at all), and otherwise reverses
core's own escaping -- `\"`, `\\`, the usual single-letter C escapes
(`\n`, `\t`, ...), and `\NNN` three-digit octal escapes for a raw
non-ASCII byte. Exported from `git_info.hpp` (not kept file-local, the
way `rstrip`/`runCommand` are) specifically so this escaping logic --
the one part of parsing a dirty-file line that can silently mangle a
real filename, not just mis-split a line -- is directly testable on
its own, independent of whatever a given porcelain line's shape
happens to be. Wired into `parseDirtyFiles` around the existing
`rstrip(line.substr(3))` call. Deliberately left a rename line's
`"<old> -> <new>"` combined string (see that function's own comment)
unresolved when only one side is quoted -- unquoting half of a
still-combined string would mean guessing which half changed, not
something this fix tries to solve.

Verified the real quoting/escaping shape directly against a real git
repository before writing anything: created files named
`weird"quote.txt` and `back\slash.txt`, ran `git status --porcelain`,
and confirmed byte-for-byte what came back (`cat -A`) before using that
exact text as the test fixtures below, rather than guessing at git's
escaping format. Added `ParseDirtyFiles.UnquotesAPathContainingADouble
Quote`/`UnquotesAPathContainingABackslash` (the end-to-end case, using
that captured real output), `ParseDirtyFiles.LeavesAnUnquotedPathAlone`
(the common case must stay untouched), and four direct
`UnquoteGitPath.*` tests covering the unquoted-passthrough case, both
escape kinds together, a genuine octal byte escape (`\303\251`, UTF-8
for é), and the "quoted at only one end" rename case staying
unresolved on purpose. Verified the fix is actually load-bearing:
reverted `parseDirtyFiles` to call `rstrip(line.substr(3))` directly
again (skipping the new unquoting call), rebuilt, and confirmed exactly
the two end-to-end tests failed with the predicted garbled output while
all four direct `UnquoteGitPath` tests -- which exercise the function
itself, not its wiring -- stayed green, confirming those two were the
only ones actually testing the regression this fix closes. Restored
the fix, rebuilt, and confirmed the full suite (140 tests) passes
again.

## Phase 33: no compiler warnings enabled at all, and what enabling them found

Unlike this account's other two from-scratch projects -- os-practice's
Makefile has carried `-Wall -Wextra` since its very first commit;
focus-monitor's CMakeLists.txt gained the same, then `-Werror`, then
`-Wshadow -Wpedantic`, across several days once the gap was noticed --
`palim`'s CMakeLists.txt never turned on any compiler warnings at all.
Added `add_compile_options(-Wall -Wextra -Wshadow -Wpedantic -Werror)`
globally, before any `add_library`/`add_executable`, so `palim_lib`,
both real executables, and the test binary all get it, not just one
target. `target_include_directories(palim_lib PUBLIC ...)` previously
mixed this project's own `src/` directory with `${OpenCV_INCLUDE_DIRS}`
in one call -- split into two, with OpenCV's own include directories
now passed with the `SYSTEM` keyword, matching focus-monitor's own
precedent: `-Werror` means any warning now fails the build, including
one originating inside a header this project doesn't own, and CI's own
build step installs whatever `libopencv-dev` the runner's current
package index has rather than a version pinned anywhere in this repo.
`SYSTEM` suppresses warnings from inside OpenCV's own headers
regardless of these flags while leaving all of them fully enforced
against this project's own code (confirmed directly in the generated
`flags.make`: `-isystem /usr/include/opencv4`, not `-I`).

Unlike focus-monitor's own history (where the codebase was already
clean when the flags were added), enabling these on `palim` found two
real things, both fixed in this same change rather than left as
follow-up work:

**`FrameHistory`'s own internal storage silently carried a dead field.**
`FrameHistory::push()` built its ring-buffer entries as
`FrameSample{timestamp, frame.clone()}` -- but `FrameSample` (defined
right above it, and also used as the capture-to-processing queue's own
message type in `main.cpp`) has *three* fields: `timestamp`, `frame`,
and `settings`. The third was always left default-constructed inside
`FrameHistory`'s buffer, and nothing anywhere ever read a buffered
frame's `settings` back out -- `bestFrameInRange()` only ever returns
`std::optional<cv::Mat>`, never the settings alongside it.
`-Wmissing-field-initializers` (part of `-Wextra`) flagged this as a
real aggregate-initialization call missing a member, not a style nit:
reusing a type built for a different role (carrying camera settings
from the capture thread to the eventual commit) inside a role that
never needed that field meant every buffered frame was copying a
`CameraSettings` (five `std::optional<int>`s) for no reason, and -- had
anyone ever actually started reading `.settings` off a buffered frame
later, expecting it to reflect *that* frame's own capture-time
settings -- they'd have silently gotten default-constructed nulls
instead. Fixed by giving `FrameHistory` its own private nested
`BufferedFrame` struct (`timestamp` + `frame` only) instead of reusing
`FrameSample`, and switching `RingBuffer<FrameSample> buffer_` to
`RingBuffer<BufferedFrame> buffer_` accordingly. `FrameSample` itself
is untouched -- `main.cpp`'s own use of it (where `settings` is
genuinely meaningful) didn't need to change at all.

**Three GTest range-for loops bound a reference to a per-iteration
temporary.** `tests/test_commit_metadata.cpp` had
`for (const std::string& id : {"003", "001", "002"})` (and two more
like it) -- the braced list is `std::initializer_list<const char*>`,
so binding a `const std::string&` to each element implicitly
constructs a temporary `std::string` per iteration.
`-Wrange-loop-construct` (part of `-Wextra`) flags this: while the
temporary's lifetime is correctly extended to match the reference's
scope here (not a dangling-reference bug in this specific case), it's
exactly the kind of implicit-conversion-inside-a-range-for pattern
that *can* dangle under slightly different code shapes, and GCC's own
suggested fix -- binding by value instead -- is strictly clearer about
what's actually happening. Changed all three loop variables from
`const std::string&` to `const std::string`.

Verified the whole codebase (`palim_lib`, `palim`, `palim-timeline`,
`palim_tests`) builds clean from scratch under the new flags, and that
the `FrameHistory` fix is genuinely load-bearing: temporarily reverted
`frame_history.hpp`/`.cpp` back to reusing `FrameSample` (restoring the
exact original missing-field-initializer call), rebuilt, and confirmed
the identical "`missing initializer for member
'palim::FrameSample::settings'`" error reappeared in exactly that one
file. Restored the fix, rebuilt, and confirmed the full suite (140
tests) passes again.

## Phase 34: formatCommit() never printed auto-exposure/auto-white-balance

Phase 5 added `exposureAuto`/`whiteBalanceAuto` (V4L2's own
auto-exposure/auto-white-balance mode controls) to `CommitMetadata`,
captured and round-tripped through `metadata.json` identically to
`exposureAbsolute`/`gain`/`whiteBalanceTemperature`. Phase 31 (Nov 24)
fixed `timeline_main.cpp`'s between-commit diff block to actually call
`formatOptionalIntChange()` for both of them -- but never audited the
*other* place a commit's camera settings get printed:
`formatCommit()`'s own per-commit summary line, which already prints
`exposureAbsolute`/`gain`/`whiteBalanceTemperature` "only when present"
(the exact shape `FormatCommit.IncludesOptionalCameraControlsOnlyWhen
Present` already tests for those three) but never printed
`exposureAuto`/`whiteBalanceAuto` at all. README's own description of
`palim-timeline` promises it prints "camera settings" per commit, not
just the three that happened to get wired up first -- the same root
cause as Phase 31, just a different call site this time, and one
Phase 31's own fix didn't touch.

Added `exposure_auto=`/`white_balance_auto=` to `formatCommit()`,
following the same "only when present" pattern as the other three
fields, placed next to the field each one modifies (`exposure_auto`
before `exposure`, `white_balance_auto` before `wb`) and using the
exact same label text `timeline_main.cpp`'s diff block already uses
for the same two fields, so a reader sees consistent naming between
the per-commit summary and the between-commit diff.

Verified against the real `palim-timeline` binary: a synthetic
`commits/001/metadata.json` with `exposure_auto: 1` and
`white_balance_auto: 0` now prints `exposure_auto=1` and
`white_balance_auto=0` in the commit's own `camera:` line, where
before this fix neither appeared at all. Extended
`FormatCommit.IncludesOptionalCameraControlsOnlyWhenPresent` to also
confirm `exposure_auto=`/`white_balance_auto=` stay absent when unset
(matching its own existing checks for `wb=`), and added
`FormatCommit.IncludesAutoExposureAndAutoWhiteBalanceWhenPresent` for
the positive case. Verified the new test is genuinely load-bearing:
temporarily reverted the two new `if` blocks in `formatCommit()`,
rebuilt, and confirmed exactly that one new test failed (both of its
assertions) while the other five `FormatCommit` tests, including the
extended "only when present" one, stayed green. Restored the fix,
rebuilt, and confirmed the full suite (141 tests) passes again.

## Phase 35: the timeline diff never reported a resolution change either

`formatCommit()` has always shown camera resolution as part of its
own `"camera: WxH"` line, right before the optional exposure/gain/
white-balance fields Phase 34 just finished auditing -- but
`timeline_main.cpp`'s between-commit diff block, which calls out every
other camera setting that changed (`exposure_auto`, `exposure`,
`gain`, `white_balance_auto`, `white_balance`), never compared
`width`/`height` between consecutive commits at all. The same root
cause as Phase 31 and Phase 34 -- README's own description of
`palim-timeline` promises it calls out "any camera setting that
changed," not just whichever ones happened to get wired into the diff
first -- just the third call site this account has now found it
missing from, and this time concretely reachable in a way the account
had to verify, not just assume: restarting `palim` against an existing
`commits/` directory with different `--width`/`--height` resumes
numbering (Phase 11) rather than starting a fresh experiment, so two
commits from different invocations of the very same physical
experiment can genuinely carry different resolutions, with nothing
ever calling that out.

Couldn't reuse `formatOptionalIntChange()` directly, unlike the other
five fields it already covers: `width`/`height` are plain `int`s in
`CommitMetadata`, never `std::optional` -- a capture resolution is
always known, never "this control isn't supported." Added a new
`formatResolutionChange(before, after)`, reporting both dimensions as
one combined `"resolution: WxH -> WxH"` line (matching how
`formatCommit()`'s own `"camera: WxH"` line already shows them
together) rather than two separate width/height lines, and wired it
into `timeline_main.cpp`'s diff block first, ahead of the
`exposure_auto` line, matching `formatCommit()`'s own field order.

Verified against the real `palim-timeline` binary: a synthetic
two-commit `commits/` directory with `width`/`height` changing from
`1280x720` to `640x480` between them now prints `resolution: 1280x720
-> 640x480` in the diff block, where before this fix the change was
silently absent. Added `FormatResolutionChange.EmptyWhenNeitherDimen
sionChanged`, `ReportsAChangeInEitherDimension`, and
`ReportsAChangeInOnlyOneDimension` (confirming a change in just one of
the two dimensions is still reported as a combined line, not silently
dropped for not changing *both*). Verified the new tests are
genuinely load-bearing: temporarily replaced
`formatResolutionChange`'s own equality check with `if (true)`,
rebuilt, and confirmed exactly the two change-reporting tests failed
(predicting empty output) while the "nothing changed" test, which
expects empty output anyway, stayed green. Restored the fix, rebuilt,
and confirmed the full suite (144 tests) passes again.

## Phase 36: `ChangeDetector::compare()` duplicated `compareWithRegion()` instead of being built from it

`ChangeResult`'s own doc comment in `change_detector.hpp` already
claimed `changedPercent` is "the same changed-% `compare()` reports" --
but the two methods computed that percentage from two entirely
separate copies of the same `changedMask()`/`countNonZero()`/divide-
by-total-pixels logic, independently. The comment's claim held only
because nobody had touched either copy since `compareWithRegion()` was
added; nothing enforced it. `compare()` isn't even reached from
`main.cpp` today -- only `compareWithRegion()` is called there (see
its call site in the capture loop) -- so the duplicate copy was kept
alive solely by its own three unit tests, pure drift risk with no
offsetting benefit: not even a hot-path optimization, since
`compareWithRegion()`'s extra `boundingRect()` call only runs when
`changedPixels > 0`.

Redefined `compare()` as `return compareWithRegion(prevFrame,
currFrame).changedPercent;`, removing its own copy of the mask/percent
computation entirely. The relationship the header comment already
asserted is now true by construction rather than by two call sites
happening to agree.

Verified behavior is unchanged: the full suite (144 tests, including
`ChangeDetectorRegion.ReportsTheSamePercentAsCompare`, which already
existed to check exactly this relationship) passes identically before
and after. Verified the new definition is genuinely wired up, not a
no-op: temporarily changed it to `return compareWithRegion(prevFrame,
currFrame).changedPercent + 1.0;`, rebuilt, and confirmed exactly the
three tests that depend on `compare()`'s own correctness failed
(`ChangeDetector.IdenticalFramesReadZero`, `ChangeDetector.SubThreshold
NoiseReadsZero`, and `ChangeDetectorRegion.ReportsTheSamePercentAsCompare`)
while the other three (which don't call `compare()`, or whose assertion
range tolerates +1.0) stayed green. Restored the fix, rebuilt, and
confirmed the full suite passes again.

## Phase 37: `FrameHistory::push()`'s `.clone()` outlived the reason it existed

The "Note on `.clone()`" above dates from Phase 1.5, before `Camera`
existed in its current form: `FrameHistory::push()` deep-copies every
frame it buffers (up to `--frame-history-capacity` of them, several
seconds' worth) because `cv::VideoCapture` backends can reuse an
internal scratch buffer across `read()` calls, and a frame held past
the next `grab()` needed its own memory rather than another reference
to that same buffer. The note itself already quantified the resulting
cost (~2.7MB per 1280×720 BGR frame, ~250MB for a 90-frame history) and
flagged it as "a deliberate correctness-over-memory tradeoff ... worth
revisiting if it matters in practice."

The precondition for that tradeoff stopped holding two phases later and
nobody went back to revisit it: Phase 2 replaced `cv::VideoCapture`
with raw V4L2 `open`/`ioctl`/`mmap` capture, whose `grab()` already
converts the driver's buffer into a brand-new `cv::Mat` it allocates
itself (`cv::cvtColor`'s own output allocation) before handing the
driver's buffer back via `VIDIOC_QBUF` -- confirmed directly in
`camera.cpp`, not just inferred from its header comment. Every `grab()`
call therefore returns a uniquely-owned buffer; there is no backend
scratch buffer left to alias. Traced every consumer of a captured frame
to confirm nothing else in the pipeline could still make `.clone()`
necessary for a different reason: `ChangeDetector::compareWithRegion()`
takes its frames `const&` and only reads them, `StateMachine` already
holds `lastFrame_`/`beforeFrame_` as plain shallow copies (no `.clone()`
of its own) for an unbounded time without issue, `BlockingQueue` moves
items rather than recycling storage, and `main.cpp`'s own `prevFrame`
likewise holds a bare shallow copy across loop iterations. `.clone()`
was defending against a scenario that can no longer occur, at a real,
already-measured memory cost.

Removed the `.clone()`; `push()` now moves its by-value `frame`
parameter straight into the buffered entry, the same bare-shallow-copy
style every other long-lived frame reference in this pipeline already
uses.

Added a new test, `FrameHistoryClonelessPushTest.PushedFrameSharesTheOriginalBuffer`,
pinning down the actual invariant this change relies on: the `cv::Mat`
`bestFrameInRange()` hands back now points at the exact same pixel
buffer (`.data`) as the one originally passed to `push()`, not a copy
of it -- the thing a reintroduced `.clone()` (or any future change that
needs one again) would immediately break.

**Verified**: the full suite (145 tests, the three pre-existing
`FrameHistoryTest` cases plus the new one) passes after the change.
Confirmed the new test is genuinely load-bearing, not a tautology:
temporarily restored the old `frame.clone()` call, rebuilt, and
confirmed exactly the new test failed (`best->data` and `original.data`
reported as two different addresses) while the three pre-existing
`FrameHistoryTest` cases -- which never depended on `push()`'s internal
copying behavior, since they already `.clone()` their own `candidates`
at the test level -- stayed green. Restored the fix, rebuilt, and
confirmed the full suite (145 tests) passes again.

## Phase 38: README's own exit-code list contradicted itself over argument errors

Rereading README.md's "Exit codes" section fresh against `main.cpp`
turned up a self-contradiction sitting two bullets apart in the same
list: the `0` bullet read "a normal exit -- Esc, `Ctrl-C`/`kill`,
`--help`, or an argument error all intentional," while the very next
bullet, for `1`, read "a startup error (bad arguments, no display
available, the camera failing to open)." Both bullets claimed an
argument error as their own. `main.cpp`'s actual `catch
(std::invalid_argument&)` block settles it: `return 1;`, not `0`.
Confirmed directly against the real binary too (`./palim
--nonexistent-flag` prints `Argument error: ...` and exits `1`), not
just read off the source. `docs/ARCHITECTURE.md` already had this right in every place it
mentions the same behavior (Phase 22's own write-up: "previously
printed an argument error and exited `1`"; Phase 26's: "print a clear
argument error and exit `1`") -- this was a README-only slip, most
likely from the `0` bullet listing `--help` and reflexively picking up
its argument-error neighbor along with it, rather than copying from
the code.

Removed "or an argument error" from the `0` bullet; the `1` bullet
already correctly covers it, so nothing else needed to change.

**Verified**: reread both bullets together -- no longer contradict
each other or `main.cpp`'s actual `return` statements. `grep -rn
"argument error" README.md docs/ARCHITECTURE.md` now shows every
remaining mention agreeing it's exit `1`. No code changed, so no
rebuild or test run was needed; the full suite (145 tests) was already
confirmed green earlier this same session before this doc-only fix.

## Phase 39: the capture thread's camera-disconnect threshold was never exposed as a flag

Found rereading `main.cpp`'s capture thread fresh, the same class of
gap Phase 26 found for `ChangeDetector`'s two knobs:
`kMaxConsecutiveGrabFailures` (how many consecutive failed
`Camera::grab()` calls, each retried after a short delay, the capture
thread tolerates before giving up and treating the camera as
disconnected rather than a transient blip -- see
`ConsecutiveFailureGuard`'s own comment) was still a bare `constexpr
int` in `main.cpp`, not a `Config` field, even though every other
constant with the exact same "right value depends on the environment"
justification (`--pixel-diff-threshold`/`--blur-kernel-size`'s own
sensor-noise tuning, resolution, the change threshold) already went
through the `Config`-and-flag treatment. A camera on a slower or
shared USB bus genuinely may need more tolerance for transient grab
failures than one on a dedicated host controller, and there was no way
to adjust it without recompiling.

Added `Config::maxConsecutiveGrabFailures` (default `30`, matching the
removed constant) and a `--max-consecutive-grab-failures` flag, parsed
with the same `parseIntAtLeast(arg, value, 1)` helper
`--frame-history-capacity`/`--max-commits` already use -- a
non-positive value would mean `ConsecutiveFailureGuard::recordFailure()`
either never fires or fires on literally the first failure, neither of
which is a sane "give the camera a few retries" threshold. The capture
thread now constructs `ConsecutiveFailureGuard` from
`config.maxConsecutiveGrabFailures` instead of the removed constant,
and its own "giving up" log line reports the configured value instead
of the old hardcoded one.

**Verified**: full suite green before (145 tests, unchanged since
Phase 38's doc-only change) and after. Added `OverridesMaxConsecutiveGrabFailures`
and `NonPositiveMaxConsecutiveGrabFailuresThrows`, and extended
`DefaultsWhenNoArgsGiven`/`AllFlagsTogether` to cover the new field.
Confirmed load-bearing two ways: reverted the default back to a
different hardcoded value (`99`) and got exactly
`DefaultsWhenNoArgsGiven` failing; separately, left the parsed value
unassigned in `parseArgs` and got exactly
`OverridesMaxConsecutiveGrabFailures`/`AllFlagsTogether` failing. Both
restored, full suite (147 tests) green again.

## Phase 40: no actual systemd unit backed the exit-code design's own rationale

Found rereading README.md's "Exit codes" section fresh: it names a
systemd unit with `Restart=on-failure`+`SuccessExitStatus=1` as the
reason exit codes `0`/`1`/`2` are split the way they are (`0`/`1` both
count as a non-retried stop, only `2` -- the camera actually
disconnecting mid-session -- gets retried), and `displayAvailable()`'s
own comment (main.cpp) independently describes the same "user session
unit, not a system one" deployment. Despite the design explicitly
anticipating this, nothing in the repo ever provided the packaging
artifact itself -- every user wanting this had to write their own unit
file from scratch, with no example to start from. focus-monitor (this
account's sibling project, built around the exact same
`Restart=on-failure`+`SuccessExitStatus=1` reasoning) already ships
`packaging/systemd/focus-monitor.service`; palim never got the
equivalent.

Added `packaging/systemd/palim.service`, mirroring focus-monitor's own
unit closely: a user unit (`~/.config/systemd/user/`, via
`After=graphical-session.target`) rather than a system one, so it
inherits the login session's own `DISPLAY`/`WAYLAND_DISPLAY` instead
of running with neither set -- exactly the condition `palim` already
exits `1` for on its own. `WorkingDirectory=%h/palim` matters here for
a reason specific to this project, not just copied from
focus-monitor's: `--output-dir` defaults to the *relative* path
`"commits"` (`Config::outputDir`), so launching from systemd's own
default working directory instead of this checkout would scatter
`commits/NNN/` somewhere unexpected rather than failing loudly.
`Restart=on-failure`/`RestartSec=5`/`SuccessExitStatus=1` carry over
unchanged, since palim's own exit-code semantics (`0`/`1` both
"success", only `2` retried) are identical to focus-monitor's.

Documented in README.md: a new "Running under systemd (optional)"
subsection (mirroring focus-monitor's own) right after the exit-codes
list it refers back to, plus a Roadmap checklist bullet.

**Verified**: `systemd-analyze verify packaging/systemd/palim.service`
in this container initially reported only that `%h/palim/build/palim`
doesn't exist here (`%h` expands to `/root` in this sandbox, not this
checkout's actual `/home/user/palim`) -- confirmed this is purely an
environment artifact, not a syntax problem, by running the exact same
command against focus-monitor's own already-accepted unit file and
getting the identical class of complaint (same missing-binary message,
different path). Creating a stub executable at the expected path made
`systemd-analyze verify` pass cleanly (exit `0`), confirming the unit
file's syntax and semantics are sound. No code changed, so no
rebuild or test run was needed beyond this; the full suite (147 tests)
was already confirmed green earlier this same session before this
doc/packaging-only change.

## Phase 41: neither binary could report what it even was

A gap in the same family as Phase 40's missing systemd unit: both
`config.hpp`'s own `parseArgs` doc comment and `timeline_format.hpp`'s
`parseTimelineArgs` already enumerate every flag either binary accepts,
and `--help`/`-h` has existed on both since Phase 22/28 -- but neither
could answer "what version of this am I running," short of reading the
source. focus-monitor (this account's sibling project) closed the
identical gap for itself the same way this phase does here: not an
invented semantic version this project has no established practice of
bumping (no `CHANGELOG`, no release tags -- a hand-maintained number
would just go stale unnoticed the first time someone forgot to bump
it), but the exact commit each binary was actually built from, which
is what anyone running this via Phase 40's own systemd unit and
debugging a problem actually wants to know.

Added `--version`/`-v` to both `palim` (`Config::versionRequested`,
`parseArgs`) and `palim-timeline` (`TimelineArgs::versionRequested`,
`parseTimelineArgs`), each checked in its own pass right after
`--help`'s own loop -- same immediate, always-available short-circuit
treatment `--help` already gets on both binaries, with `--help` kept
strictly ahead of `--version` if somehow both are passed together
(asking "what does this program do" sits a step above asking "which
version is this"). `CMakeLists.txt` resolves `git rev-parse --short
HEAD` once at configure time into `PALIM_GIT_COMMIT`, set `PUBLIC` on
`palim_lib` so both executables (and the test binary, harmlessly) pick
it up through linking against it rather than defining it twice; falls
back to `"unknown"` if git isn't on `PATH` or this checkout isn't
actually a git repository, the same tradeoff focus-monitor's own
`--version` already accepted. Each binary also carries its own
`#ifndef PALIM_GIT_COMMIT` fallback, for a build of that one file
outside this project's own `CMakeLists.txt` entirely.

**Verified**: a from-scratch `cmake` configure + build (not just an
incremental one) confirmed `./palim --version`/`-v` and `./palim-timeline
--version`/`-v` each print `<binary-name> <actual-HEAD-short-hash>`
(cross-checked directly against `git rev-parse --short HEAD`) and exit
`0`, and that `--help`/`--version` passed together in either order
still prints usage on both binaries. Added
`LongVersionFlagSetsVersionRequested`/`ShortVersionFlagSetsVersionRequested`/
`VersionFlagTakesPriorityOverAnInvalidFlag`/`HelpFlagTakesPriorityOverVersionFlag`
to `test_config.cpp`, and the matching four (plus
`VersionFlagIsNotMistakenForACommitsDirectory`,
`VersionFlagTakesPriorityOverAPositionalArgument`) to
`test_timeline_format.cpp` -- 147 -> 156 tests. Confirmed both new
priority tests are load-bearing: swapped the `--help`/`--version`
check order in both `parseArgs` and `parseTimelineArgs` and got exactly
`ParseArgs.HelpFlagTakesPriorityOverVersionFlag` and
`ParseTimelineArgs.HelpFlagTakesPriorityOverVersionFlag` failing,
nothing else; restored both and reconfirmed the full suite (156 tests)
green.

## Phase 42: `--dry-run`, so tuning detection doesn't fill disk with real commits

Every detection knob this project has (`--threshold`,
`--pixel-diff-threshold`, `--blur-kernel-size`) exists because the
right value depends on the actual camera and room -- but there was no
way to *watch* detection behave while tuning those knobs without every
threshold crossing writing a real `commits/NNN/` directory to disk.
Getting them right meant either tolerating a pile of probably-wrong
commits accumulating during tuning, or deleting `--output-dir` by hand
afterward. Comparable tools (motion-detection security software,
visual-regression diff tools) commonly offer exactly this: a mode that
runs the real detection pipeline and reports what it sees, without
committing anything to persistent storage.

Added `Config::dryRun` (default `false`) and the bare `--dry-run` flag
(no value, same immediate-recognition style `--help`/`--version` use,
just without their short-circuit-and-return: every other flag still
gets validated and applied normally). `main.cpp`'s storage thread is
the only thing that changes: when `dryRun` is set, it never
constructs a `SnapshotWriter` at all -- not just skips calling
`write()` on one. This matters because `SnapshotWriter`'s own
constructor already has a disk side effect of its own
(`create_directories(outputDir_)`), which "never touch disk" has to
avoid too, not only the per-commit writes; `std::optional<SnapshotWriter>`
left unset until `!config.dryRun` is confirmed defers that
construction (and its side effect) entirely. The capture and
processing threads, the live preview window, and the existing
`"changed: X%"`/`"CHANGE DETECTED"` console output are all completely
unchanged and still run exactly as they do in a real session --
`--dry-run` only ever silences the storage thread's own disk-facing
half, replacing `"COMMIT saved"` with `"[dry-run] commit detected, not
written"`.

**Verified**: added `ParseArgs.DryRunFlagSetsDryRun` and extended
`ParseArgs.DefaultsWhenNoArgsGiven` to assert `dryRun` defaults to
`false` -- 156 -> 157 tests, full suite green. Confirmed load-bearing:
temporarily left `--dry-run` unassigned in `parseArgs` and got exactly
`ParseArgs.DryRunFlagSetsDryRun` failing, all 35 other `ParseArgs`
cases still passing; restored and reconfirmed green. `main.cpp`'s own
storage-thread change isn't exercisable live in this headless
container (no real camera, no display) the same way `Camera::grab()`
itself never is -- verified instead with a standalone program running
the exact `std::optional<SnapshotWriter>`/`dryRun` branch copied from
`main.cpp`: with `dryRun = true`, `--output-dir`'s directory is never
created at all; with `dryRun = false`, it is, confirmed both ways
directly against the real filesystem.

## Phase 43: README's exit-code list never mentioned `--version`

Checked README.md's "Exit codes" section fresh against `main.cpp`,
the same kind of recheck Phase 38 did for the same section: the `0`
bullet read "a normal exit -- Esc, `Ctrl-C`/`kill`, or `--help`, all
intentional" -- correct the day it was written, but never updated when
Phase 41 added `--version`/`-v`, even though `main.cpp` checks
`config.versionRequested` right alongside `config.helpRequested`
(confirmed directly: `grep -n "versionRequested\|helpRequested\|return
0" src/main.cpp` shows both checked before the camera or display are
ever touched, both returning `0`). `--dry-run` (Phase 42) doesn't
belong in this same list -- it still runs the full pipeline and exits
through the normal `0`/`1`/`2` paths, not an immediate no-camera exit
like `--help`/`--version` -- so only `--version` was actually missing.
`palim-timeline`'s own `--version` is already documented correctly in
the separate "Viewing the timeline" section; this was specifically the
main `palim` binary's exit-code list falling behind.

Added `--version` to the `0` bullet, right after `--help`.

**Verified**: reread the bullet against `main.cpp`'s actual control
flow -- no longer omits a real exit-`0`-without-opening-the-camera
path. Documentation-only change; no code touched, so no rebuild was
needed. The full suite (157 tests) was already confirmed green earlier
this same session before this fix.

## Phase 44: CI never actually ran either real binary, only `palim_tests`

`.github/workflows/build-and-test.yml` configured, built, and ran
`ctest` -- but `ctest` only ever runs `palim_tests`, the pure-logic
unit test executable. Neither `palim` nor `palim-timeline` was ever
invoked by CI at all, so `main()`'s and `timeline_main()`'s own wiring
of `parseArgs`/`parseTimelineArgs` -- the exact exit code, the
"Usage:"/"Argument error:" text, `--version`'s stdout -- had no
coverage here, the same gap this account's sibling project
focus-monitor already closed for its own single binary (its CI runs
several smoke tests directly against the compiled executable). Confirmed
directly: `grep -rn "\./build/palim\|build/palim-timeline" .github/`
returned nothing before this fix.

This runner is headless (no `DISPLAY`/`WAYLAND_DISPLAY`) and has no
camera, so `palim` itself can only be smoke-tested up through its own
no-display check: `--help`, `--version`, an unrecognized flag, and a
bare no-args run all return before ever touching a camera, which is as
far as this can reach without one (matching `Camera::grab()`'s own
long-standing exclusion from this suite). `palim-timeline` needs
neither a display nor a camera, so its real-directory-listing path is
reachable here too: pointed at a directory that doesn't exist, it
correctly reports "No commits found" and exits `0` (not an error,
since an empty/missing commits directory is a legitimate thing to
point it at, not a failure) -- confirmed directly against the real
binary before adding the check.

Added a "Smoke-test the real binaries" CI step exercising all of the
above against both compiled executables.

**Verified**: ran the exact shell logic now in CI locally against
both real binaries first, confirming every expected exit code and
output shape (including that `--version`'s output matches `^palim
[0-9a-f]+$`/`^palim-timeline [0-9a-f]+$` -- the shape, not an exact
hash, since that changes on every commit) before adding it to the
workflow file. No source code changed; the full `ctest` suite (157
tests) stayed green throughout, confirmed both before and after this
change, since nothing it exercises touches the CI workflow file at
all.

## Phase 45: the preview window was the one resource `main()` never tore down explicitly

`main()`'s own comments are explicit about why shutdown matters:
`installShutdownSignalHandlers()`'s comment says a signal now "joins
all three threads cleanly instead of corrupting whatever commit was in
progress," and every resource this function owns backs that up by
being torn down deterministically rather than left to however the OS
happens to handle an exiting process -- the capture thread's `Camera`
via its own destructor (closes the V4L2 fd, `munmap`s every buffer),
the three worker threads via explicit `join()`s. The one exception:
`cv::namedWindow()` opens the preview window, but nothing ever calls
`cv::destroyWindow()`/`destroyAllWindows()` again before `main()`
returns -- the window (and whatever state its highgui backend holds
for it) was left to implicit process-exit cleanup, not the same
explicit, deterministic teardown every other resource here gets.

Confirmed this gap is real, not just a theoretical asymmetry: `grep
-rn "destroyWindow\|destroyAllWindows" src/ tests/` returned nothing
anywhere in the codebase before this fix.

Added `cv::destroyAllWindows()` right after the main thread's own GUI
loop exits, before the three `join()`s -- torn down exactly when the
thread that owns it is done with it, the same timing every other
resource here already uses.

**Verified**: this runner has no camera and no real `DISPLAY`, so the
full pipeline (camera open -> worker threads -> this exact line)
can't run end to end here, the same long-standing limit `Camera::
grab()` and the display check have always had. But `namedWindow`/
`imshow`/`waitKey`/`destroyAllWindows` themselves don't need a camera
to exercise -- confirmed directly under `Xvfb` (available in this
container) with a standalone program running that exact call sequence
against a virtual display: all four calls completed cleanly, including
`destroyAllWindows()` itself. No code outside this one call site
changed; the full `ctest` suite (157 tests) stayed green, unaffected
since nothing in it touches a GUI window.

## Phase 46: an implausible `width`/`height` in `metadata.json` overflowed the cast that reads it back

`commit_metadata.cpp`'s own doc comment already sets the bar for this
file: it's "just enough string-searching to read our own fixed schema
back out," built to degrade gracefully on a torn or hand-edited
`metadata.json` rather than crash whatever's reading it. `extractDouble()`
holds up that bar for itself -- a `try`/`catch` around `std::stod` falls
back to `0.0` on anything it can't parse -- but `readCommitMetadata()`'s
two callers, `m.width = static_cast<int>(extractDouble(json, "width"))`
and the same for `height`, narrow that `double` straight into an `int`
with no check in between. `std::stod` has no concept of "too big for an
`int`": `"width": 1e300` and `"width": nan` both parse as a clean,
finite-looking (for `nan`, not even finite, just no-exception) `double`,
and only the narrowing `static_cast<int>` right after fails -- undefined
behavior, not a bounds-checked fallback.

Confirmed this gap is real with a standalone repro built against
`-fsanitize=float-cast-overflow`: a `metadata.json` with `"width": 1e300`
produced `commit_metadata.cpp:193:45: runtime error: 1e+300 is outside
the range of representable values of type 'int'` before this fix, with
no exception and no fallback -- the exact same shape of bug this
account's other two projects (`focus-monitor`'s `--stats` cast,
`os-practice`'s `va_arg` mismatch) already turned up this week, just on
a hand-rolled JSON reader's `width`/`height` fields instead of a stats
counter or a syscall argument. `extractOptionalInt()` (used for
exposure/gain/white-balance) doesn't share the gap: it goes through
`std::stoi`, which throws `std::out_of_range` -- already caught -- for
anything outside `int`'s range, so it was never in scope for this fix.

Added `extractBoundedInt()`, which calls `extractDouble()` and then
checks `std::isfinite()` and both ends of `int`'s range before the
narrowing cast, falling back to `0` otherwise -- the same
malformed-input-gets-a-default convention `extractDouble()` itself
already uses. `m.width`/`m.height` now go through it instead of a bare
`static_cast<int>`.

**Verified**: two new tests (`ImplausibleWidthFallsBackToZeroInsteadOfOverflowing`
for `1e300`, `NonFiniteWidthAndHeightFallBackToZero` for `nan`/`-inf`)
confirm the fallback, with a well-formed sibling field on the other
dimension in each case to confirm this is a per-field fallback, not a
whole-document failure. Confirmed these tests are load-bearing by
temporarily gutting `extractBoundedInt()`'s check back to a no-op: only
those two tests failed, nothing else, then restored the real check and
reconfirmed all 159 tests green. Re-ran the `-fsanitize=float-cast-overflow`
repro against the fixed code: no warning, `width` falls back to `0`
while a valid sibling `height` still parses correctly.

## Phase 47: `extractBoundedInt()` guarded against overflow, but not against a nonsensical sign

Phase 46 closed the undefined-behavior gap in `extractBoundedInt()`
(`commit_metadata.cpp`): a `width`/`height` field too large, too small,
or non-finite to fit in an `int` now falls back to `0` instead of
overflowing the narrowing cast. But that fix only ever checked
*representability* -- whether the value fits in `int` at all -- not
*plausibility*. `-100` and `0` are both ordinary, perfectly
representable `int`s, so both sailed straight through unchanged, even
though neither is a width or height this program could ever actually
have captured: `Config`'s own CLI-side validation
(`parseIntAtLeast(..., 1)`, `config.cpp`) already requires `--width`/
`--height` to be `>= 1`, so every real camera resolution `palim` itself
ever writes to `metadata.json` is strictly positive. A hand-edited or
corrupted field with `"width": -100` or `"width": 0` has no real-capture
explanation at all, yet `readCommitMetadata()` read it back as a
literal, equally nonsensical dimension -- `palim-timeline` would happily
print `camera: -100x480`.

This is the same shape of gap Phase 46 itself closed for the overflow
case, just one level up: a value that passes a necessary check (fits in
`int`) without passing a *sufficient* one (is actually a plausible value
for this specific field). `extractDouble()`'s own `changeScore`/
`sharpnessScore` callers are rightly left unbounded (see Phase 46's own
comment -- they stay doubles all the way through, with no narrowing
cast and no known valid range to check against), but `width`/`height`
specifically have both: a known range (positive) and a narrowing cast
downstream, which is exactly what makes a plausibility check both
possible and worthwhile here, unlike the two score fields.

Added one more condition to `extractBoundedInt()`: `value <= 0.0`
now falls back to `0`, same as the overflow/non-finite cases, right
alongside them rather than as a separate check -- all three are the
same question ("is this a value `width`/`height` could ever actually
be?"), just three different ways to fail it.

**Verified**: `NonPositiveWidthAndHeightFallBackToZero` covers `"width":
-100` and `"height": 0` together, confirming both the negative and the
exactly-zero case fall back correctly with no cross-field interference.
Confirmed load-bearing by temporarily relaxing the new check back to
Phase 46's original overflow-only condition: exactly this one test
failed, all 159 others (including both of Phase 46's own tests) stayed
green; restored the real check and reconfirmed the full suite (now 160
tests) green.

## Phase 48: `grab()` indexed `buffers_` with a driver-reported value it never checked

Phase 46/47 closed two narrowing-cast overflow gaps in
`commit_metadata.cpp`, both of the same shape: a value read from
somewhere outside this process (a hand-edited JSON field) reaching a
memory-unsafe operation (a narrowing cast) without first being checked
against what that operation can actually survive. `camera.cpp`'s
`grab()` had the identical shape, just a level more severe: after
`VIDIOC_DQBUF` hands back a filled buffer, `grab()` reads the kernel's
own `buf.index` -- which buffer, of the ones `mapBuffers()`/
`queueAllBuffers()` originally handed to the driver, this one is -- and
uses it directly as `buffers_[buf.index]`, a bare `vector::operator[]`
with no bounds check of its own.

Under a conformant V4L2 driver, `buf.index` can only ever be one of the
indices this process itself handed the driver in the first place (`0`
through `buffers_.size() - 1`), so this has never been observed to
misbehave. But that guarantee comes entirely from driver correctness,
not from anything this code itself verifies -- the same gap Phase
46/47's `width`/`height` fields had before `extractBoundedInt()`
existed, just trusting a buggy or corrupted driver's own ioctl reply
instead of a hand-edited file. Where the metadata.json case overflows a
narrowing cast (undefined behavior on the arithmetic), an out-of-range
`buf.index` here is worse: an out-of-bounds vector read, undefined
behavior on the memory access itself, reachable on literally the very
first `grab()` call rather than needing a hand-edited file to trigger
it.

Added a bounds check right after `VIDIOC_DQBUF` succeeds and before
`buf.index` is used for anything: `buf.index >= buffers_.size()` logs
the out-of-range index and returns `std::nullopt`, the same failure
shape `grab()` already returns for a failed `VIDIOC_DQBUF`/`VIDIOC_QBUF`
just above and below it. There's no driver state worth trying to
recover here (the index itself is what isn't trusted, so there's
nothing safe to requeue), but returning `nullopt` still feeds into
`main.cpp`'s existing `ConsecutiveFailureGuard` the same way those
other failures do -- a driver that keeps doing this is still caught and
reported as a disconnect, rather than this process silently reading
out-of-bounds memory or crashing outright on the first occurrence.

**Verified**: `grab()`'s driver interaction has never been unit-testable
here (see `test_camera.cpp`'s own comment -- no `/dev/video0` in this
container, and `Camera` talks to real ioctl()/mmap() calls with no mock
seam to inject a bad `buf.index` through), so this is verified by code
review rather than a new test, the same limitation every other
`grab()`-internals change in this file has always had. Full `ctest`
suite (160 tests) stays green and unaffected, since nothing in it
exercises this code path.

## Phase 49: every setting lived only on the command line, with no way to persist a preferred set of them

Every field in `Config` had been a command-line-only flag since
`config.hpp`/`config.cpp` were first pulled out of `main.cpp`'s
hardcoded constants -- there was no way to keep a preferred set of
values (a device path that's always the same on one machine, thresholds
tuned for one desk and one camera, an output directory someone always
uses) without retyping the same flags on every run, or wrapping the
binary in a shell alias or script of one's own. A sibling project in
this account (focus-monitor) had the exact same gap in its own,
differently-shaped CLI config and closed it with a `--config PATH` flag
the same day; palim's `Config`/`parseArgs()` turned out to have an
equally real, equally environment-dependent set of settings
(`--device`, `--width`/`--height`, `--threshold`, `--pixel-diff-threshold`,
`--blur-kernel-size`, ...) with no file-based equivalent either.

Added `readConfigFileArgs()` in `config.cpp`: reads a plain text file
and flattens it into the same whitespace-separated token list
`parseArgs()`'s own main loop already expects from `argv`. `#` starts a
comment that runs to the end of its line, even following real content
on the same line, so a setting can be annotated inline; a blank or
comment-only line contributes no tokens. `--config PATH` is pulled out
of the real `args` before the main loop ever sees it, and the file's
own tokens are spliced in at the front of what's left -- so a
same-named flag that actually appears later, on the real command line,
still wins, for free, via the exact "last flag wins" rule a repeated
CLI flag already has (the main loop just overwrites `Config`'s field
again); no separate override mechanism needed. A missing or unreadable
`--config` path throws `std::invalid_argument`, the same treatment
every other bad argument here already gets. `--help`/`-h` and
`--version`/`-v` still short-circuit everything before `--config` is
even looked at, unchanged from before.

Added six `ParseArgs` tests in `tests/test_config.cpp` (file settings
applied, comments/blank lines ignored, command-line override in both
argument orders, a missing file, `--config` missing its own value, and
an unrecognized flag inside the file rejected the same way one on the
command line already is), using a small `TempConfigFile` RAII helper to
write the file each test needs.

**Verified**: temporarily disabled the token splice (while still
reading and discarding the file, so `readConfigFileArgs()` itself still
ran) and got exactly the three tests that depend on the file's own
tokens actually applying fail (`ConfigFileSetsValuesAsIfTheyWereOnTheCommandLine`,
`ConfigFileCommentsAndBlankLinesAreIgnored`, `UnknownFlagInsideConfigFileThrows`)
-- the override/missing-file/missing-value tests correctly kept
passing, since none of them depend on the splice itself. Restored and
reconfirmed the full `ctest` suite (166 tests) green. Also manually
smoke-tested the real `palim` binary directly (a config file setting
`--width`/`--height`/`--dry-run`, a missing file, `--config` with no
value) before trusting the unit tests alone.

## Phase 50: metadata.json's JSON escaping only ever covered `"` and `\`, not control characters

`SnapshotWriter::writeMetadata()`'s `jsonEscape()` embeds `git.commitHash`
and each entry of `git.dirtyFiles` as JSON string values, escaping `"`
and `\` so neither one prematurely ends or corrupts the string. But
RFC 8259 requires every control character (0x00-0x1F) inside a JSON
string to be escaped too, and `jsonEscape()` never did that: a dirty
file whose real name contains one -- an embedded newline or tab, say --
sailed straight through literally. This isn't a hypothetical: `git_info.cpp`'s
own `unquoteGitPath()` already correctly decodes exactly such bytes back
out of `git status --porcelain`'s own quoting of an unusual filename
(`"weird\nname.txt"` in git's porcelain output unquotes to a real
embedded newline), so a real file with a control character in its name
reaches `jsonEscape()` as a genuine possibility, not a contrived one --
and once there, it was written straight into `metadata.json`, producing
a file that is not actually valid JSON, even though the vast majority
of ordinary filenames never reveal the gap.

The reading side had the matching half of the same gap: `commit_metadata.cpp`'s
`jsonUnescape()` (its own comment already named it as deliberately
"revers[ing] SnapshotWriter's `jsonEscape()`") only ever reversed `\"`
and `\\`, the only two escapes `jsonEscape()` used to write. Fixing one
side without the other would have left a value that round-trips
correctly today silently broken the moment the writer started escaping
more than it used to -- the exact same "found in one place, not yet
propagated to the matching counterpart" shape this account's other
recent fixes (config read/write pairs, session-log format/parse pairs)
have already run into more than once.

Pulled `jsonEscape()` out of its anonymous namespace into `snapshot_writer.hpp`
as a free function (the same reason `EscapeForShell` in this account's
other project, focus-monitor, is a free function rather than private to
whatever class calls it): so this correctness-critical logic can be
unit-tested directly, on crafted strings, without needing a real dirty
git working tree with an exotically-named file in it. Extended it to
escape `\n`/`\t`/`\r`/`\b`/`\f` by their short named form and any other
control character as `\u00XX`, matching exactly what RFC 8259 requires
and nothing more (it never needs to emit `\u` for anything at or above
0x20, since every byte ≥ 0x20 this program could ever actually write is
already either `"`/`\` or a plain printable byte). Extended
`jsonUnescape()` to reverse the complete set, including a hand-rolled
`\uXXXX` hex decoder (`hexDigitValue()`, avoiding `std::stoi`'s
exception-on-malformed-input in favor of this file's existing
conservative style) -- a `\u` escape that isn't followed by exactly 4
valid hex digits (truncated at the end of the string, say) is left
exactly as written rather than guessed at or dropped, the same
fallback `unquoteGitPath()` (`git_info.cpp`) already takes for an escape
sequence it doesn't recognize either.

Added four `JsonEscape` tests in `tests/test_snapshot_writer.cpp`
(an ordinary string unchanged, `"`/`\` escaped, the five named control
escapes, and the generic `\u00XX` fallback for one with no short name).
Added two more in `tests/test_commit_metadata.cpp`, matching the
existing `DirtyFile...` round-trip test style there: a dirty file name
containing a raw `\n` and one containing `\u0001` in the JSON source
both come back with the real byte restored, and a deliberately
truncated `\u00` (cut off before its 4th hex digit) comes back exactly
as written rather than silently mangled.

**Verified**: temporarily reverted `jsonEscape()` to its old `"`/`\`-only
form and got exactly the two new control-character `JsonEscape` tests
fail (the ordinary-string and quote/backslash tests correctly kept
passing); separately reverted `jsonUnescape()` to its old form (keeping
`hexDigitValue()` itself, marked `[[maybe_unused]]`, to isolate this
from the writer-side revert above) and got exactly the new
`DirtyFileWithEmbeddedControlCharactersIsUnescaped` test fail, while
the pre-existing quote/backslash round-trip tests and the new malformed-
`\u`-escape fallback test all correctly kept passing. Restored both and
reconfirmed the full `ctest` suite (172 tests) green.

## Phase 51: `--config` existed, but still had to be typed on every single run

A sibling project in this account (focus-monitor) just closed an
equivalent gap in its own `--config PATH` feature: that flag, from two
days ago, let a user keep a preferred set of settings in a file instead
of retyping flags on every run, but only if they remembered to pass
`--config` every single time -- the exact friction `--config` was meant
to remove in the first place, just pushed one step further out.
Most CLI tools that support a config file at all also look for one at a
well-known default location without needing a flag to say so (an "rc
file" convention), and `parseArgs()` had no equivalent: the gap applied
here just as much as it did to focus-monitor, with no reason palim
itself was any less affected by it.

`parseArgs()` now takes an optional `homeDir` parameter (`main.cpp`
passes `std::getenv("HOME")`). When `args` has no `--config` at all,
`parseArgs()` looks for `homeDir/.palim.conf` (`kDefaultConfigFileName`)
and, if that file actually exists, loads it exactly the way an explicit
`--config PATH` would -- same `readConfigFileArgs()` call, same
splice-in-before-the-real-command-line placement, so a CLI flag still
overrides it for free via the existing "last flag wins" rule. Unlike an
explicit `--config`, this default file's mere absence isn't an error
(there's often no config set up at all yet); only a default file that
exists but can't actually be opened goes through the same real-error
handling (`std::invalid_argument`) an explicit `--config` already gets.
An explicit `--config` always takes priority outright -- the default
lookup only runs when `args` has no `--config` at all. `homeDir ==
nullptr` or `""` (an unset or emptily-set `HOME`) just skips the
lookup, the same as every existing test that doesn't pass a second
argument at all.

Added six `ParseArgs` test cases in `tests/test_config.cpp` (default
file loaded, its absence not an error, an explicit `--config`
overriding it, a CLI flag overriding it, and null/empty `homeDir` both
skipping the lookup), using a new `TempHomeDir` RAII helper (a
throwaway directory, optionally pre-seeded with the default file).

**Verified**: temporarily disabled the default-path branch and got
exactly the one test that depends on it actually firing
(`DefaultConfigFileIsLoadedWhenNoExplicitConfigFlagIsGiven`) fail, with
every other `ParseArgs` test (47 of them) still passing; restored and
reconfirmed the full `ctest` suite (178 tests) green. Manually
smoke-tested the real `palim` binary too (`HOME` pointing at a
directory with a `.palim.conf` setting `--width`/`--height`/`--dry-run`
and no `--config` flag at all, and separately at a directory with no
such file) before trusting the unit tests alone.

## Phase 52: no way to confirm a camera actually works without a display

`--dry-run` (Phase 42) already let someone tune detection flags against
a real camera without committing anything to disk -- but it still runs
the full pipeline, live preview window included, which means it still
needs a real `DISPLAY`/`WAYLAND_DISPLAY` to even start. That left no way
to confirm the one thing most likely to actually be wrong with a fresh
setup -- `--device`/`--width`/`--height` actually opening a working
camera -- from a plain SSH session with no X forwarding, or as a
systemd `ExecStartPre` health check before the real unit starts. A
sibling project in this account (focus-monitor) had the identical gap
and closed it with its own `--dry-run`-equivalent flag that skips the
display check entirely; `main.cpp`'s own display check here had no such
escape hatch, and redefining `--dry-run` itself to also skip the preview
window would have quietly broken what that flag already promises (both
in its own doc comment and in README.md's own table: "run the full
pipeline... live preview...").

Added `Config::check` and a `--check` flag, distinct from `--dry-run`.
`main.cpp`'s display-availability check now also skips when
`config.check` is set (it never calls `cv::namedWindow()` in that mode,
so there's nothing left for that check to protect); right after the
camera opens and `isOpened()` is confirmed, `--check` prints a short
success line and returns `0`, before `cv::namedWindow()` or any of the
three worker threads ever start. `installShutdownSignalHandlers()`
stays unconditional, the same "simpler to call once than special-case
every mode that doesn't strictly need it" reasoning `--dry-run` already
established for its own unconditional calls.

Added `CheckFlagDefaultsToFalse`/`CheckFlagSetsCheck` in
`tests/test_config.cpp`, mirroring `DryRunFlagSetsDryRun`'s own shape.

**Verified**: temporarily removed the `--check` case from `parseArgs()`
(falling through to "unrecognized argument") and got exactly
`CheckFlagSetsCheck` fail (an `std::invalid_argument` thrown where the
test expected `config.check == true`); restored and reconfirmed the
full `ctest` suite (180 tests) green. Manually verified the real
binary's distinct behavior in this headless, camera-less container:
`palim --check` skips the "no display available" error entirely and
fails instead with "Failed to open camera at /dev/video0" -- a
different, specific message a normal run (which fails at the display
check first) never reaches here; `palim --help` lists `[--check]`.

## Phase 53: README's exit-code list never mentioned `--check` either

The same gap Phase 43 already found and fixed once for `--version`
turned up again for `--check` (Phase 52): the `0` bullet in README's
"Exit codes" section still only named "Esc, `Ctrl-C`/`kill`, `--help`,
or `--version`" as the normal, intentional exit-0 cases, never updated
when `--check` was added right alongside them -- `main.cpp` returns `0`
from `--check`'s own success branch the same immediate, no-camera-loop
way `--help`/`--version` do (confirmed directly: `grep -n "config.check"
src/main.cpp` shows the success path returning `0` right after
`isOpened()` is confirmed, before `cv::namedWindow()` or any worker
thread ever starts). `--dry-run` still correctly stays out of this list
for the exact reason Phase 43's own entry already gives -- it runs the
full pipeline and exits through the normal `0`/`1`/`2` paths, not an
immediate no-camera exit.

`--check`'s own *failure* case (the camera failing to open) needed no
change: it already falls under the `1` bullet's existing "the camera
failing to open" wording, which was never specific to any one flag.

Added `--check` to the `0` bullet, right after `--version`.

**Verified**: comment/documentation-only change, no code touched; full
`ctest` suite (180 tests) confirmed still green, unaffected.

## Phase 54: a `--config`-file value (or a value from a shell-less launch context) never got the shell's own `~` expansion

A sibling project in this account (focus-monitor) found and fixed the
exact same gap in its own CLI parsing a day before this one: a value
typed directly on a real interactive shell's command line already gets
a leading `~` expanded to `$HOME` by the shell itself, before the
program's own argument parser ever sees `argv` -- but that courtesy
quietly stops at the edge of anything that isn't an interactive shell.
palim has the identical shape of gap, just on its own three path-typed
flags instead of focus-monitor's: a value read back out of a `--config`
file (`readConfigFileArgs` has no shell of its own to expand anything
for it) never gets it, and neither does this program launched from a
context that never runs through a shell at all (a systemd unit's plain
`ExecStart=` with a literal `--output-dir ~/...` argument, a script
calling `execve()` directly with a literal `argv`).

Confirmed the gap was real here too, not just a plausible-sounding
inference from a sibling project's own fix: `parseArgs({"--output-dir",
"~/mycommits"}, "/home/alice")` left `outputDir` as the literal,
un-expanded string `"~/mycommits"` -- `SnapshotWriter` would then try to
create a directory named `~` in whatever the current working directory
happened to be, rather than `/home/alice/mycommits`, the first time a
commit actually needed writing.

Added `expandHomeDirTilde(value, homeDir)` in `config.cpp`: expands a
bare `"~"` or a `"~/..."` prefix to `homeDir`, deliberately leaving
`"~username"` (a different user's home directory -- a real shell-level
user-database lookup this function doesn't attempt) and anything else
untouched; `homeDir == nullptr` or `""` (unset/emptily-set `HOME`)
leaves `value` untouched too, the same as every other `homeDir`-aware
code path in this file already does. Applied at the three real
`parseArgs` call sites that take a user-typed path: `--device`'s own
value, `--output-dir`'s own value, and `--config`'s own `PATH` value
(the one that decides which file `readConfigFileArgs` actually opens).

Added `OutputDirExpandsATildePrefix`, `DeviceExpandsATildePrefix`,
`ConfigFlagPathExpandsATildePrefix`,
`OutputDirSetViaConfigFileExpandsATildePrefix`,
`TildeUsernamePrefixIsLeftUnexpanded`, and
`NullHomeDirLeavesATildePrefixUnexpanded` in `tests/test_config.cpp`.

**Verified**: confirmed load-bearing -- temporarily reduced
`expandHomeDirTilde` to a bare pass-through (`(void)homeDir; return
value;`) and got exactly the first four of those six tests fail (the
"leave alone"/null-or-empty-`homeDir` tests correctly kept passing,
since a plain pass-through still satisfies "do nothing" for those);
restored and reconfirmed the full `ctest` suite (189 tests, up from
183) green, clean under `-Wall -Wextra -Wshadow -Wpedantic -Werror`.
Re-ran the original repro against the real library code and confirmed
`--output-dir ~/mycommits` now resolves to the real home directory
instead of the literal string. Documented in README.md, right after
the `--config` override-priority paragraph it extends.

## Phase 55: `palim-timeline` never said how many commits there were, or over how long

Every other piece of this project's own "git for the physical world"
framing has a software-Git analog it deliberately echoes -- `git log`
tells you up front how many commits exist and roughly how far back they
go, the moment you run it, without making you scroll to the first and
last entries and read their timestamps by hand. `palim-timeline` had no
equivalent: it went straight from the `Experiment Timeline` header into
the full per-commit listing, so "how many commits are even in here?"
and "how much ground did this experiment actually cover?" both required
counting entries and doing the timestamp arithmetic yourself -- a real
gap for exactly the kind of multi-hour (or multi-day) unattended run
`--max-commits` (Phase 17) and `--config`/`$HOME/.palim.conf` (Phases
49/51) already exist to support, where the full listing can run to
dozens or hundreds of entries.

Added `formatSummary(commits)` to `timeline_format.cpp`/`.hpp`: `"<N>
commit(s)"`, plus `" over <formatDuration(...)>"` when there are at
least two commits and both the first's and the last's `"timestamp"`
fields (in `listCommits`'s own numeric-ID order -- see
`commitDirectoryLessThan`'s own comment -- which matches chronological
order under any normal run) parse back into a time the last one isn't
earlier than. `timeline_main.cpp` now prints it right after the header,
before the per-commit loop, the same "overview first, detail below"
ordering real `git log --stat`'s own summary line already follows.

Measuring the span needed a new small helper, `parseTimestamp()`
(anonymous-namespace, `timeline_format.cpp`): parses a `"timestamp"`
string exactly the format `SnapshotWriter::formatTimestamp` wrote it in
(`"%Y-%m-%dT%H:%M:%S"`, via `localtime_r`) back into a `std::time_t` via
`std::get_time`/`std::mktime` -- the literal inverse operation.
`std::mktime` interprets a `std::tm` as *local* time, so the round trip
is self-consistent as long as the same timezone/DST rules were in
effect when both endpoints' timestamps were originally written; the one
exception (a run straddling a DST transition) only skews the reported
span by an hour, never crashes or misorders anything. A timestamp that
doesn't match the format at all -- a hand-edited or corrupted
`metadata.json`, or one read back from before the `"timestamp"` field
existed, which `commit_metadata.cpp`'s own `extractRawValue` already
falls back to `""` for -- returns `std::nullopt` rather than throwing,
the same "malformed input degrades gracefully, never crashes the whole
read" convention `extractBoundedInt`/`extractOptionalInt` already follow
for every other field in this same file's reading path. `formatSummary`
also refuses to report a span when the parsed "last" timestamp comes out
earlier than the parsed "first" one (a hand-edited file could easily
produce that) rather than printing something like `"over -5s"` --
leaving just the commit count, the same fallback a parse failure gets.

`formatDuration(totalSeconds)` renders the span as the coarsest two
units that still convey it (`"45s"`, `"1m 5s"`, `"2h 15m"`) rather than
down to the second for a multi-hour run, which would be harder to read,
not more informative -- exposed as its own public function (like
`formatShortHash`) so its three bands and their boundaries (59s/60s,
59m59s/1h0m) are each tested directly.

Added `FormatDuration.FormatsSecondsBelowAMinute`,
`FormatDuration.FormatsMinutesAndSecondsBelowAnHour`,
`FormatDuration.FormatsHoursAndMinutesAtAndAboveAnHour`,
`FormatSummary.SingularWordingForExactlyOneCommit`,
`FormatSummary.PluralWordingForZeroOrSeveralCommits`,
`FormatSummary.SpansFromTheFirstCommitToTheLastAcrossIntermediateOnes`,
`FormatSummary.OmitsTheDurationClauseWhenATimestampDoesNotParse`, and
`FormatSummary.OmitsTheDurationClauseWhenTheLastTimestampPrecedesTheFirst`
to `tests/test_timeline_format.cpp`.

**Verified**: confirmed load-bearing -- temporarily dropped the `*last
>= *first` guard (leaving only `first && last`) and got exactly
`OmitsTheDurationClauseWhenTheLastTimestampPrecedesTheFirst` fail, with
the actual output showing the exact nonsensical case this guard exists
to prevent (`"2 commits over -5s"` instead of the expected `"2
commits"`); restored and reconfirmed the full `ctest` suite (197 tests,
up from 189) green, clean under `-Wall -Wextra -Wshadow -Wpedantic
-Werror`. Also ran the real `palim-timeline` binary against a
hand-built three-commit directory with timestamps 2h42m apart and
confirmed it printed `"3 commits over 2h 42m"` right after the header,
matching `formatDuration`'s own coarsest-two-units output exactly.
Documented in README.md's "Viewing the timeline" section (with a sample
summary line) and its Testing section.

## Phase 56: `--max-commits 0` couldn't override a `--config` file's finite cap back to unlimited

Every other capped flag in `parseArgs` rejects its own default value as
nonsense if typed explicitly (`--frame-history-capacity 0`,
`--max-consecutive-grab-failures 0`) because none of their defaults
*are* a value with its own meaning -- they're just ordinary starting
points. `--max-commits` is the one exception: `Config::maxCommits`
already defaults to `0`, and that `0` is itself a real, documented
value, "unlimited," that `SnapshotWriter::prune()` explicitly checks
for (`maxCommits_ <= 0` is a no-op). The CLI parser hadn't caught up to
that: `--max-commits` used the same `parseIntAtLeast(arg, value, 1)`
every other positive-only flag uses, so `--max-commits 0` on the real
command line threw `"--max-commits must be >= 1, got '0'"` -- the one
value matching this flag's own default was the one value its own flag
couldn't be set to.

That wasn't just a philosophical gap. README.md's flag table documents
one override rule for every flag: "a same-named flag that actually
appears on the real command line always overrides the file's own
value." A `--config`/`$HOME/.palim.conf` setting `--max-commits 50` for
everyday use had no way back to unlimited for a single run -- omitting
`--max-commits` from the real command line doesn't mean unlimited, it
means "whatever the file already set," so the file's `50` would keep
winning no matter what. `--max-commits 0`, the one value that should
have meant "no, really, unlimited this time," was exactly the value
this parser refused.

Confirmed directly: `parseArgs({"--max-commits", "0"})` threw before
this fix; `parseArgs({"--config", <file with "--max-commits 50">,
"--max-commits", "0"})` threw the same way, even though
`CommandLineFlagOverridesTheSameFlagInTheConfigFile` already proves the
override mechanism itself works fine for an ordinary value like
`--width`.

Changed `--max-commits`'s validation in `config.cpp` from
`parseIntAtLeast(arg, value, 1)` to `parseIntAtLeast(arg, value, 0)` --
negative values are still rejected (a cap can't be less than no cap at
all), but `0` is now accepted the same as every other value this flag's
own default already uses. Updated the doc comments on `parseArgs` in
`config.hpp` and at the `--max-commits` call site in `config.cpp` to
explain why this one flag's minimum differs from its neighbors.

Renamed `NonPositiveMaxCommitsThrows` to `NegativeMaxCommitsThrows`
(keeping only the `-5` case) and added
`ExplicitZeroMaxCommitsMeansUnlimited` and
`CommandLineCanOverrideAFiniteMaxCommitsBackToUnlimited` (the latter
using the existing `TempConfigFile` fixture to reproduce the exact
config-file-plus-override scenario above) to `tests/test_config.cpp`.

**Verified**: confirmed load-bearing -- temporarily restored the old
`parseIntAtLeast(arg, value, 1)` minimum and got exactly
`ExplicitZeroMaxCommitsMeansUnlimited` and
`CommandLineCanOverrideAFiniteMaxCommitsBackToUnlimited` fail (both with
the original `"--max-commits must be >= 1, got '0'"` exception),
nothing else; restored the fix and reconfirmed the full `ctest` suite
(199 tests, up from 197) green. Documented in README.md's flag-rules
paragraph, right where it lists each flag's own valid range.

## Phase 57: a dirty file name containing a literal `]` truncated `palim-timeline`'s whole `dirty_files` list

`commit_metadata.cpp`'s `extractStringArray` (the reader for
`metadata.json`'s `"dirty_files"` array) used to find the array's own
closing `]` with a plain `json.find(']', arrayStart)`, then parse quoted
string entries only within that pre-sliced span. That's the same class
of mistake `findClosingQuote` already exists to avoid for a single
string's own closing quote (see its own comment, and Phase 32): neither
`"]"` nor `","` is a character `jsonEscape()` has any reason to escape,
since neither is JSON-reserved, so an entirely ordinary, valid Unix
filename containing one (`notes[draft].txt`, `a]weird.txt`) is written
into the array completely literally. Finding the array's real end with a
bracket search that doesn't know about string boundaries finds that
embedded `]` first instead, slicing `content` short mid-string; the
quote-scanning loop that follows then finds no complete quoted string at
all inside that truncated slice and silently returns an empty list --
not a parse error, not a partial list, just a confident wrong answer
that a commit touched no dirty files when it actually touched several.

Confirmed directly, not just reasoned about: writing a `dirty_files`
array of `["a]weird.txt", "normal.txt"]` to a real `metadata.json` and
reading it back through `readCommitMetadata` returned zero entries
instead of two.

Fixed by not pre-slicing on a bracket search at all. `extractStringArray`
now walks forward from the array's `[`, and at each position asks which
comes first: the next `]` or the next `"`. A quote coming first starts a
real entry, parsed with the same quote-respecting `findClosingQuote`
already used elsewhere -- which only ever looks for quotes, so an
embedded `]` inside that entry's own content is correctly consumed as
part of the string instead of mistaken for the array's end. A `]` coming
first (nothing left before it but whitespace or a comma) is genuinely
the end, since nothing else in this fixed schema can precede a real `]`.

Added `DirtyFileWithEmbeddedBracketDoesNotTruncateTheArray` to
`tests/test_commit_metadata.cpp`, covering both a bracket mid-filename
(`notes[draft].txt`) and one that would have been mistaken for the
array's own close (`a]weird.txt`), followed by an unremarkable third
entry to confirm parsing resumes correctly afterward -- the same
"prove it didn't just stop early" shape as
`DirtyFileEndingInLiteralBackslashDoesNotCorruptParsing` already uses
for a trailing backslash.

**Verified**: confirmed load-bearing -- temporarily restored the old
pre-slice-then-scan implementation (naive `arrayEnd = json.find(']',
arrayStart)`, parsing only within `content`) and got exactly the new
test fail, reporting an empty list instead of the three expected
entries; restored the fix and reconfirmed the full `ctest` suite (200
tests, up from 199) green, clean under
`-Wall -Wextra -Wshadow -Wpedantic -Werror`.

## Phase 58: `--ignore-region` excludes a part of the frame no retuning could filter out

`ChangeDetector` already has two knobs for telling real motion apart
from noise (`--pixel-diff-threshold`, the minimum per-pixel intensity
difference to count; `--blur-kernel-size`, the Gaussian blur that
filters sensor noise before that comparison) -- but both apply
uniformly across the whole frame. Neither one has any notion of "this
part of the frame doesn't matter." A desk-watching setup that happens
to have a second monitor, a blinking status LED, or a wall clock
anywhere in frame has no way to stop that part from reading as
permanent "changing" noise: raising `--pixel-diff-threshold` high
enough to ignore a monitor's own brightness swings would just as
readily swallow real desk changes elsewhere in the same frame, since
the threshold can't tell *where* a given difference came from. This is
a well-established feature in comparable motion-detection software
(security-camera NVR software's "privacy masks"/"exclusion zones," for
instance) for exactly this reason -- the frame as a whole is rarely
*entirely* relevant to what the tool is meant to be watching for.

Added `ChangeDetector`'s own third constructor argument,
`std::optional<cv::Rect> ignoreRegion` (default `std::nullopt`,
excluding nothing -- this project's behavior before this existed), and
the matching `Config::ignoreRegion` plus `--ignore-region x,y,w,h` CLI
flag (`config.cpp`'s new `parseRect`, mirroring `parseIntAtLeast`'s own
style: `x`/`y` must be `>= 0`, `w`/`h` must be `>= 1`, and anything
other than exactly 4 comma-separated integers is rejected). Applied in
`ChangeDetector::changedMask()`, right after the existing
`cv::threshold` call: the ignored rectangle, clipped to the mask's own
bounds with `cv::Rect`'s `&` operator (so a region that partially or
entirely falls outside the real frame -- a camera that ends up
reporting a different resolution than requested, or just a typo --
is clipped down to whatever actually overlaps rather than throwing or
being rejected outright), is zeroed out of the binary change mask
before `compareWithRegion()` counts pixels or computes a bounding box.
Deliberately a mask operation on `mask` itself, not a crop of the
frames being compared or a separate pre-filter: `changedPixels`/
`totalPixels` in `compareWithRegion()` still divide by the *whole*
frame's area, so excluding a region only ever removes its own
contribution to "how much changed" -- it doesn't also shrink what
"100% changed" means for the rest of the frame, the same reasoning
Phase 8's bounding box already applies to an all-zero mask (no pixel
crossed the threshold means no meaningful box, not a zero-area one).

Not validated against the actual capture resolution at parse time: the
real frame size isn't known yet at that point (`--width`/`--height`
are requests, and a camera is free to actually deliver something else
entirely), so `ChangeDetector` itself -- which does know the real frame
size, on every call -- is where the clipping already has to happen
regardless of whatever `--width`/`--height` were asked for.

Added four new `TEST`s to `tests/test_change_detector.cpp`:
a change entirely inside `ignoreRegion` reads as no change at all
(`changedPercent` `0.0`, no `changedRegion`); a change entirely outside
it reads identically with or without the flag; a change straddling the
boundary is still partially detected for the part outside it, not
suppressed or left untouched wholesale; and a region whose stated
`w`/`h` run well past the frame's own right/bottom edges doesn't throw
and still excludes whatever of it actually overlaps. Added eight new
`TEST`s to `tests/test_config.cpp` covering `parseRect`'s own
validation (wrong field count, a non-integer field, a negative
origin, a non-positive width/height) and the existing override rule
(a command-line `--ignore-region` beats a `--config` file's own
value, same as every other flag already guarantees).

**Verified**: confirmed load-bearing on both sides -- temporarily
removed the masking `if` block from `ChangeDetector::changedMask()` and
got exactly the three tests that depend on masking actually happening
fail (the "change outside ignoreRegion is unaffected" test correctly
still passed, since it never depended on masking in the first place);
restored and separately reverted `parseRect`'s two `parseIntAtLeast`
calls down to plain `parseInt` and got exactly the negative-origin and
non-positive-width/height tests fail, with the field-count and
non-integer tests (which `parseInt`/the field-count check alone already
catch) correctly still passing; restored both fixes and reconfirmed the
full `ctest` suite (212 tests, up from 200) green, clean under
`-Wall -Wextra -Wshadow -Wpedantic -Werror`.

## Phase 59: `changed_region` only ever reflected the tick that *started* a change, not the whole episode

Phase 14 already fixed `changeScore`/`changedRegion` reading off the
wrong tick entirely -- the *final*, stability-confirming one, which by
definition is at or below the threshold and so carries a meaningless
score and an incidental-noise region, instead of the tick that actually
triggered `Stable -> Changing`. That fix captured both once, at the
triggering tick, and left them untouched for the rest of the episode.

It didn't go far enough for `changedRegion` specifically. A real desk
change routinely takes several frames to finish happening -- a hand
sliding a notebook across the desk, say -- and each `Changing` tick's
`changedRegion` only ever describes that one frame-to-frame diff against
the tick right before it, not the full extent of what's moved so far.
Pinning the commit's region to just the triggering tick's own reading
meant `after_annotated.jpg`'s whole reason for existing -- "show a human
at a glance where palim thinks the desk changed" (Phase 14's own words,
still true) -- was answering with wherever the change happened to be
when it first crossed the threshold, not where it ended up. The same
gap applied across a `WaitForStable -> Changing` resumption (see
`MotionResumingMidWaitResetsTheClock`): the resumption's own region was
discarded exactly like the triggering tick's was preserved, even though
both describe the same one continuous episode.

Renamed `StateMachine`'s private `triggerChangedRegion_` to
`accumulatedChangedRegion_` and added a small anonymous-namespace
`UnionRegion()` helper in `state_machine.cpp` wrapping `cv::Rect`'s own
`operator|` (which already computes the minimal bounding rectangle
containing both operands, including the empty-rect case) for a pair of
`std::optional<cv::Rect>`. The `Stable -> Changing` transition still
initializes it from the triggering tick's region exactly as before; a
new `else` branch on the `Changing` case's `if (!changing)` now unions
in every subsequent above-threshold tick's region while the episode
continues; and the `WaitForStable -> Changing` resumption branch unions
in that tick's region too, rather than only flipping `state_` back.
`triggerChangeScore_` (and `beforeFrame_`) are deliberately untouched --
a single percentage has no sensible way to "accumulate" the way a
bounding box does, so Phase 14's "triggering tick only" reasoning for
`changeScore` still stands; this phase is scoped to `changedRegion`
alone.

A tick's `changedRegion` can be non-null even when it's *not* above
threshold -- `ChangeDetector::compareWithRegion()` reports one for any
nonzero changed-pixel count, independent of `changeThresholdPercent_`
(see its own comment in `change_detector.cpp`) -- so `UnionRegion()` is
only ever called from a branch that already knows `changing` is true;
a sub-threshold tick's region, wherever it shows up (including the
final, stability-confirming tick itself), still never contributes,
the same incidental-noise reasoning Phase 14 already established.

Renamed `ResumedMotionDoesNotOverwriteTheOriginalTrigger` to
`ResumedMotionExtendsTheRegionButNotTheOriginalChangeScore` and updated
its expectation from the bare triggering region to the union of the
triggering and resumption regions (its `changeScore` assertion is
unchanged). Added `CommitEventRegionIsTheUnionOfEveryChangingTicksRegion`
(three consecutive real `Changing` ticks, each with a distinct region,
confirming the commit's region is their union) and
`SubThresholdTicksDoNotContributeToTheAccumulatedRegion` (a non-null
region on the tick that drops below threshold and starts
`WaitForStable`, confirming it's excluded). The existing
`CommitEventReflectsTheRegionFromTheTriggeringTick` needed no change --
it only ever exercises a single `Changing` tick, so the union of one
region is still just that region.

**Verified**: clean `ctest` suite (214, up from 212) passed before and
after, clean under `-Wall -Wextra -Wshadow -Wpedantic -Werror`. Removed
both `UnionRegion()` call sites (collapsing the `Changing`/`WaitForStable`
branches back to flipping `state_` alone, and deleting the
now-unused helper) and got exactly the two new accumulation tests fail,
each showing the stale triggering-tick-only region instead of the
expected union -- the other ten `StateMachineTest` cases, including
`SubThresholdTicksDoNotContributeToTheAccumulatedRegion`, correctly kept
passing since none of them exercise more than one real `Changing` tick.
Restored both call sites and the helper, rebuilt, and reconfirmed the
full suite green again.

## Phase 60: `--ignore-region` could only ever name one exclusion zone

Phase 58 gave `ChangeDetector` a way to exclude a rectangle of the
frame from detection entirely -- a second monitor, a blinking status
LED, a wall clock -- but only one. `Config::ignoreRegion` was a single
`std::optional<cv::Rect>`, and the matching `--ignore-region` flag
simply overwrote whatever value a previous occurrence (or a `--config`
file) had set, the same "last one wins" rule every other flag in this
project already follows. That's the right rule for a flag with exactly
one sensible value at a time (`--threshold`, `--output-dir`), but
`--ignore-region` isn't one of those: a real desk shot can easily have
more than one of these distractions in frame at once -- a monitor in
one corner *and* a wall clock in another -- and there was no way to
exclude both, only whichever one was typed last. Comparable
motion-detection software doesn't have this limit either: security-
camera NVR software's own "privacy masks"/"exclusion zones" (the same
prior art Phase 58 already pointed to) are routinely plural, not
singular, for exactly this reason.

Changed `Config::ignoreRegion` to `Config::ignoreRegions`, a
`std::vector<cv::Rect>` (default empty, excluding nothing -- the same
behavior an unset `--ignore-region` already had), and
`ChangeDetector`'s own third constructor argument from
`std::optional<cv::Rect>` to `std::vector<cv::Rect> ignoreRegions`
(default `{}`). `ChangeDetector::changedMask()`'s masking step is now a
loop over that list instead of a single `if`: each region is clipped to
the mask's own bounds independently, with `cv::Rect`'s `&` operator
exactly as before, so one region landing partially or entirely outside
the frame doesn't affect whether another, fully in-bounds region still
gets masked.

`config.cpp`'s `--ignore-region` branch changed from an assignment to a
`push_back`, making it the one flag in this project that's genuinely
repeatable rather than "last one wins" -- and, since `parseArgs`
already splices a `--config` file's tokens in ahead of the real command
line's (see `config.hpp`'s own comment), that same accumulation applies
across the two: a `--config` file's own region(s) and the real command
line's `--ignore-region`(s) are now both kept, not one replacing the
other. No other flag in this project works this way, so this is
deliberately the one documented exception to the "command line
overrides the file" rule stated for every other flag.

Updated `tests/test_change_detector.cpp`'s existing `ignoreRegion`
tests to pass a one-element list instead of a bare `cv::Rect`, and
added `TwoRegionsAreBothExcludedAtOnce` (two separate changed areas,
each inside its own, independently-clipped ignore region, confirming
both are excluded at once rather than just the first). Renamed
`tests/test_config.cpp`'s `IgnoreRegionDefaultsToNullopt`/
`OverridesIgnoreRegion` to `IgnoreRegionDefaultsToEmpty`/
`SetsIgnoreRegion` to match the new type, and added
`RepeatedIgnoreRegionFlagsAllAccumulate` (two `--ignore-region` flags on
one command line, confirming both land in `ignoreRegions` in order) and
rewrote `CommandLineIgnoreRegionOverridesConfigFile` as
`IgnoreRegionAccumulatesAcrossConfigFileAndCommandLine` (a `--config`
file's region plus a real command-line region, confirming both are kept
rather than the second replacing the first).

**Verified**: confirmed load-bearing on both sides -- temporarily
collapsed `changedMask()`'s loop down to only ever masking
`ignoreRegions_[0]` and got exactly `TwoRegionsAreBothExcludedAtOnce`
fail (the single-region tests, which never exercise a second region,
correctly still passed); restored, then separately reverted
`config.cpp`'s `push_back` back to a plain assignment and got exactly
`RepeatedIgnoreRegionFlagsAllAccumulate` and
`IgnoreRegionAccumulatesAcrossConfigFileAndCommandLine` fail, each
showing only the last region instead of every one of them; restored
both fixes and reconfirmed the full `ctest` suite (216 tests, up from
214) green, clean under `-Wall -Wextra -Wshadow -Wpedantic -Werror`.
Also ran the real `palim` binary directly with two `--ignore-region`
flags against a nonexistent device: both parsed without error, and
execution reached the same "Failed to open camera" `--check` already
reports for a bad device path, confirming the repeated flag doesn't
trip any parse-time rejection end to end.

## Phase 61: `--headless` runs the real pipeline with no display at all

Phase 52 added `--check`, so a camera/device-path problem could be
confirmed from a plain SSH session with no X forwarding -- but `--check`
only ever confirms the camera opens, then exits; it never runs the real
capture/detection/storage pipeline at all. `--dry-run` (Phase 42) does
run that full pipeline, but still shows the live preview window, so it
still needs `DISPLAY`/`WAYLAND_DISPLAY` set, same as a real run. Between
those two, there was no way to run palim's actual purpose -- watching a
desk and writing real commits -- on a machine with no graphical session
ever running at all: a camera-only, always-on box with no desktop
environment, not one running unattended behind an *existing* graphical
login (the only case the systemd section's existing user-unit sample,
Phase 40, has an answer for). The exact same gap, and the exact same
fix, as the sibling focus-monitor project's own `--headless`.

Added `Config::headless` (default `false`) alongside the existing
`dryRun`/`check` fields. `main.cpp` skips the display-availability
check for it the same way it already does for `--check` (both now
appear in that condition), never calls `cv::namedWindow()`, and in the
main thread's own loop -- the only place any of the three worker
threads' own logic (capture, change detection, commit writing) ever
touches `highgui` -- replaces the `cv::imshow()`/`cv::waitKey()`/Esc
handling with a plain `std::this_thread::sleep_for()` wait for
`ShutdownFlag`. The capture thread still updates the shared
`displayFrame` unconditionally either way; that one `cv::Mat` header
assignment per frame is cheap enough that a second code path in a
*different* thread, just to skip it, isn't worth the risk of the two
threads' behavior silently drifting apart later. `cv::destroyAllWindows()`
at the end is skipped too, under the same caution
`displayAvailable()`'s own comment already gives `cv::namedWindow()`
itself: nothing here has verified any `highgui` call is safe to make
without a display actually reachable, so none are called at all rather
than trusting one to be a harmless no-op. A `--headless` session's only
ways to end are the same two non-keypress paths a real session already
has: `Ctrl-C`/`SIGTERM` (`ShutdownFlag`), or the camera disconnecting
(`ConsecutiveFailureGuard`, in the capture thread) -- there's no Esc to
read, since there's no window to read it from.

Added `HeadlessFlagDefaultsToFalse`/`HeadlessFlagIsAccepted` to
`tests/test_config.cpp`, mirroring the existing `--check`/`--dry-run`
tests, plus `DryRunAndHeadlessCanBothBeSet`/`CheckAndHeadlessCanBothBeSet`
confirming `parseArgs` treats all three as independent (main.cpp's own
`--check` early-return is what actually makes `--headless` irrelevant
in that specific combination -- that's main.cpp's business, not
`parseArgs`'s to enforce).

**Verified**: confirmed load-bearing -- temporarily renamed the
`--headless` branch in `config.cpp` to a different flag string and got
exactly the three tests that pass `--headless` fail
(`HeadlessFlagIsAccepted`, `DryRunAndHeadlessCanBothBeSet`,
`CheckAndHeadlessCanBothBeSet`; `HeadlessFlagDefaultsToFalse`, which
never passes it, correctly kept passing); restored and reconfirmed the
full `ctest` suite (220 tests, up from 216) green, clean under
`-Wall -Wextra -Wshadow -Wpedantic -Werror`. Ran the real `palim`
binary directly in this container (no `DISPLAY`/`WAYLAND_DISPLAY` set,
no real camera): without `--headless`, `./build/palim --device
/dev/video99` fails with the "no display available" error, as before;
with `--headless` added, the exact same command skips that error
entirely and reaches the camera-open failure instead ("Failed to open
camera at /dev/video99") -- direct, end-to-end proof the display check
is genuinely skipped for this flag's own code path, not coincidentally
unreached. `--help`'s usage line lists the new flag.

## Phase 62: `RingBuffer(0)` segfaulted instead of rejecting a nonsensical capacity

`ring_buffer.hpp`'s `RingBuffer<T>` is a generic, fixed-capacity circular
buffer -- `FrameHistory`'s own storage, and the thing `--frame-history-
capacity` actually sizes -- but its constructor never checked that
`capacity` was anything in particular. A capacity of zero builds a
zero-size `std::vector<T>` and then immediately breaks both of `push()`'s
own invariants on the very first call: `buffer_[writeIndex_]` has no
valid index at all to write to (there's no element zero of an empty
vector), and `writeIndex_ = (writeIndex_ + 1) % capacity_` divides by
zero. Neither is a "weird value that happens to work out" -- both are
undefined behavior, confirmed directly: a standalone `RingBuffer<int>(0)`
followed by one `push()`, built with
`-fsanitize=address,undefined`, segfaulted inside `push()` on a
null-pointer write, exactly where the out-of-bounds index resolves to.

Not reachable today through this project's own real call path --
`config.cpp`'s `--frame-history-capacity` parsing already rejects
anything less than 1 via `parseIntAtLeast(arg, value, 1)`, and
`FrameHistory`'s constructor passes that value straight through -- the
same "latent, not yet triggered" shape as Phase 33/34's own preemption
races before anything concretely collided with them. But a generic,
reusable container used by exactly one caller today isn't guaranteed to
stay that way, and nothing about `RingBuffer` itself should depend on
every current and future caller independently rediscovering "never
pass zero" instead of the constructor simply refusing to build an
unusable object in the first place.

Fixed by having the constructor throw `std::invalid_argument` when
`capacity` is zero, matching the exception type `config.cpp`'s own
validation already throws for every other "this argument doesn't make
sense" case in this codebase.

Added `RingBuffer.ZeroCapacityThrowsInsteadOfLeavingAnUnusableBuffer` to
`tests/test_ring_buffer.cpp`.

**Verified**: confirmed load-bearing -- temporarily removed the new
check and got exactly that one new test fail; restored it and
reconfirmed the full `ctest` suite (221 tests, up from 220) green,
clean under `-Wall -Wextra -Wshadow -Wpedantic -Werror`. Separately
rebuilt the standalone zero-capacity repro above with the fix in place:
it now throws `std::invalid_argument("RingBuffer capacity must be at
least 1")` and cleanly aborts via an uncaught exception instead of
segfaulting.

## Phase 63: a bad `--output-dir` crashed the whole process instead of reporting a clean error

Found rereading `main.cpp`'s storage thread fresh: `SnapshotWriter`'s
constructor calls `std::filesystem::create_directories(outputDir_)`
with nothing around it to catch a failure, and `main.cpp` constructs
one via `snapshotWriter.emplace(config.outputDir, config.maxCommits)`
inside `storageThread`'s own lambda, also with no `try`/`catch`. If
`--output-dir` names a path `create_directories` can't actually turn
into a directory -- a regular file already sitting there, a read-only
parent, a permissions problem -- that throws
`std::filesystem::filesystem_error` straight out of the constructor,
and from there straight out of a `std::thread`'s entry function with
nothing above it to catch it. The C++ standard doesn't let an exception
escape a thread's function and keep running: it calls
`std::terminate()`, which aborts the *entire* process, including the
still-running capture and processing threads, mid-session.

This is the exact same hazard class Phase 27 already fixed for
`write()`'s own `create_directories` call (a stray file occupying the
"NNN" path a commit needs to become) -- just one level up, in the
constructor, and never covered by that fix: every test written against
`SnapshotWriter` since (including Phase 27's own) constructs it against
a plain, freshly-`remove_all`'d temp directory, so the constructor's
own `create_directories` call has never once been exercised against a
path collision.

Confirmed directly with a standalone program linked against
`palim_lib`: pointed a fresh `SnapshotWriter`'s constructor at a path
with a regular file already sitting at it (the same collision shape
Phase 27's own test uses, just one level up) and watched it abort with
`terminate called after throwing an instance of
'std::filesystem::__cxx11::filesystem_error'` -- confirming this isn't
a theoretical gap but a real, reproducible crash.

Fixed in `main.cpp`, not `snapshot_writer.cpp`: wrapped the
`snapshotWriter.emplace(...)` call in `storageThread`'s lambda in a
`try`/`catch` for `std::filesystem::filesystem_error`. On catch, prints
a clear `std::cerr` message naming the path and the underlying error
(matching every other startup-failure message in this file), sets a new
`outputDirFailed` atomic (the same shape as the existing
`cameraDisconnected` atomic right above it in the source), calls
`palim::ShutdownFlag::instance().request()` to cleanly stop the capture
and processing threads the exact same way a camera disconnect already
does, and returns from the lambda early -- skipping the `while (true)`
loop entirely rather than ever touching `snapshotWriter` again. `main()`
checks `outputDirFailed` right after joining all three threads and
returns exit code `1` (the same "a startup error, don't bother
retrying" code every other unrecoverable startup failure in this
function already uses), checked ahead of `cameraDisconnected`'s own
`2` -- the two can't both be true in practice (the camera opens long
before the storage thread ever runs), but the one
`Restart=on-failure` should never retry wins if they somehow were.

**Verified**: confirmed load-bearing with the same standalone-program
approach used to find the bug -- replaced the bare `emplace()` call
with the exact `try`/`catch` now in `main.cpp` and reran the identical
path-collision repro: it now prints `Failed to create --output-dir
"...": filesystem error: ...` and returns cleanly instead of aborting.
Full `ctest` suite (221 tests, unchanged -- `main.cpp` itself has no
test coverage of its own, the same established gap every other
camera-dependent piece of it already has) still green after a clean
rebuild, clean under `-Wall -Wextra -Wshadow -Wpedantic -Werror`. Also
ran the real `palim` binary directly against `--help`, an unrecognized
flag, `--check`, and `--headless` (all exercised before `main.cpp`
ever reaches the storage thread in this camera-less container) to
confirm none of those paths regressed.

## Phase 64: both binaries' usage strings omitted the `-v`/`-h` short flags

Found rereading `main.cpp` and `timeline_main.cpp` fresh, right after
checking README's own flag table: `config.cpp`'s `parseArgs` has always
accepted `--help`/`-h` and `--version`/`-v` as equivalent (`arg ==
"--help" || arg == "-h"`, and the same shape for `--version`/`-v`), and
`timeline_format.cpp`'s `parseTimelineArgs` does the exact same thing
for `palim-timeline` -- README's own flag table (`` `--version` / `-v` ``,
`` `--help` / `-h` ``) and Running section (`palim-timeline --help  #
or -h`) both already document the short forms consistently. But
`main.cpp`'s own `printUsage()` -- shared, by its own comment, between
the `--help` path and the argument-error path specifically "so the two
can't end up listing a different set of flags from each other" -- only
ever printed `[--version] [--help]`, and `timeline_main.cpp`'s own
`printUsage()` only `[--version] [--help]` too, both silently dropping
the short forms that comment's whole stated purpose was to keep from
ever drifting out of sync with. The exact same staleness, in the exact
same kind of shared usage-string function, already found and fixed in
the sibling focus-monitor project's `PrintUsage()` a few days ago.

Changed both strings to `[--version|-v] [--help|-h]`, matching the
"flag / short-flag" pairing README already uses for both. Confirmed
with the real binaries: `palim --help`, `-h`, `--version`, and `-v` all
still behave exactly as before (same output, same exit codes), and
both `palim --help` and `palim --bogus-flag`'s argument-error path now
print the short forms too -- same for `palim-timeline --help`/`-h`.
Full `ctest` suite (221 tests, unchanged -- this only changes two
literal strings, and neither binary's usage text has its own unit
test) still green after a clean rebuild, clean under `-Wall -Wextra
-Wshadow -Wpedantic -Werror`. CI's own smoke tests only check `palim
--help`'s exit code and a `^Usage: palim ` prefix match (confirmed by
reading `build-and-test.yml` directly), and `palim-timeline --help`'s
exit code alone -- neither greps for the full string, so this needed
no CI changes.

## Phase 65: `--headless`'s own system-wide systemd unit was described but never provided

Found rereading README's systemd section fresh, right after `camera.cpp`,
`commit_metadata.cpp`, and `git_info.cpp` all turned up nothing: the
section explains that `--headless` (Phase 61) lets an always-on,
camera-only box with no desktop environment register palim as a
system-wide unit (`/etc/systemd/system/`) instead of the sibling user
unit -- but `packaging/systemd/` only ever held `palim.service`, the
user unit the prose itself calls "instead of". A reader following that
paragraph had no actual file to copy, only a description of one,
exactly the same documentation-without-a-worked-example gap
focus-monitor's own README had for its `--headless` flag until that
sibling project's `packaging/systemd/focus-monitor-headless.service`
closed it a few days ago.

Added `packaging/systemd/palim-headless.service`, mirroring
focus-monitor's headless unit's own reasoning for everything that
differs from the sibling user unit: no `After=graphical-session.target`
(headless never needs a display), a hardcoded `/opt/palim` path instead
of `%h` (a system unit has no implicit `%h` until `User=` is set, and
then only to that account's own home, not whichever account installs
the file), a non-root `User=palim`/`Group=video` (this project only
ever opens a V4L2 device and writes `commits/NNN/`, and a system unit
defaults to root otherwise), and `WantedBy=multi-user.target` instead
of `graphical-session.target`. Kept the same
`Restart=on-failure`+`SuccessExitStatus=1`+`RestartSec=5` combination
every other unit in this account's projects already uses, for the same
reason: exit codes 0/1 are both something retrying won't fix, leaving
exit code 2 (the camera disconnecting mid-session) as the one case
actually worth restarting for.

Verified with `systemd-analyze verify packaging/systemd/palim-headless.service`:
failed first pointing at the real gap this unit's own `ExecStart`
depends on existing (`/opt/palim/build/palim` not present on this
machine), then passed cleanly (exit 0) once a temporary `ln -s
/home/user/palim /opt/palim` symlink (removed again immediately after)
gave it a real binary to find at that path -- confirming the check
reached the point of validating `ExecStart` itself, not just the unit's
syntax. Added the matching README section (a `cp`/`systemctl --user`
install snippet's system-wide equivalent: `sudo cp` into
`/etc/systemd/system/`, `sudo systemctl enable --now`) right after the
existing paragraph that names this gap, the same way the sibling unit's
own install snippet already sits next to its own explanation.
