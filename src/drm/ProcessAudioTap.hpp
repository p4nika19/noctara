#pragma once

#include <QObject>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>

namespace noctara::drm {

// Wait-free circular buffer of transient mono float PCM samples for FFT visualization.
// Written from a platform audio capture callback/thread, read from the GUI thread. Never persisted.
class ProcessAudioRing {
public:
    static constexpr std::size_t kCapacity = 16384;  // power of 2 (~341 ms at 48 kHz)
    static_assert((kCapacity & (kCapacity - 1)) == 0);

    void reset(int sampleRate = 48000) noexcept
    {
        m_sampleRate.store(std::clamp(sampleRate, 8000, 384000), std::memory_order_relaxed);
        const std::uint64_t total = m_writeTotal.load(std::memory_order_acquire);
        m_baseline.store(total, std::memory_order_release);
        m_lastWriteNs.store(0, std::memory_order_relaxed);
        m_callbacks.store(0, std::memory_order_relaxed);
        m_hasSignal.store(false, std::memory_order_relaxed);
    }

    void setSampleRate(int sampleRate) noexcept
    {
        if (sampleRate > 0) {
            m_sampleRate.store(std::clamp(sampleRate, 8000, 384000), std::memory_order_relaxed);
        }
    }

    void pushMono(std::span<const float> samples) noexcept
    {
        if (samples.empty()) {
            return;
        }
        constexpr std::size_t kMask = kCapacity - 1;
        std::uint64_t pos = m_writeTotal.load(std::memory_order_relaxed);
        bool nonZero = false;
        for (const float raw : samples) {
            const float s = std::isfinite(raw) ? raw : 0.0F;
            if (std::abs(s) > 1e-6F) {
                nonZero = true;
            }
            m_samples[pos & kMask].store(s, std::memory_order_relaxed);
            ++pos;
        }
        m_lastWriteNs.store(nowNs(), std::memory_order_relaxed);
        m_writeTotal.store(pos, std::memory_order_release);
        m_callbacks.fetch_add(1, std::memory_order_relaxed);
        if (nonZero) {
            m_hasSignal.store(true, std::memory_order_release);
        }
    }

    void pushInterleaved(const float* data, std::size_t frames, std::size_t channels) noexcept
    {
        if (data == nullptr || frames == 0 || channels == 0) {
            return;
        }
        constexpr std::size_t kMask = kCapacity - 1;
        std::uint64_t pos = m_writeTotal.load(std::memory_order_relaxed);
        const float invChannels = 1.0F / static_cast<float>(channels);
        bool nonZero = false;
        for (std::size_t i = 0; i < frames; ++i) {
            float mono = 0.0F;
            for (std::size_t c = 0; c < channels; ++c) {
                const float raw = data[(i * channels) + c];
                if (std::isfinite(raw)) {
                    mono += raw;
                }
            }
            mono *= invChannels;
            if (std::abs(mono) > 1e-6F) {
                nonZero = true;
            }
            m_samples[pos & kMask].store(mono, std::memory_order_relaxed);
            ++pos;
        }
        m_lastWriteNs.store(nowNs(), std::memory_order_relaxed);
        m_writeTotal.store(pos, std::memory_order_release);
        m_callbacks.fetch_add(1, std::memory_order_relaxed);
        if (nonZero) {
            m_hasSignal.store(true, std::memory_order_release);
        }
    }

    void pushZeros(std::size_t frames) noexcept
    {
        if (frames == 0) {
            return;
        }
        constexpr std::size_t kMask = kCapacity - 1;
        std::uint64_t pos = m_writeTotal.load(std::memory_order_relaxed);
        const std::size_t capped = std::min(frames, kCapacity);
        for (std::size_t i = 0; i < capped; ++i) {
            m_samples[pos & kMask].store(0.0F, std::memory_order_relaxed);
            ++pos;
        }
        m_lastWriteNs.store(nowNs(), std::memory_order_relaxed);
        m_writeTotal.store(pos, std::memory_order_release);
        m_callbacks.fetch_add(1, std::memory_order_relaxed);
    }

