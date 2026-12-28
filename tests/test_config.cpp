#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "config.hpp"

namespace {

// RAII helper for the --config tests below that need a real file on
// disk -- parseArgs's own file-reading path (readConfigFileArgs) can't
// be exercised any other way.
class TempConfigFile {
 public:
    explicit TempConfigFile(const std::string& contents)
        : path_(std::filesystem::temp_directory_path() / "palim_test_config.conf") {
        std::ofstream(path_) << contents;
    }
    ~TempConfigFile() { std::filesystem::remove(path_); }
    std::string path() const { return path_.string(); }

 private:
    std::filesystem::path path_;
};

// RAII helper for the default-config-file tests below: a throwaway
// directory to pass as parseArgs's `homeDir`, with or without a
// kDefaultConfigFileName (".palim.conf") file inside it -- the
// directory-plus-well-known-filename shape that lookup actually needs,
// which TempConfigFile above (a single arbitrary path) can't stand in
// for.
class TempHomeDir {
 public:
    explicit TempHomeDir(const std::optional<std::string>& defaultConfigContents = std::nullopt)
        : dir_(std::filesystem::temp_directory_path() / "palim_test_home") {
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directory(dir_);
        if (defaultConfigContents) {
            std::ofstream(dir_ / ".palim.conf") << *defaultConfigContents;
        }
    }
    ~TempHomeDir() { std::filesystem::remove_all(dir_); }
    std::string path() const { return dir_.string(); }

