#include "media/Mixer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numbers>

namespace noctara::media {

namespace {

constexpr std::int64_t kBlock = 1024;

float approach(float value, float target, float step)
{
    return value < target ? std::min(value + step, target) : std::max(value - step, target);
}

}  // namespace

Mixer::Mixer(AudioFormat format)
    : m_format(format)
    , m_rampFrames(std::max<std::int64_t>(1, static_cast<std::int64_t>(format.sampleRate) * kRampMs / 1000))
    , m_b(static_cast<std::size_t>(kBlock * format.channels))
    , m_currentNorm(format)
    , m_nextNorm(format)
{
}

void Mixer::setVoices(std::shared_ptr<PcmRing> current, std::shared_ptr<PcmRing> next)
{
    const std::scoped_lock lock(m_mutex);
    m_current = std::move(current);
    m_next = std::move(next);
    m_fadeLength = 0;
    m_fadeIn = 0.0F;
    m_ended = false;
    m_currentNorm.reset();
    m_nextNorm.reset();
}

bool Mixer::replaceNext(std::shared_ptr<PcmRing> ring, std::uint64_t seenAdvances)
{
    const std::scoped_lock lock(m_mutex);
    if (m_advances.load() != seenAdvances) {
        return false;
    }
    if (ring != m_next) {
        if (m_fadeLength > 0) {
            m_fadeLength = 0;  // the crossfade target went away; the current voice finishes alone
        }
        m_nextNorm.reset();
    }
    m_next = std::move(ring);
    if (m_next) {
        m_ended = false;
    }
    return true;
}

void Mixer::interrupt()
{
    const std::scoped_lock lock(m_mutex);
    m_fadeLength = 0;
    m_ended = false;
    m_currentNorm.resetShortTerm();
}

void Mixer::setCrossfadeFrames(std::int64_t frames)
{
    const std::scoped_lock lock(m_mutex);
    m_crossfadeFrames = std::max<std::int64_t>(frames, 0);
}

void Mixer::setGain(float gain)
{
    if (!std::isfinite(gain)) {
        return;  // a NaN target would make approach() lower the gain without bound
    }
    const std::scoped_lock lock(m_mutex);
    m_targetGain = std::clamp(gain, 0.0F, 1.0F);
}

void Mixer::setPaused(bool paused)
{
    const std::scoped_lock lock(m_mutex);
    m_paused = paused;
    if (!paused) {
        m_silent = false;
    }
}

void Mixer::setNormalization(NormalizationConfig config)
{
    const std::scoped_lock lock(m_mutex);
    m_currentNorm.setConfig(config);
    m_nextNorm.setConfig(config);
}

void Mixer::setVisualizerEnabled(bool enabled) noexcept
{
    m_visLastReadEnd = 0;
    if (enabled) {
        m_visBaseline.store(m_visWriteTotal.load(std::memory_order_acquire), std::memory_order_relaxed);
    }
    m_visualizerEnabled.store(enabled, std::memory_order_release);
}

std::size_t Mixer::copyVisualizerSamples(std::span<float> out, std::int64_t latencyFrames)
{
    if (!m_visualizerEnabled.load(std::memory_order_acquire) || out.empty()) {
        return 0;
    }
    const std::uint64_t total = m_visWriteTotal.load(std::memory_order_acquire);
    const std::uint64_t baseline = m_visBaseline.load(std::memory_order_relaxed);
    if (total <= baseline) {
        return 0;
    }

    constexpr std::size_t kVisMask = kVisualizerBufferSize - 1;
    // Leave a safety margin behind the write head so a concurrent audio callback cannot lap our read window.
    constexpr std::uint64_t kSafetyMargin = 4096;
    const std::uint64_t available = std::min<std::uint64_t>(total - baseline, kVisualizerBufferSize - kSafetyMargin);
    if (available == 0) {
        return 0;
    }

    std::size_t count = 0;
    std::uint64_t readEnd = 0;
    if (latencyFrames <= 0) {
        count = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), available));
        readEnd = total;
    } else {
        if (available < out.size()) {
            return 0;
        }
        const std::int64_t nowNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        const std::int64_t writeNs = m_visWriteTimeNs.load(std::memory_order_relaxed);
        const std::int64_t elapsedNs = std::max<std::int64_t>(0, nowNs - writeNs);
        const std::int64_t sampleRate = std::max(m_format.sampleRate, 8000);
        const auto elapsedFrames =
            static_cast<std::int64_t>((static_cast<double>(elapsedNs) * static_cast<double>(sampleRate)) / 1e9);
        // Audio stopped or starved well past the hardware output buffer: report silence rather than stale samples.
        if (elapsedFrames > latencyFrames + (sampleRate / 4)) {
            m_visLastReadEnd = 0;
            return 0;
        }
        const auto maxDelay = static_cast<std::int64_t>(available - out.size());
        const std::int64_t delay = std::clamp<std::int64_t>(latencyFrames - elapsedFrames, 0, maxDelay);
        readEnd = total - static_cast<std::uint64_t>(delay);

        // Keep the playback-aligned read cursor monotonically non-decreasing across slight audio-callback timing
        // jitter.
        const std::uint64_t minEnd = (total - available) + out.size();
        const auto maxJitter = static_cast<std::uint64_t>(sampleRate / 20);  // 50 ms
        if (m_visLastReadEnd >= minEnd && m_visLastReadEnd <= total && m_visLastReadEnd > readEnd &&
            (m_visLastReadEnd - readEnd) <= maxJitter) {
            readEnd = m_visLastReadEnd;
        }
        m_visLastReadEnd = readEnd;
        count = out.size();
    }

    const std::uint64_t start = readEnd - count;
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = m_visRing[(start + i) & kVisMask].load(std::memory_order_relaxed);
    }
    return count;
}

