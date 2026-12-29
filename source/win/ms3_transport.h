#pragma once

#include <algorithm>
#include <cstdint>

namespace ap {

// The status label has no play flag. One isolated selection change is not
// enough to start audio; two successive advancing observations indicate motion.
class Ms3Transport
{
public:
    bool update (bool advanced, bool jumpedBack, uint64_t nowMs,
                 bool transportValid = false, bool playing = false,
                 uint64_t keepAliveMs = 1500)
    {
        keepAliveMs = std::max<uint64_t> (1, keepAliveMs);
        if (transportValid)
        {
            m_sawExplicit = true;
            m_candidateMs = 0;
            if (!playing)
            {
                m_waitForMotion = true;
                m_playCandidate = false;
                m_lastAdvanceMs = 0;
                return false;
            }
            if (m_waitForMotion)
            {
                // A transient checked-state bounce after Stop is not a new
                // Play. Require another checked sample AND real raw progress;
                // interpolating a frozen readout would create its own restart.
                if (!m_playCandidate || !advanced || jumpedBack)
                {
                    m_playCandidate = true;
                    return false;
                }
                m_waitForMotion = false;
            }
            m_lastAdvanceMs = nowMs;
            return true;
        }
        // Once a real transport is available, losing its TogglePattern for a
        // poll must not switch to a seven-second motion-based Play lease.
        if (m_sawExplicit)
            return m_lastAdvanceMs != 0 && nowMs >= m_lastAdvanceMs &&
                   nowMs - m_lastAdvanceMs < 250;
        const bool wasPlaying = m_lastAdvanceMs != 0 && nowMs >= m_lastAdvanceMs &&
                                nowMs - m_lastAdvanceMs < keepAliveMs;
        if (advanced)
        {
            if (wasPlaying || (m_candidateMs != 0 && nowMs > m_candidateMs &&
                               nowMs - m_candidateMs < keepAliveMs))
            {
                m_lastAdvanceMs = nowMs;
                m_candidateMs = 0;
            }
            else m_candidateMs = nowMs;
        }
        else if (jumpedBack)
        {
            // A stopped host can move its play cursor backwards (click a bar,
            // selection restore, loop reset). That is not evidence that the
            // transport is still running. Extending the keep-alive here made the
            // companion continue after Stop. Without an actual Play flag a
            // loop is ambiguous, so fail closed and require new motion to arm.
            m_lastAdvanceMs = m_candidateMs = 0;
        }
        return m_lastAdvanceMs != 0 && nowMs >= m_lastAdvanceMs &&
               nowMs - m_lastAdvanceMs < keepAliveMs;
    }

    void reset ()
    {
        m_lastAdvanceMs = m_candidateMs = 0;
        m_sawExplicit = m_waitForMotion = m_playCandidate = false;
    }
    void disconnect ()
    {
        m_lastAdvanceMs = m_candidateMs = 0;
        m_waitForMotion = true;
        m_playCandidate = false;
    }

private:
    uint64_t m_lastAdvanceMs = 0;
    uint64_t m_candidateMs = 0;
    bool m_sawExplicit = false;
    bool m_waitForMotion = false;
    bool m_playCandidate = false;
};

} // namespace ap
