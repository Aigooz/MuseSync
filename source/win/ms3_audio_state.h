#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace ap {

// A versioned command, not just an audible flag: Stop -> Play between two
// device callbacks must still invalidate all audio queued before Stop.
class Ms3AudioState
{
public:
    bool setAudible (bool value)
    {
        uint64_t old = m_command.load (std::memory_order_acquire);
        do
        {
            if (audible (old) == value) return false;
        }
        while (!m_command.compare_exchange_weak (old,
            ((old + 2) & ~uint64_t (1)) | (value ? 1 : 0),
            std::memory_order_acq_rel, std::memory_order_acquire));
        return true;
    }

    void flush () { m_command.fetch_add (2, std::memory_order_acq_rel); }
    void seeked ()
    {
        // Monotonic render generations start at one. The initial device start
        // is always invalidated because no audio packet may survive the first
        // authoritative host seek, including a seek to score time zero.
        m_renderRevision.fetch_add (1, std::memory_order_acq_rel);
        flush ();
    }
    uint64_t snapshot () const { return m_command.load (std::memory_order_acquire); }
    uint64_t renderRevision () const
    {
        return m_renderRevision.load (std::memory_order_acquire) + 1;
    }
    static bool audible (uint64_t command) { return (command & 1) != 0; }

private:
    std::atomic<uint64_t> m_command {0};
    std::atomic<uint64_t> m_renderRevision {0};
};

// Refill to a bounded target on EVERY device event. Skipping a refill while a
// half-buffer is left can underrun when the next engine period exceeds it.
inline uint32_t ms3RefillFrames (uint32_t capacity, uint32_t target, uint32_t padding)
{
    return padding < capacity && padding < target
        ? std::min (capacity, target) - padding : 0;
}

} // namespace ap
