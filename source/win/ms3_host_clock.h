#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ap {

// Tracks the staircase-shaped MS3 status readout as a continuous host clock.
//
// MuseScore 3 exposes a bar:beat:tick label, not a sample position. The label
// is sampled asynchronously and can be tens of milliseconds old, and it often
// stays unchanged through a long note. Treating the raw value as "now" makes a
// jump look like a late ordinary step; using the age of the sample fixes that.
//
// The clock deliberately separates two concepts:
//   * a checkpoint: a fresh raw reading is an authoritative host coordinate;
//   * a prediction: between checkpoints the local monotonic clock advances.
//
// A real discontinuity is reported through takeJump() so the backend can
// perform exactly one pending seek before rendering. Ordinary staircase steps
// never request an audio seek.
class Ms3HostClock
{
public:
    /// Anchor a newly started host transport. A play edge must use the last
    /// visible stopped position, not an old selection or the first status
    /// sample, so the caller supplies the coordinate explicitly.
    void startAt (double seconds, uint64_t nowMs)
    {
        if (!std::isfinite (seconds) || seconds < 0.0) return;
        m_estimate = seconds;
        m_anchorMs = nowMs;
        m_initialized = true;
        m_playing = true;
        m_jump = false;
        m_haveLastPlayingRaw = false;
        clearStoppedCandidate ();
    }

    /// Keep a stopped position exact while the host is not advancing.
    void pauseAt (double seconds, uint64_t nowMs)
    {
        if (!std::isfinite (seconds) || seconds < 0.0) return;
        m_estimate = seconds;
        m_anchorMs = nowMs;
        m_initialized = true;
        m_playing = false;
        m_jump = false;
        // Keep the last playback label. MuseScore can leave that exact label in
        // the status bar after Stop; it must not turn into a user seek merely
        // because it is observed again.
        clearStoppedCandidate ();
    }

    /// Returns the continuous score position for this observation. `sampleAge`
    /// is the age of the raw UIA reading; while playing it projects the reading
    /// to the observation instant. `jumpedBack` is supplied by the backstep
    /// filter (so a transient stale label is not mistaken for a loop). `fresh`
    /// is true only when the bar/beat/tick payload itself changed.
    double update (double raw, bool stepped, bool jumpedBack, bool held,
                   bool playing, bool transportValid, uint64_t nowMs,
                   double sampleAge = 0.0, bool fresh = true)
    {
        (void) stepped;
        (void) transportValid;
        m_jump = false;
        if (!std::isfinite (raw) || raw < 0.0)
            return m_initialized ? m_estimate : 0.0;

        const bool wasInitialized = m_initialized;
        const double observationDelta = wasInitialized && nowMs > m_anchorMs
            ? static_cast<double> (nowMs - m_anchorMs) * 0.001 : 0.0;
        const double age = playing
            ? std::clamp (std::isfinite (sampleAge) ? sampleAge : 0.0,
                          0.0, std::max (0.120, observationDelta + 0.010))
            : 0.0;
        const double observed = raw + age;

        if (!wasInitialized)
        {
            m_estimate = observed;
            m_anchorMs = nowMs;
            m_playing = playing;
            m_initialized = true;
            if (playing)
            {
                m_lastPlayingRaw = raw;
                m_lastPlayingLead = std::clamp (m_estimate - raw, 0.0, 0.35);
                m_haveLastPlayingRaw = true;
            }
            else clearStoppedCandidate ();
            return m_estimate;
        }

        const bool wasPlaying = m_playing;
        const double elapsed = nowMs > m_anchorMs
            ? static_cast<double> (nowMs - m_anchorMs) * 0.001 : 0.0;

        // Advance the continuous clock between observations. A repeated label
        // is expected during a long note and is not a new checkpoint.
        if (wasPlaying && elapsed > 0.0)
            m_estimate += elapsed;

        if (playing)
        {
            if (!wasPlaying)
            {
                // startAt() normally handles the Play edge. If a caller simply
                // flips the flag, keep the exact paused anchor; a genuinely
                // different fresh reading is a forward seek and must jump.
                if (fresh && observed > m_estimate + 0.35)
                {
                    m_estimate = observed;
                    m_jump = true;
                }
            }
            else
            {
                // A genuine forward jump is one where the age-corrected host
                // coordinate is beyond what the local clock could have
                // produced, even allowing for one quantised status interval.
                const double error = observed - m_estimate;
                const double forwardTolerance = std::max (0.35, elapsed * 0.75 + 0.20);
                if (!held && jumpedBack)
                {
                    m_estimate = observed;
                    m_jump = true;
                }
                else if (fresh && !held && error > forwardTolerance &&
                         error > std::max (0.65, elapsed * 0.75 + 0.35))
                {
                    // A forward click/drag can skip an arbitrary distance. The
                    // audio must follow it immediately with one pending seek.
                    m_estimate = observed;
                    m_jump = true;
                }
                else if (fresh && !held && error >= 0.0 &&
                         error <= std::max (0.18, elapsed + 0.12))
                {
                    // A normal status step is a checkpoint for the same
                    // continued transport; align the display clock to it but
                    // never ask the audio device to reposition.
                    m_estimate = observed;
                }
            }
        }
        else
        {
            if (wasPlaying)
            {
                // MuseScore freezes playPos when the transport stops, but the
                // status bar can keep showing the coordinate from the previous
                // note. Only an actually changed label can settle the clock.
                const bool stalePlaybackLabel = m_haveLastPlayingRaw &&
                    std::abs (raw - m_lastPlayingRaw) <= 0.02;
                if (!stalePlaybackLabel)
                {
                    if (std::abs (raw - m_estimate) <= 0.35 || raw > m_estimate)
                    {
                        // The label caught up within one normal staircase
                        // interval. It is the exact stopped coordinate.
                        m_estimate = raw;
                        m_lastPlayingRaw = raw;
                    }
                    else
                    {
                        const double rawDelta = raw - m_lastPlayingRaw;
                        if (rawDelta > 0.0 && rawDelta <= elapsed + 0.35)
                        {
                            // A short note may end between two coarse status
                            // samples. Preserve the small lead that was already
                            // visible instead of dropping it or extrapolating
                            // through the whole poll interval.
                            m_estimate = raw + m_lastPlayingLead;
                            m_lastPlayingRaw = raw;
                        }
                        else
                        {
                            // A distant coordinate can be a selection restored
                            // by Stop. Do not jump until it persists; the same
                            // rule protects real paused seeks from one stale
                            // accessibility sample.
                            beginStoppedCandidate (raw, nowMs);
                        }
                    }
                }
                clearStoppedCandidateIfMatch (raw);
            }
            else if (!held)
            {
                // While stopped, only a real click/seek moves the host cursor.
                // A changed label needs two agreeing observations because the
                // first one can be the old playback payload arriving after the
                // transport button has already flipped to off.
                const double delta = raw - m_estimate;
                const bool exact = std::abs (delta) <= 0.02;
                const bool oldPlaybackLabel = m_haveLastPlayingRaw &&
                    std::abs (raw - m_lastPlayingRaw) <= 0.02;
                if (exact || oldPlaybackLabel)
                {
                    clearStoppedCandidate ();
                }
                else if (m_stoppedCandidateValid &&
                         std::abs (raw - m_stoppedCandidateRaw) <= 0.02)
                {
                    if (nowMs >= m_stoppedCandidateMs &&
                        nowMs - m_stoppedCandidateMs >= 20)
                    {
                        m_estimate = raw;
                        m_jump = true;
                        m_lastPlayingRaw = raw;
                        clearStoppedCandidate ();
                    }
                }
                else beginStoppedCandidate (raw, nowMs);
            }
        }

        if (playing)
        {
            m_lastPlayingRaw = raw;
            m_lastPlayingLead = std::clamp (m_estimate - raw, 0.0, 0.35);
            m_haveLastPlayingRaw = true;
            clearStoppedCandidate ();
        }
        m_anchorMs = nowMs;
        m_playing = playing;
        return m_estimate;
    }

