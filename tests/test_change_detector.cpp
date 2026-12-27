#include <gtest/gtest.h>

#include "change_detector.hpp"

namespace {

TEST(ChangeDetector, IdenticalFramesReadZero) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();

    palim::ChangeDetector detector;
    EXPECT_DOUBLE_EQ(detector.compare(a, b), 0.0);
}

TEST(ChangeDetector, LargeChangeReadsRoughlyProportional) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    b(cv::Rect(0, 0, 640, 240)).setTo(cv::Scalar(250, 250, 250));  // top half changed drastically

    palim::ChangeDetector detector;
    const double changed = detector.compare(a, b);

    // Should read close to 50% (blur bleed at the boundary keeps it from
    // being exact).
    EXPECT_GT(changed, 45.0);
    EXPECT_LT(changed, 55.0);
}

TEST(ChangeDetector, SubThresholdNoiseReadsZero) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b(480, 640, CV_8UC3, cv::Scalar(105, 105, 105));  // +5, below default threshold of 25

    palim::ChangeDetector detector;
    EXPECT_DOUBLE_EQ(detector.compare(a, b), 0.0);
}

TEST(ChangeDetectorRegion, IdenticalFramesHaveNoRegion) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();

    palim::ChangeDetector detector;
    const auto result = detector.compareWithRegion(a, b);
    EXPECT_DOUBLE_EQ(result.changedPercent, 0.0);
    EXPECT_FALSE(result.changedRegion.has_value());
}

TEST(ChangeDetectorRegion, ReportsTheSamePercentAsCompare) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    b(cv::Rect(0, 0, 640, 240)).setTo(cv::Scalar(250, 250, 250));

    palim::ChangeDetector detector;
    EXPECT_DOUBLE_EQ(detector.compareWithRegion(a, b).changedPercent, detector.compare(a, b));
}

// A change confined to one corner should report a region close to that
// corner's bounds, not the whole frame -- the entire point of this
// feature over the bare percentage compare() already returns.
TEST(ChangeDetectorRegion, LocalizedChangeReportsATightBoundingBox) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    const cv::Rect changedArea(400, 300, 150, 100);  // bottom-right-ish, well clear of edges
    b(changedArea).setTo(cv::Scalar(250, 250, 250));

    palim::ChangeDetector detector;
    const auto result = detector.compareWithRegion(a, b);
    ASSERT_TRUE(result.changedRegion.has_value());

    const cv::Rect& region = *result.changedRegion;
    // GaussianBlur bleeds the edges by roughly half the blur kernel
    // (default 21, so ~10px) in each direction -- allow generous slack
    // rather than pin an exact pixel match to an implementation detail.
    constexpr int kSlack = 15;
    EXPECT_GE(region.x, changedArea.x - kSlack);
    EXPECT_LE(region.x, changedArea.x + kSlack);
    EXPECT_GE(region.y, changedArea.y - kSlack);
    EXPECT_LE(region.y, changedArea.y + kSlack);
    EXPECT_LE(region.br().x, changedArea.br().x + kSlack);
    EXPECT_LE(region.br().y, changedArea.br().y + kSlack);
    // The real point: tight, not "the whole 640x480 frame".
    EXPECT_LT(region.width, 640);
    EXPECT_LT(region.height, 480);
}

// A change confined entirely within ignoreRegion should read as no
// change at all -- the whole point of the feature: a part of the frame
// that changes on its own (a monitor, a blinking LED) shouldn't trip
// detection no matter how large or sharp that change is.
TEST(ChangeDetectorIgnoreRegion, ChangeEntirelyInsideIgnoreRegionReadsZero) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    const cv::Rect changedArea(400, 300, 150, 100);
    b(changedArea).setTo(cv::Scalar(250, 250, 250));

    palim::ChangeDetector detector(/*pixelDiffThreshold=*/25, /*blurKernelSize=*/21,
                                    /*ignoreRegions=*/{cv::Rect(380, 280, 200, 150)});
    const auto result = detector.compareWithRegion(a, b);
    EXPECT_DOUBLE_EQ(result.changedPercent, 0.0);
    EXPECT_FALSE(result.changedRegion.has_value());
}

