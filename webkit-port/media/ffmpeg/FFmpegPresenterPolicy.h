// SPDX-License-Identifier: GPL-3.0-or-later
//
// Frame presentation rules of the ffmpeg media engine's presenter thread
// (FFmpegVideoPresenter.h). Engine-independent (no WebCore/WTF/ffmpeg):
// callers pass the clock time, so the host tests drive it with a fake clock.
//
//  - while playing, frames are timed by SmoothVideoClock, which follows the
//    audio clock without its steps;
//  - a frame is due once the clock reached its pts (5 ms early tolerance on
//    the audio clock, which moves in steps; 0.5 ms on the smooth one);
//    the presenter sleeps until then, at most maxWaitSeconds at a time,
//    because an audio-driven clock can jump;
//  - a due frame is shown even when it is late, unless it is more than
//    1.5 frame intervals late and a newer frame is already decoded: then it
//    is dropped and the newer one is considered instead;
//  - paused or seeking, the first frame of a new position is shown at once.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>

namespace WebCore {
namespace FFmpegMedia {

constexpr double presenterEarlyTolerance = 0.005;
// On the smooth clock an early frame is only jitter: wait for its time.
constexpr double presenterSmoothEarlyTolerance = 0.0005;
constexpr double presenterLateIntervals = 1.5;
constexpr double presenterDefaultInterval = 1.0 / 30;
constexpr double presenterMinWaitSeconds = 0.001;
constexpr double presenterMaxWaitSeconds = 0.010;
// No frame decoded yet while playing: poll the decoder's output this often.
constexpr double presenterPollSeconds = 0.004;
// Paused, nothing to show: the main thread wakes the presenter on changes.
constexpr double presenterIdleSeconds = 0.020;

enum class PresentAction { Wait, Show, Drop };

struct PresentDecision {
    PresentAction action { PresentAction::Wait };
    // Wait: seconds of media time until the frame is due.
    double untilDue { 0 };
    // Show/Drop: how late the frame is (never negative).
    double lateness { 0 };
};

// Frame duration, else the distance to the next frame, else 30 fps; bounded
// so a broken timestamp neither drops everything nor nothing.
inline double presentationInterval(double framePts, double frameDuration, std::optional<double> nextPts)
{
    double interval = frameDuration;
    if (!(interval > 0) && nextPts && *nextPts > framePts)
        interval = *nextPts - framePts;
    if (!(interval > 0))
        interval = presenterDefaultInterval;
    return std::clamp(interval, 1.0 / 240, 0.25);
}

inline PresentDecision decidePresentation(double framePts, double frameDuration, std::optional<double> nextPts, double clock, bool showAtOnce, double earlyTolerance = presenterEarlyTolerance)
{
    PresentDecision decision;
    if (showAtOnce) {
        decision.action = PresentAction::Show;
        decision.lateness = std::max(0.0, clock - framePts);
        return decision;
    }
    if (framePts > clock + earlyTolerance) {
        decision.action = PresentAction::Wait;
        decision.untilDue = framePts - clock;
        return decision;
    }
    decision.lateness = std::max(0.0, clock - framePts);
    double interval = presentationInterval(framePts, frameDuration, nextPts);
    decision.action = decision.lateness > presenterLateIntervals * interval && nextPts ? PresentAction::Drop : PresentAction::Show;
    return decision;
}

// Resume from a hidden page (FFmpegVideoDecoder::runRemote). While hidden the
// decoder holds its input queue rather than draining it: a drained queue lets
// the source feed forward to the end of the buffered range, so decode resumes
// far ahead of the audio clock and the player (which only reaches those pts
// much later) shows nothing while the UI's slots fill with unshowable frames.
//
// resumeDecodeAheadOfClock models where decode resumes relative to the clock.
// `drainWhileHidden` false (the fix) keeps the resume position at the hold
// point, which the advancing clock has caught up to or passed, so the frame
// is at or behind the clock and plays at once; true (the old behaviour)
// resumes at the buffered end, ahead of the clock, which freezes. Returns the
// seconds the first decoded frame is ahead of the clock (<= 0: behind, shown
// at once and dropped-behind as needed).
inline double resumeDecodeAheadOfClock(bool drainWhileHidden, double holdPts, double bufferedEndPts,
    double clockAtResume, double gopSeconds)
{
    double resumePts = drainWhileHidden ? bufferedEndPts : holdPts;
    // Decode restarts at the first keyframe at or after the resume position.
    double keyframePts = resumePts + gopSeconds;
    return keyframePts - clockAtResume;
}

// The player recovers after a resume only when the first decoded frame is
// within reach of the clock (not stuck far ahead of it).
inline bool resumeConverges(double aheadOfClockSeconds, double reachSeconds)
{
    return aheadOfClockSeconds <= reachSeconds;
}

// Wall-clock seconds to sleep before the next decision. `untilDue` is media
// time; at playback rate r it passes r times faster.
inline double presenterWaitSeconds(std::optional<double> untilDue, double rate, bool running)
{
    if (!running)
        return presenterIdleSeconds;
    if (!untilDue)
        return presenterPollSeconds;
    double wall = rate > 0 ? *untilDue / rate : *untilDue;
    return std::clamp(wall, presenterMinWaitSeconds, presenterMaxWaitSeconds);
}

// The playback position frames are timed by. The audio clock is the master,
// but it advances in report steps and wobbles by milliseconds, which showed as
// uneven frame times. This clock runs on wall time and leans towards the audio
// clock by at most 1 % of speed (inaudible as lip-sync error, invisible as
// motion); only a real jump (a seek, an audio gap) moves it at once.
class SmoothVideoClock {
public:
    // Fraction of the offset corrected per second.
    static constexpr double followGain = 0.5;
    static constexpr double maxSlew = 0.01;
    static constexpr double snapSeconds = 0.25;
    // Just started: line up at once instead of slewing for many seconds.
    static constexpr double settleSeconds = 2.0;
    static constexpr double settleSnapSeconds = 0.04;
    // The audio clock not moving for this long has stopped (its reports come
    // every 20 ms or so).
    static constexpr double standstillSeconds = 0.08;
    // Not read for this long: nothing to continue from.
    static constexpr double maxGapSeconds = 1.0;

