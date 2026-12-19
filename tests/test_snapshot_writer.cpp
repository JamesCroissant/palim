#include <gtest/gtest.h>

#include <fstream>

#include "snapshot_writer.hpp"

namespace {

cv::Mat solidFrame(int shade) { return cv::Mat(40, 40, CV_8UC3, cv::Scalar(shade, shade, shade)); }

palim::CommitEvent makeCommitEvent() {
    palim::CommitEvent event;
    event.before = solidFrame(50);
    event.after = solidFrame(200);
    event.changeScore = 42.0;
    event.stableWindowStart = std::chrono::steady_clock::now();
    event.stableWindowEnd = event.stableWindowStart + std::chrono::seconds(1);
    return event;
}

class SnapshotWriterTest : public ::testing::Test {
protected:
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "palim_test_snapshot_writer";

    void SetUp() override { std::filesystem::remove_all(dir); }
    void TearDown() override { std::filesystem::remove_all(dir); }
};

TEST_F(SnapshotWriterTest, FirstCommitInAFreshDirectoryIsNumbered001) {
    palim::SnapshotWriter writer(dir);
    EXPECT_TRUE(writer.write(makeCommitEvent()));

    EXPECT_TRUE(std::filesystem::exists(dir / "001" / "before.jpg"));
    EXPECT_TRUE(std::filesystem::exists(dir / "001" / "after.jpg"));
    EXPECT_TRUE(std::filesystem::exists(dir / "001" / "metadata.json"));
}

// The bug this test guards against: write() used to be void, so a
// commit that failed to save -- a full disk, a permissions problem, a
// stray file occupying the exact "NNN" path a future commit ID needs --
// had no way to tell main.cpp's storage thread anything went wrong. It
// printed "COMMIT saved" regardless, and in the case reproduced here
// (create_directories throwing std::filesystem::filesystem_error because
// a regular file already sits at the path write() needs to turn into a
// directory) it didn't just lie about success -- it threw straight out
// of write(), which would have crashed the whole storage thread (and,
// with it, the still-running capture/processing threads' work) over one
// bad commit.
TEST_F(SnapshotWriterTest, WriteReturnsFalseInsteadOfCrashingWhenTheCommitDirectoryCannotBeCreated) {
    palim::SnapshotWriter writer(dir);
    // "001" is the ID the first write() call will try to use -- block it
    // with a regular file instead of letting it become a directory.
    std::ofstream(dir / "001") << "a stray file, not a directory";

    EXPECT_FALSE(writer.write(makeCommitEvent()));
    // Nothing crashed (we got here), and no half-written artifacts ended
    // up anywhere claiming to be commit 001.
    EXPECT_FALSE(std::filesystem::exists(dir / "001" / "before.jpg"));

    // The writer must still be usable afterwards -- one bad commit
    // doesn't wedge every future one.
    EXPECT_TRUE(writer.write(makeCommitEvent()));
    EXPECT_TRUE(std::filesystem::exists(dir / "002" / "before.jpg"));
}

TEST_F(SnapshotWriterTest, SuccessiveCommitsInOneRunIncrementSequentially) {
    palim::SnapshotWriter writer(dir);
    writer.write(makeCommitEvent());
    writer.write(makeCommitEvent());
    writer.write(makeCommitEvent());

    EXPECT_TRUE(std::filesystem::exists(dir / "001"));
    EXPECT_TRUE(std::filesystem::exists(dir / "002"));
    EXPECT_TRUE(std::filesystem::exists(dir / "003"));
}

// The bug this test guards against: a second SnapshotWriter constructed
// against a directory that already has commits 001-003 (e.g. after
// restarting palim) must continue at 004, not restart at 001 and
// silently overwrite the real commits already there.
TEST_F(SnapshotWriterTest, ResumingInAnExistingDirectoryDoesNotOverwritePriorCommits) {
    {
        palim::SnapshotWriter firstRun(dir);
        firstRun.write(makeCommitEvent());
        firstRun.write(makeCommitEvent());
        firstRun.write(makeCommitEvent());
    }

    // Mark commit 002 with a sentinel file, so overwriting that
    // directory (not just skipping the ID) would be caught too.
    std::ofstream sentinel(dir / "002" / "sentinel.txt");
    sentinel << "do not touch";
    sentinel.close();

    {
        palim::SnapshotWriter secondRun(dir);
        secondRun.write(makeCommitEvent());
    }

    EXPECT_TRUE(std::filesystem::exists(dir / "004"));
    EXPECT_FALSE(std::filesystem::exists(dir / "005"));
    ASSERT_TRUE(std::filesystem::exists(dir / "002" / "sentinel.txt"));
    std::ifstream check(dir / "002" / "sentinel.txt");
    std::string contents;
    std::getline(check, contents);
    EXPECT_EQ(contents, "do not touch");
}

// A non-numeric subdirectory (something a human created, or a future
// unrelated output) must not confuse the scan into throwing or into
// picking a bogus "highest ID".
TEST_F(SnapshotWriterTest, IgnoresNonNumericSubdirectories) {
    std::filesystem::create_directories(dir / "not-a-commit");
    std::filesystem::create_directories(dir / "001");

    palim::SnapshotWriter writer(dir);
    writer.write(makeCommitEvent());

    EXPECT_TRUE(std::filesystem::exists(dir / "002"));
}

// listCommitDirs's own comment already names this exact case ("a
// numeric name too long for int -- skip it"), but nothing exercised it:
// an all-digits directory name past INT_MAX makes std::stoi throw
// std::out_of_range, caught and skipped the same way a non-numeric name
// already is above -- not a crash, and not silently wrapped/truncated
// into some bogus small ID that could then collide with a real commit.
TEST_F(SnapshotWriterTest, IgnoresNumericSubdirectoryNamesTooLongForInt) {
    std::filesystem::create_directories(dir / "99999999999");  // digits only, overflows int
    std::filesystem::create_directories(dir / "001");

    palim::SnapshotWriter writer(dir);
    writer.write(makeCommitEvent());

    EXPECT_TRUE(std::filesystem::exists(dir / "002"));
}

// maxCommits defaults to 0 (unlimited) -- writing well past any
// plausible cap must never delete anything, matching this project's
// behavior before the cap existed.
TEST_F(SnapshotWriterTest, DefaultMaxCommitsOfZeroNeverPrunes) {
    palim::SnapshotWriter writer(dir);
    for (int i = 0; i < 5; ++i) {
        writer.write(makeCommitEvent());
    }

    EXPECT_TRUE(std::filesystem::exists(dir / "001"));
    EXPECT_TRUE(std::filesystem::exists(dir / "005"));
}

// With a cap set, writing past it deletes the oldest (lowest-numbered)
// commits first -- the most recent maxCommits ones survive.
TEST_F(SnapshotWriterTest, WritingPastMaxCommitsDeletesTheOldestFirst) {
    palim::SnapshotWriter writer(dir, /*maxCommits=*/3);
    for (int i = 0; i < 5; ++i) {
        writer.write(makeCommitEvent());
    }

    EXPECT_FALSE(std::filesystem::exists(dir / "001"));
    EXPECT_FALSE(std::filesystem::exists(dir / "002"));
    EXPECT_TRUE(std::filesystem::exists(dir / "003"));
    EXPECT_TRUE(std::filesystem::exists(dir / "004"));
    EXPECT_TRUE(std::filesystem::exists(dir / "005"));
}

// A backlog from a previous run under a larger (or no) cap is trimmed
// down to a newly-lowered cap in one pass on the very next write, not
// retroactively on construction and not one write() at a time.
TEST_F(SnapshotWriterTest, LoweringTheCapTrimsAnExistingBacklogOnTheNextWrite) {
    {
        palim::SnapshotWriter firstRun(dir);  // unlimited
        for (int i = 0; i < 5; ++i) {
            firstRun.write(makeCommitEvent());
        }
    }

    palim::SnapshotWriter secondRun(dir, /*maxCommits=*/2);
    // Construction alone (findNextAvailableId's own scan) must not prune.
    EXPECT_TRUE(std::filesystem::exists(dir / "001"));

    secondRun.write(makeCommitEvent());  // writes 006, then prunes to the cap

    EXPECT_TRUE(std::filesystem::exists(dir / "006"));
    EXPECT_TRUE(std::filesystem::exists(dir / "005"));
    EXPECT_FALSE(std::filesystem::exists(dir / "004"));
    EXPECT_FALSE(std::filesystem::exists(dir / "001"));
}

// Pruning must delete directories, not just leave an empty shell behind
// -- a pruned commit's before.jpg should not survive as orphaned data.
TEST_F(SnapshotWriterTest, PruningActuallyRemovesTheDirectoryContents) {
    palim::SnapshotWriter writer(dir, /*maxCommits=*/1);
    writer.write(makeCommitEvent());
    ASSERT_TRUE(std::filesystem::exists(dir / "001" / "before.jpg"));

    writer.write(makeCommitEvent());

    EXPECT_FALSE(std::filesystem::exists(dir / "001"));
    EXPECT_FALSE(std::filesystem::exists(dir / "001" / "before.jpg"));
}

// Pruning must not disturb the numbering sequence -- the next write
// after a prune still continues from the true highest ID ever written,
// not from however many directories happen to currently exist.
TEST_F(SnapshotWriterTest, PruningDoesNotResetTheIdSequence) {
    palim::SnapshotWriter writer(dir, /*maxCommits=*/2);
    for (int i = 0; i < 4; ++i) {
        writer.write(makeCommitEvent());
    }
    EXPECT_TRUE(std::filesystem::exists(dir / "003"));
    EXPECT_TRUE(std::filesystem::exists(dir / "004"));

    writer.write(makeCommitEvent());
    EXPECT_TRUE(std::filesystem::exists(dir / "005"));
    EXPECT_FALSE(std::filesystem::exists(dir / "003"));
}

TEST(JsonEscape, LeavesAnOrdinaryStringUnchanged) {
    EXPECT_EQ(palim::jsonEscape("src/capture.cpp"), "src/capture.cpp");
}

TEST(JsonEscape, EscapesQuotesAndBackslashes) {
    EXPECT_EQ(palim::jsonEscape("weird\"quote.txt"), "weird\\\"quote.txt");
    EXPECT_EQ(palim::jsonEscape("weird\\"), "weird\\\\");
}

// A raw control character (an embedded newline or tab in an unusual but
// real filename -- exactly what git_info.cpp's own unquoteGitPath
// already decodes correctly from git's own quoting of such a name) must
// never reach the output literally: RFC 8259 requires every control
// character be escaped, and a literal one here would make metadata.json
// invalid JSON.
TEST(JsonEscape, EscapesNamedControlCharacters) {
    EXPECT_EQ(palim::jsonEscape("weird\nname"), "weird\\nname");
    EXPECT_EQ(palim::jsonEscape("weird\tname"), "weird\\tname");
    EXPECT_EQ(palim::jsonEscape("weird\rname"), "weird\\rname");
    EXPECT_EQ(palim::jsonEscape("weird\bname"), "weird\\bname");
    EXPECT_EQ(palim::jsonEscape("weird\fname"), "weird\\fname");
}

// A control character with no short named escape (e.g. 0x01, SOH) falls
// back to the generic \u00XX form -- still a single valid escape, not a
// raw byte.
TEST(JsonEscape, EscapesOtherControlCharactersAsUnicodeEscapes) {
    EXPECT_EQ(palim::jsonEscape(std::string("weird\x01name")), "weird\\u0001name");
    EXPECT_EQ(palim::jsonEscape(std::string("weird\x1fname")), "weird\\u001fname");
}

}  // namespace
