#include "commit_metadata.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>

namespace palim {

namespace {

// Finds the closing quote for a JSON string whose opening quote is at
// s[openQuotePos], honoring backslash escapes correctly: a quote
// preceded by an *odd* number of consecutive backslashes is itself
// escaped (part of the string's content), not the closing delimiter.
// Checking only the single preceding character -- which is what this
// used to do -- gets that wrong for a value containing a literal
// backslash immediately before a real delimiter: a dirty file path
// ending in one literal "\" is written as "\\" by SnapshotWriter's
// jsonEscape(), and a naive single-character check sees that trailing
// backslash and wrongly concludes the quote right after it is escaped,
// sending the search past the string's real end.
std::optional<std::size_t> findClosingQuote(const std::string& s, std::size_t openQuotePos) {
    std::size_t pos = openQuotePos + 1;
    while (true) {
        pos = s.find('"', pos);
        if (pos == std::string::npos) {
            return std::nullopt;
        }
        std::size_t backslashCount = 0;
        for (std::size_t i = pos; i > 0 && s[i - 1] == '\\'; --i) {
            ++backslashCount;
        }
        if (backslashCount % 2 == 0) {
            return pos;
        }
        ++pos;  // this quote is escaped; keep searching after it
    }
}

// Returns c's value as a hex digit (0-15), or -1 if it isn't one --
// used below to decode a \uXXXX escape without throwing on a malformed
// one (an exception here would mean one bad dirty-file name aborts
// reading this whole document, not just that one string).
int hexDigitValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// Reverses SnapshotWriter's jsonEscape(): turns \", \\, \n, \t, \r, \b,
// \f, and \u00XX back into the literal byte each one represents, the
// complete set jsonEscape() ever writes, so a round-tripped string
// value (including one containing a raw control character, like an
// embedded newline in an unusual filename) comes back exactly as it
// went in. An escape this function doesn't recognize (including a
// malformed \u not followed by 4 hex digits) is left exactly as
// written rather than guessed at or dropped -- the same conservative
// "keep it literal" fallback unquoteGitPath (git_info.cpp) already uses
// for an escape sequence it doesn't recognize either.
std::string jsonUnescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) {
            out += s[i];
            continue;
        }
        switch (s[i + 1]) {
            case '"':
                out += '"';
                ++i;
                break;
            case '\\':
                out += '\\';
                ++i;
                break;
            case 'n':
                out += '\n';
                ++i;
                break;
            case 't':
                out += '\t';
                ++i;
                break;
            case 'r':
                out += '\r';
                ++i;
                break;
            case 'b':
                out += '\b';
                ++i;
                break;
            case 'f':
                out += '\f';
                ++i;
                break;
            case 'u': {
                const int d0 = i + 2 < s.size() ? hexDigitValue(s[i + 2]) : -1;
                const int d1 = i + 3 < s.size() ? hexDigitValue(s[i + 3]) : -1;
                const int d2 = i + 4 < s.size() ? hexDigitValue(s[i + 4]) : -1;
                const int d3 = i + 5 < s.size() ? hexDigitValue(s[i + 5]) : -1;
                if (d0 >= 0 && d1 >= 0 && d2 >= 0 && d3 >= 0) {
                    out += static_cast<char>((d0 << 12) | (d1 << 8) | (d2 << 4) | d3);
                    i += 5;
                } else {
                    out += s[i];
                }
                break;
            }
            default:
                out += s[i];
        }
    }
    return out;
}

