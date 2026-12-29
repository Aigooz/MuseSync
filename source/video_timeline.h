#pragma once

#include <cmath>

namespace ap {

// Score selection is only a fallback while stopped. An unchanged selection
// must never pull playback back to the note selected before pressing Play.
class VideoTimeline
{
public:
    bool hasSelection () const { return m_selectionKnown; }
    bool hasOverride () const { return m_override; }

    double update (double hostSeconds, bool hostValid, bool playing,
                   bool selectionValid, double selectionSeconds)
    {
        const bool hostJump = m_initialized && hostValid && m_hostValid &&
            std::abs (hostSeconds - m_hostSeconds) > 1e-4;
        // A bridge read can fail for one tick and recover with exactly the same
        // selection. That is not a user seek. Keep the last known coordinate
        // across invalid reads so a false -> true validity bounce cannot pull a
        // stopped playhead back to the note selected before playback started.
        const bool selectionChanged = selectionValid &&
            (!m_selectionKnown ||
             std::abs (selectionSeconds - m_selectionSeconds) > 1e-4);
        if (selectionValid)
            m_missingSelectionReads = 0;
        else if (m_missingSelectionReads < kMissingReadLimit)
            ++m_missingSelectionReads;
        // Stopping is the one play-state edge that makes an old override
        // unsafe: it is the exact moment MuseScore can restore a stale note.
        // Pure host HUD steps are not a transport edge and must not evict a
        // valid stopped selection.
        const bool stoppedNow = m_initialized && m_playing && !playing;
        if (playing || stoppedNow || !selectionValid)
            m_override = false;
        if (!playing && selectionChanged) m_override = true;
        // A native seek (for example moving the score's own play cursor) is a
        // newer user action than the last selection click. Accept it while
        // stopped, but do not re-arm that stale selection merely because an
        // accessibility read failed and then recovered.
        if (!playing && hostJump && selectionValid && !selectionChanged) m_override = false;
        m_hostSeconds = hostSeconds;
        m_hostValid = hostValid;
        m_playing = playing;
        if (selectionValid)
        {
            m_selectionSeconds = selectionSeconds;
            m_selectionKnown = true;
        }
        m_initialized = true;
        return m_override ? m_selectionSeconds : hostSeconds;
    }

private:
    static constexpr int kMissingReadLimit = 3;
    bool m_initialized = false, m_hostValid = false, m_playing = false;
    bool m_selectionKnown = false, m_override = false;
    int m_missingSelectionReads = 0;
    double m_hostSeconds = 0.0, m_selectionSeconds = 0.0;
};

} // namespace ap
