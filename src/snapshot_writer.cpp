#include "snapshot_writer.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <utility>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "frame_quality.hpp"
#include "git_info.hpp"

namespace palim {

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            default:
                if (c < 0x20) {
                    std::ostringstream oss;
                    oss << "\\u" << std::hex << std::setfill('0') << std::setw(4) << static_cast<int>(c);
                    out += oss.str();
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

namespace {

// Renders the control's value, or the JSON literal null if this device
// doesn't support it.
std::string jsonOptionalInt(std::optional<int> value) {
    return value ? std::to_string(*value) : "null";
}

// Scans outputDir for subdirectories this class could have written
// (named "NNN", all digits -- anything else, a stray file or a
// directory a human created, is ignored rather than treated as a parse
// error), returning each one's numeric ID paired with its path, sorted
// ascending (oldest first). Shared by findNextAvailableId() (wants the
// newest -- the last entry) and pruneOldCommits() (wants to delete the
// oldest -- the first few entries).
std::vector<std::pair<int, std::filesystem::path>> listCommitDirs(const std::filesystem::path& outputDir) {
    std::vector<std::pair<int, std::filesystem::path>> dirs;
    if (!std::filesystem::exists(outputDir)) {
        return dirs;
    }
    for (const auto& entry : std::filesystem::directory_iterator(outputDir)) {
        if (!entry.is_directory()) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        const bool allDigits =
            !name.empty() &&
            std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
        if (!allDigits) {
            continue;
        }
        try {
            dirs.emplace_back(std::stoi(name), entry.path());
        } catch (const std::exception&) {
            continue;  // e.g. a numeric name too long for int -- skip it
        }
    }
    std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return dirs;
}

// Restarting palim against a directory with existing commits must
// resume numbering from there, not restart at 1 and silently overwrite
// them -- the exact failure mode this function exists to prevent.
int findNextAvailableId(const std::filesystem::path& outputDir) {
    const auto dirs = listCommitDirs(outputDir);
    return dirs.empty() ? 1 : dirs.back().first + 1;
}

}  // namespace

SnapshotWriter::SnapshotWriter(std::filesystem::path outputDir, int maxCommits)
    : outputDir_(std::move(outputDir)), maxCommits_(maxCommits) {
    std::filesystem::create_directories(outputDir_);
    nextId_ = findNextAvailableId(outputDir_);
}

std::string SnapshotWriter::formatTimestamp(std::chrono::system_clock::time_point tp) {
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
    localtime_r(&t, &tm);

    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S");
    return oss.str();
}

bool SnapshotWriter::write(const CommitEvent& event) {
    std::ostringstream id;
    id << std::setw(3) << std::setfill('0') << nextId_;

    const std::filesystem::path dir = outputDir_ / id.str();

    // Everything below -- create_directories, cv::imwrite, the metadata
    // ofstream -- can fail. create_directories throws std::filesystem::
    // filesystem_error rather than returning false when "dir" can't
    // actually become a directory (e.g. a stray file already sitting at
    // that exact "NNN" path); cv::imwrite instead fails silently (returns
    // false, no throw) for the more common disk-full/permission/missing-
    // directory cases. Catching both here, in one place, is what makes
    // the rest of this function's per-call bool checks below actually
    // meaningful -- without this, a thrown filesystem_error would
    // propagate straight out of write() and crash the whole storage
    // thread (and, with it, the still-running capture/processing threads'
    // work) over what should only ever cost this one commit.
    try {
        std::filesystem::create_directories(dir);

        bool ok = true;
        ok &= cv::imwrite((dir / "before.jpg").string(), event.before);
        ok &= cv::imwrite((dir / "after.jpg").string(), event.after);

        // A visible answer to "where did it change?" alongside the
        // metadata one: a copy of `after` with the changed region boxed,
        // rather than drawing on `after.jpg` itself -- computeSharpness()
        // below and any future consumer of the raw frame should still see
        // exactly what the camera captured, not an annotated version of
        // it.
        if (event.changedRegion) {
            cv::Mat annotated = event.after.clone();
            cv::rectangle(annotated, *event.changedRegion, cv::Scalar(0, 0, 255), 2);
            ok &= cv::imwrite((dir / "after_annotated.jpg").string(), annotated);
        }

        ok &= writeMetadata(dir, event);

        if (!ok) {
            std::cerr << "[palim] Warning: failed to fully write commit " << id.str() << " to "
                      << dir.string() << "\n";
        }

        ++nextId_;
        pruneOldCommits();
        return ok;
    } catch (const std::exception& e) {
        std::cerr << "[palim] Warning: failed to write commit " << id.str() << " to " << dir.string()
                   << ": " << e.what() << "\n";
        ++nextId_;
        pruneOldCommits();
        return false;
    }
}

bool SnapshotWriter::writeMetadata(const std::filesystem::path& dir, const CommitEvent& event) {
    const std::string timestamp = formatTimestamp(std::chrono::system_clock::now());
    const double sharpness = computeSharpness(event.after);
    const GitInfo git = captureGitInfo();

    const CameraSettings& cam = event.settings;

    std::ofstream meta(dir / "metadata.json");
    meta << "{\n"
         << "  \"timestamp\": \"" << timestamp << "\",\n"
         << "  \"change_score\": " << event.changeScore << ",\n"
         << "  \"sharpness_score\": " << sharpness << ",\n";
    // region_x/y/w/h, not x/y/width/height: the "camera" object below
    // already owns "width"/"height" as unique top-level key names, and
    // commit_metadata.cpp's reader finds a key anywhere in the whole
    // document rather than tracking which nested object it's in -- see
    // its own comment. Reusing "width"/"height" here would make it read
    // back the wrong one.
    if (event.changedRegion) {
        const cv::Rect& r = *event.changedRegion;
        meta << "  \"changed_region\": {\n"
             << "    \"region_x\": " << r.x << ",\n"
             << "    \"region_y\": " << r.y << ",\n"
             << "    \"region_w\": " << r.width << ",\n"
             << "    \"region_h\": " << r.height << "\n"
             << "  },\n";
    } else {
        meta << "  \"changed_region\": null,\n";
    }
    meta << "  \"camera\": {\n"
         << "    \"width\": " << cam.width << ",\n"
         << "    \"height\": " << cam.height << ",\n"
         << "    \"exposure_auto\": " << jsonOptionalInt(cam.exposureAuto) << ",\n"
         << "    \"exposure_absolute\": " << jsonOptionalInt(cam.exposureAbsolute) << ",\n"
         << "    \"gain\": " << jsonOptionalInt(cam.gain) << ",\n"
         << "    \"white_balance_auto\": " << jsonOptionalInt(cam.whiteBalanceAuto) << ",\n"
         << "    \"white_balance_temperature\": " << jsonOptionalInt(cam.whiteBalanceTemperature) << "\n"
         << "  },\n"
         << "  \"git\": {\n"
         << "    \"available\": " << (git.available ? "true" : "false") << (git.available ? ",\n" : "\n");
    if (git.available) {
        meta << "    \"commit\": \"" << jsonEscape(git.commitHash) << "\",\n"
             << "    \"dirty_files\": [";
        for (std::size_t i = 0; i < git.dirtyFiles.size(); ++i) {
            meta << (i == 0 ? "\n" : ",\n") << "      \"" << jsonEscape(git.dirtyFiles[i]) << "\"";
        }
        meta << (git.dirtyFiles.empty() ? "" : "\n") << "    ]\n";
    }
    meta << "  }\n"
         << "}\n";

    return static_cast<bool>(meta);
}

// Deletes the oldest (lowest-numbered) commit directories until at most
// maxCommits_ remain. A no-op when maxCommits_ is 0 (unlimited) or the
// count hasn't exceeded it yet -- this runs after every write(), so
// there's never more than one commit's worth to prune in the common
// case, but a backlog from a previous run under a larger (or no) limit
// is trimmed down to the new cap in one pass rather than one write() at
// a time.
void SnapshotWriter::pruneOldCommits() {
    if (maxCommits_ <= 0) {
        return;
    }
    const auto dirs = listCommitDirs(outputDir_);  // ascending by ID, oldest first
    if (dirs.size() <= static_cast<std::size_t>(maxCommits_)) {
        return;
    }
    const std::size_t toRemove = dirs.size() - static_cast<std::size_t>(maxCommits_);
    for (std::size_t i = 0; i < toRemove; ++i) {
        std::filesystem::remove_all(dirs[i].second);
    }
}

}  // namespace palim