void Mixer::render(std::span<float> out)
{
    const auto channels = static_cast<std::size_t>(m_format.channels);
    const auto frames = static_cast<std::int64_t>(out.size() / channels);
    const std::size_t trailing = out.size() - (static_cast<std::size_t>(frames) * channels);
    if (trailing > 0) {
        std::fill_n(out.data() + (static_cast<std::size_t>(frames) * channels), trailing, 0.0F);
    }
    const bool captureVis = m_visualizerEnabled.load(std::memory_order_acquire);
    std::uint64_t visTotal = captureVis ? m_visWriteTotal.load(std::memory_order_relaxed) : 0;
    const std::uint64_t visStart = visTotal;
    const std::scoped_lock lock(m_mutex);
    for (std::int64_t done = 0; done < frames; done += kBlock) {
        renderBlock(out.data() + (static_cast<std::size_t>(done) * channels), std::min(kBlock, frames - done),
                    captureVis, visTotal);
    }
    if (captureVis && visTotal > visStart) {
        const std::int64_t nowNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        m_visWriteTimeNs.store(nowNs, std::memory_order_relaxed);
        m_visWriteTotal.store(visTotal, std::memory_order_release);
    }
}

void Mixer::renderBlock(float* out, std::int64_t frames, bool captureVis, std::uint64_t& visWriteTotal)
{
    constexpr std::size_t kVisMask = kVisualizerBufferSize - 1;
    const auto channels = static_cast<std::size_t>(m_format.channels);
    if (m_paused && m_pauseGain <= 0.0F) {
        std::fill_n(out, static_cast<std::size_t>(frames) * channels, 0.0F);
        m_silent = true;
        return;  // nothing is consumed while paused
    }
    const std::int64_t got = pull(out, frames);
    const float targetPause = m_paused ? 0.0F : 1.0F;
    const bool steady = m_gain == m_targetGain && m_pauseGain == targetPause && m_fadeIn == 1.0F;
    if (steady && !captureVis) {
        const float gain = m_gain * m_pauseGain;
        const std::size_t sampleCount = static_cast<std::size_t>(got) * channels;
        if (gain == 0.0F) {
            std::fill_n(out, sampleCount, 0.0F);
        } else if (gain != 1.0F) {
            for (std::size_t s = 0; s < sampleCount; ++s) {
                out[s] *= gain;
            }
        }
    } else {
        const float step = 1.0F / static_cast<float>(m_rampFrames);
        const float invChannels = channels > 0 ? (1.0F / static_cast<float>(channels)) : 1.0F;
        for (std::int64_t i = 0; i < got; ++i) {
            m_gain = approach(m_gain, m_targetGain, step);
            m_pauseGain = approach(m_pauseGain, targetPause, step);
            m_fadeIn = approach(m_fadeIn, 1.0F, step);
            const float envGain = m_pauseGain * m_fadeIn;
            const float gain = m_gain * envGain;
            float* frame = out + (static_cast<std::size_t>(i) * channels);
            if (captureVis) {
                float mono = 0.0F;
                for (std::size_t c = 0; c < channels; ++c) {
                    mono += frame[c];
                }
                m_visRing[visWriteTotal & kVisMask].store(mono * invChannels * envGain, std::memory_order_relaxed);
                ++visWriteTotal;
            }
            for (std::size_t c = 0; c < channels; ++c) {
                frame[c] *= gain;
            }
        }
    }
    if (got < frames) {
        std::fill_n(out + (static_cast<std::size_t>(got) * channels), static_cast<std::size_t>(frames - got) * channels,
                    0.0F);
        if (captureVis) {
            const auto silentFrames = static_cast<std::size_t>(frames - got);
            for (std::size_t i = 0; i < silentFrames; ++i) {
                m_visRing[visWriteTotal & kVisMask].store(0.0F, std::memory_order_relaxed);
                ++visWriteTotal;
            }
        }
        m_fadeIn = 0.0F;  // whatever comes after the gap fades in
        if (m_paused) {
            m_pauseGain = 0.0F;
        }
    }
}

