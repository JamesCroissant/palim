#pragma once

#include <optional>
#include <vector>

#include <opencv2/core.hpp>

namespace palim {

// Result of compareWithRegion(): the same changed-% compare() reports,
// plus where on the frame that change was concentrated.
struct ChangeResult {
    double changedPercent = 0.0;
    // The smallest axis-aligned rectangle containing every pixel counted
    // as changed. nullopt iff changedPercent's mask was entirely empty
    // (no pixel crossed pixelDiffThreshold_) -- there's no meaningful
    // bounding box of nothing.
    std::optional<cv::Rect> changedRegion;
};

// Stateless: given two frames, returns what fraction of pixels changed
// (and, via compareWithRegion, where). Doesn't decide whether that amount
// of change "means" anything -- that judgment (and the state it
// requires) belongs to StateMachine.
class ChangeDetector {
public:
    // pixelDiffThreshold: minimum per-pixel intensity difference (0-255)
    // to count as "changed", after blurring. Filters out sensor noise
    // and small lighting flicker.
    //
    // ignoreRegions excludes each of these rectangles (in the same
    // coordinate space as the frames passed to compare()/
    // compareWithRegion(), each clipped independently to the frame's own
    // bounds -- nothing throws if one is partially or entirely outside
    // them) from both the changed-% count and the bounding box: a
    // second monitor, a blinking status LED, or a wall clock in frame
    // would otherwise read as constant "changing" noise no --pixel-diff-
    // threshold/--blur-kernel-size retuning can filter out, since both
    // already operate on the whole frame uniformly and have no notion of
    // "this part doesn't matter." A real desk shot can easily have more
    // than one such distraction at once (a monitor *and* a wall clock),
    // so this takes as many as the caller wants to pass, not just one --
    // empty (the default) excludes nothing.
    explicit ChangeDetector(int pixelDiffThreshold = 25, int blurKernelSize = 21,
                             std::vector<cv::Rect> ignoreRegions = {});

    // Returns percentage (0.0-100.0) of pixels that differ between the
    // two frames. Frames must be the same size. Defined in terms of
    // compareWithRegion() below (see change_detector.cpp) -- this is
    // just its changedPercent, for callers that don't need the region.
    double compare(const cv::Mat& prevFrame, const cv::Mat& currFrame) const;

    // Same comparison as compare(), but also reports the bounding box of
    // where the frame changed -- a first, concrete step toward the
    // spec's "what changed physically?" goal (section 4): not *what*
    // changed, just *where*, but that's still strictly more than a bare
    // percentage says.
    ChangeResult compareWithRegion(const cv::Mat& prevFrame, const cv::Mat& currFrame) const;

private:
    cv::Mat changedMask(const cv::Mat& prevFrame, const cv::Mat& currFrame) const;
    static cv::Mat preprocess(const cv::Mat& frame, int blurKernelSize);

    int pixelDiffThreshold_;
    int blurKernelSize_;
    std::vector<cv::Rect> ignoreRegions_;
};

}  // namespace palim
