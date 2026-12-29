#pragma once

#include "gui.h"
#include "ms3_playhead.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace ap {

// MuseScore's status label uses TimeSigMap bar numbers, which need not match
// the printed numbers after a pickup or a measure-number offset.
class Ms3BarCache
{
public:
    int cachedBars () const { return m_builtThrough; }

    bool matches (const GridMetadata& grid) const
    {
        const auto& changes = grid.effectiveChanges ();
        const auto& measures = grid.effectiveMeasures ();
        const auto& tempos = grid.effectiveTempos ();
        if (m_changesView && m_changesView == grid.sharedChanges &&
            m_measuresView && m_measuresView == grid.sharedMeasures &&
            m_temposView && m_temposView == grid.sharedTempos &&
            m_bpm == grid.bpm && m_beats == grid.beats &&
            m_denominator == grid.denominator)
            return !m_bars.empty ();
        if (m_bars.empty () || m_bpm != grid.bpm || m_beats != grid.beats ||
            m_denominator != grid.denominator || m_changes.size () != changes.size () ||
            m_measures.size () != measures.size () || m_tempos.size () != tempos.size ())
            return false;
        for (size_t i = 0; i < m_changes.size (); ++i)
            if (m_changes[i].bar != changes[i].bar || m_changes[i].beats != changes[i].beats ||
                m_changes[i].denom != changes[i].denom) return false;
        for (size_t i = 0; i < m_measures.size (); ++i)
            if (m_measures[i].bar != measures[i].bar ||
                m_measures[i].quarters != measures[i].quarters ||
                m_measures[i].number != measures[i].number ||
                m_measures[i].readoutDenom != measures[i].readoutDenom) return false;
        for (size_t i = 0; i < m_tempos.size (); ++i)
            if (m_tempos[i].quarter != tempos[i].quarter ||
                m_tempos[i].bpm != tempos[i].bpm) return false;
        return true;
    }

    double secondsAt (const GridMetadata& grid, const PlayheadSample& sample)
    {
        const auto& bar = barAt (grid, sample.bar);
        const double withinQuarter = std::max (0, sample.beat - 1) * 4.0 / bar.readoutDenom +
                                     std::max (0, sample.tick) / 480.0;
        return m_tempo.secondsAtQuarter (bar.startQuarter + withinQuarter);
    }

private:
    void rebuild (const GridMetadata& grid, int requestedBar, bool sameGrid)
    {
        const auto& changes = grid.effectiveChanges ();
        const auto& measures = grid.effectiveMeasures ();
        const auto& tempos = grid.effectiveTempos ();
        m_bpm = grid.bpm;
        m_beats = grid.beats;
        m_denominator = grid.denominator;
        m_changesView = grid.sharedChanges;
        m_measuresView = grid.sharedMeasures;
        m_temposView = grid.sharedTempos;
        if (m_changesView && m_measuresView && m_temposView)
        {
            m_changes.clear ();
            m_measures.clear ();
            m_tempos.clear ();
        }
        else
        {
            m_changes = changes;
            m_measures = measures;
            m_tempos = tempos;
        }
        m_tempo = TempoTimeline (m_bpm, tempos);
        // Grow ahead of the readout to avoid rebuilding once per measure.
        const int previousLimit = sameGrid ? m_builtThrough : 0;
        const int limit = std::min (100000, std::max (requestedBar, previousLimit + 64));
        const double quarterSec = 60.0 / (grid.bpm > 0.0f ? grid.bpm : 120.0f);
        // A measure override may contain up to 256 quarters at 1 BPM.
        // stopBar bounds the work even when the time window is generous.
        const double span = 15360.0 * limit + 1.0;
        buildBars (0.0, span, 0.0, quarterSec, grid.beats, grid.denominator,
                   changes, m_bars, measures, tempos, limit);
        m_builtThrough = limit;
    }

    const BarMark& barAt (const GridMetadata& grid, int readoutBar)
    {
        const int target = std::clamp (readoutBar, 1, 100000);
        const bool sameGrid = matches (grid);
        if (!sameGrid || target > m_builtThrough) rebuild (grid, target, sameGrid);
        // TimeSigMap::normalize numbers each actual measure sequentially;
        // BarMark::number is instead the engraved number shown to the user.
        return m_bars[std::min (static_cast<size_t> (target - 1), m_bars.size () - 1)];
    }

    float m_bpm = 0.0f;
    int m_beats = 0, m_denominator = 0, m_builtThrough = 0;
    std::vector<BarMark> m_bars;
    std::shared_ptr<const std::vector<TimeSigChange>> m_changesView;
    std::shared_ptr<const std::vector<MeasureOverride>> m_measuresView;
    std::shared_ptr<const std::vector<TempoChange>> m_temposView;
    std::vector<TimeSigChange> m_changes;
    std::vector<MeasureOverride> m_measures;
    std::vector<TempoChange> m_tempos;
    TempoTimeline m_tempo {120.0f, {}};
};

} // namespace ap