 private:
    std::filesystem::path dir_;
};

TEST(ParseArgs, DefaultsWhenNoArgsGiven) {
    const auto config = palim::parseArgs({});
    EXPECT_FALSE(config.helpRequested);
    EXPECT_FALSE(config.versionRequested);
    EXPECT_EQ(config.devicePath, "/dev/video0");
    EXPECT_EQ(config.width, 1280);
    EXPECT_EQ(config.height, 720);
    EXPECT_DOUBLE_EQ(config.changeThresholdPercent, 5.0);
    EXPECT_EQ(config.stableDuration, std::chrono::milliseconds(2000));
    EXPECT_EQ(config.outputDir, "commits");
    EXPECT_EQ(config.frameHistoryCapacity, 90);
    EXPECT_EQ(config.maxCommits, 0);
    EXPECT_EQ(config.pixelDiffThreshold, 25);
    EXPECT_EQ(config.blurKernelSize, 21);
    EXPECT_EQ(config.maxConsecutiveGrabFailures, 30);
    EXPECT_FALSE(config.dryRun);
}

TEST(ParseArgs, OverridesFrameHistoryCapacity) {
    const auto config = palim::parseArgs({"--frame-history-capacity", "30"});
    EXPECT_EQ(config.frameHistoryCapacity, 30);
}

// Zero (or negative) would reach RingBuffer's wraparound indexing, which
// divides by its capacity -- a modulo-by-zero on the very first frame
// pushed, not just an odd-but-safe setting.
TEST(ParseArgs, NonPositiveFrameHistoryCapacityThrows) {
    EXPECT_THROW(palim::parseArgs({"--frame-history-capacity", "0"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--frame-history-capacity", "-30"}), std::invalid_argument);
}

TEST(ParseArgs, OverridesMaxCommits) {
    const auto config = palim::parseArgs({"--max-commits", "50"});
    EXPECT_EQ(config.maxCommits, 50);
}

// Unlike every other capped flag in this parser, --max-commits's own
// default (0) *is* a legal, meaningful value -- Config::maxCommits's
// own comment and SnapshotWriter::prune() both treat 0 as "unlimited,"
// not a sentinel this parser should refuse. A user has to be able to
// explicitly assert it, not just omit the flag: once a --config file
// (or $HOME/.palim.conf) sets --max-commits to some finite cap, merely
// omitting --max-commits on the real command line leaves that file's
// value in effect -- it doesn't force unlimited -- so --max-commits 0
// on the real command line is the only way to override a file's finite
// cap back to unlimited, the exact override README.md's own flag table
// documents ("a same-named flag that actually appears on the real
// command line always overrides the file's own value") for every flag.
TEST(ParseArgs, ExplicitZeroMaxCommitsMeansUnlimited) {
    const auto config = palim::parseArgs({"--max-commits", "0"});
    EXPECT_EQ(config.maxCommits, 0);
}

// Only negative values are nonsense here -- a cap can't be less than
// no cap at all.
TEST(ParseArgs, NegativeMaxCommitsThrows) {
    EXPECT_THROW(palim::parseArgs({"--max-commits", "-5"}), std::invalid_argument);
}

TEST(ParseArgs, OverridesDevicePath) {
    const auto config = palim::parseArgs({"--device", "/dev/video2"});
    EXPECT_EQ(config.devicePath, "/dev/video2");
}

TEST(ParseArgs, OverridesWidthAndHeight) {
    const auto config = palim::parseArgs({"--width", "640", "--height", "480"});
    EXPECT_EQ(config.width, 640);
    EXPECT_EQ(config.height, 480);
}

TEST(ParseArgs, OverridesThreshold) {
    const auto config = palim::parseArgs({"--threshold", "12.5"});
    EXPECT_DOUBLE_EQ(config.changeThresholdPercent, 12.5);
}

TEST(ParseArgs, OverridesStableMs) {
    const auto config = palim::parseArgs({"--stable-ms", "500"});
    EXPECT_EQ(config.stableDuration, std::chrono::milliseconds(500));
}

TEST(ParseArgs, OverridesOutputDir) {
    const auto config = palim::parseArgs({"--output-dir", "/tmp/my-commits"});
    EXPECT_EQ(config.outputDir, "/tmp/my-commits");
}

TEST(ParseArgs, AllFlagsTogether) {
    const auto config =
        palim::parseArgs({"--device", "/dev/video3", "--width", "320", "--height", "240", "--threshold", "8",
                           "--stable-ms", "1500", "--output-dir", "out", "--frame-history-capacity", "45",
                           "--max-commits", "200", "--pixel-diff-threshold", "40", "--blur-kernel-size", "15",
                           "--max-consecutive-grab-failures", "10"});
    EXPECT_EQ(config.devicePath, "/dev/video3");
    EXPECT_EQ(config.width, 320);
    EXPECT_EQ(config.height, 240);
    EXPECT_DOUBLE_EQ(config.changeThresholdPercent, 8.0);
    EXPECT_EQ(config.stableDuration, std::chrono::milliseconds(1500));
    EXPECT_EQ(config.outputDir, "out");
    EXPECT_EQ(config.frameHistoryCapacity, 45);
    EXPECT_EQ(config.maxCommits, 200);
    EXPECT_EQ(config.pixelDiffThreshold, 40);
    EXPECT_EQ(config.blurKernelSize, 15);
    EXPECT_EQ(config.maxConsecutiveGrabFailures, 10);
}

TEST(ParseArgs, OverridesPixelDiffThreshold) {
    const auto config = palim::parseArgs({"--pixel-diff-threshold", "40"});
    EXPECT_EQ(config.pixelDiffThreshold, 40);
}

TEST(ParseArgs, ZeroPixelDiffThresholdIsAccepted) {
    const auto config = palim::parseArgs({"--pixel-diff-threshold", "0"});
    EXPECT_EQ(config.pixelDiffThreshold, 0);
}

// Negative is nonsense for an absolute pixel-intensity difference; 255 or
// above could never be exceeded by an 8-bit absdiff (cv::threshold's
// src > thresh would never hold), which would silently disable change
// detection entirely rather than failing loudly here.
TEST(ParseArgs, PixelDiffThresholdOutOfRangeThrows) {
    EXPECT_THROW(palim::parseArgs({"--pixel-diff-threshold", "-1"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--pixel-diff-threshold", "255"}), std::invalid_argument);
}

TEST(ParseArgs, OverridesBlurKernelSize) {
    const auto config = palim::parseArgs({"--blur-kernel-size", "9"});
    EXPECT_EQ(config.blurKernelSize, 9);
}

// cv::GaussianBlur requires a positive, odd kernel size -- anything else
// would surface as an uncaught cv::Exception assertion failure out of
// ChangeDetector::preprocess the first time a frame is processed, instead
// of a clear error at the CLI boundary.
TEST(ParseArgs, NonPositiveOrEvenBlurKernelSizeThrows) {
    EXPECT_THROW(palim::parseArgs({"--blur-kernel-size", "0"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--blur-kernel-size", "-3"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--blur-kernel-size", "10"}), std::invalid_argument);
}

TEST(ParseArgs, IgnoreRegionDefaultsToEmpty) {
    const auto config = palim::parseArgs({});
    EXPECT_TRUE(config.ignoreRegions.empty());
}

TEST(ParseArgs, SetsIgnoreRegion) {
    const auto config = palim::parseArgs({"--ignore-region", "10,20,300,150"});
    ASSERT_EQ(config.ignoreRegions.size(), 1u);
    EXPECT_EQ(config.ignoreRegions[0], cv::Rect(10, 20, 300, 150));
}

TEST(ParseArgs, IgnoreRegionAcceptsZeroOrigin) {
    const auto config = palim::parseArgs({"--ignore-region", "0,0,50,50"});
    ASSERT_EQ(config.ignoreRegions.size(), 1u);
    EXPECT_EQ(config.ignoreRegions[0], cv::Rect(0, 0, 50, 50));
}

// The whole point of making this repeatable rather than a single
// optional value: a real desk shot can have more than one distraction
// (a monitor in one corner, a wall clock in another) that each need
// their own exclusion zone at once.
TEST(ParseArgs, RepeatedIgnoreRegionFlagsAllAccumulate) {
    const auto config = palim::parseArgs(
        {"--ignore-region", "10,20,300,150", "--ignore-region", "500,400,50,50"});
    ASSERT_EQ(config.ignoreRegions.size(), 2u);
    EXPECT_EQ(config.ignoreRegions[0], cv::Rect(10, 20, 300, 150));
    EXPECT_EQ(config.ignoreRegions[1], cv::Rect(500, 400, 50, 50));
}

TEST(ParseArgs, IgnoreRegionWithWrongFieldCountThrows) {
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "10,20,300"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "10,20,300,150,5"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--ignore-region", ""}), std::invalid_argument);
}

TEST(ParseArgs, IgnoreRegionWithNonIntegerFieldThrows) {
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "x,20,300,150"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "10,20,300,15.5"}), std::invalid_argument);
}

TEST(ParseArgs, IgnoreRegionWithNegativeOriginThrows) {
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "-1,20,300,150"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "10,-1,300,150"}), std::invalid_argument);
}

TEST(ParseArgs, IgnoreRegionWithNonPositiveWidthOrHeightThrows) {
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "10,20,0,150"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "10,20,300,0"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--ignore-region", "10,20,-5,150"}), std::invalid_argument);
}

// Unlike every other flag's "command line overrides the file" rule,
// --ignore-region accumulates: a --config file's own region(s) and the
// real command line's are both kept, not one replacing the other --
// see Config::ignoreRegions's own comment for why.
TEST(ParseArgs, IgnoreRegionAccumulatesAcrossConfigFileAndCommandLine) {
    TempConfigFile file("--ignore-region 0,0,10,10\n");
    const auto config = palim::parseArgs({"--config", file.path(), "--ignore-region", "50,60,70,80"});
    ASSERT_EQ(config.ignoreRegions.size(), 2u);
    EXPECT_EQ(config.ignoreRegions[0], cv::Rect(0, 0, 10, 10));
    EXPECT_EQ(config.ignoreRegions[1], cv::Rect(50, 60, 70, 80));
}

// Same gap NonPositiveFrameHistoryCapacityThrows/NegativeMaxCommitsThrows
// above already cover for their own flags -- this was the one remaining
// hardcoded capture-thread constant main.cpp never exposed.
TEST(ParseArgs, OverridesMaxConsecutiveGrabFailures) {
    const auto config = palim::parseArgs({"--max-consecutive-grab-failures", "5"});
    EXPECT_EQ(config.maxConsecutiveGrabFailures, 5);
}

TEST(ParseArgs, NonPositiveMaxConsecutiveGrabFailuresThrows) {
    EXPECT_THROW(palim::parseArgs({"--max-consecutive-grab-failures", "0"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--max-consecutive-grab-failures", "-5"}), std::invalid_argument);
}

// A bare flag, not one taking a value -- confirms it's recognized at
// all (UnrecognizedFlagThrows below would otherwise catch a typo'd
// flag name silently passing this test if parseArgs just ignored it).
TEST(ParseArgs, DryRunFlagSetsDryRun) {
    const auto config = palim::parseArgs({"--dry-run"});
    EXPECT_TRUE(config.dryRun);
}

TEST(ParseArgs, CheckFlagDefaultsToFalse) {
    EXPECT_FALSE(palim::parseArgs({}).check);
}

TEST(ParseArgs, CheckFlagSetsCheck) {
    const auto config = palim::parseArgs({"--check"});
    EXPECT_TRUE(config.check);
}

TEST(ParseArgs, HeadlessFlagDefaultsToFalse) {
    EXPECT_FALSE(palim::parseArgs({}).headless);
}

TEST(ParseArgs, HeadlessFlagIsAccepted) {
    const auto config = palim::parseArgs({"--headless"});
    EXPECT_TRUE(config.headless);
}

// --headless and --dry-run/--check are independent flags -- nothing in
// parseArgs itself treats them as mutually exclusive (main.cpp's own
// --check early-return makes --headless irrelevant in that combination,
// but that's main.cpp's business, not parseArgs's to enforce).
TEST(ParseArgs, DryRunAndHeadlessCanBothBeSet) {
    const auto config = palim::parseArgs({"--dry-run", "--headless"});
    EXPECT_TRUE(config.dryRun);
    EXPECT_TRUE(config.headless);
}

TEST(ParseArgs, CheckAndHeadlessCanBothBeSet) {
    const auto config = palim::parseArgs({"--check", "--headless"});
    EXPECT_TRUE(config.check);
    EXPECT_TRUE(config.headless);
}

TEST(ParseArgs, UnrecognizedFlagThrows) {
    EXPECT_THROW(palim::parseArgs({"--bogus"}), std::invalid_argument);
}

TEST(ParseArgs, LongHelpFlagSetsHelpRequested) {
    EXPECT_TRUE(palim::parseArgs({"--help"}).helpRequested);
}

TEST(ParseArgs, ShortHelpFlagSetsHelpRequested) {
    EXPECT_TRUE(palim::parseArgs({"-h"}).helpRequested);
}

// --help wins regardless of what else is on the command line -- an
// otherwise-invalid flag before or after it must not throw instead of
// recognizing help, the same way every other command-line tool lets
// --help take priority over the rest of argv.
TEST(ParseArgs, HelpFlagTakesPriorityOverAnInvalidFlag) {
    EXPECT_TRUE(palim::parseArgs({"--bogus", "--help"}).helpRequested);
    EXPECT_TRUE(palim::parseArgs({"--help", "--bogus"}).helpRequested);
    EXPECT_THROW(palim::parseArgs({"--width"}), std::invalid_argument);  // sanity: normally throws
    EXPECT_TRUE(palim::parseArgs({"--width", "--help"}).helpRequested);
}

TEST(ParseArgs, LongVersionFlagSetsVersionRequested) {
    const auto config = palim::parseArgs({"--version"});
    EXPECT_TRUE(config.versionRequested);
    EXPECT_FALSE(config.helpRequested);
}

TEST(ParseArgs, ShortVersionFlagSetsVersionRequested) {
    EXPECT_TRUE(palim::parseArgs({"-v"}).versionRequested);
}

// Same immediate-priority treatment as --help's own test above, just for
// --version instead.
TEST(ParseArgs, VersionFlagTakesPriorityOverAnInvalidFlag) {
    EXPECT_TRUE(palim::parseArgs({"--bogus", "--version"}).versionRequested);
    EXPECT_TRUE(palim::parseArgs({"--version", "--bogus"}).versionRequested);
    EXPECT_TRUE(palim::parseArgs({"--width", "--version"}).versionRequested);
}

// --help is checked first (see parseArgs's own comment), so when both
// are somehow passed together, --help should win -- versionRequested
// must stay false, not just helpRequested true.
TEST(ParseArgs, HelpFlagTakesPriorityOverVersionFlag) {
    const auto helpThenVersion = palim::parseArgs({"--help", "--version"});
    EXPECT_TRUE(helpThenVersion.helpRequested);
    EXPECT_FALSE(helpThenVersion.versionRequested);

    const auto versionThenHelp = palim::parseArgs({"--version", "--help"});
    EXPECT_TRUE(versionThenHelp.helpRequested);
    EXPECT_FALSE(versionThenHelp.versionRequested);
}

TEST(ParseArgs, FlagMissingValueThrows) {
    EXPECT_THROW(palim::parseArgs({"--device"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--width"}), std::invalid_argument);
}

TEST(ParseArgs, NonIntegerWidthThrows) {
    EXPECT_THROW(palim::parseArgs({"--width", "wide"}), std::invalid_argument);
}

TEST(ParseArgs, TrailingGarbageAfterNumberThrows) {
    // std::stoi/std::stod silently accept a numeric prefix and ignore the
    // rest ("2abc" -> 2) unless the caller checks how much was consumed --
    // exactly the bug this test guards against.
    EXPECT_THROW(palim::parseArgs({"--width", "640x480"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--threshold", "5percent"}), std::invalid_argument);
}

TEST(ParseArgs, NonNumericThresholdThrows) {
    EXPECT_THROW(palim::parseArgs({"--threshold", "none"}), std::invalid_argument);
}

// A negative or zero width/height parses cleanly as an int but is
// nonsense for a pixel dimension -- and would otherwise get cast to a
// huge V4L2_FMT __u32 in Camera::setFormat rather than fail loudly here.
TEST(ParseArgs, NonPositiveWidthOrHeightThrows) {
    EXPECT_THROW(palim::parseArgs({"--width", "0"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--width", "-640"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--height", "0"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--height", "-480"}), std::invalid_argument);
}

// A negative stable-duration would make "now - stableSince_ >=
// stableDuration_" true on essentially the first tick after any change,
// committing instantly instead of waiting for real stability.
TEST(ParseArgs, NegativeStableMsThrows) {
    EXPECT_THROW(palim::parseArgs({"--stable-ms", "-1"}), std::invalid_argument);
}

TEST(ParseArgs, ZeroStableMsIsAccepted) {
    const auto config = palim::parseArgs({"--stable-ms", "0"});
    EXPECT_EQ(config.stableDuration, std::chrono::milliseconds(0));
}

// std::stod parses "nan"/"inf"/"-inf" as a clean, no-exception success,
// and a plain negative number parses too -- none of them mean anything
// as a change-percentage threshold.
TEST(ParseArgs, NonFiniteOrNegativeThresholdThrows) {
    EXPECT_THROW(palim::parseArgs({"--threshold", "nan"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--threshold", "inf"}), std::invalid_argument);
    EXPECT_THROW(palim::parseArgs({"--threshold", "-5"}), std::invalid_argument);
}

TEST(ParseArgs, ZeroThresholdIsAccepted) {
    const auto config = palim::parseArgs({"--threshold", "0"});
    EXPECT_DOUBLE_EQ(config.changeThresholdPercent, 0.0);
}

TEST(ParseArgs, ConfigFileSetsValuesAsIfTheyWereOnTheCommandLine) {
    const TempConfigFile config("--width 640\n--height 480\n");
    const auto result = palim::parseArgs({"--config", config.path()});
    EXPECT_EQ(result.width, 640);
    EXPECT_EQ(result.height, 480);
}

// '#' starts a comment to the end of its line, even right after real
// content on the same line, and blank lines (or lines that are nothing
// but a comment) contribute no tokens at all.
TEST(ParseArgs, ConfigFileCommentsAndBlankLinesAreIgnored) {
    const TempConfigFile config(
        "# a full-line comment\n"
        "\n"
        "--width 800  # inline comment after a real setting\n"
        "   \n");
    const auto result = palim::parseArgs({"--config", config.path()});
    EXPECT_EQ(result.width, 800);
}

// A flag typed on the actual command line always wins over the same
// flag set inside --config's file, regardless of which side of
// --config it appears on.
TEST(ParseArgs, CommandLineFlagOverridesTheSameFlagInTheConfigFile) {
    const TempConfigFile config("--width 640\n");
    const auto afterConfig = palim::parseArgs({"--config", config.path(), "--width", "1920"});
    EXPECT_EQ(afterConfig.width, 1920);
    const auto beforeConfig = palim::parseArgs({"--width", "1920", "--config", config.path()});
    EXPECT_EQ(beforeConfig.width, 1920);
}

// The motivating scenario for ExplicitZeroMaxCommitsMeansUnlimited above:
// a config file pins --max-commits to a finite cap, and the real command
// line's own "--max-commits 0" has to be able to override it back to
// unlimited the same way CommandLineFlagOverridesTheSameFlagInTheConfigFile
// just above already confirms for an ordinary value -- not a special case
// that's quietly exempt from the one override mechanism every other flag
// gets.
TEST(ParseArgs, CommandLineCanOverrideAFiniteMaxCommitsBackToUnlimited) {
    const TempConfigFile config("--max-commits 50\n");
    const auto config2 = palim::parseArgs({"--config", config.path(), "--max-commits", "0"});
    EXPECT_EQ(config2.maxCommits, 0);
}

TEST(ParseArgs, MissingConfigFileThrows) {
    EXPECT_THROW(palim::parseArgs({"--config", "/nonexistent/palim_test.conf"}), std::invalid_argument);
}

TEST(ParseArgs, ConfigFlagMissingItsValueThrows) {
    EXPECT_THROW(palim::parseArgs({"--config"}), std::invalid_argument);
}

// An unrecognized flag inside the config file is rejected the exact
// same way an unrecognized flag on the real command line already is --
// no separate validation path, since the file's tokens flow through the
// same main loop.
TEST(ParseArgs, UnknownFlagInsideConfigFileThrows) {
    const TempConfigFile config("--not-a-real-flag\n");
    EXPECT_THROW(palim::parseArgs({"--config", config.path()}), std::invalid_argument);
}

// No --config flag anywhere in args, but a real homeDir/.palim.conf
// exists: parseArgs loads it automatically, the same "persistent
// preference, no flag needed" behavior a "~/.<toolname>rc" file gives
// many other CLI tools.
TEST(ParseArgs, DefaultConfigFileIsLoadedWhenNoExplicitConfigFlagIsGiven) {
    const TempHomeDir home("--width 640\n");
    const auto result = palim::parseArgs({}, home.path().c_str());
    EXPECT_EQ(result.width, 640);
}

// The common case: no --config flag, and no default file sitting in
// homeDir either. This has to behave exactly like passing no homeDir at
// all (every other test in this file) -- a missing default config is
// the ordinary, unremarkable state of things, not an error.
TEST(ParseArgs, AbsentDefaultConfigFileIsNotAnError) {
    const TempHomeDir home;  // no defaultConfigContents -- nothing written
    const auto result = palim::parseArgs({}, home.path().c_str());
    EXPECT_EQ(result.width, 1280);  // untouched default
}

// An explicit --config PATH always wins outright over the default file
// -- the default lookup only ever runs when args has no --config at
// all, so the default file's setting should never even be consulted
// here.
TEST(ParseArgs, ExplicitConfigFlagTakesPriorityOverTheDefaultConfigFile) {
    const TempHomeDir home("--width 640\n");
    const TempConfigFile explicitConfig("--width 800\n");
    const auto result = palim::parseArgs({"--config", explicitConfig.path()}, home.path().c_str());
    EXPECT_EQ(result.width, 800);
}

// A flag typed on the real command line still overrides the same flag
// set via the *default* config file, exactly the same override rule an
// explicit --config's own settings already follow.
TEST(ParseArgs, CommandLineFlagOverridesTheDefaultConfigFile) {
    const TempHomeDir home("--width 640\n");
    const auto result = palim::parseArgs({"--width", "1920"}, home.path().c_str());
    EXPECT_EQ(result.width, 1920);
}

// homeDir == nullptr (the default parameter value, and what every other
// test in this file implicitly passes) skips the default-config lookup
// entirely -- confirmed explicitly here rather than only ever relying
// on it being every other test's unstated default.
TEST(ParseArgs, NullHomeDirSkipsTheDefaultConfigLookup) {
    const auto result = palim::parseArgs({});
    EXPECT_EQ(result.width, 1280);
}

// An empty homeDir string is treated the same as a null one --
// getenv() returning "" for an explicitly-but-emptily-set HOME is a
// real possibility this shouldn't crash or misbehave on, not just a
// theoretical input.
TEST(ParseArgs, EmptyHomeDirSkipsTheDefaultConfigLookup) {
    const auto result = palim::parseArgs({}, "");
    EXPECT_EQ(result.width, 1280);
}

// A value typed directly on a real interactive shell's command line
// already gets "~" expanded by the shell itself, before parseArgs ever
// sees argv -- but --output-dir/--device/--config's own PATH can all
// also come from a --config file (no shell involved at all) or from a
// context that never runs through a shell in the first place (a
// systemd unit's plain ExecStart=). These three cover each of those
// real call sites directly, the same "typed on the command line" shape
// every other --config-file-vs-command-line test in this file already
// exercises, just for a tilde instead of an ordinary flag value.
TEST(ParseArgs, OutputDirExpandsATildePrefix) {
    const TempHomeDir home;
    const auto result = palim::parseArgs({"--output-dir", "~/mycommits"}, home.path().c_str());
    EXPECT_EQ(result.outputDir, home.path() + "/mycommits");
}

TEST(ParseArgs, DeviceExpandsATildePrefix) {
    const TempHomeDir home;
    const auto result = palim::parseArgs({"--device", "~/fake-video-device"}, home.path().c_str());
    EXPECT_EQ(result.devicePath, home.path() + "/fake-video-device");
}

// No file actually exists at the expanded path, so this still throws
// (MissingConfigFileThrows already covers that generally) -- what this
// test actually checks is *which* path readConfigFileArgs tried to
// open: the error message names the expanded path, not the literal
// "~/nonexistent.conf" it would name without this fix.
TEST(ParseArgs, ConfigFlagPathExpandsATildePrefix) {
    const TempHomeDir home;
    try {
        palim::parseArgs({"--config", "~/nonexistent.conf"}, home.path().c_str());
        FAIL() << "expected std::invalid_argument";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find(home.path() + "/nonexistent.conf"), std::string::npos);
    }
}

// --output-dir set via a --config file (no shell involved at all, the
// exact call site that motivated this fix) expands the same way a
// command-line value does.
TEST(ParseArgs, OutputDirSetViaConfigFileExpandsATildePrefix) {
    const TempHomeDir home;
    const TempConfigFile config("--output-dir ~/mycommits\n");
    const auto result = palim::parseArgs({"--config", config.path()}, home.path().c_str());
    EXPECT_EQ(result.outputDir, home.path() + "/mycommits");
}

// "~username" (a different user's home directory -- a real shell-level
// lookup expandHomeDirTilde doesn't attempt) is left exactly as
// written, not guessed at.
TEST(ParseArgs, TildeUsernamePrefixIsLeftUnexpanded) {
    const TempHomeDir home;
    const auto result = palim::parseArgs({"--output-dir", "~bob/mycommits"}, home.path().c_str());
    EXPECT_EQ(result.outputDir, "~bob/mycommits");
}

// homeDir == nullptr (the default) leaves a tilde-prefixed value
// completely untouched, the same as every other homeDir-aware code
// path in this file already does -- there's nowhere for it to expand
// to.
TEST(ParseArgs, NullHomeDirLeavesATildePrefixUnexpanded) {
    const auto result = palim::parseArgs({"--output-dir", "~/mycommits"});
    EXPECT_EQ(result.outputDir, "~/mycommits");
}

}  // namespace
