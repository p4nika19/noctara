#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace noctara::media {

// Lightweight 1024-point Hann-windowed real-to-complex FFT (computed via a 512-point packed complex FFT) that
// maps live mono PCM into 32 logarithmically spaced perceptual frequency bands in [0, 1], with time-constant-based
// attack/release smoothing. Pure C++, zero allocations.
class SpectrumAnalyzer {
public:
    static constexpr std::size_t kFftSize = 1024;
    static constexpr std::size_t kHalfFft = kFftSize / 2;
    static constexpr std::size_t kBandCount = 32;

    SpectrumAnalyzer();

    // Updates smoothed bands from live mono PCM samples (up to kFftSize samples, oldest first).
    void analyze(std::span<const float> monoSamples, int sampleRate, float dtSeconds = 1.0F / 60.0F);

    // Decays all bands gently toward zero while paused/idle. Returns true while any band is still non-zero.
    [[nodiscard]] bool decay(float dtSeconds = 1.0F / 60.0F);

    void reset() noexcept;

    [[nodiscard]] const std::array<float, kBandCount>& bands() const noexcept { return m_bands; }

private:
    struct BandSpec {
        std::size_t bin0 = 1;
        std::size_t bin1 = 2;
        float invCount = 1.0F;
        float interpFrac = 0.0F;
        float tiltDb = 0.0F;
        bool subBin = false;
    };

    void ensureBandMap(int sampleRate) noexcept;
    void smoothToward(const std::array<float, kBandCount>& target, float dtSeconds) noexcept;

    std::array<float, kFftSize> m_window{};
    std::array<std::size_t, kHalfFft> m_bitRev{};
    std::array<float, kHalfFft> m_twiddleReal{};
    std::array<float, kHalfFft> m_twiddleImag{};
    std::array<BandSpec, kBandCount> m_bandMap{};
    int m_cachedSampleRate = 0;
    std::array<float, kHalfFft> m_real{};
    std::array<float, kHalfFft> m_imag{};
    std::array<float, kHalfFft> m_magSq{};
    std::array<float, kBandCount> m_bands{};
};

}  // namespace noctara::media
