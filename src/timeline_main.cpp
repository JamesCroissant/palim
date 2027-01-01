#include <iostream>
#include <vector>

#include "commit_metadata.hpp"
#include "timeline_format.hpp"

namespace {
// Shared with any future error path, so usage text can't drift from
// what --help itself prints -- the same reasoning palim's own
// printUsage (main.cpp) already follows.
void printUsage(std::ostream& out) {
    out << "Usage: palim-timeline [commits_dir] [--version|-v] [--help|-h]\n";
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
    const palim::TimelineArgs args =
        palim::parseTimelineArgs(std::vector<std::string>(argv + 1, argv + argc));
    if (args.helpRequested) {
        // Requesting help is not an error -- stdout and exit 0, matching
        // how every other command-line tool (and palim's own --help)
        // treats it rather than looking like a failure.
        printUsage(std::cout);
        return 0;
    }

    if (args.versionRequested) {
        // The exact commit this binary was built from, not an invented
        // semantic version -- same stdout/exit-0 treatment as --help
        // just above, for the same reason.
        std::cout << "palim-timeline " << PALIM_GIT_COMMIT << "\n";
        return 0;
    }

    const std::filesystem::path& commitsDir = args.commitsDir;
    const auto commits = palim::listCommits(commitsDir);

    if (commits.empty()) {
        std::cout << "No commits found in " << commitsDir << "\n";
        return 0;
    }

    std::cout << "Experiment Timeline\n\n";
    std::cout << palim::formatSummary(commits) << "\n";
    for (std::size_t i = 0; i < commits.size(); ++i) {
        std::cout << palim::formatCommit(commits[i]);

        if (i + 1 < commits.size()) {
            const auto& next = commits[i + 1];
            std::cout << "\n        |\n";
            std::cout << palim::formatResolutionChange(commits[i], next);
            std::cout << palim::formatOptionalIntChange("exposure_auto", commits[i].exposureAuto, next.exposureAuto);
            std::cout << palim::formatOptionalIntChange("exposure", commits[i].exposureAbsolute, next.exposureAbsolute);
            std::cout << palim::formatOptionalIntChange("gain", commits[i].gain, next.gain);
            std::cout << palim::formatOptionalIntChange("white_balance_auto", commits[i].whiteBalanceAuto,
                                                          next.whiteBalanceAuto);
            std::cout << palim::formatOptionalIntChange("white_balance", commits[i].whiteBalanceTemperature,
                                                          next.whiteBalanceTemperature);
            std::cout << palim::formatGitChange(commits[i], next);
            std::cout << "        v\n\n";
        }
    }

    return 0;
}