    /// Consumes the flag set by the last update. The backend turns it into one
    /// pending audio seek; it is never left armed across unrelated samples.
    bool takeJump ()
    {
        const bool value = m_jump;
        m_jump = false;
        return value;
    }

    void resetPosition ()
    {
        m_estimate = 0.0;
        m_anchorMs = 0;
        m_initialized = false;
        m_jump = false;
        m_haveLastPlayingRaw = false;
        clearStoppedCandidate ();
    }

    /// Re-anchor the estimate at an already authoritative stopped position
    /// without changing the inferred playing/paused state. Used when a
    /// selection bounce has briefly hidden the status readout.
    void anchorAt (double seconds, uint64_t nowMs)
    {
        if (!std::isfinite (seconds) || seconds < 0.0) return;
        m_estimate = seconds;
        m_anchorMs = nowMs;
        m_initialized = true;
        m_playing = false;
        // This coordinate came from the selection bridge and is authoritative.
        // Keep the previous playback label so a delayed UIA refresh cannot
        // replace it with stale audio position.
        clearStoppedCandidate ();
    }

    void reset () { resetPosition (); m_playing = false; }

private:
    void clearStoppedCandidate ()
    {
        m_stoppedCandidateValid = false;
        m_stoppedCandidateRaw = 0.0;
        m_stoppedCandidateMs = 0;
    }

    void beginStoppedCandidate (double raw, uint64_t nowMs)
    {
        m_stoppedCandidateValid = true;
        m_stoppedCandidateRaw = raw;
        m_stoppedCandidateMs = nowMs;
    }

    void clearStoppedCandidateIfMatch (double raw)
    {
        if (m_stoppedCandidateValid &&
            std::abs (raw - m_stoppedCandidateRaw) <= 0.02)
            clearStoppedCandidate ();
    }

    double m_estimate = 0.0;
    uint64_t m_anchorMs = 0;
    bool m_playing = false;
    bool m_initialized = false;
    bool m_jump = false;
    bool m_haveLastPlayingRaw = false;
    double m_lastPlayingRaw = 0.0;
    double m_lastPlayingLead = 0.0;
    bool m_stoppedCandidateValid = false;
    double m_stoppedCandidateRaw = 0.0;
    uint64_t m_stoppedCandidateMs = 0;
};

} // namespace ap
