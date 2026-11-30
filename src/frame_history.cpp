#include "frame_history.hpp"

#include "frame_quality.hpp"

namespace palim {

FrameHistory::FrameHistory(std::size_t capacity) : buffer_(capacity) {}

void FrameHistory::push(cv::Mat frame, std::chrono::steady_clock::time_point timestamp) {
    // No clone() here: that was only ever needed for cv::VideoCapture's
    // documented internal-buffer-reuse gotcha (reads past the next
    // grab() could alias a backend scratch buffer), and Camera hasn't
    // used cv::VideoCapture since Phase 2's raw V4L2 rewrite -- grab()
    // now allocates a brand-new cv::Mat (via cv::cvtColor's own output
    // allocation) on every single call, confirmed directly in
    // camera.cpp, so there's no shared buffer left to alias in the
    // first place. `frame` is already this function's own private copy
    // of the Mat header (pass-by-value), sharing refcounted ownership of
    // that unique buffer the same way every other stage of this pipeline
    // (StateMachine's lastFrame_/beforeFrame_, main.cpp's own prevFrame)
    // already holds onto frames well past their original grab() call,
    // with no clone() of their own.
    buffer_.push(BufferedFrame{timestamp, std::move(frame)});
}

std::optional<cv::Mat> FrameHistory::bestFrameInRange(std::chrono::steady_clock::time_point from,
                                                        std::chrono::steady_clock::time_point to) const {
    std::optional<cv::Mat> best;
    double bestScore = -1.0;

    for (const auto& sample : buffer_.snapshot()) {
        if (sample.timestamp < from || sample.timestamp > to) {
            continue;
        }
        const double score = computeSharpness(sample.frame);
        if (score > bestScore) {
            bestScore = score;
            best = sample.frame;
        }
    }
    return best;
}

}  // namespace palim
