#include "timeline_format.hpp"

#include <algorithm>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace palim {

namespace {

// Parses a timestamp exactly as SnapshotWriter::formatTimestamp wrote it
// ("%Y-%m-%dT%H:%M:%S", via localtime_r) back into a std::time_t, or
// nullopt if it doesn't match that format at all -- a hand-edited or
// corrupted metadata.json's "timestamp" field, or one from before that
// field existed (commit_metadata.cpp's extractRawValue falls back to
// "" for a missing key), shouldn't crash or silently misreport
// formatSummary's elapsed time, just leave it out the same way a
// missing/malformed "changed_region" already is for formatCommit.
// mktime() interprets a std::tm as *local* time, the exact inverse of
// the localtime_r() that produced this string, so the round trip is
// self-consistent as long as the same timezone/DST rules were in effect
// when both the first and last commit's timestamps were written --
// true for all but a multi-day run straddling a DST transition, which
// would only skew the summary's reported span by an hour, never crash
// or misorder anything.
std::optional<std::time_t> parseTimestamp(const std::string& timestamp) {
    std::tm tm{};
    std::istringstream in(timestamp);
    in >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (in.fail()) {
        return std::nullopt;
    }
    tm.tm_isdst = -1;  // let mktime() determine DST rather than assuming either way
    const std::time_t result = std::mktime(&tm);
    if (result == static_cast<std::time_t>(-1)) {
        return std::nullopt;
    }
    return result;
}

}  // namespace

TimelineArgs parseTimelineArgs(const std::vector<std::string>& args) {
    TimelineArgs result;
    for (const auto& arg : args) {
        if (arg == "--help" || arg == "-h") {
            result.helpRequested = true;
            return result;
        }
    }
    for (const auto& arg : args) {
        if (arg == "--version" || arg == "-v") {
            result.versionRequested = true;
            return result;
        }
    }
    if (!args.empty()) {
        result.commitsDir = args[0];
    }
    return result;
}

std::string formatShortHash(const std::string& hash) {
    return hash.substr(0, std::min<std::size_t>(7, hash.size()));
}

std::string formatOptionalIntChange(const std::string& label, std::optional<int> before,
                                     std::optional<int> after) {
    if (before == after) {
        return "";
    }
    std::ostringstream out;
    out << "        " << label << ": ";
    if (before) {
        out << *before;
    } else {
        out << "?";
    }
    out << " -> ";
    if (after) {
        out << *after;
    } else {
        out << "?";
    }
    out << "\n";
    return out.str();
}

std::string formatResolutionChange(const CommitMetadata& before, const CommitMetadata& after) {
    if (before.width == after.width && before.height == after.height) {
        return "";
    }
    std::ostringstream out;
    out << "        resolution: " << before.width << "x" << before.height << " -> " << after.width << "x"
        << after.height << "\n";
    return out.str();
}

std::string formatGitChange(const CommitMetadata& before, const CommitMetadata& after) {
    if (!before.gitAvailable || !after.gitAvailable) {
        return "";
    }
    if (before.gitCommit == after.gitCommit && before.dirtyFiles == after.dirtyFiles) {
        return "";
    }

    std::ostringstream out;
    if (before.gitCommit != after.gitCommit) {
        out << "        git: " << formatShortHash(before.gitCommit) << " -> "
            << formatShortHash(after.gitCommit) << "\n";
    }

    std::vector<std::string> newlyDirty;
    for (const auto& file : after.dirtyFiles) {
        if (std::find(before.dirtyFiles.begin(), before.dirtyFiles.end(), file) == before.dirtyFiles.end()) {
            newlyDirty.push_back(file);
        }
    }
    if (!newlyDirty.empty()) {
        out << "        newly modified:";
        for (const auto& file : newlyDirty) {
            out << " " << file;
        }
        out << "\n";
    }
    return out.str();
}

std::string formatCommit(const CommitMetadata& c) {
    std::ostringstream out;
    out << "#" << c.id << "  " << c.timestamp << "\n";
    out << "  change: " << c.changeScore << "%   sharpness: " << c.sharpnessScore << "\n";
    if (c.changedRegion) {
        const auto& r = *c.changedRegion;
        out << "  region: (" << r.x << "," << r.y << ") " << r.width << "x" << r.height << "\n";
    }
    out << "  camera: " << c.width << "x" << c.height;
    if (c.exposureAuto) {
        out << "  exposure_auto=" << *c.exposureAuto;
    }
    if (c.exposureAbsolute) {
        out << "  exposure=" << *c.exposureAbsolute;
    }
    if (c.gain) {
        out << "  gain=" << *c.gain;
    }
    if (c.whiteBalanceAuto) {
        out << "  white_balance_auto=" << *c.whiteBalanceAuto;
    }
    if (c.whiteBalanceTemperature) {
        out << "  wb=" << *c.whiteBalanceTemperature << "K";
    }
    out << "\n";
    if (c.gitAvailable) {
        out << "  git: " << formatShortHash(c.gitCommit) << " (" << c.dirtyFiles.size() << " dirty files)\n";
    }
    return out.str();
}

std::string formatDuration(long long totalSeconds) {
    if (totalSeconds < 60) {
        return std::to_string(totalSeconds) + "s";
    }
    const long long totalMinutes = totalSeconds / 60;
    if (totalMinutes < 60) {
        return std::to_string(totalMinutes) + "m " + std::to_string(totalSeconds % 60) + "s";
    }
    const long long totalHours = totalMinutes / 60;
    return std::to_string(totalHours) + "h " + std::to_string(totalMinutes % 60) + "m";
}

std::string formatSummary(const std::vector<CommitMetadata>& commits) {
    std::ostringstream out;
    out << commits.size() << (commits.size() == 1 ? " commit" : " commits");

    if (commits.size() >= 2) {
        const auto first = parseTimestamp(commits.front().timestamp);
        const auto last = parseTimestamp(commits.back().timestamp);
        if (first && last && *last >= *first) {
            out << " over " << formatDuration(static_cast<long long>(std::difftime(*last, *first)));
        }
    }

    out << "\n";
    return out.str();
}

}  // namespace palim
