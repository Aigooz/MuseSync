#pragma once

#include <algorithm>
#include <cstdint>

namespace ap::ui {

// Theme indices are stored in VST3 project state; light/dark retain their indices.
struct Theme
{
    const wchar_t* name;
    uint32_t paper, surface, ink, muted, rule, softRule;
    uint32_t accent, accentSoft, audioHead, scoreHead;
};

inline constexpr Theme themes[] = {
    // MuseSync "Quiet Studio": neutral surfaces + one product accent (teal) + a
    // softened low-area signal for the audio playhead. Theme indices are stable.
    {L"亮色",   0xf3f3f4, 0xffffff, 0x191b1d, 0x5b6066, 0xd5d8db, 0xe6e8ea, 0x0f6b5e, 0xe7f0ee, 0xb85348, 0x2f7d5b},
    {L"暗色",   0x17181a, 0x1e2023, 0xf1f2f3, 0xa7adb4, 0x35383c, 0x2a2d31, 0x5fbdaa, 0x243834, 0xd98d84, 0x5fbdaa},
    {L"黑色",   0x000000, 0x0e0f10, 0xf5f5f5, 0xb4b8bd, 0x2a2d31, 0x202225, 0x6fc6b3, 0x162b27, 0xdf9b92, 0x6fc6b3},
    {L"MuseScore", 0xeeeeee, 0xffffff, 0x232527, 0x5b6066, 0xd5d8db, 0xe6e8ea, 0x1b6fa8, 0xe4eff6, 0xb85348, 0x2f7d5b},
};

inline constexpr int themeCount = static_cast<int> (sizeof themes / sizeof themes[0]);
inline constexpr int defaultTheme = 1;
inline int clampTheme (int value) { return std::clamp (value, 0, themeCount - 1); }

} // namespace ap::ui
