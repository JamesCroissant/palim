#include "config.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace palim {

namespace {

int parseInt(const std::string& flag, const std::string& value) {
    try {
        std::size_t consumed = 0;
        const int parsed = std::stoi(value, &consumed);
        if (consumed != value.size()) {
            throw std::invalid_argument("");
        }
        return parsed;
    } catch (const std::exception&) {
        throw std::invalid_argument(flag + " expects an integer, got '" + value + "'");
    }
}

// Like parseInt, but rejects anything below `min` -- a negative or zero
// value is nonsense for a pixel dimension or a millisecond duration, and
// a negative width/height specifically would otherwise get cast to a
// huge V4L2_FMT __u32 (Camera::setFormat) rather than fail loudly here.
int parseIntAtLeast(const std::string& flag, const std::string& value, int min) {
    const int parsed = parseInt(flag, value);
    if (parsed < min) {
        throw std::invalid_argument(flag + " must be >= " + std::to_string(min) + ", got '" + value + "'");
    }
    return parsed;
}

// Like parseInt, but rejects anything outside [min, max] -- used for
// --pixel-diff-threshold, where both ends matter: negative is nonsense
// for an absolute pixel-intensity difference, and 255 or above could
// never be exceeded by an 8-bit diff (cv::threshold's src > thresh would
// never hold), silently disabling change detection instead of failing
// loudly.
int parseIntInRange(const std::string& flag, const std::string& value, int min, int max) {
    const int parsed = parseInt(flag, value);
    if (parsed < min || parsed > max) {
        throw std::invalid_argument(flag + " must be between " + std::to_string(min) + " and " +
                                     std::to_string(max) + ", got '" + value + "'");
    }
    return parsed;
}

// cv::GaussianBlur requires its kernel size to be a positive odd integer
// (or exactly 0, meaning "derive it from sigma" -- not an option here,
// since ChangeDetector always passes sigma 0 too). Rejected here rather
// than left to surface as an uncaught cv::Exception assertion failure
// out of ChangeDetector::preprocess the first time a frame is processed.
int parsePositiveOddInt(const std::string& flag, const std::string& value) {
    const int parsed = parseIntAtLeast(flag, value, 1);
    if (parsed % 2 == 0) {
        throw std::invalid_argument(flag + " must be odd, got '" + value + "'");
    }
    return parsed;
}

// Parses --ignore-region's "x,y,w,h" value: exactly 4 comma-separated
// integers, x/y non-negative (a rectangle can't start off-frame in a
// way that means anything -- ChangeDetector clips against the actual
// frame at comparison time anyway, so there's nothing for a negative
// origin to express that 0 doesn't already), w/h strictly positive (a
// zero-or-negative-area rectangle excludes nothing, so it's nonsense to
// ask for one rather than just omitting the flag).
cv::Rect parseRect(const std::string& flag, const std::string& value) {
    std::vector<std::string> parts;
    std::stringstream ss(value);
    std::string part;
    while (std::getline(ss, part, ',')) {
        parts.push_back(part);
    }
    if (parts.size() != 4) {
        throw std::invalid_argument(flag + " expects x,y,w,h, got '" + value + "'");
    }
    const int x = parseIntAtLeast(flag, parts[0], 0);
    const int y = parseIntAtLeast(flag, parts[1], 0);
    const int w = parseIntAtLeast(flag, parts[2], 1);
    const int h = parseIntAtLeast(flag, parts[3], 1);
    return cv::Rect(x, y, w, h);
}

double parseDouble(const std::string& flag, const std::string& value) {
    try {
        std::size_t consumed = 0;
        const double parsed = std::stod(value, &consumed);
        if (consumed != value.size()) {
            throw std::invalid_argument("");
        }
        return parsed;
    } catch (const std::exception&) {
        throw std::invalid_argument(flag + " expects a number, got '" + value + "'");
    }
}

// std::stod parses "nan"/"inf"/"-inf" as a clean, no-exception success --
// none of them mean anything as a change-percentage threshold.
double parseNonNegativeFiniteDouble(const std::string& flag, const std::string& value) {
    const double parsed = parseDouble(flag, value);
    if (!std::isfinite(parsed) || parsed < 0.0) {
        throw std::invalid_argument(flag + " must be a finite number >= 0, got '" + value + "'");
    }
    return parsed;
}

// Returns the next argument and advances i past it, or throws if this
// flag was the last argument.
const std::string& nextValue(const std::string& flag, const std::vector<std::string>& args, std::size_t& i) {
    if (i + 1 >= args.size()) {
        throw std::invalid_argument(flag + " requires a value");
    }
    return args[++i];
}

// Reads --config PATH's file and flattens it into the same whitespace-
// separated token list parseArgs's own main loop already expects from
// argv -- so --device/--width/--threshold/etc. behave identically
// whether they came from a file or the real command line, with no new
// parsing logic of their own. '#' starts a comment that runs to the end
// of its line (even following real content on the same line, so a
// setting can be annotated inline); a line that's empty or all comment
// after that contributes no tokens. Throws std::invalid_argument if the
// file can't be opened -- a missing or misspelled --config path should
// be a clear, immediate error, the same treatment every other bad
// argument here already gets, not an empty, silently-ignored config.
std::vector<std::string> readConfigFileArgs(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        throw std::invalid_argument("could not open config file: " + path);
    }
    std::vector<std::string> tokens;
    std::string line;
    while (std::getline(in, line)) {
        const auto commentStart = line.find('#');
        const std::string content = commentStart == std::string::npos ? line : line.substr(0, commentStart);
        std::istringstream lineStream(content);
        std::string token;
        while (lineStream >> token) {
            tokens.push_back(token);
        }
    }
    return tokens;
}

