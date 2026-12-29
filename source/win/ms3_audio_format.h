#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmreg.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ap {

enum class Ms3SampleFormat { Unsupported, Float32, Pcm8, Pcm16, Pcm24, Pcm32 };

// WASAPI commonly returns WAVE_FORMAT_EXTENSIBLE even for ordinary float or
// PCM output. Check its subformat before writing a device buffer.
inline Ms3SampleFormat ms3SampleFormat (const WAVEFORMATEX& format)
{
    if (!format.nChannels || !format.nSamplesPerSec || !format.wBitsPerSample ||
        format.wBitsPerSample % 8 ||
        format.nBlockAlign != format.nChannels * (format.wBitsPerSample / 8))
        return Ms3SampleFormat::Unsupported;

    WORD tag = format.wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE)
    {
        if (format.cbSize < sizeof (WAVEFORMATEXTENSIBLE) - sizeof (WAVEFORMATEX))
            return Ms3SampleFormat::Unsupported;
        const auto& extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE&> (format);
        const GUID pcm = {1, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
        const GUID ieeeFloat = {3, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
        if (!extended.Samples.wValidBitsPerSample ||
            extended.Samples.wValidBitsPerSample > format.wBitsPerSample)
            return Ms3SampleFormat::Unsupported;
        if (IsEqualGUID (extended.SubFormat, pcm)) tag = WAVE_FORMAT_PCM;
        else if (IsEqualGUID (extended.SubFormat, ieeeFloat) &&
                 extended.Samples.wValidBitsPerSample == 32) tag = WAVE_FORMAT_IEEE_FLOAT;
        else return Ms3SampleFormat::Unsupported;
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && format.wBitsPerSample == 32)
        return Ms3SampleFormat::Float32;
    if (tag == WAVE_FORMAT_PCM)
    {
        switch (format.wBitsPerSample)
        {
            case 8: return Ms3SampleFormat::Pcm8;
            case 16: return Ms3SampleFormat::Pcm16;
            case 24: return Ms3SampleFormat::Pcm24;
            case 32: return Ms3SampleFormat::Pcm32;
        }
    }
    return Ms3SampleFormat::Unsupported;
}

// Extensible PCM stores valid bits left-aligned in the container. Quantize to
// the advertised precision before writing so padding bits are always zero.
inline void writeMs3Pcm (unsigned char* out, unsigned bytes, unsigned validBits, float sample)
{
    if (!std::isfinite (sample)) sample = 0.0f;
    const double value = std::clamp (static_cast<double> (sample), -1.0, 1.0);
    const int64_t half = int64_t {1} << (validBits - 1);
    const int64_t quantized = value <= -1.0 ? -half
        : std::llround (value * static_cast<double> (half - 1));
    const unsigned padding = bytes * 8 - validBits;
    const uint64_t raw = bytes == 1
        ? static_cast<uint64_t> (quantized + half) << padding
        : static_cast<uint64_t> (quantized) << padding;
    for (unsigned i = 0; i < bytes; ++i)
        out[i] = static_cast<unsigned char> (raw >> (8 * i));
}

} // namespace ap
