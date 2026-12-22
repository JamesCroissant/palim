#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "commit_metadata.hpp"

namespace palim {

// Formatting for palim-timeline's own output, pulled out of
// timeline_main.cpp as plain string-returning functions (instead of
// printing straight to std::cout) so they're reachable from tests --
// timeline_main.cpp itself has `int main()`, so nothing in it can be
// linked into a test binary without a duplicate-symbol clash, and this
// logic had no test coverage at all before now, not even indirectly.

// palim-timeline's own command-line arguments: an optional positional
// commits directory (defaulting to "commits", matching palim's own
// --output-dir default), and --help/-h.
struct TimelineArgs {
    bool helpRequested = false;
    // Set when the caller passed --version/-v (and --help wasn't also
    // given). Same immediate-priority treatment as helpRequested, just
    // one step below it -- see parseTimelineArgs's own comment.
    bool versionRequested = false;
    std::filesystem::path commitsDir = "commits";
};

// Parses palim-timeline's argv (pass argv+1, argc-1 worth of arguments,
// not argv[0]). --help/-h anywhere in `args` takes priority over the
// positional argument, the same way palim's own --help (Phase 22)
// already takes priority over everything else in *its* argv --
// previously, palim-timeline had no such check at all: `palim-timeline
// --help` silently treated "--help" as the commits directory path and
// printed "No commits found in --help" instead of any actual help
// text. Any further positional arguments beyond the first are ignored,
// matching this project's own pre-existing behavior (only argv[1] was
// ever read). --version/-v gets the same immediate-priority treatment,
// checked in its own pass right after --help's so --help still wins if
// both are somehow passed together.
TimelineArgs parseTimelineArgs(const std::vector<std::string>& args);

// Truncates a Git commit hash to 7 characters (or less, if shorter).
std::string formatShortHash(const std::string& hash);

// "        <label>: <before> -> <after>\n", or an empty string if
// before == after (nothing changed, nothing to report). "?" stands in
// for a control this device didn't support (std::nullopt).
std::string formatOptionalIntChange(const std::string& label, std::optional<int> before,
                                     std::optional<int> after);

// "        resolution: <W>x<H> -> <W>x<H>\n", or an empty string if
// neither dimension changed. Unlike every other camera setting
// (exposure, gain, white balance, ...), width/height are plain `int`s
// in CommitMetadata, never std::optional -- a capture resolution is
// always known, never "unsupported by this device" -- so this can't
// reuse formatOptionalIntChange, and reports both dimensions as one
// combined change (matching how formatCommit's own "camera: WxH" line
// already shows them together) rather than as two separate lines.
// Reachable in practice, not just theoretically: restarting palim
// against an existing commits/ directory with different --width/
// --height resumes numbering (Phase 11) rather than starting a new
// experiment, so two commits from different invocations of the same
// experiment can genuinely have different resolutions.
std::string formatResolutionChange(const CommitMetadata& before, const CommitMetadata& after);

// The "what changed on the software side?" block between two
// consecutive commits: the Git commit hash moving, and any files that
// became dirty that weren't before (files that went from dirty to
// clean are deliberately not reported -- this answers "what got worse
// since the last commit", not a full symmetric diff). Empty if Git
// wasn't available for either commit, or nothing changed.
std::string formatGitChange(const CommitMetadata& before, const CommitMetadata& after);

// The per-commit summary block: timestamp, change/sharpness scores,
// the changed region (if any), camera settings, and Git state (if
// available).
std::string formatCommit(const CommitMetadata& c);

// "<N>s"/"<N>m <N>s"/"<N>h <N>m", the coarsest two units that still
// convey the actual span -- a 2-day experiment reported down to the
// second would be harder to read, not more informative. `totalSeconds`
// must be >= 0 (formatSummary below only ever calls this after
// confirming the later timestamp isn't earlier than the first one).
std::string formatDuration(long long totalSeconds);

// "<N> commit(s)", plus "over <formatDuration(...)>" when at least two
// commits have timestamps that parse (as SnapshotWriter::formatTimestamp
// wrote them) and the last one isn't earlier than the first -- the
// at-a-glance "how much ground did this experiment actually cover"
// palim-timeline's per-commit listing doesn't answer on its own, since
// that means scrolling to the first and last entries and reading the
// timestamps by hand. Only ever omits the "over ..." clause (not the
// whole line) when there's nothing meaningful to measure: a single
// commit, or a timestamp this build can't parse (a hand-edited or
// corrupted metadata.json, or one written before the "timestamp" field
// existed at all).
std::string formatSummary(const std::vector<CommitMetadata>& commits);

}  // namespace palim