// Finds "key": <value> and returns <value> (quotes stripped and
// escapes reversed for string values, otherwise the raw token up to
// the next , \n or }). Works here only because every key SnapshotWriter
// emits is unique across the whole document -- there's no need to
// track which object (top-level, "camera", "git") a key belongs to.
std::optional<std::string> extractRawValue(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    pos += needle.size();
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    if (pos >= json.size()) {
        return std::nullopt;
    }

    if (json[pos] == '"') {
        const auto end = findClosingQuote(json, pos);
        if (!end) {
            return std::nullopt;
        }
        return jsonUnescape(json.substr(pos + 1, *end - pos - 1));
    }

    auto end = json.find_first_of(",\n}", pos);
    if (end == std::string::npos) {
        end = json.size();
    }
    std::string value = json.substr(pos, end - pos);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

// std::stoi/std::stod throw on a value that isn't a parseable number at
// all -- reachable not just from a hand-edited file, but from a write
// torn mid-field (the process killed, or the disk full, between writing
// a key's colon and its value): extractRawValue still finds the key and
// returns whatever (possibly empty) text sits before the next
// ','/'\n'/'}', so the raw/null checks below never catch it, and the
// stoi/stod call sees something like "" instead. Every other way this
// function already tolerates a bad document -- a missing key, an
// explicit "null", a missing "changed_region" -- returns cleanly rather
// than throwing; an unparseable-but-present value is treated the same
// way here, not as a reason to crash whatever's reading this document
// (readCommitMetadata, and through it palim-timeline's whole listing).
std::optional<int> extractOptionalInt(const std::string& json, const std::string& key) {
    auto raw = extractRawValue(json, key);
    if (!raw || *raw == "null") {
        return std::nullopt;
    }
    try {
        return std::stoi(*raw);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

double extractDouble(const std::string& json, const std::string& key) {
    auto raw = extractRawValue(json, key);
    if (!raw) {
        return 0.0;
    }
    try {
        return std::stod(*raw);
    } catch (const std::exception&) {
        return 0.0;
    }
}

// extractDouble() above returns std::stod's result verbatim, with no
// isfinite or range check -- fine for changeScore/sharpnessScore, which
// stay doubles all the way through, but width/height (the only two
// callers that narrow the result to int, below) need more: a
// "width" field that's finite but far outside int's range, or
// nan/inf (std::stod parses both as a clean, no-exception "success",
// same hazard config.h-style timing flags in this account's sibling
// projects already guard against), overflows static_cast<int> --
// undefined behavior, not just a weird dimension. Confirmed directly
// with -fsanitize=float-cast-overflow: a "width": 1e300 field passes
// extractDouble() cleanly (a valid, finite double) and only overflows
// on the narrowing cast right after it. Malformed input here means a
// hand-edited or corrupted metadata.json, not a real width/height this
// program ever wrote itself -- falls back to 0, the same convention
// extractDouble's own try/catch already uses.
//
// Beyond that overflow hazard, this also rejects anything <= 0: both
// call sites are camera dimensions, and Config's own CLI-side
// validation (parseIntAtLeast(..., 1), see config.cpp) already
// guarantees every width/height this program itself ever writes is
// strictly positive -- there's no real capture that was ever "0x480"
// or "-100x480", only a hand-edited or corrupted field could produce
// one. Without this, such a value sailed through the overflow check
// above just as cleanly as a real resolution (it's finite and well
// within int's range), surfacing as a nonsensical negative or
// zero dimension in palim-timeline's output instead of the same "this
// field doesn't make sense" fallback the overflow/non-finite cases
// already get.
int extractBoundedInt(const std::string& json, const std::string& key) {
    const double value = extractDouble(json, key);
    if (!std::isfinite(value) || value <= 0.0 ||
        value > static_cast<double>(std::numeric_limits<int>::max())) {
        return 0;
    }
    return static_cast<int>(value);
}

std::optional<ChangedRegion> extractChangedRegion(const std::string& json) {
    // All four or none: "changed_region" is written as either a whole
    // object or the single token `null` (see SnapshotWriter), never
    // partially populated.
    const auto x = extractOptionalInt(json, "region_x");
    const auto y = extractOptionalInt(json, "region_y");
    const auto w = extractOptionalInt(json, "region_w");
    const auto h = extractOptionalInt(json, "region_h");
    if (!x || !y || !w || !h) {
        return std::nullopt;
    }
    return ChangedRegion{*x, *y, *w, *h};
}

// Finding the array's closing "]" up front, then parsing quoted strings
// only within that pre-sliced span, used to get the slice itself wrong
// whenever an entry's own content contains a literal "]" -- an entirely
// ordinary, valid Unix filename character (e.g. "notes[draft].txt") that
// jsonEscape() has no reason to escape, since "]" isn't a JSON-reserved
// character. A naive json.find(']', arrayStart) finds that embedded "]"
// first, slicing content short mid-string; the quote-scanning loop below
// then finds no valid quote pair at all inside the truncated slice and
// silently returns an empty list instead of the real one. Confirmed
// directly: a dirty_files array containing "a]weird.txt" then
// "normal.txt" read back as zero entries instead of two.
//
// Fixed by never pre-slicing on a bracket search at all: walk forward
// from the array's "[", and at each step ask which comes first, the
// next "]" or the next '"'. A quote coming first starts a real entry --
// parsed with the same quote-respecting findClosingQuote() used
// elsewhere, which only ever looks for quotes, so an embedded "]" inside
// that entry's own content is correctly consumed as part of the string
// instead of mistaken for the array's end. A "]" coming first (nothing
// left but whitespace/commas before it) is genuinely the end: there is
// no other character valid between entries in this schema that could
// also precede a real "]".
std::vector<std::string> extractStringArray(const std::string& json, const std::string& key) {
    std::vector<std::string> result;
    const std::string needle = "\"" + key + "\":";
    auto keyPos = json.find(needle);
    if (keyPos == std::string::npos) {
        return result;
    }
    auto arrayStart = json.find('[', keyPos);
    if (arrayStart == std::string::npos) {
        return result;
    }

    std::size_t i = arrayStart + 1;
    while (true) {
        const auto closeBracket = json.find(']', i);
        const auto openQuote = json.find('"', i);
        if (openQuote == std::string::npos || (closeBracket != std::string::npos && closeBracket < openQuote)) {
            break;  // the real end of the array: no entry starts before it
        }
        const auto close = findClosingQuote(json, openQuote);
        if (!close) {
            break;
        }
        result.push_back(jsonUnescape(json.substr(openQuote + 1, *close - openQuote - 1)));
        i = *close + 1;
    }
    return result;
}

}  // namespace

std::optional<CommitMetadata> readCommitMetadata(const std::filesystem::path& commitDir) {
    std::ifstream file(commitDir / "metadata.json");
    if (!file) {
        return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    const std::string json = buffer.str();

    CommitMetadata m;
    m.id = commitDir.filename().string();
    m.timestamp = extractRawValue(json, "timestamp").value_or("");
    m.changeScore = extractDouble(json, "change_score");
    m.sharpnessScore = extractDouble(json, "sharpness_score");
    m.changedRegion = extractChangedRegion(json);
    m.width = extractBoundedInt(json, "width");
    m.height = extractBoundedInt(json, "height");
    m.exposureAuto = extractOptionalInt(json, "exposure_auto");
    m.exposureAbsolute = extractOptionalInt(json, "exposure_absolute");
    m.gain = extractOptionalInt(json, "gain");
    m.whiteBalanceAuto = extractOptionalInt(json, "white_balance_auto");
    m.whiteBalanceTemperature = extractOptionalInt(json, "white_balance_temperature");
    m.gitAvailable = extractRawValue(json, "available").value_or("false") == "true";
    m.gitCommit = extractRawValue(json, "commit").value_or("");
    m.dirtyFiles = extractStringArray(json, "dirty_files");
    return m;
}

namespace {

// SnapshotWriter::write() zero-pads a commit's numeric ID to 3 digits
// (std::setw(3)), but that only sets a *minimum* width -- it doesn't
// truncate or widen the padding once an ID needs more digits than that,
// so directory "1000" is 4 characters, not "1000" re-padded to stay
// ahead of "999". A long-running, unattended session (exactly the use
// case --max-commits exists for) can genuinely reach a 4-digit commit
// count, and from there plain lexicographic path comparison gets the
// order wrong: "1000" sorts *before* "999" as a string ('1' < '9'),
// even though 1000 > 999 as a commit number. Parsing each directory
// name as the integer ID it actually is (the same way
// SnapshotWriter's own listCommitDirs() already does, for the same
// reason) and sorting by that instead makes the order correct no
// matter how many digits a commit ID ever grows to -- not just safe up
// to some larger but still eventually-reachable padding width.
std::optional<int> parseCommitId(const std::filesystem::path& dir) {
    const std::string name = dir.filename().string();
    if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return std::nullopt;
    }
    try {
        return std::stoi(name);
    } catch (const std::exception&) {
        return std::nullopt;  // e.g. a numeric name too long for int
    }
}

}  // namespace

// Directories outside SnapshotWriter's own "NNN" naming (a stray file,
// something a human created) have no parsed ID -- falling back to
// comparing those by path, as this used to do unconditionally whenever
// *either* side lacked an ID, does *not* keep the overall ordering a
// strict weak one (std::sort's own documented requirement for its
// comparator) despite what this function used to claim: a numeric dir
// compared against a non-numeric one fell back to raw path comparison,
// which doesn't respect the numeric dirs' own relative order once
// their digit widths differ. E.g. with "999", "1000", and a stray
// "5_quarantine": "1000" < "5_quarantine" and "5_quarantine" < "999"
// both hold under plain path comparison ('1' < '5' < '9'), which would
// require "1000" < "999" by transitivity -- but the numeric branch
// below correctly says 1000 is *not* less than 999. Confirmed directly:
// the old version had commitDirectoryLessThan(1000, 5_quarantine) and
// commitDirectoryLessThan(5_quarantine, 999) both true, but
// commitDirectoryLessThan(1000, 999) false -- a contract violation,
// not a strict weak ordering. Three real-world facts make the
// triggering input concretely reachable at once, not just theoretical:
// --max-commits (Phase 17) doesn't exist to prevent a long run from
// ever reaching a 4-digit ID, this file's own
// ReturnsCommitsInNumericOrderAcrossDifferentIdWidths test already
// establishes 4-digit IDs happen, and any stray non-"NNN" entry in
// commits/ (a human-created backup dir, anything this function already
// anticipated) supplies the non-numeric side. Fixed by always ranking
// a dir with a parsed numeric ID before one without, instead of only
// privileging the numeric comparison when *both* sides have one --
// group membership (has-an-ID or not) is now itself consistent and
// totally ordered, so there's no path left for an A<B<C<A-style cycle
// between a numeric and a non-numeric entry.
bool commitDirectoryLessThan(const std::filesystem::path& a, const std::filesystem::path& b) {
    const auto idA = parseCommitId(a);
    const auto idB = parseCommitId(b);
    if (idA && idB) {
        return *idA < *idB;
    }
    if (idA.has_value() != idB.has_value()) {
        return idA.has_value();  // a numeric ID always sorts first
    }
    return a < b;  // neither has an ID: fall back to path
}

std::vector<CommitMetadata> listCommits(const std::filesystem::path& commitsDir) {
    std::vector<CommitMetadata> result;
    if (!std::filesystem::exists(commitsDir)) {
        return result;
    }

    std::vector<std::filesystem::path> dirs;
    for (const auto& entry : std::filesystem::directory_iterator(commitsDir)) {
        if (entry.is_directory()) {
            dirs.push_back(entry.path());
        }
    }
    // See commitDirectoryLessThan's own comment for why this can't just
    // fall back to comparing paths whenever either side lacks a parsed
    // numeric ID.
    std::sort(dirs.begin(), dirs.end(), commitDirectoryLessThan);

    for (const auto& dir : dirs) {
        if (auto m = readCommitMetadata(dir)) {
            result.push_back(*m);
        }
    }
    return result;
}

}  // namespace palim
