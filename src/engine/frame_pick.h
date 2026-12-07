#pragma once

// Which frame of a video a position picks (Video Frame, fugue/video-frame): the one rule the node's kernel and its face on the
// canvas both use, so the frame the face shows is the frame a run takes. A position is a fraction of the frames, 0 the first and
// 1 the last; frames are counted from 0, and frame k lasts from k / fps to (k + 1) / fps.

#include <QtGlobal>

#include <algorithm>
#include <cmath>

namespace fugue::framepick {

// The frames a video has: the container's count, else its length times its rate (0: none, or not known).
inline qint64 count(qint64 frames, double duration, double fps) {
    if (frames > 0)
        return frames;
    return duration > 0 && fps > 0 ? std::llround(duration * fps) : 0;
}

// The frame `position` picks of `count`: the nearest, round(position x (count - 1)).
inline qint64 at(double position, qint64 count) {
    if (count <= 1 || !std::isfinite(position))
        return 0;
    return std::llround(std::clamp(position, 0.0, 1.0) * double(count - 1));
}

// The position that picks `frame` of `count`, exactly: frame / (count - 1), 0 for a video of one frame.
inline double position(qint64 frame, qint64 count) {
    if (count <= 1)
        return 0;
    return double(std::clamp<qint64>(frame, 0, count - 1)) / double(count - 1);
}

// When `frame` starts, in seconds; a fraction of a frame is a time inside it (frame + 0.5 its middle). 0 with no rate.
inline double time(double frame, double fps) { return fps > 0 ? frame / fps : 0; }

// The frame of `count` that is showing at `seconds`, the first or the last outside the video.
inline qint64 frameAt(double seconds, double fps, qint64 count) {
    if (count <= 0 || fps <= 0 || !std::isfinite(seconds))
        return 0;
    return std::clamp<qint64>(qint64(std::floor(seconds * fps)), 0, count - 1);
}

} // namespace fugue::framepick