    // The position at wall time `now`, given the audio clock's. It stands
    // still until the audio clock moves: at the start the sound needs
    // 100-200 ms to reach the speakers, and it can stop later (underrun).
    double update(double now, double audio, double rate)
    {
        double elapsed = now - m_now;
        if (!m_valid || rate != m_rate || elapsed < 0 || elapsed > maxGapSeconds) {
            if (m_valid)
                ++m_snaps;
            m_valid = true;
            m_moving = false;
            m_rate = rate;
            return jump(now, audio);
        }
        bool audioMoved = audio != m_audio;
        if (!m_moving) {
            if (!audioMoved) {
                m_now = now;
                return m_position;
            }
            m_moving = true;
            m_startedAt = now;
            return jump(now, audio);
        }
        if (!audioMoved && now - m_audioMovedAt > standstillSeconds) {
            ++m_stops;
            m_moving = false;
            m_now = now;
            return m_position;
        }
        double predicted = m_position + elapsed * rate;
        double limit = now - m_startedAt < settleSeconds ? settleSnapSeconds : snapSeconds;
        if (std::abs(audio - predicted) > limit) {
            ++m_snaps;
            return jump(now, audio);
        }
        if (audioMoved) {
            m_audio = audio;
            m_audioMovedAt = now;
        }
        m_offset = audio - predicted;
        m_position = predicted + std::clamp(m_offset * followGain, -maxSlew, maxSlew) * rate * elapsed;
        m_now = now;
        return m_position;
    }

    // The next update() starts at the audio clock (paused, stalled, seeking).
    void reset() { m_valid = false; }

    // Audio clock minus this clock at the last update.
    double offset() const { return m_offset; }
    // Times it jumped to the audio clock while running.
    unsigned snaps() const { return m_snaps; }
    // Times it stopped because the audio clock did.
    unsigned stops() const { return m_stops; }

private:
    double jump(double now, double audio)
    {
        m_position = audio;
        m_offset = 0;
        m_audio = audio;
        m_audioMovedAt = now;
        m_now = now;
        return m_position;
    }

    bool m_valid { false };
    bool m_moving { false };
    double m_now { 0 };
    double m_position { 0 };
    double m_rate { 1 };
    double m_offset { 0 };
    double m_audio { 0 };
    double m_audioMovedAt { 0 };
    double m_startedAt { 0 };
    unsigned m_snaps { 0 };
    unsigned m_stops { 0 };
};

// Per-interval counters for the "presenter:" log line.
class PresenterStats {
public:
    void record(const PresentDecision& decision)
    {
        if (decision.action == PresentAction::Wait)
            return;
        ++m_due;
        if (decision.action == PresentAction::Show) {
            ++m_shown;
            m_maxLateness = std::max(m_maxLateness, decision.lateness);
        } else
            ++m_lateDropped;
    }

    unsigned due() const { return m_due; }
    unsigned shown() const { return m_shown; }
    unsigned lateDropped() const { return m_lateDropped; }
    double maxLatenessMilliseconds() const { return m_maxLateness * 1000; }

    // True once `interval` seconds passed since the first call (which only
    // starts the interval); the caller then logs line() and calls reset().
    bool intervalElapsed(double now, double interval)
    {
        if (!m_started) {
            m_started = true;
            m_intervalStart = now;
            return false;
        }
        return now - m_intervalStart >= interval;
    }

    std::string line() const
    {
        char text[128];
        snprintf(text, sizeof(text), "presenter: due %u shown %u late-dropped %u max lateness %.1f ms", m_due, m_shown, m_lateDropped, maxLatenessMilliseconds());
        return text;
    }

    void reset(double now)
    {
        m_due = m_shown = m_lateDropped = 0;
        m_maxLateness = 0;
        m_intervalStart = now;
    }

private:
    unsigned m_due { 0 };
    unsigned m_shown { 0 };
    unsigned m_lateDropped { 0 };
    double m_maxLateness { 0 };
    double m_intervalStart { 0 };
    bool m_started { false };
};

} // namespace FFmpegMedia
} // namespace WebCore
