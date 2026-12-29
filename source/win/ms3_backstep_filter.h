#pragma once

#include <cstdint>

namespace ap {

// A brief backwards read can be a stale UIA value. Hold it only long enough to
// distinguish it from a real seek or a short loop, which must be followed.
class Ms3BackstepFilter
{
public:
    bool hold (double rawSeconds, double referenceSeconds, bool haveReference,
               uint64_t nowMs)
    {
        if (!haveReference)
        {
            reset ();
            return false;
        }
        if (rawSeconds >= referenceSeconds - 0.05)
        {
            // A loop can finish before the normal confirmation interval. Keep
            // evidence that the held readout advanced before it recovered.
            if (m_pending)
            {
                m_recentProgress = m_progressed;
                m_recoveredMs = nowMs;
            }
            m_pending = false;
            return false;
        }
        if (!m_pending || nowMs < m_startedMs)
        {
            // Repeated backward movement after a forward recovery is evidence
            // of a short loop rather than one isolated stale UIA read.
            if (m_recentProgress && nowMs >= m_recoveredMs && nowMs - m_recoveredMs < 500)
            {
                reset ();
                return false;
            }
            m_pending = true;
            m_startedMs = nowMs;
            m_startRaw = m_lastRaw = rawSeconds;
            m_progressed = false;
            m_recentProgress = false;
        }
        else
        {
            if (rawSeconds > m_startRaw + 0.05) m_progressed = true;
            if (m_progressed && rawSeconds < m_lastRaw - 0.05)
            {
                reset ();
                return false;
            }
            m_lastRaw = rawSeconds;
        }
        if (nowMs - m_startedMs < 350) return true;
        reset ();
        return false;
    }

    void reset () { m_pending = m_progressed = m_recentProgress = false; }

private:
    bool m_pending = false;
    bool m_progressed = false;
    bool m_recentProgress = false;
    uint64_t m_startedMs = 0;
    uint64_t m_recoveredMs = 0;
    double m_startRaw = 0.0;
    double m_lastRaw = 0.0;
};

} // namespace ap
