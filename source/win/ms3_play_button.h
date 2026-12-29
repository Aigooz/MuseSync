#pragma once

#include <string>

namespace ap {

// MuseScore 3.6 gives the transport tool button the QAction name and help
// text below. Require both to avoid mistaking an unrelated "Play" control for
// the transport. Other translations safely fall back to motion inference.
inline bool isMs3PlayButton (const std::wstring& name, const std::wstring& help)
{
    const bool english = (name == L"Play" || name == L"&Play") &&
        help.find (L"Start or stop playback") != std::wstring::npos;
    const bool chinese = (name == L"播放" || name == L"播放(&P)") &&
        (help.find (L"开始/暂停") != std::wstring::npos ||
         help.find (L"开始或停止播放") != std::wstring::npos);
    return english || chinese;
}

} // namespace ap
