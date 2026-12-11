#pragma once
#include <array>
#include <memory>
#include <cstddef>

namespace obsffgl {
constexpr size_t kSpectrumBins = 64;
using Spectrum = std::array<float, kSpectrumBins>;
class AudioSpectrum;
std::shared_ptr<AudioSpectrum> acquireAudioSpectrum(unsigned mix);
bool readAudioSpectrum(const std::shared_ptr<AudioSpectrum>& source, Spectrum& result);
float spectrumElement(const Spectrum& spectrum, unsigned index, unsigned count);
}