// A change outside ignoreRegion is unaffected by it -- ignoreRegion
// excludes only its own area, not detection generally.
TEST(ChangeDetectorIgnoreRegion, ChangeOutsideIgnoreRegionIsUnaffected) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    const cv::Rect changedArea(400, 300, 150, 100);
    b(changedArea).setTo(cv::Scalar(250, 250, 250));

    palim::ChangeDetector withIgnore(25, 21,
                                      {cv::Rect(0, 0, 50, 50)});  // top-left corner, nowhere near changedArea
    palim::ChangeDetector withoutIgnore(25, 21);
    EXPECT_DOUBLE_EQ(withIgnore.compare(a, b), withoutIgnore.compare(a, b));
}

// A change straddling the ignoreRegion boundary should still be
// detected for the part outside it -- ignoreRegion masks out its own
// pixels, not the whole change just because part of it overlaps.
TEST(ChangeDetectorIgnoreRegion, ChangePartiallyOverlappingIgnoreRegionIsPartiallyDetected) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    b(cv::Rect(0, 0, 640, 240)).setTo(cv::Scalar(250, 250, 250));  // top half changed

    palim::ChangeDetector withIgnore(25, 21, {cv::Rect(0, 0, 640, 120)});  // top quarter ignored
    const double changed = withIgnore.compare(a, b);
    // Roughly the other quarter (240-row change minus the 120-row
    // ignored slice, over the whole 480-row frame) should still read as
    // changed -- not 0 (fully suppressed) and not ~50% (ignoreRegion had
    // no effect).
    EXPECT_GT(changed, 15.0);
    EXPECT_LT(changed, 35.0);
}

// A region reaching past the frame's own bounds shouldn't throw or
// behave as if it were clamped to nothing -- only the part that
// actually overlaps the frame is excluded, same as a region entirely
// inside it.
TEST(ChangeDetectorIgnoreRegion, RegionExtendingPastFrameBoundsIsClippedNotRejected) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    b(cv::Rect(0, 0, 640, 240)).setTo(cv::Scalar(250, 250, 250));  // top half changed

    // Starts inside the frame but its stated width/height run well past
    // the right/bottom edges.
    palim::ChangeDetector withIgnore(25, 21, {cv::Rect(0, 0, 10000, 240)});
    EXPECT_NO_THROW({
        const double changed = withIgnore.compare(a, b);
        // Should read close to 0% -- the whole changed top half is
        // within the clipped region -- but not an exact 0.0: GaussianBlur
        // bleeds the change a few rows past row 240, same edge effect
        // LocalizedChangeReportsATightBoundingBox above already allows
        // slack for, and that sliver falls just outside the ignored
        // region's own boundary.
        EXPECT_LT(changed, 1.0);
    });
}

// The actual point of taking a list rather than a single region: two
// separate changing distractions (e.g. a monitor in one corner and a
// wall clock in another) must both be excludable at once, not just
// whichever one a single --ignore-region could name.
TEST(ChangeDetectorIgnoreRegion, TwoRegionsAreBothExcludedAtOnce) {
    cv::Mat a(480, 640, CV_8UC3, cv::Scalar(100, 100, 100));
    cv::Mat b = a.clone();
    const cv::Rect topLeft(50, 50, 100, 100);
    const cv::Rect bottomRight(450, 300, 100, 100);
    b(topLeft).setTo(cv::Scalar(250, 250, 250));
    b(bottomRight).setTo(cv::Scalar(250, 250, 250));

    // Each ignore region is padded 20px past its own changed area -- the
    // same margin ChangeEntirelyInsideIgnoreRegionReadsZero above already
    // uses to clear GaussianBlur's own edge bleed (kernel size 21, so
    // ~10px in each direction).
    palim::ChangeDetector detector(25, 21, {cv::Rect(30, 30, 140, 140), cv::Rect(430, 280, 140, 140)});
    const auto result = detector.compareWithRegion(a, b);
    EXPECT_DOUBLE_EQ(result.changedPercent, 0.0);
    EXPECT_FALSE(result.changedRegion.has_value());
}

}  // namespace
