#pragma once

#include "media/Decoder.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace noctara::media {

// Soft asymmetric loudness normalization configuration.
// `quietStrength` and `loudStrength` are in 0…1: 0 leaves tracks in that direction untouched, 1 pulls them all the
// way to the reference loudness (-14 LUFS), and intermediate values soften extremes while keeping relative dynamics.
struct NormalizationConfig {
    bool enabled = false;
    float quietStrength = 0.55F;
    float loudStrength = 0.55F;

    friend bool operator==(const NormalizationConfig&, const NormalizationConfig&) = default;
};

// Per-voice ITU-R BS.1770 K-weighted loudness tracker and smooth asymmetric normalizer with a peak safety limiter.
// Runs on the audio thread with zero allocations after construction.
class LoudnessNormalizer {
public:
    static constexpr float kTargetLufs = -14.0F;
    static constexpr float kSilenceGateLufs = -50.0F;
    static constexpr float kRelativeGateLu = 10.0F;
    static constexpr float kMaxBoostDb = 12.0F;
    static constexpr float kMaxCutDb = 14.0F;
    static constexpr float kLimiterCeiling = 0.8912509F;  // -1.0 dBFS

    explicit LoudnessNormalizer(AudioFormat format);

    void setConfig(NormalizationConfig config) noexcept;
    [[nodiscard]] NormalizationConfig config() const noexcept { return m_config; }

    // Clears track loudness history and filter state (called when a new track starts).
    void reset() noexcept;
    // Clears only the short-term filter/window state while keeping the current track's loudness estimate (seek).
    void resetShortTerm() noexcept;

    // Processes interleaved PCM frames in-place on the audio thread.
    void process(std::span<float> interleaved) noexcept;

    [[nodiscard]] float currentGain() const noexcept { return m_gain; }
    [[nodiscard]] float estimatedLufs() const noexcept { return m_trackLufs; }
    [[nodiscard]] bool hasEstimate() const noexcept { return m_hasEstimate; }

private:
    struct BiquadCoeffs {
        double b0 = 1.0;
        double b1 = 0.0;
        double b2 = 0.0;
        double a1 = 0.0;
        double a2 = 0.0;
    };

    struct BiquadState {
        double z1 = 0.0;
        double z2 = 0.0;

        double step(double x, const BiquadCoeffs& c) noexcept
        {
            const double y = (c.b0 * x) + z1;
            z1 = (c.b1 * x) - (c.a1 * y) + z2;
            z2 = (c.b2 * x) - (c.a2 * y);
            return y;
        }
    };

    void updateBlock(double blockEnergy) noexcept;
    void recomputeTarget() noexcept;

    static constexpr std::size_t kMaxChannels = 8;

    AudioFormat m_format;
    NormalizationConfig m_config;
    BiquadCoeffs m_shelf;
    BiquadCoeffs m_highpass;
    std::array<BiquadState, kMaxChannels> m_shelfState{};
    std::array<BiquadState, kMaxChannels> m_hpState{};

    // 4 × 100 ms sliding ring = 400 ms momentary EBU R128 loudness window.
    static constexpr std::size_t kWindowBlocks = 4;
    std::array<double, kWindowBlocks> m_blockPowers{};
    std::size_t m_blockCursor = 0;
    std::size_t m_blocksFilled = 0;
    std::int64_t m_blockFrames = 4800;
    std::int64_t m_accumFrames = 0;
    double m_accumEnergy = 0.0;

    bool m_hasEstimate = false;
    std::uint32_t m_activeBlocks = 0;
    float m_trackLufs = kTargetLufs;
    float m_momentaryLufs = kSilenceGateLufs;

    float m_gain = 1.0F;
    float m_targetGain = 1.0F;
    float m_limiterGain = 1.0F;

    float m_alphaDown = 0.0F;
    float m_alphaUp = 0.0F;
    float m_alphaFast = 0.0F;
    float m_limRelease = 0.0F;
};

}  // namespace noctara::media
