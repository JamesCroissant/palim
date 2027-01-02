# palim

**Git for the physical world.**

A camera tool that watches a desk (or workbench, or breadboard) through a
webcam, automatically detects when something physically changes, and
records the before/after state — the way `git commit` records a change in
code, without you having to stop and write it down yourself.

## Why

Software has `git diff`, `git log`, `git checkout`. Hardware and physical
experimentation don't have an equivalent: "was the USB hub in the loop
when this worked?", "what exposure setting was I using in that test?",
"what did the wiring look like before I changed it?" — normally you'd
have to remember, or stop and take a photo and write a note every time.

`palim` tries to remove that manual step. You just work; the camera
notices when the physical state has meaningfully changed, waits for
things to settle, and saves a record automatically.

The name comes from *palimpsest*: a manuscript whose earlier writing was
scraped away and written over, but never fully disappears — traces of the
previous layer remain visible underneath. That's the idea here: every
physical state, even the ones you've since changed, leaves a trace you
can go back and look at.

## Status

Early and incremental, by design. The current implementation proves the
core loop:

```
physical change on the desk → detected → before/after frames + metadata saved
```

See [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) for the full design
rationale and what's implemented.

## How it works

Capture, processing, and storage run on separate threads, connected by
thread-safe queues:

```
[capture thread]              [processing thread]                [storage thread]

Camera (raw V4L2:       FrameHistory (ring buffer of        SnapshotWriter
open/ioctl/mmap)         recent frames)                       (picks the sharpest
      │                        │                                "after" frame,
      ▼                        ▼                                writes before.jpg /
BlockingQueue<FrameSample> ─► ChangeDetector (changed %)         after.jpg /
      │                        │                                metadata.json)
      ▼                        ▼                                     ▲
 displayFrame            StateMachine (STABLE →                      │
 (for the GUI,             CHANGING → WAIT_FOR_STABLE)                │
 [main thread])                │                                     │
                                ▼                                     │
                         BlockingQueue<CommitEvent> ──────────────────┘
```

When the desk holds still for 2 seconds after a detected change, `palim`
writes a numbered commit:

```
commits/
└── 001/
    ├── before.jpg
    ├── after.jpg
    ├── after_annotated.jpg   # only when a changed region was localized
    └── metadata.json
```

```json
{
  "timestamp": "2026-09-15T09:22:08",
  "change_score": 42.5,
  "sharpness_score": 1197.52,
  "changed_region": {
    "region_x": 412,
    "region_y": 198,
    "region_w": 230,
    "region_h": 160
  },
  "camera": {
    "width": 1280,
    "height": 720,
    "exposure_auto": 1,
    "exposure_absolute": 220,
    "gain": 32,
    "white_balance_auto": 1,
    "white_balance_temperature": 4600
  },
  "git": {
    "available": true,
    "commit": "a91e32f...",
    "dirty_files": ["src/camera.hpp", "src/main.cpp"]
  }
}
```

The `camera` block comes from `VIDIOC_G_CTRL` at capture time — any
control the device doesn't support reads as `null` rather than failing
the whole commit. The `git` block reflects whatever repo `palim` is run
from (`git` subprocess calls in the current working directory) —
`available: false` if it's not run inside a Git repo, or `git` isn't
installed. `changed_region` is a bounding box around the pixels that
actually changed, covering every frame across the whole change (not
just whichever one happened to trigger detection) (`null` when nothing
crossed the detection threshold, or absent entirely in commits made
before this field existed) — when present, `after_annotated.jpg` shows
that box drawn on the "after" frame.

## Building

Requires a C++17 compiler, CMake ≥ 3.16, pthreads, Linux V4L2 headers
(already present on most distros via the kernel headers package),
OpenCV (`core`, `imgproc`, `highgui`, `imgcodecs`), and GTest for the
test suite (optional — see below).

```sh
# Debian/Ubuntu
sudo apt-get install libopencv-dev cmake build-essential linux-libc-dev libgtest-dev

cmake -S . -B build
cmake --build build
```