std::int64_t Mixer::pull(float* out, std::int64_t frames)
{
    const auto channels = static_cast<std::size_t>(m_format.channels);
    const auto at = [&](std::int64_t frame) {
        return out + (static_cast<std::size_t>(frame) * channels);
    };
    std::int64_t done = 0;
    bool starved = false;
    while (done < frames && m_current) {
        if (m_fadeLength == 0 && m_next && m_crossfadeFrames > 0 && m_current->finished()) {
            const std::int64_t left = m_current->available();
            if (left > 0 && left <= m_crossfadeFrames) {
                m_fadeLength = left;
            }
        }
        if (m_fadeLength > 0 && (!m_next || !m_current->finished())) {
            m_fadeLength = 0;  // seeked or next voice disappeared before crossfade finished
        }
        if (m_fadeLength > 0) {
            const std::int64_t left = m_current->available();
            const std::int64_t a = m_current->read(
                std::span(at(done), static_cast<std::size_t>(std::min(frames - done, left)) * channels));
            if (a > 0) {
                m_currentNorm.process(std::span(at(done), static_cast<std::size_t>(a) * channels));
            }
            const std::int64_t bRead = m_next->read(std::span(m_b.data(), static_cast<std::size_t>(a) * channels));
            if (bRead > 0) {
                m_nextNorm.process(std::span(m_b.data(), static_cast<std::size_t>(bRead) * channels));
            }
            if (bRead < a) {
                std::fill_n(m_b.data() + (static_cast<std::size_t>(bRead) * channels),
                            static_cast<std::size_t>(a - bRead) * channels, 0.0F);
            }
            const auto length = static_cast<double>(m_fadeLength);
            const double startAngle =
                std::clamp((length - static_cast<double>(left)) / length, 0.0, 1.0) * (std::numbers::pi / 2.0);
            const double stepAngle = (std::numbers::pi / 2.0) / length;
            double fadeOut = std::cos(startAngle);
            double fadeIn = std::sin(startAngle);
            const double cosStep = std::cos(stepAngle);
            const double sinStep = std::sin(stepAngle);
            for (std::int64_t i = 0; i < a; ++i) {
                const auto gOut = static_cast<float>(std::clamp(fadeOut, 0.0, 1.0));
                const auto gIn = static_cast<float>(std::clamp(fadeIn, 0.0, 1.0));
                float* frame = at(done + i);
                const float* incoming = m_b.data() + (static_cast<std::size_t>(i) * channels);
                for (std::size_t c = 0; c < channels; ++c) {
                    frame[c] = (frame[c] * gOut) + (incoming[c] * gIn);
                }
                const double nextOut = (fadeOut * cosStep) - (fadeIn * sinStep);
                const double nextIn = (fadeIn * cosStep) + (fadeOut * sinStep);
                fadeOut = nextOut;
                fadeIn = nextIn;
            }
            done += a;
            if (m_current->drained()) {
                promote();
            } else if (a == 0) {
                starved = true;
                break;
            }
            continue;
        }
        std::int64_t want = frames - done;
        if (m_next && m_crossfadeFrames > 0 && m_current->finished()) {
            // Stop where the crossfade begins; the next pass blends.
            const std::int64_t beforeFade = m_current->available() - m_crossfadeFrames;
            if (beforeFade > 0 && beforeFade < want) {
                const std::int64_t got =
                    m_current->read(std::span(at(done), static_cast<std::size_t>(beforeFade) * channels));
                if (got > 0) {
                    m_currentNorm.process(std::span(at(done), static_cast<std::size_t>(got) * channels));
                }
                done += got;
                continue;
            }
        }
        const std::int64_t got = m_current->read(std::span(at(done), static_cast<std::size_t>(want) * channels));
        if (got > 0) {
            m_currentNorm.process(std::span(at(done), static_cast<std::size_t>(got) * channels));
        }
        done += got;
        if (done < frames) {
            if (!m_current->drained()) {
                starved = true;
                break;
            }
            if (!m_next) {
                m_ended = true;
                break;
            }
            promote();
        }
    }
    m_starved = starved;
    return done;
}

void Mixer::promote()
{
    m_current = std::move(m_next);
    m_next.reset();
    std::swap(m_currentNorm, m_nextNorm);
    m_nextNorm.reset();
    m_fadeLength = 0;
    m_ended = false;
    m_advances.fetch_add(1);
}

}  // namespace noctara::media
