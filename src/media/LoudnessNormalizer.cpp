#include "media/LoudnessNormalizer.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace noctara::media {

namespace {

// ITU-R BS.1770-4 Stage 1: pre-filter high shelf (+4 dB above ~1682 Hz).
auto makeShelfCoeffs(double sampleRate) noexcept
{
    constexpr double kF0 = 1681.974450955533;
    constexpr double kGainDb = 3.999843853973347;
    constexpr double kQ = 0.7071752369554196;
    const double k = std::tan(std::numbers::pi * kF0 / sampleRate);
    const double vh = std::pow(10.0, kGainDb / 20.0);
    const double vb = std::pow(vh, 0.4996667741545416);
    const double a0 = 1.0 + (k / kQ) + (k * k);
    return std::array<double, 5>{
        (vh + (vb * k / kQ) + (k * k)) / a0, 2.0 * ((k * k) - vh) / a0,       (vh - (vb * k / kQ) + (k * k)) / a0,
        2.0 * ((k * k) - 1.0) / a0,          (1.0 - (k / kQ) + (k * k)) / a0,
    };
}

// ITU-R BS.1770-4 Stage 2: RLB high-pass filter (~38 Hz).
auto makeHighpassCoeffs(double sampleRate) noexcept
{
    constexpr double kF0 = 38.13547087602444;
    constexpr double kQ = 0.5003270373238773;
    const double k = std::tan(std::numbers::pi * kF0 / sampleRate);
    const double a0 = 1.0 + (k / kQ) + (k * k);
    return std::array<double, 5>{
        1.0 / a0, -2.0 / a0, 1.0 / a0, 2.0 * ((k * k) - 1.0) / a0, (1.0 - (k / kQ) + (k * k)) / a0,
    };
}

float timeConstantCoeff(double seconds, double sampleRate) noexcept
{
    if (seconds <= 0.0 || sampleRate <= 0.0) {
        return 1.0F;
    }
    return static_cast<float>(1.0 - std::exp(-1.0 / (seconds * sampleRate)));
}

float softLimit(float sample) noexcept
{
    constexpr float kKnee = 0.96F;
    const float absVal = std::abs(sample);
    if (absVal <= kKnee) {
        return sample;
    }
    const float excess = (absVal - kKnee) / (1.0F - kKnee);
    const float shaped = kKnee + ((1.0F - kKnee) * std::tanh(excess));
    return std::copysign(shaped, sample);
}

}  // namespace

LoudnessNormalizer::LoudnessNormalizer(AudioFormat format)
    : m_format(format)
{
    const double sr = std::clamp(static_cast<double>(format.sampleRate), 8000.0, 384000.0);
    const auto shelf = makeShelfCoeffs(sr);
    m_shelf = {.b0 = shelf[0], .b1 = shelf[1], .b2 = shelf[2], .a1 = shelf[3], .a2 = shelf[4]};
    const auto hp = makeHighpassCoeffs(sr);
    m_highpass = {.b0 = hp[0], .b1 = hp[1], .b2 = hp[2], .a1 = hp[3], .a2 = hp[4]};
    m_blockFrames = std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(sr * 0.1)));
    m_alphaDown = timeConstantCoeff(0.25, sr);
    m_alphaUp = timeConstantCoeff(1.20, sr);
    m_alphaFast = timeConstantCoeff(0.18, sr);
    m_limRelease = timeConstantCoeff(0.08, sr);
}

void LoudnessNormalizer::setConfig(NormalizationConfig config) noexcept
{
    config.quietStrength = std::clamp(config.quietStrength, 0.0F, 1.0F);
    config.loudStrength = std::clamp(config.loudStrength, 0.0F, 1.0F);
    m_config = config;
    recomputeTarget();
}

void LoudnessNormalizer::reset() noexcept
{
    resetShortTerm();
    m_hasEstimate = false;
    m_activeBlocks = 0;
    m_trackLufs = kTargetLufs;
    m_momentaryLufs = kSilenceGateLufs;
    m_gain = 1.0F;
    m_targetGain = 1.0F;
    m_limiterGain = 1.0F;
}

void LoudnessNormalizer::resetShortTerm() noexcept
{
    std::ranges::fill(m_shelfState, BiquadState{});
    std::ranges::fill(m_hpState, BiquadState{});
    m_blockPowers.fill(0.0);
    m_blockCursor = 0;
    m_blocksFilled = 0;
    m_accumFrames = 0;
    m_accumEnergy = 0.0;
}