This produces three binaries: `palim` (the capture pipeline),
`palim-timeline` (the CLI viewer, below), and `palim_tests`.

## Testing

```sh
cmake --build build --target palim_tests
ctest --test-dir build            # or: ./build/palim_tests
```

Covers `ChangeDetector` (including changed-region bounding boxes),
`StateMachine` (including that its very first tick ever, even if it
already reads as "changing," can't start a commit cycle with no real
baseline frame to use as `before`), `RingBuffer`, `FrameHistory`,
`computeSharpness` (`frame_quality`: a perfectly uniform frame scores
exactly 0, a frame with real edge content scores above 0, and blurring
that same frame lowers its score -- the documented "higher means more
in-focus" contract pinned down with concrete content, not just two
already-noisy frames compared to each other), `BlockingQueue`
(including concurrent producer/consumer and ThreadSanitizer-clean
shutdown behavior), `GitInfo` (including `parseDirtyFiles`'s handling
of `git status --porcelain` lines -- ordinary entries, a rename kept as
one combined string, a trailing `\r`, lines too short to contain a
path, and `unquoteGitPath` reversing the double-quoting and C-escaping
git itself applies to any path containing a literal quote, backslash,
or non-ASCII byte -- against synthetic text, not just whatever this
repo's own working tree looks like at test time), `commit_metadata` parsing (including
`changed_region`, its `null` form, its absence in older commits,
dirty file paths containing a literal backslash or double quote, a
numeric field left empty by a write torn mid-field, and `listCommits`
ordering commits by their actual numeric ID rather than lexicographic
directory-name order once IDs cross a digit-width boundary like
999 → 1000 -- including when a stray, non-numeric directory sits
alongside IDs that have crossed such a boundary, which a plain
path-comparison fallback gets internally inconsistent rather than
just differently ordered),
CLI argument parsing (`parseArgs`), `displayAvailable` (whether
`DISPLAY`/`WAYLAND_DISPLAY` count as set), `Camera`'s failure paths (no
device present, a non-V4L2 device), and `palim-timeline`'s own output
formatting (`timeline_format`: hash truncation, the `?`-for-unsupported-
control convention, that a file going from dirty back to clean is
deliberately *not* reported, since that diff is one-directional by
design, that a resolution change between consecutive commits is
reported as one combined `WxH -> WxH` line rather than two separate
width/height lines, and the summary line's own singular/plural wording,
end-to-end (not gap-summed) span measurement across intermediate
commits, and graceful fallback to just the commit count when a
timestamp doesn't parse or the span would come out negative).
`Camera::grab()` against real hardware isn't covered here —
that needs an actual camera. Pass `-DPALIM_BUILD_TESTS=OFF` to `cmake`
to skip building the test suite (and its GTest dependency) entirely.

Runs automatically on every push and pull request via GitHub Actions
(`.github/workflows/build-and-test.yml`): installs the same
dependencies as the Building section above, then configures, builds,
and runs the full `ctest` suite -- no camera is available on that
runner, which is exactly why `Camera::grab()` itself stays out of
scope for both this suite and CI alike. `ctest` only ever runs
`palim_tests`, never `palim`/`palim-timeline` themselves, so CI also
smoke-tests the two real binaries directly: `palim --help`/`--version`,
an unrecognized flag, and a bare no-args run (this runner has no
display either, so that's as far as `palim` itself can get without a
camera); `palim-timeline --help`/`--version` and a nonexistent commits
directory (reported as "no commits found", not an error, which doesn't
need a camera or a display either).

## Running

```sh
./build/palim
```

Opens `/dev/video0` directly via V4L2 and shows a live preview. Press
**Esc**, or send `SIGINT`/`SIGTERM` (Ctrl-C, or a plain `kill`), to quit
-- both join the capture/processing/storage threads cleanly rather than
risking a commit left half-written mid-shutdown. Commits are written to
`commits/` in the current working directory as physical changes are
detected. If the camera is unplugged or its driver gets stuck, `palim`
gives up and shuts down after enough consecutive failed frame grabs in
a row (logging why), rather than spinning the capture thread at 100%
CPU forever.

A GUI session (`DISPLAY` or `WAYLAND_DISPLAY` set) is required to show
that preview window -- `palim` checks for one before ever opening the
camera and exits cleanly with an error if neither is set, rather than
starting the camera and all three worker threads only to abort when
`cv::namedWindow()` reaches for a display that isn't there.

`--headless` skips that requirement (and the preview window itself) so
the real capture/detection/commit loop can run on a machine with no
desktop environment at all -- see `--headless`'s own entry below.

### Exit codes

- `0`: a normal exit -- Esc (not applicable under `--headless`, which
  has no window to read it from), `Ctrl-C`/`kill`, `--help`,
  `--version`, or `--check` succeeding (confirming the camera opens,
  without ever running the capture pipeline), all intentional, nothing
  worth automatically retrying.
- `1`: a startup error (bad arguments, no display available -- skipped
  entirely under `--check`/`--headless`, see their own entries below --
  the camera failing to open, or `--output-dir` pointing somewhere that
  can't actually become a directory -- a regular file already there, a
  read-only parent, a permissions problem).
- `2`: the camera disconnected mid-session (gave up after enough
  consecutive failed frame grabs in a row). Kept distinct from `0`/`1`
  so a supervisor -- a systemd unit with
  `Restart=on-failure`+`SuccessExitStatus=1`, a watch script -- can
  tell "the user stopped it on purpose" apart from "the camera fell
  off the bus, this is worth restarting for" from the exit code alone.

### Running under systemd (optional)

The exit-code design above exists specifically to support this, but
until now nothing in this repo actually provided the packaging
artifact itself -- a sample user unit (mirroring the same
`Restart=on-failure`+`SuccessExitStatus=1` combination, and the same
reasoning, as focus-monitor's own) now lives at
`packaging/systemd/palim.service`:

```sh
cp packaging/systemd/palim.service ~/.config/systemd/user/
# Edit WorkingDirectory/ExecStart if this isn't checked out at ~/palim
systemctl --user enable --now palim.service
```

Like focus-monitor, this has to be a *user* unit (`~/.config/systemd/user/`),
not a system one, so it inherits the login session's own
`DISPLAY`/`WAYLAND_DISPLAY` rather than running with neither set --
exactly the condition `palim` already exits `1` for on its own (see
above), which `SuccessExitStatus=1` then treats as a normal,
non-retried stop rather than a crash loop.

A machine with no graphical login session at all -- a camera-only,
always-on box, not one running unattended behind an *existing* desktop
session -- has no `DISPLAY`/`WAYLAND_DISPLAY` to inherit in the first
place, so the user unit above would just exit `1` immediately every
time. Passing `--headless` on `ExecStart` instead lets the real
capture/detection/commit loop run with no display at all (see
`--headless`'s own entry below), so such a machine can register palim
as a system-wide unit (`/etc/systemd/system/`) instead of a user one,
without ever needing `graphical-session.target` -- a sample now lives at
`packaging/systemd/palim-headless.service`:

```sh
sudo cp packaging/systemd/palim-headless.service /etc/systemd/system/
# Edit WorkingDirectory/ExecStart if this isn't checked out at /opt/palim,
# and User= to a real, dedicated account added to the video group
# (usermod -aG video <user>) -- a system-wide unit defaults to root
# otherwise, which this project has no actual need for.
sudo systemctl enable --now palim-headless.service
```

All of that is configurable via flags instead of recompiling:

```sh
./build/palim --device /dev/video2 --width 640 --height 480 \
              --threshold 8 --stable-ms 1500 --output-dir /tmp/palim-commits
```

| Flag | Meaning | Default |
| --- | --- | --- |
| `--device` | V4L2 device path | `/dev/video0` |
| `--width` / `--height` | capture resolution | `1280` / `720` |
| `--threshold` | change-% that counts as "changing" | `5` |
| `--stable-ms` | how long the desk must hold still before committing | `2000` |
| `--output-dir` | where `commits/NNN/` snapshots are written | `commits` |
| `--frame-history-capacity` | recent frames `FrameHistory` keeps, to pick the sharpest "after" frame from | `90` (~3s at 30fps) |
| `--max-commits` | cap on how many `commits/NNN/` directories ever exist at once -- past it, the oldest are deleted after each new write | unlimited |
| `--pixel-diff-threshold` | minimum per-pixel intensity difference (after blurring) to count as "changed" -- not `--threshold` above, which is the *fraction* of pixels that then has to cross before the desk counts as "changing" | `25` |
| `--blur-kernel-size` | Gaussian blur kernel size applied before that pixel comparison, to filter sensor noise and small lighting flicker | `21` |
| `--ignore-region` | `x,y,w,h` rectangle (frame pixel coordinates) excluded from both the changed-% count and the bounding box -- for a part of the frame that changes on its own (a second monitor, a blinking status LED, a wall clock) and would otherwise read as permanent "changing" noise no amount of `--pixel-diff-threshold`/`--blur-kernel-size` retuning can filter out, since both already apply uniformly across the whole frame. Repeatable -- pass it more than once to exclude more than one such distraction at once; unlike every other flag above, a `--config` file's own region(s) and the real command line's are *both* kept, not one overriding the other | unset (nothing excluded) |
| `--max-consecutive-grab-failures` | how many consecutive failed camera grabs the capture thread tolerates before giving up and treating the camera as disconnected | `30` |
| `--dry-run` | run the full pipeline (camera, detection, live preview, console output) but never touch disk -- no `--output-dir` created, no `commits/NNN` written. For tuning `--threshold`/`--pixel-diff-threshold`/`--blur-kernel-size` against a real camera and room before committing to a real run | off |
| `--check` | confirm `--device`/`--width`/`--height` actually open a working camera, then exit -- never opens the preview window or starts the capture/detection/storage threads, so (unlike `--dry-run` above) it needs no `DISPLAY`/`WAYLAND_DISPLAY` at all. For a systemd `ExecStartPre` health check, or just confirming a camera/device-path change works from a plain SSH session with no X forwarding | off |
| `--headless` | run the real capture/detection/commit pipeline -- unlike `--check` above, which never starts it, and unlike `--dry-run` above, which still shows the live preview -- but never call `cv::namedWindow`/`cv::imshow`/`cv::waitKey`, so (like `--check`) it needs no `DISPLAY`/`WAYLAND_DISPLAY` at all. For an always-on, camera-only box with no desktop environment ever running, not one running unattended behind an *existing* graphical login (the only case the systemd section above otherwise has an answer for). The only ways to end a `--headless` session are the same two non-keypress paths a real session already has: `Ctrl-C`/`kill`, or the camera disconnecting | off |
| `--config` | load any of the flags above from a file instead of retyping them every run -- one flag (and its value, if any) per line, `#` starts a comment to the end of its line, blank/comment-only lines are ignored. A same-named flag that actually appears on the real command line always overrides the file's own value. When `--config` isn't given at all, `$HOME/.palim.conf` is loaded automatically if it exists | — |
| `--version` / `-v` | print `palim <commit>` (the exact commit this binary was built from) and exit `0` -- takes priority over every other flag except `--help` | — |
| `--help` / `-h` | print usage and exit `0` -- takes priority over every other flag, valid or not | — |

`--width`/`--height`/`--frame-history-capacity`/
`--max-consecutive-grab-failures` must be
positive, `--max-commits` must be >= 0 (0 is accepted -- the same
"unlimited" value it already defaults to, so a `--config`/
`$HOME/.palim.conf` setting a finite cap can still be overridden back
to unlimited from the real command line, the same way any other flag's
file setting can be overridden), `--stable-ms` must be >= 0, `--threshold` must be a finite
number >= 0, `--pixel-diff-threshold` must be between 0 and 254, and
`--blur-kernel-size` must be a positive odd number -- each is rejected
at parse time rather than silently accepted (a negative width/height
would otherwise become a huge unsigned value in the V4L2 format
request, a non-positive frame-history capacity would divide by zero on
the very first frame pushed into it, a negative stable duration would
commit on essentially the next tick instead of waiting for real
stability, `nan`/`inf`/negative parse cleanly as doubles but mean
nothing as a threshold, 255 or above could never be exceeded by an
8-bit pixel difference and would silently disable change detection
instead of failing loudly, and an even or non-positive blur kernel size
would otherwise crash with an uncaught OpenCV assertion the first time
a frame is processed instead of being rejected up front).
`--ignore-region` must be exactly 4 comma-separated integers (`x,y,w,h`),
`x`/`y` >= 0 and `w`/`h` >= 1 -- a negative origin or a zero-or-negative
area excludes nothing meaningful, so it's rejected rather than silently
accepted as a no-op. Not checked against the actual capture
resolution at parse time (the real frame size isn't known yet, and a
camera can report a different resolution than requested anyway) --
a region that ends up partially or entirely outside the real frame is
simply clipped to whatever overlaps it, down to excluding nothing at
all, rather than being rejected. Each `--ignore-region` occurrence is
validated and clipped independently of every other one, so passing
`--ignore-region 0,0,50,50 --ignore-region 600,0,50,50` excludes both
corners at once, not just whichever one happened to be typed last.

`--config` lets a preferred set of the flags above live in a file
instead of being retyped on every run:

```sh
# ~/.palim.conf
--device /dev/video2
--threshold 8           # this desk's own lighting needs a higher bar
--output-dir /tmp/palim-commits
```

```sh
./build/palim --config ~/.palim.conf
```

Any of the same flags also passed on the real command line still win
over the file's own value -- `--config` just fills in whatever the
command line doesn't already specify, not the other way around.

`--device`, `--output-dir`, and `--config`'s own `PATH` all expand a
leading `~` (bare, or followed by `/...`) to `$HOME`, the same shorthand
a real interactive shell already expands on its own for a value typed
directly on the command line -- but a value read back out of a
`--config` file (no shell involved at all), or this program launched
from a context that never runs through a shell in the first place (a
systemd unit's plain `ExecStart=`), never got that courtesy before. So
`--output-dir ~/palim-commits` inside `~/.palim.conf` above now resolves
to the real home directory, not a literal directory named `~` created
under wherever `palim` happens to be run from. `~username` (a different
user's home directory) is left exactly as written.

If `--config` is never passed at all, `$HOME/.palim.conf` is loaded
automatically when it exists (and simply ignored, not an error, when it
doesn't -- not having set one up yet is the ordinary case):

```sh
./build/palim
```

is then equivalent to `./build/palim --config ~/.palim.conf` above, with
no flag needed at all. An explicit `--config PATH`, or the same flag on
the real command line, still overrides this default file exactly the
same way either one overrides an explicit `--config`'s own file.

Left running unattended, `commits/` only ever grows -- two JPEGs (three
with a localized region, see `--threshold` above) per commit, with no
upper bound on how many commits ever accumulate. `--max-commits`
caps it: once exceeded, the oldest commits are deleted (directory and
all) after each new write, newest-first preserved. Omit it (the
default) to keep every commit forever, same as before this flag
existed.

Developed against a Logitech/Logicool C270 on Linux; any UVC webcam that
supports YUYV capture should work. Linux-only — there's no cross-platform
abstraction here on purpose (see the project's own learning goals in
`docs/ARCHITECTURE.md`).

### Viewing the timeline

```sh
./build/palim-timeline            # reads ./commits by default
./build/palim-timeline path/to/commits
./build/palim-timeline --help     # or -h
./build/palim-timeline --version  # or -v
```

Prints a one-line summary (how many commits, and the span from the
first to the last) right after the header, then each commit's change
score, sharpness, changed region (when one was localized), camera
settings, and Git state in order, calling out any camera setting or Git
state (commit hash, newly modified files) that changed since the
previous commit:

```
Experiment Timeline

12 commits over 2h 42m

#001  2026-12-22T09:00:00
  change: 12.3%   sharpness: 500.1
  camera: 1280x720
  ...
```

The span is measured end to end (first commit's timestamp to the
last's), not summed across the gaps between consecutive commits, and is
left off entirely -- showing just the commit count -- for a single
commit, or when a timestamp can't be parsed back (a hand-edited or
corrupted `metadata.json`, or one written before the `"timestamp"`
field existed at all). `--help`/`-h` takes priority over the positional
directory argument, the same way `palim`'s own `--help` does;
`--version`/`-v` prints `palim-timeline <commit>` and exits `0`, same as
`palim`'s own `--version` (`--help` wins if both are somehow passed
together).

## Roadmap

Sections referenced below are from the original project spec; see
`docs/ARCHITECTURE.md` for how they map onto the code.

- [x] Change detection + stable-state commit loop (Phase 1)
- [x] Ring buffer + best-frame selection (Phase 1.5)
- [x] Raw V4L2 capture (open/ioctl/mmap) instead of `cv::VideoCapture` (Phase 2)
- [x] Multithreaded capture / processing / storage pipeline (Phase 3)
- [x] Git integration (pair each physical commit with the current
      `git rev-parse HEAD` and dirty-file list) (Phase 4)
- [x] Richer V4L2 metadata (exposure, gain, white balance) per commit (Phase 5)
- [x] Timeline CLI (`palim-timeline`) (Phase 6)
- [x] "What changed?" diffing for Git state (commit + dirty files) between commits (Phase 6.1)
- [x] GTest suite covering all of the above (Phase 7)
- [x] Changed-region localization: bounding box of *where* the frame changed, drawn on a saved `after_annotated.jpg` (Phase 8)
- [x] CLI flags for camera device, resolution, change threshold, stable duration, output directory, and frame-history capacity, instead of recompiling, each validated at parse time (Phase 9)
- [x] Clean shutdown on `SIGINT`/`SIGTERM`, joining all three threads instead of risking a half-written commit (Phase 10)
- [x] Restarting `palim` against an existing `commits/` directory resumes numbering instead of overwriting earlier commits (Phase 11)
- [x] The capture thread gives up cleanly (instead of busy-spinning forever) after enough consecutive failed frame grabs in a row — a disconnected camera or a stuck driver (Phase 12)
- [x] `--max-commits` bounds disk usage for an unattended, long-running `palim` by pruning the oldest commits once the cap is exceeded (Phase 17)
- [x] `--pixel-diff-threshold`/`--blur-kernel-size` expose `ChangeDetector`'s own sensitivity and noise-filtering knobs, each validated at parse time (Phase 26)
- [x] A commit that fails to write (disk full, permissions, a blocked path) is reported instead of silently claiming success, and can no longer crash the whole capture/processing/storage pipeline (Phase 27)
- [x] `palim-timeline --help`/`-h` prints usage instead of being silently misread as the commits directory (Phase 28)
- [x] A dirty file whose name contains a quote, backslash, or non-ASCII byte is recorded under its real name instead of git's own quoted/escaped text (Phase 32)
- [x] `--max-consecutive-grab-failures` exposes the capture thread's camera-disconnect threshold, instead of recompiling (Phase 39)
- [x] A sample systemd user unit (`packaging/systemd/palim.service`), backing the exit-code design's own `Restart=on-failure`+`SuccessExitStatus=1` story with an actual packaging artifact instead of just a rationale (Phase 40)
- [x] `--version`/`-v` on both `palim` and `palim-timeline`, reporting the exact commit each binary was built from instead of an unmaintained semantic version (Phase 41)
- [x] `--dry-run` runs the full pipeline (camera, detection, live preview) without ever touching disk, for tuning detection flags before a real unattended run (Phase 42)
- [x] CI smoke-tests the real `palim`/`palim-timeline` binaries directly (--help/--version/an unrecognized flag/a nonexistent commits directory), not just `palim_tests`'s own unit tests (Phase 44)
- [x] An implausible `width`/`height` in a hand-edited `metadata.json` (far outside `int`'s range, or `nan`/`inf`) falls back to `0` instead of overflowing the narrowing cast that reads it back (Phase 46)
- [x] A negative or zero `width`/`height` in a hand-edited `metadata.json` falls back to `0` too, matching every real capture's own `>= 1` validation instead of being read back as a literal nonsensical dimension (Phase 47)
- [x] `grab()` checks the V4L2 driver's own buffer index against how many buffers it actually mapped before using it, instead of trusting it unconditionally for an out-of-bounds vector access (Phase 48)
- [x] `--config PATH` loads any of the above flags from a file instead of retyping them every run, with a same-named command-line flag always overriding the file's own value (Phase 49)
- [x] `metadata.json`'s JSON escaping covers every control character RFC 8259 requires, not just `"` and `\` -- a dirty file name containing a raw newline/tab no longer produces invalid JSON (Phase 50)
- [x] `$HOME/.palim.conf` is loaded automatically when `--config` isn't passed at all, so a persistent preference never has to be typed out on every run (Phase 51)
- [x] `--check` confirms the camera actually opens and exits, without ever needing a display or starting the capture pipeline -- for a systemd `ExecStartPre` check or a plain SSH session with no X forwarding, which even `--dry-run` can't do since it still runs the live preview window (Phase 52)
- [x] `--device`, `--output-dir`, and `--config`'s own `PATH` all expand a leading `~` to `$HOME`, the same courtesy a real shell already gives a value typed on the command line but never extends to a `--config` file's own value or a shell-less launch context (Phase 54)
- [x] `palim-timeline` prints a one-line summary (commit count, and the end-to-end span from the first commit to the last) right after its header, instead of making the commit count and overall duration something you have to work out by scrolling and reading timestamps by hand (Phase 55)
- [x] A dirty file name containing a literal `]` (an ordinary, valid filename character) no longer truncates `palim-timeline`'s whole `dirty_files` list down to nothing (Phase 57)
- [x] `--ignore-region x,y,w,h` excludes a rectangle of the frame (a second monitor, a blinking status LED, a wall clock) from both the changed-% count and the bounding box, for a part of the frame that changes on its own and no amount of `--pixel-diff-threshold`/`--blur-kernel-size` retuning can filter out (Phase 58)
- [x] `changed_region` covers the whole change, not just wherever it happened to be on the single frame that first crossed the threshold -- a change spanning several frames before settling down now gets the union of every one of those frames' own regions (Phase 59)
- [x] `--ignore-region` is repeatable, so more than one distraction (a second monitor *and* a wall clock) can each get their own exclusion zone at once, instead of only ever the single region the flag could previously name (Phase 60)
- [x] `--headless` runs the real capture/detection/commit pipeline with no display at all, instead of only `--check`'s one-shot camera check or `--dry-run`'s tuning aid (which still needs a display for its own preview window) -- for an always-on, camera-only box with no desktop environment ever running (Phase 61)
- [x] `RingBuffer`, the generic container `FrameHistory` is built on, rejects a zero capacity with a clean exception instead of segfaulting on its first `push()` (Phase 62)
- [x] A `--output-dir` that can't actually become a directory (a regular file already there, a read-only parent, a permissions problem) is reported and shuts down cleanly, instead of crashing the whole process via an uncaught exception out of the storage thread (Phase 63)
- [x] `palim`'s and `palim-timeline`'s own `--help`/argument-error usage strings show the `-v`/`-h` short flags both binaries have always accepted, instead of only the long forms (Phase 64)
- [x] A sample system-wide systemd unit (`packaging/systemd/palim-headless.service`) for `--headless`'s own always-on, camera-only box, instead of only describing that case in prose with no actual file to install (Phase 65)
- [ ] Physical-side "what" changed (object recognition, beyond the bounding box above)
- [ ] "Possible cause" debugging suggestions

## License

Apache License 2.0 — see [`LICENSE`](LICENSE).
