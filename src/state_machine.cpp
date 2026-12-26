#include "state_machine.hpp"

namespace palim {

namespace {

// cv::Rect's own operator| already computes the minimal bounding
// rectangle containing both operands; this just extends that to a pair
// of std::optional<cv::Rect>, where "no region yet" (nullopt) unions
// away to whatever the other side has, the same way an empty cv::Rect
// already does inside operator| itself.
std::optional<cv::Rect> UnionRegion(const std::optional<cv::Rect>& a, const std::optional<cv::Rect>& b) {
    if (!a) {
        return b;
    }
    if (!b) {
        return a;
    }
    return *a | *b;
}

}  // namespace

StateMachine::StateMachine(double changeThresholdPercent, std::chrono::milliseconds stableDuration)
    : changeThresholdPercent_(changeThresholdPercent), stableDuration_(stableDuration) {}

std::optional<CommitEvent> StateMachine::update(double changedPercent, std::optional<cv::Rect> changedRegion,
                                                 const cv::Mat& frame, std::chrono::steady_clock::time_point now,
                                                 const CameraSettings& settings) {
    std::optional<CommitEvent> event;
    const bool changing = changedPercent > changeThresholdPercent_;
    // lastFrame_ is still its default-constructed, empty self until the
    // very end of this function's first-ever call sets it to a real
    // frame -- so on that first call, there is no genuine "frame just
    // before this one" to fall back on yet. Letting a Stable -> Changing
    // transition through anyway would capture that empty Mat as
    // beforeFrame_, and SnapshotWriter::write() crashes trying to
    // cv::imwrite() an empty image. Camera auto-exposure/white-balance
    // settling in the first couple of real frames, or the desk already
    // mid-motion when palim starts, both make this concretely reachable,
    // not just a theoretical gap.
    const bool haveBaseline = !lastFrame_.empty();

    switch (state_) {
        case State::Stable:
            if (haveBaseline && changing) {
                // lastFrame_ is the most recent frame we saw while still
                // stable — i.e. the state of the desk just before this
                // change started. changedPercent at this exact instant
                // describes the change that triggered this commit cycle --
                // captured now, not read off whichever tick eventually
                // confirms stability (see the eventual CommitEvent below,
                // and triggerChangeScore_'s own comment in
                // state_machine.hpp). changedRegion starts the same way,
                // but — unlike changedPercent — keeps accumulating below,
                // rather than staying pinned to this one tick's own
                // possibly-partial reading.
                beforeFrame_ = lastFrame_;
                triggerChangeScore_ = changedPercent;
                accumulatedChangedRegion_ = changedRegion;
                state_ = State::Changing;
            }
            break;

        case State::Changing:
            if (!changing) {
                state_ = State::WaitForStable;
                stableSince_ = now;
            } else {
                // Still genuinely changing (above threshold, same as the
                // tick that triggered this episode) -- a real desk change
                // can easily take several frames to finish moving across
                // the shot, each one only capturing wherever it happens
                // to be at that instant relative to the one before it.
                // Unioning every one of those into a running bounding box
                // is what actually answers "where did the *whole* change
                // happen," not just "where was it when it first crossed
                // the threshold."
                accumulatedChangedRegion_ = UnionRegion(accumulatedChangedRegion_, changedRegion);
            }
            break;

        case State::WaitForStable:
            if (changing) {
                // Motion resumed before we reached stableDuration_; treat
                // it as still one continuous change -- including this
                // tick's own region in the accumulation above, the same
                // as any other real Changing tick, for the same reason
                // beforeFrame_/triggerChangeScore_ aren't reset by a
                // resumption either: this is still the same change
                // episode, not a new one.
                state_ = State::Changing;
                accumulatedChangedRegion_ = UnionRegion(accumulatedChangedRegion_, changedRegion);
            } else if (now - stableSince_ >= stableDuration_) {
                event = CommitEvent{beforeFrame_,              frame,        triggerChangeScore_,
                                     accumulatedChangedRegion_, stableSince_, now,
                                     settings};
                state_ = State::Stable;
            }
            break;
    }

    lastFrame_ = frame;
    return event;
}

}  // namespace palim