// The file name parseArgs looks for in homeDir when `args` has no
// --config flag at all -- see parseArgs's own comment on homeDir for
// why its absence isn't an error the way a missing explicit --config
// path is.
const char* kDefaultConfigFileName = ".palim.conf";

// Expands a leading "~" (bare, or followed by "/...") to homeDir -- the
// same shorthand a real interactive shell already expands, on its own,
// for a value typed directly on a real command line, before this
// program ever sees argv. That courtesy quietly stops at the edge of
// anything that isn't an interactive shell, though: a value read back
// out of a --config file (readConfigFileArgs above has no shell of its
// own to do this), or this whole program launched from a context that
// never runs through a shell at all (a systemd unit's plain ExecStart=
// with a literal "--output-dir ~/..." argument, a script calling
// execve() directly). Confirmed directly, not just by inspection:
// parseArgs({"--output-dir", "~/mycommits"}, "/home/alice") left
// outputDir as the literal, un-expanded string "~/mycommits" before
// this existed -- SnapshotWriter would then try to create a directory
// named "~" in the current directory rather than
// /home/alice/mycommits. Deliberately narrow, the same as the sibling
// focus-monitor project's own identical fix: only a bare "~" or
// "~/..." expands (the one shape every shell's own tilde expansion
// needs no external user-database lookup for); "~username" (a
// different user's home directory) is left exactly as written, and
// homeDir == nullptr or "" (unset/emptily-set HOME) leaves `value`
// untouched, same as every other homeDir-aware code path here already
// does.
std::string expandHomeDirTilde(const std::string& value, const char* homeDir) {
    if (homeDir == nullptr || homeDir[0] == '\0') {
        return value;
    }
    if (value == "~") {
        return homeDir;
    }
    if (value.rfind("~/", 0) == 0) {
        return std::string(homeDir) + value.substr(1);
    }
    return value;
}

}  // namespace

