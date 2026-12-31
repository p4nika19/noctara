#include "media/SpectrumAnalyzer.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace noctara::media {

namespace {

constexpr float kMinFreqHz = 45.0F;
constexpr float kMaxFreqHz = 14000.0F;
constexpr float kFloorDb = -54.0F;
constexpr float kCeilDb = -6.0F;
constexpr float kAttackTauSec = 0.032F;
constexpr float kReleaseTauSec = 0.145F;
constexpr float kIdleTauSec = 0.18F;
constexpr float kIdleSnap = 0.002F;

}  // namespace

SpectrumAnalyzer::SpectrumAnalyzer()
{
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    for (std::size_t i = 0; i < kFftSize; ++i) {
        m_window[i] =
            static_cast<float>(0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(kFftSize))));
    }
    constexpr std::size_t kBits = 10;  // log2(1024)
    for (std::size_t i = 0; i < kFftSize; ++i) {
        std::size_t rev = 0;
        for (std::size_t b = 0; b < kBits; ++b) {
            rev = (rev << 1U) | ((i >> b) & 1U);
        }
        m_bitRev[i] = rev;
    }
    // Precompute exact radix-2 twiddle factors once so FFT stages do zero per-frame trig and suffer zero drift.
    for (std::size_t k = 0; k < kFftSize / 2; ++k) {
        const double angle = -kTwoPi * static_cast<double>(k) / static_cast<double>(kFftSize);
        m_twiddleReal[k] = static_cast<float>(std::cos(angle));
        m_twiddleImag[k] = static_cast<float>(std::sin(angle));
    }
}

void SpectrumAnalyzer::ensureBandMap(int sampleRate) noexcept
{
    const int srInt = std::clamp(sampleRate > 0 ? sampleRate : 48000, 8000, 384000);
    if (srInt == m_cachedSampleRate) {
        return;
    }
    m_cachedSampleRate = srInt;
    const auto sr = static_cast<float>(srInt);
    const float maxFreq = std::min(kMaxFreqHz, sr * 0.45F);
    const float minFreq = std::min(kMinFreqHz, maxFreq * 0.25F);
    const float logRatio = std::log(maxFreq / minFreq);
    const float binHz = sr / static_cast<float>(kFftSize);
    constexpr std::size_t kMaxBin = (kFftSize / 2) - 1;

    for (std::size_t b = 0; b < kBandCount; ++b) {
        const float f0 = minFreq * std::exp(logRatio * static_cast<float>(b) / static_cast<float>(kBandCount));
        const float f1 = minFreq * std::exp(logRatio * static_cast<float>(b + 1) / static_cast<float>(kBandCount));
        const float centerHz = std::sqrt(f0 * f1);
        // Mild pink-spectrum tilt (+2.6 dB/octave above 200 Hz) so mids and highs stay lively alongside bass.
        const float tiltDb = 2.6F * std::log2(std::max(centerHz, 80.0F) / 200.0F);

        BandSpec spec;
        spec.tiltDb = tiltDb;
        if ((f1 - f0) < binHz) {
            // Sub-bin low-frequency band: smoothly interpolate fractional FFT bin position instead of repeating
            // the same single bin across bands 0..3.
            const float centerBin = std::clamp(centerHz / binHz, 1.0F, static_cast<float>(kMaxBin));
            const auto k0 = static_cast<std::size_t>(std::floor(centerBin));
            spec.subBin = true;
            spec.bin0 = k0;
            spec.bin1 = std::min(k0 + 1, kMaxBin);
            spec.interpFrac = centerBin - static_cast<float>(k0);
        } else {
            spec.subBin = false;
            spec.bin0 = std::clamp<std::size_t>(static_cast<std::size_t>(std::floor(f0 / binHz)), 1, kMaxBin);
            spec.bin1 =
                std::clamp<std::size_t>(static_cast<std::size_t>(std::ceil(f1 / binHz)), spec.bin0 + 1, kFftSize / 2);
            spec.invCount = 1.0F / static_cast<float>(spec.bin1 - spec.bin0);
        }
        m_bandMap[b] = spec;
    }
}

void SpectrumAnalyzer::reset() noexcept
{
    m_bands.fill(0.0F);
}

void SpectrumAnalyzer::smoothToward(const std::array<float, kBandCount>& target, float dtSeconds) noexcept
{
    const float dt = std::clamp(dtSeconds, 0.001F, 0.1F);
    const float attack = 1.0F - std::exp(-dt / kAttackTauSec);
    const float release = 1.0F - std::exp(-dt / kReleaseTauSec);
    for (std::size_t i = 0; i < kBandCount; ++i) {
        const float t = std::clamp(target[i], 0.0F, 1.0F);
        const float rate = t > m_bands[i] ? attack : release;
        m_bands[i] += (t - m_bands[i]) * rate;
        if (m_bands[i] < kIdleSnap && t <= kIdleSnap) {
            m_bands[i] = 0.0F;
        }
    }
}