void LoudnessNormalizer::updateBlock(double blockEnergy) noexcept
{
    const double meanPower = blockEnergy / static_cast<double>(m_blockFrames);
    m_blockPowers[m_blockCursor] = meanPower;
    m_blockCursor = (m_blockCursor + 1) % kWindowBlocks;
    if (m_blocksFilled < kWindowBlocks) {
        ++m_blocksFilled;
    }

    double sumPower = 0.0;
    for (std::size_t i = 0; i < m_blocksFilled; ++i) {
        sumPower += m_blockPowers[i];
    }
    const double windowPower = sumPower / static_cast<double>(m_blocksFilled);
    if (windowPower <= 1e-12) {
        m_momentaryLufs = kSilenceGateLufs - 10.0F;
        return;
    }

    // Mono tracks carry one channel; scale to stereo-equivalent loudness so mono tracks match stereo reference.
    const double stereoEquivalent = m_format.channels == 1 ? windowPower * 2.0 : windowPower;
    m_momentaryLufs = static_cast<float>(-0.691 + (10.0 * std::log10(stereoEquivalent)));
    if (m_momentaryLufs < kSilenceGateLufs) {
        return;  // silence / fade-in: keep the previous estimate unchanged
    }

    ++m_activeBlocks;
    if (!m_hasEstimate) {
        m_hasEstimate = true;
        m_trackLufs = m_momentaryLufs;
    } else if (m_activeBlocks <= 15) {
        // Fast initial lock-in over the first ~1.5 s of active audio.
        m_trackLufs += 0.28F * (m_momentaryLufs - m_trackLufs);
    } else if (m_momentaryLufs > m_trackLufs) {
        // Adapt upward faster when a quiet intro enters a louder section.
        m_trackLufs += 0.10F * (m_momentaryLufs - m_trackLufs);
    } else if (m_momentaryLufs >= m_trackLufs - kRelativeGateLu) {
        // EBU R128 relative gate: ignore quiet breakdowns/fades so they never pump up.
        m_trackLufs += 0.015F * (m_momentaryLufs - m_trackLufs);
    }

    recomputeTarget();
}

void LoudnessNormalizer::recomputeTarget() noexcept
{
    if (!m_config.enabled || !m_hasEstimate) {
        m_targetGain = 1.0F;
        return;
    }
    // React smoothly if momentary loudness surges noticeably above the running track estimate.
    const float effectiveLufs =
        m_momentaryLufs >= kSilenceGateLufs ? std::max(m_trackLufs, m_momentaryLufs - 2.0F) : m_trackLufs;
    const float diff = kTargetLufs - effectiveLufs;
    float gainDb = 0.0F;
    if (diff > 0.0F) {
        gainDb = std::min(diff * m_config.quietStrength, kMaxBoostDb);
    } else {
        gainDb = std::max(diff * m_config.loudStrength, -kMaxCutDb);
    }
    m_targetGain = std::pow(10.0F, gainDb / 20.0F);
}

void LoudnessNormalizer::process(std::span<float> interleaved) noexcept
{
    const auto rawChannels = static_cast<std::size_t>(std::max(m_format.channels, 1));
    const std::size_t filterChannels = std::min(rawChannels, kMaxChannels);
    const auto frames = static_cast<std::int64_t>(interleaved.size() / rawChannels);
    if (frames <= 0) {
        return;
    }

    // Fast path: disabled and already back at unity gain.
    const bool bypassOutput = !m_config.enabled && std::abs(m_gain - 1.0F) < 1e-4F && m_limiterGain > 0.9999F;
    if (bypassOutput) {
        m_gain = 1.0F;
        m_limiterGain = 1.0F;
        return;
    }

    std::int64_t i = 0;
    while (i < frames) {
        const std::int64_t chunkStart = i;
        const std::int64_t blockRemaining = std::max<std::int64_t>(1, m_blockFrames - m_accumFrames);
        const std::int64_t end = std::min(frames, i + blockRemaining);
        for (; i < end; ++i) {
            float* frame = interleaved.data() + (static_cast<std::size_t>(i) * rawChannels);

            // Measure K-weighted energy of the pre-normalized signal.
            double frameEnergy = 0.0;
            for (std::size_t c = 0; c < filterChannels; ++c) {
                const double sample = std::isfinite(frame[c]) ? static_cast<double>(frame[c]) : 0.0;
                const double s1 = m_shelfState[c].step(sample, m_shelf);
                const double s2 = m_hpState[c].step(s1, m_highpass);
                frameEnergy += s2 * s2;
            }
            m_accumEnergy += frameEnergy;

            // Smoothly slew the loudness gain without clicks.
            const float alpha = (!m_config.enabled || m_activeBlocks <= 10)
                                    ? m_alphaFast
                                    : (m_targetGain < m_gain ? m_alphaDown : m_alphaUp);
            m_gain += (m_targetGain - m_gain) * alpha;

            // Fast-attack / smooth-release peak ceiling limiter to prevent clipping when boosting quiet tracks.
            float peak = 0.0F;
            for (std::size_t c = 0; c < rawChannels; ++c) {
                peak = std::max(peak, std::abs(frame[c] * m_gain));
            }
            if (peak > kLimiterCeiling) {
                const float needed = kLimiterCeiling / peak;
                if (needed < m_limiterGain) {
                    m_limiterGain = needed;
                }
            } else {
                m_limiterGain += (1.0F - m_limiterGain) * m_limRelease;
            }

            const float totalGain = m_gain * m_limiterGain;
            for (std::size_t c = 0; c < rawChannels; ++c) {
                frame[c] = softLimit(frame[c] * totalGain);
            }
        }
        m_accumFrames += (end - chunkStart);
        if (m_accumFrames >= m_blockFrames) {
            updateBlock(m_accumEnergy);
            m_accumFrames = 0;
            m_accumEnergy = 0.0;
        }
    }
}

}  // namespace noctara::media
