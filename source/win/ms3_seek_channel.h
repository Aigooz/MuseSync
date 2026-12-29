#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>

namespace ap {

// Single-producer/single-consumer host-seek handoff for the MS3 companion.
// A queue is intentionally avoided: rapid score jumps must resolve to the last
// target only, never replay an obsolete target after a newer one.
class Ms3SeekChannel
{
public:
    struct Request
    {
        uint64_t sequence = 0;
        uint64_t seekRevision = 0;
        bool playing = false;
        double seconds = 0.0;
        /// Device frames that should be pre-rolled after the seek. Zero means
        /// render immediately (renderForDevice is also used by offline tests).
        uint32_t waitFrames = 0;
    };

    void publish (double seconds, bool playing, uint64_t seekRevision,
                  uint32_t waitFrames = 0)
    {
        if (!std::isfinite (seconds) || seconds < 0.0 ||
            seekRevision == 0) return;
        const uint64_t sequence =
            m_published.load (std::memory_order_relaxed) + 1;
        m_seconds.store (seconds, std::memory_order_relaxed);
        m_seekRevision.store (seekRevision, std::memory_order_relaxed);
        m_playing.store (playing, std::memory_order_relaxed);
        m_targetFrames.store (waitFrames, std::memory_order_relaxed);
        m_targetFramesSequence.store (sequence, std::memory_order_relaxed);
        // Release publishes the payload before the new sequence. The
        // renderer may skip intermediate targets, but never accepts a stale
        // coordinate with a newer sequence.
        m_published.store (sequence, std::memory_order_release);
    }

    bool takeLatest (Request& out)
    {
        if (!peekLatest (out)) return false;
        commit (out.sequence);
        return true;
    }

    bool peekLatest (Request& out) const
    {
        for (;;)
        {
            const uint64_t sequence =
                m_published.load (std::memory_order_acquire);
            if (sequence == m_consumed) return false;
            const double seconds = m_seconds.load (std::memory_order_relaxed);
            const uint64_t seekRevision =
                m_seekRevision.load (std::memory_order_relaxed);
            const bool playing = m_playing.load (std::memory_order_relaxed);
            const uint32_t waitFrames =
                m_targetFramesSequence.load (std::memory_order_relaxed) == sequence
                    ? m_targetFrames.load (std::memory_order_relaxed) : 0;
            const uint64_t confirmation =
                m_published.load (std::memory_order_acquire);
            if (confirmation != sequence) continue;
            out.sequence = sequence;
            out.seekRevision = seekRevision;
            out.playing = playing;
            out.seconds = seconds;
            out.waitFrames = waitFrames;
            return true;
        }
    }

    void commit (uint64_t sequence)
    {
        const uint64_t current =
            m_published.load (std::memory_order_acquire);
        if (sequence <= current && sequence > m_consumed)
            m_consumed = sequence;
    }

    void clear () { m_consumed = m_published.load (std::memory_order_acquire); }
    void updateWaitFrames (uint32_t frames)
    {
        m_targetFrames.store (frames, std::memory_order_relaxed);
    }
    uint64_t publishedSequence () const
    {
        return m_published.load (std::memory_order_acquire);
    }

private:
    std::atomic<uint64_t> m_published {0};
    std::atomic<uint64_t> m_consumed {0};
    std::atomic<double> m_seconds {0.0};
    std::atomic<uint64_t> m_seekRevision {0};
    std::atomic<bool> m_playing {false};
    std::atomic<uint32_t> m_targetFrames {0};
    std::atomic<uint64_t> m_targetFramesSequence {0};
};

} // namespace ap
