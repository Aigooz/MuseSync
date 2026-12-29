#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ap {

// The parts of an exact MuseScore 3 seek that must survive stale UIA samples.
// Keeping this small state machine separate from the backend makes the two
// failure-prone transitions testable without a running MuseScore instance.
class Ms3CommandState
{
public:
    void begin (double targetSec, bool resume, bool playSignalObserved,
                uint64_t nowMs, uint64_t ackTimeoutMs)
    {
        m_pending = true;
        m_ackSeen = false;
        m_applied = false;
        m_targetSec = targetSec;
        m_resume = resume;
        m_lastCommandPlaying = resume;
        m_playSignalObserved = playSignalObserved;
        m_startedMs = nowMs;
        m_ackMs = 0;
        m_timeoutMs = ackTimeoutMs;
    }

    void acknowledge (double targetSec, bool resume, bool playSignalObserved,
                      uint64_t nowMs, uint64_t staleLeaseMs = 0)
    {
        if (!m_pending) return;
        m_ackSeen = true;
        m_ackMs = nowMs;
        m_applied = true;
        m_targetSec = targetSec;
        m_resume = resume;
        m_playSignalObserved = playSignalObserved;
        // A stale UIA sample is not evidence that the resume failed. It remains
        // suppressed until UIA reaches the exact target or the bounded lease.
        m_staleUntilMs = nowMs + (staleLeaseMs ? staleLeaseMs : m_timeoutMs);
    }

    bool observeStale (double rawSec, uint64_t nowMs)
    {
        if (!m_applied) return false;
        // Keep the exact ACK target authoritative until its bounded lease ends.
        // A new UIA tick can briefly land near the target while still describing
        // the pre-seek transport, so proximity is not proof that the label has
        // refreshed. Releasing early here allowed one extra rewind to start.
        if (expired (nowMs))
        {
            m_staleUntilMs = 0;
            return false;
        }
        return true;
    }

    void fail (uint64_t nowMs)
    {
        if (!m_ackSeen) m_lastCommandPlaying = false;
        returnToNormal (nowMs);
    }

    bool shouldIgnoreTransientStop (uint64_t nowMs, uint64_t toleranceMs) const
    {
        return m_applied && m_resume && m_staleUntilMs &&
               nowMs < m_staleUntilMs &&
               m_ackMs < m_staleUntilMs - std::min (m_timeoutMs, toleranceMs) &&
               nowMs >= m_ackMs &&
               nowMs - m_ackMs <= toleranceMs;
    }

    bool pending () const { return m_pending; }
    bool applied () const { return m_applied; }
    bool resume () const { return m_resume; }
    double targetSec () const { return m_targetSec; }
    uint64_t ackRequestedMs () const { return m_startedMs; }
    uint64_t ackSeenMs () const { return m_ackMs; }
    bool timedOut (uint64_t nowMs) const
    {
        return m_pending && !m_ackSeen && nowMs >= m_startedMs &&
               nowMs - m_startedMs > m_timeoutMs;
    }
    bool expired (uint64_t nowMs) const
    {
        return m_staleUntilMs && nowMs >= m_staleUntilMs;
    }
    bool acceptAckAfterTimeout (uint64_t nowMs) const
    {
        // A late exact ACK is still better than an unconfirmed pre-seek UIA
        // sample. Keep accepting it for another timeout interval.
        return m_pending && !m_applied && nowMs >= m_startedMs &&
               nowMs - m_startedMs <= m_timeoutMs * 2;
    }
    bool shouldHoldOldSample (uint64_t nowMs) const
    {
        // Before an exact result arrives, the bridge may still be inside
        // MuseScore's asynchronous Stop -> select -> Play sequence. The frozen
        // UIA coordinate belongs to the old playhead even after the first wait
        // expires. Continue to withhold it until the late-ACK window closes or
        // a definite failure ends the command.
        return m_pending && !m_applied && acceptAckAfterTimeout (nowMs);
    }

private:
    void returnToNormal (uint64_t nowMs)
    {
        m_pending = false;
        m_ackSeen = false;
        m_applied = false;
        m_staleUntilMs = 0;
        m_startedMs = nowMs;
        m_ackMs = 0;
    }

    bool m_pending = false;
    bool m_ackSeen = false;
    bool m_applied = false;
    bool m_resume = false;
    bool m_lastCommandPlaying = false;
    bool m_playSignalObserved = false;
    double m_targetSec = -1.0;
    uint64_t m_startedMs = 0;
    uint64_t m_ackMs = 0;
    uint64_t m_staleUntilMs = 0;
    uint64_t m_timeoutMs = 1500;
};

} // namespace ap