    // Returns 0 when the audio stream stopped delivering callbacks longer than `maxAgeMs` ago so the visualizer
    // smoothly decays instead of freezing on stale samples.
    [[nodiscard]] std::size_t copyLatest(std::span<float> out, int* sampleRate = nullptr,
                                         std::int64_t maxAgeMs = 250) const noexcept
    {
        if (sampleRate != nullptr) {
            *sampleRate = m_sampleRate.load(std::memory_order_relaxed);
        }
        if (out.empty()) {
            return 0;
        }
        const std::uint64_t total = m_writeTotal.load(std::memory_order_acquire);
        const std::uint64_t baseline = m_baseline.load(std::memory_order_acquire);
        if (total <= baseline) {
            return 0;
        }
        if (maxAgeMs > 0) {
            const std::int64_t lastNs = m_lastWriteNs.load(std::memory_order_relaxed);
            if (lastNs > 0 && (nowNs() - lastNs) > (maxAgeMs * 1'000'000LL)) {
                return 0;
            }
        }
        constexpr std::uint64_t kSafetyMargin = 4096;
        const std::uint64_t available = std::min<std::uint64_t>(total - baseline, kCapacity - kSafetyMargin);
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), available));
        if (count == 0) {
            return 0;
        }
        constexpr std::size_t kMask = kCapacity - 1;
        const std::uint64_t start = total - count;
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = m_samples[(start + i) & kMask].load(std::memory_order_relaxed);
        }
        return count;
    }

    [[nodiscard]] bool hasSignal() const noexcept { return m_hasSignal.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t callbacks() const noexcept { return m_callbacks.load(std::memory_order_relaxed); }
    [[nodiscard]] int sampleRate() const noexcept { return m_sampleRate.load(std::memory_order_relaxed); }

private:
    [[nodiscard]] static std::int64_t nowNs() noexcept
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    std::array<std::atomic<float>, kCapacity> m_samples{};
    std::atomic<std::uint64_t> m_writeTotal{0};
    std::atomic<std::uint64_t> m_baseline{0};
    std::atomic<std::int64_t> m_lastWriteNs{0};
    std::atomic<std::uint64_t> m_callbacks{0};
    std::atomic<bool> m_hasSignal{false};
    std::atomic<int> m_sampleRate{48000};
};

// Captures transient live audio levels exclusively from Noctara's own protected playback helper process tree for
// FFT visualization (never saved, never touches other apps' audio).
//   Linux:   PulseAudio / pipewire-pulse per-stream monitor (pa_stream_set_monitor_stream)
//   Windows: WASAPI Process Loopback (PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE)
//   macOS:   CoreAudio Process Tap (macOS 14.2+, AudioHardwareCreateProcessTap + private aggregate device)
class ProcessAudioTap : public QObject {
    Q_OBJECT

public:
    enum class PermissionStatus : std::uint8_t {
        NotRequired,
        Unknown,
        Granted,
        Denied,
        Unsupported,
    };
    Q_ENUM(PermissionStatus)

    explicit ProcessAudioTap(QObject* parent = nullptr);
    ~ProcessAudioTap() override;
    ProcessAudioTap(const ProcessAudioTap&) = delete;
    ProcessAudioTap& operator=(const ProcessAudioTap&) = delete;
    ProcessAudioTap(ProcessAudioTap&&) = delete;
    ProcessAudioTap& operator=(ProcessAudioTap&&) = delete;

    // Starts or retargets capture for `rootPid`'s process tree; 0 stops capture.
    void setTarget(qint64 rootPid);
    void stop();

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] PermissionStatus permissionStatus() const noexcept;

    // Called while the DRM helper is actively playing audible audio so platforms whose OS privacy check returns
    // zero-filled buffers (macOS Sequoia TCC) can reliably detect denial without false positives on pause/silence.
    void reportPlaybackAudible(bool audible);

    // Clears a previously recorded Denied status before a user-requested retry.
    void clearDeniedState();

    // Wait-free read of the newest transient mono samples for FFT analysis.
    [[nodiscard]] std::size_t copySamples(std::span<float> out, int* sampleRate = nullptr) const noexcept;

    // Whether the current OS exposes a dedicated privacy settings pane for audio capture permissions (macOS).
    [[nodiscard]] static bool supportsPermissionSettings() noexcept;
    static void openSystemPermissionSettings();

Q_SIGNALS:
    void permissionDenied();
    void permissionStatusChanged();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace noctara::drm