Config parseArgs(const std::vector<std::string>& args, const char* homeDir) {
    Config config;

    for (const std::string& arg : args) {
        if (arg == "--help" || arg == "-h") {
            config.helpRequested = true;
            return config;
        }
    }

    // Checked in its own pass, after --help's but before anything else:
    // --help still wins if both are somehow passed together, but
    // --version gets the exact same short-circuit treatment --help
    // already does.
    for (const std::string& arg : args) {
        if (arg == "--version" || arg == "-v") {
            config.versionRequested = true;
            return config;
        }
    }

    // --config PATH is pulled out of `args` here, before the main loop
    // below ever sees it, so that loop needs no special case for it at
    // all: `effectiveArgs` is just `args` with every "--config PATH"
    // pair removed and the config file's own tokens (if any) spliced in
    // at the front, in file order, ahead of everything that's left of
    // the real command line. Since a repeated flag already just
    // overwrites its earlier value as this loop scans left to right,
    // that ordering alone gives any same-named flag that actually
    // appears later in `args` (i.e. on the real command line, not
    // inside the file) priority over the file's own setting, with no
    // separate override mechanism needed. A --config inside the file
    // itself isn't given any special recursive handling -- it simply
    // reaches the main loop as an ordinary unrecognized flag and is
    // rejected the same way any other unknown flag is.
    std::vector<std::string> effectiveArgs;
    {
        std::string configPath;
        bool haveConfigFlag = false;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (args[i] == "--config") {
                configPath = expandHomeDirTilde(nextValue(args[i], args, i), homeDir);
                haveConfigFlag = true;
                continue;
            }
            effectiveArgs.push_back(args[i]);
        }
        // No explicit --config at all: fall back to the default path,
        // but only when it actually exists -- see parseArgs's own
        // comment above on why its absence is the ordinary case, not an
        // error, unlike an explicit --config PATH the user actually
        // typed. A default file that *does* exist but can't be opened
        // still falls into the same readConfigFileArgs() call (and the
        // same exception) as the explicit case just below, since that
        // failure is just as real either way.
        if (!haveConfigFlag && homeDir != nullptr && homeDir[0] != '\0') {
            const std::string defaultPath = std::string(homeDir) + "/" + kDefaultConfigFileName;
            if (std::filesystem::exists(defaultPath)) {
                configPath = defaultPath;
                haveConfigFlag = true;
            }
        }
        if (haveConfigFlag) {
            const auto fileArgs = readConfigFileArgs(configPath);
            effectiveArgs.insert(effectiveArgs.begin(), fileArgs.begin(), fileArgs.end());
        }
    }

    for (std::size_t i = 0; i < effectiveArgs.size(); ++i) {
        const std::string& arg = effectiveArgs[i];

        if (arg == "--device") {
            config.devicePath = expandHomeDirTilde(nextValue(arg, effectiveArgs, i), homeDir);
        } else if (arg == "--width") {
            config.width = parseIntAtLeast(arg, nextValue(arg, effectiveArgs, i), 1);
        } else if (arg == "--height") {
            config.height = parseIntAtLeast(arg, nextValue(arg, effectiveArgs, i), 1);
        } else if (arg == "--threshold") {
            config.changeThresholdPercent = parseNonNegativeFiniteDouble(arg, nextValue(arg, effectiveArgs, i));
        } else if (arg == "--stable-ms") {
            config.stableDuration =
                std::chrono::milliseconds(parseIntAtLeast(arg, nextValue(arg, effectiveArgs, i), 0));
        } else if (arg == "--output-dir") {
            config.outputDir = expandHomeDirTilde(nextValue(arg, effectiveArgs, i), homeDir);
        } else if (arg == "--frame-history-capacity") {
            config.frameHistoryCapacity = parseIntAtLeast(arg, nextValue(arg, effectiveArgs, i), 1);
        } else if (arg == "--max-commits") {
            // >= 0, not >= 1 like every other capped flag above: 0 is
            // Config::maxCommits's own documented default, meaning
            // "unlimited" (SnapshotWriter::prune() explicitly treats
            // maxCommits_ <= 0 as a no-op), not a sentinel this parser
            // should carve out as invalid. Rejecting it here used to
            // mean a user's --config/$HOME/.palim.conf setting a finite
            // cap (say, 50) could never be overridden back to unlimited
            // from the real command line -- the one override mechanism
            // this project documents for every flag ("a same-named flag
            // that actually appears on the real command line always
            // overrides the file's own value," README.md's own flag
            // table) silently didn't hold for this specific value.
            // "Just omit the flag," the workaround an earlier version of
            // this comment suggested, doesn't actually work once a
            // config file is already setting it -- omitting --max-commits
            // on the command line leaves the file's own value in effect,
            // it doesn't force unlimited. Only negative values are
            // rejected now, the same as every other flag already treats
            // "parses but is nonsensical."
            config.maxCommits = parseIntAtLeast(arg, nextValue(arg, effectiveArgs, i), 0);
        } else if (arg == "--pixel-diff-threshold") {
            config.pixelDiffThreshold = parseIntInRange(arg, nextValue(arg, effectiveArgs, i), 0, 254);
        } else if (arg == "--blur-kernel-size") {
            config.blurKernelSize = parsePositiveOddInt(arg, nextValue(arg, effectiveArgs, i));
        } else if (arg == "--ignore-region") {
            // Unlike every other flag here, this one accumulates rather
            // than overwrites -- see Config::ignoreRegions's own comment
            // for why a real desk shot can need more than one exclusion
            // zone at once, and config.hpp's own parseArgs comment for
            // how that interacts with a --config file's own regions.
            config.ignoreRegions.push_back(parseRect(arg, nextValue(arg, effectiveArgs, i)));
        } else if (arg == "--max-consecutive-grab-failures") {
            config.maxConsecutiveGrabFailures = parseIntAtLeast(arg, nextValue(arg, effectiveArgs, i), 1);
        } else if (arg == "--dry-run") {
            config.dryRun = true;
        } else if (arg == "--check") {
            config.check = true;
        } else if (arg == "--headless") {
            config.headless = true;
        } else {
            throw std::invalid_argument("unrecognized argument: " + arg);
        }
    }

    return config;
}

}  // namespace palim
