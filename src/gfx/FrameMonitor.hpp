#pragma once

#include "gfx/QualityGovernor.hpp"

#include <QObject>
#include <QPointer>
#include <QQuickWindow>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <vector>

namespace noctara::gfx {

// Paces presented frames to a frame-rate cap on a grid of one period per frame: after a frame was presented,
// the render thread may start the next one shortly before the next grid slot, so the following VSync wait
// absorbs the difference. After a late frame the next one may follow at once; after an idle scene the grid
// restarts from the presented frame, so the first frames are not let through in a burst. Pure; render thread
// only.
class FramePacer {
public:
    using Clock = std::chrono::steady_clock;

    // When to start the next frame after one was presented at `presented`; nothing for no cap (0).
    [[nodiscard]] std::optional<Clock::time_point> wakeUp(Clock::time_point presented, int capFps);
    // The cap for the next frame: `interactiveFps` for a moment after the last input, so that energy saving slows
    // only what plays by itself, never scrolling, hover feedback or a page switch.
    [[nodiscard]] static int capFor(int idleFps, int interactiveFps, Clock::duration sinceInput) noexcept;

private:
    std::optional<Clock::time_point> m_slot;  // when the next frame may be presented
};

// Measures rendering on a window and paces it to the frame-rate cap.
//
// On the render thread it records the GPU time of each frame (QRhi timestamps, when the backend supports them)
// and the interval between presented frames; on the GUI thread it summarises them once per second of
// rendering. Nothing runs while the window is idle: the summary timer is armed by the first frame after a
// pause, so a static scene causes no wake-ups.
class FrameMonitor : public QObject {
    Q_OBJECT

public:
    explicit FrameMonitor(QObject* parent = nullptr);

    // Enables GPU timestamps, so it must be called before the window is first shown.
    void attach(QQuickWindow* window);
    // 0 = no cap beyond VSync. Applied by sleeping on the render thread after a frame is presented; never on
    // the GUI thread (the software renderer draws there), where it would delay input handling.
    // `interactiveFps` replaces it for a moment after each user input.
    void setFrameCap(int fps, int interactiveFps) noexcept;

Q_SIGNALS:
    void measured(const noctara::gfx::FrameWindowStats& stats, double fps);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    using Clock = std::chrono::steady_clock;

    void onRendered();                       // render thread
    void onSwapped();                        // render thread
    void pace(Clock::time_point presented);  // render thread
    void summarise();                        // GUI thread

    QPointer<QQuickWindow> m_window;
    std::atomic<int> m_frameCapFps{0};
    std::atomic<int> m_interactiveCapFps{0};

    // Render thread only.
    FramePacer m_pacer;
    Clock::time_point m_lastSwap;
    bool m_hasLastSwap = false;

    std::mutex m_inputMutex;
    std::condition_variable m_inputArrived;  // ends the render thread's sleep when the cap no longer applies
    Clock::time_point m_lastInput;           // guarded by m_inputMutex

    std::mutex m_mutex;
    bool m_windowOpen = false;          // guarded by m_mutex
    std::vector<double> m_gpuMs;        // guarded by m_mutex
    std::vector<double> m_intervalsMs;  // guarded by m_mutex
    int m_frames = 0;                   // guarded by m_mutex
    Clock::time_point m_windowStart;    // guarded by m_mutex
};

// 90th percentile of the samples (by partial sort); 0 for an empty input.
[[nodiscard]] double percentile90(std::vector<double> samples);
// 90th percentile of the intervals between presented frames, for a frame budget of `budgetMs`. Pauses longer
// than a couple of missed frames (low-rate redraws of an otherwise idle scene) are left out.
[[nodiscard]] double frameIntervalP90(std::vector<double> intervalsMs, double budgetMs);

}  // namespace noctara::gfx