void SpectrumAnalyzer::analyze(std::span<const float> monoSamples, int sampleRate, float dtSeconds)
{
    const std::size_t count = std::min(monoSamples.size(), kFftSize);
    const std::size_t offset = kFftSize - count;

    // Remove DC offset from the active sample window so constant bias cannot bleed into low bass bins via the
    // Hann window sidelobes.
    float dc = 0.0F;
    if (count > 0) {
        float sum = 0.0F;
        for (std::size_t i = 0; i < count; ++i) {
            const float raw = monoSamples[i];
            if (std::isfinite(raw)) {
                sum += raw;
            }
        }
        dc = sum / static_cast<float>(count);
    }

    for (std::size_t i = 0; i < kFftSize; ++i) {
        float sample = 0.0F;
        if (i >= offset) {
            const float raw = monoSamples[i - offset];
            sample = std::isfinite(raw) ? (raw - dc) : 0.0F;
        }
        const std::size_t rev = m_bitRev[i];
        m_real[rev] = sample * m_window[i];
        m_imag[rev] = 0.0F;
    }

    // Iterative radix-2 Cooley-Tukey FFT using precomputed twiddle factors.
    for (std::size_t len = 2; len <= kFftSize; len <<= 1U) {
        const std::size_t half = len >> 1U;
        const std::size_t step = kFftSize / len;
        for (std::size_t i = 0; i < kFftSize; i += len) {
            for (std::size_t j = 0; j < half; ++j) {
                const std::size_t tw = j * step;
                const float wr = m_twiddleReal[tw];
                const float wi = m_twiddleImag[tw];
                const std::size_t u = i + j;
                const std::size_t v = u + half;
                const float tr = (wr * m_real[v]) - (wi * m_imag[v]);
                const float ti = (wr * m_imag[v]) + (wi * m_real[v]);
                m_real[v] = m_real[u] - tr;
                m_imag[v] = m_imag[u] - ti;
                m_real[u] += tr;
                m_imag[u] += ti;
            }
        }
    }

    ensureBandMap(sampleRate);
    constexpr float kNormScale = 2.0F / (static_cast<float>(kFftSize) * 0.5F);  // compensate Hann coherent gain

    std::array<float, kBandCount> target{};
    for (std::size_t b = 0; b < kBandCount; ++b) {
        const BandSpec& spec = m_bandMap[b];
        float combined = 0.0F;
        if (spec.subBin) {
            const float m0 =
                std::sqrt((m_real[spec.bin0] * m_real[spec.bin0]) + (m_imag[spec.bin0] * m_imag[spec.bin0]));
            const float m1 =
                std::sqrt((m_real[spec.bin1] * m_real[spec.bin1]) + (m_imag[spec.bin1] * m_imag[spec.bin1]));
            combined = (((1.0F - spec.interpFrac) * m0) + (spec.interpFrac * m1)) * kNormScale;
        } else {
            float sumSq = 0.0F;
            float peakSq = 0.0F;
            for (std::size_t k = spec.bin0; k < spec.bin1; ++k) {
                const float magSq = (m_real[k] * m_real[k]) + (m_imag[k] * m_imag[k]);
                sumSq += magSq;
                peakSq = std::max(peakSq, magSq);
            }
            const float rms = std::sqrt(sumSq * spec.invCount) * kNormScale;
            const float peakMag = std::sqrt(peakSq) * kNormScale;
            combined = (0.65F * rms) + (0.35F * peakMag);
        }

        const float db = (20.0F * std::log10(std::max(combined, 1e-6F))) + spec.tiltDb;
        const float normalized = std::clamp((db - kFloorDb) / (kCeilDb - kFloorDb), 0.0F, 1.0F);
        // Slight visual curve for crisp dynamics.
        target[b] = std::pow(normalized, 1.12F);
    }

    // Mild 3-tap spatial smoothing keeps adjacent frequency bands flowing organically across the ribbon.
    std::array<float, kBandCount> smoothed{};
    for (std::size_t b = 0; b < kBandCount; ++b) {
        const float prev = b > 0 ? target[b - 1] : target[b];
        const float next = (b + 1) < kBandCount ? target[b + 1] : target[b];
        smoothed[b] = (0.20F * prev) + (0.60F * target[b]) + (0.20F * next);
    }

    smoothToward(smoothed, dtSeconds);
}

bool SpectrumAnalyzer::decay(float dtSeconds)
{
    const float dt = std::clamp(dtSeconds, 0.001F, 0.1F);
    const float factor = std::exp(-dt / kIdleTauSec);
    bool any = false;
    for (float& band : m_bands) {
        band *= factor;
        if (band < kIdleSnap) {
            band = 0.0F;
        } else {
            any = true;
        }
    }
    return any;
}

}  // namespace noctara::media
