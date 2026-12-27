#include "change_detector.hpp"

#include <utility>

#include <opencv2/imgproc.hpp>

namespace palim {

ChangeDetector::ChangeDetector(int pixelDiffThreshold, int blurKernelSize,
                                std::vector<cv::Rect> ignoreRegions)
    : pixelDiffThreshold_(pixelDiffThreshold),
      blurKernelSize_(blurKernelSize),
      ignoreRegions_(std::move(ignoreRegions)) {}

cv::Mat ChangeDetector::preprocess(const cv::Mat& frame, int blurKernelSize) {
    cv::Mat gray;
    cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);

    cv::Mat blurred;
    cv::GaussianBlur(gray, blurred, cv::Size(blurKernelSize, blurKernelSize), 0);
    return blurred;
}

cv::Mat ChangeDetector::changedMask(const cv::Mat& prevFrame, const cv::Mat& currFrame) const {
    cv::Mat prevProcessed = preprocess(prevFrame, blurKernelSize_);
    cv::Mat currProcessed = preprocess(currFrame, blurKernelSize_);

    cv::Mat diff;
    cv::absdiff(prevProcessed, currProcessed, diff);

    cv::Mat mask;
    cv::threshold(diff, mask, pixelDiffThreshold_, 255, cv::THRESH_BINARY);

    // Zeroed out, not cropped away: changedPixels/totalPixels below both
    // still divide by the whole frame's area, so an ignored region just
    // can never itself cross the threshold -- it doesn't also shrink
    // what "100% changed" means for the rest of the frame. Each region
    // is clipped independently, so one entirely or partially outside the
    // frame doesn't affect whether another, fully in-bounds region still
    // gets masked.
    for (const cv::Rect& region : ignoreRegions_) {
        const cv::Rect clipped = region & cv::Rect(0, 0, mask.cols, mask.rows);
        if (clipped.area() > 0) {
            mask(clipped).setTo(0);
        }
    }
    return mask;
}

// Defined in terms of compareWithRegion() rather than its own copy of
// changedMask()/countNonZero()/percent math -- the two used to compute
// that identically but independently, which only held because nobody had
// touched either copy since. ChangeResult's own doc comment already
// states this as fact ("the same changed-% compare() reports"); now it's
// true by construction instead of by two call sites staying in sync on
// their own. compare() isn't even reachable from main.cpp today (only
// compareWithRegion() is called there), kept alive solely by its own
// tests -- the duplication was pure risk with no corresponding benefit,
// not even a hot-path optimization: boundingRect() below only runs when
// changedPixels > 0, so this costs nothing extra beyond that check.
double ChangeDetector::compare(const cv::Mat& prevFrame, const cv::Mat& currFrame) const {
    return compareWithRegion(prevFrame, currFrame).changedPercent;
}

ChangeResult ChangeDetector::compareWithRegion(const cv::Mat& prevFrame, const cv::Mat& currFrame) const {
    const cv::Mat mask = changedMask(prevFrame, currFrame);

    const int changedPixels = cv::countNonZero(mask);
    const int totalPixels = mask.rows * mask.cols;

    ChangeResult result;
    result.changedPercent = (static_cast<double>(changedPixels) / totalPixels) * 100.0;
    // boundingRect on an all-zero mask returns Rect(0,0,0,0) -- a
    // zero-area rectangle isn't a meaningful "where", so only report one
    // when something actually crossed the threshold.
    if (changedPixels > 0) {
        result.changedRegion = cv::boundingRect(mask);
    }
    return result;
}

}  // namespace palim
