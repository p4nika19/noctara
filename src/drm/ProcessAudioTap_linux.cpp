#include "core/Log.hpp"
#include "drm/ProcessAudioTap.hpp"

#include <QFile>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <pulse/pulseaudio.h>
#include <unordered_map>
#include <vector>

namespace noctara::drm {

namespace {

constexpr int kSampleRate = 48000;

struct ProcStat {
    qint64 ppid = 0;
    qint64 pgrp = 0;
};

std::optional<ProcStat> readProcStat(qint64 pid)
{
    if (pid <= 0) {
        return std::nullopt;
    }
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const QByteArray raw = f.readAll();
    const qsizetype closeParen = raw.lastIndexOf(')');
    if (closeParen < 0 || closeParen + 2 >= raw.size()) {
        return std::nullopt;
    }
    const QList<QByteArray> fields = raw.mid(closeParen + 2).trimmed().split(' ');
    // After ") ": [0]=state, [1]=ppid, [2]=pgrp
    if (fields.size() < 3) {
        return std::nullopt;
    }
    bool okPpid = false;
    bool okPgrp = false;
    const qint64 ppid = fields[1].toLongLong(&okPpid);
    const qint64 pgrp = fields[2].toLongLong(&okPgrp);
    if (!okPpid || !okPgrp) {
        return std::nullopt;
    }
    return ProcStat{.ppid = ppid, .pgrp = pgrp};
}

// Returns true if `pid` equals `rootPid`, belongs to `rootPid`'s process group (DrmHost places the helper in its
// own process group), or has `rootPid` as an ancestor in /proc.
bool belongsToProcessTree(qint64 pid, qint64 rootPid)
{
    if (pid <= 0 || rootPid <= 0) {
        return false;
    }
    if (pid == rootPid) {
        return true;
    }
    qint64 cur = pid;
    for (int depth = 0; depth < 12 && cur > 1; ++depth) {
        const std::optional<ProcStat> st = readProcStat(cur);
        if (!st) {
            return false;
        }
        if (st->pgrp == rootPid || st->ppid == rootPid) {
            return true;
        }
        if (st->ppid == cur || st->ppid <= 1) {
            return false;
        }
        cur = st->ppid;
    }
    return false;
}

qint64 pidFromProplist(const pa_proplist* props)
{
    if (props == nullptr) {
        return 0;
    }
    for (const char* key : {"pipewire.sec.pid", PA_PROP_APPLICATION_PROCESS_ID}) {
        const char* val = pa_proplist_gets(props, key);
        if (val != nullptr && val[0] != '\0') {
            char* end = nullptr;
            const long long parsed = std::strtoll(val, &end, 10);
            if (end != val && parsed > 0) {
                return static_cast<qint64>(parsed);
            }
        }
    }
    return 0;
}

struct SinkInputEntry {
    std::uint32_t client = PA_INVALID_INDEX;
    qint64 directPid = 0;
    bool corked = false;
};

}  // namespace

struct ProcessAudioTap::Impl {
    ProcessAudioRing ring;
    std::atomic<bool> active{false};
    std::atomic<PermissionStatus> status{PermissionStatus::NotRequired};
    qint64 targetPid = 0;

    // PulseAudio threaded mainloop objects — owned on the GUI thread, accessed inside mainloop lock.
    pa_threaded_mainloop* mainloop = nullptr;
    pa_context* context = nullptr;
    pa_stream* stream = nullptr;
    std::uint32_t monitoredSinkInput = PA_INVALID_INDEX;
    std::unordered_map<std::uint32_t, qint64> clientPids;
    std::unordered_map<std::uint32_t, SinkInputEntry> sinkInputs;
    bool shuttingDown = false;

    void start(qint64 pid)
    {
        stop();
        if (pid <= 0) {
            return;
        }
        targetPid = pid;
        shuttingDown = false;
        ring.reset(kSampleRate);

        mainloop = pa_threaded_mainloop_new();
        if (mainloop == nullptr) {
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
            return;
        }
        pa_mainloop_api* api = pa_threaded_mainloop_get_api(mainloop);
        context = pa_context_new(api, "Noctara Visualizer");
        if (context == nullptr) {
            pa_threaded_mainloop_free(mainloop);
            mainloop = nullptr;
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
            return;
        }
        pa_context_set_state_callback(context, &Impl::onContextState, this);
        if (pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
            qCDebug(lcDrm) << "process audio tap: PulseAudio/PipeWire server unavailable";
            pa_context_set_state_callback(context, nullptr, nullptr);
            pa_context_unref(context);
            context = nullptr;
            pa_threaded_mainloop_free(mainloop);
            mainloop = nullptr;
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
            return;
        }
        if (pa_threaded_mainloop_start(mainloop) < 0) {
            pa_context_set_state_callback(context, nullptr, nullptr);
            pa_context_disconnect(context);
            pa_context_unref(context);
            context = nullptr;
            pa_threaded_mainloop_free(mainloop);
            mainloop = nullptr;
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
            return;
        }
        status.store(PermissionStatus::NotRequired, std::memory_order_release);
        active.store(true, std::memory_order_release);
    }

    void stop()
    {
        active.store(false, std::memory_order_release);
        targetPid = 0;
        if (mainloop == nullptr) {
            return;
        }
        pa_threaded_mainloop_lock(mainloop);
        shuttingDown = true;
        detachStreamLocked();
        clientPids.clear();
        sinkInputs.clear();
        if (context != nullptr) {
            pa_context_set_subscribe_callback(context, nullptr, nullptr);
            pa_context_set_state_callback(context, nullptr, nullptr);
            pa_context_disconnect(context);
            pa_context_unref(context);
            context = nullptr;
        }
        pa_threaded_mainloop_unlock(mainloop);
        pa_threaded_mainloop_stop(mainloop);
        pa_threaded_mainloop_free(mainloop);
        mainloop = nullptr;
        ring.reset(kSampleRate);
    }

    // --- All methods below run inside pa_threaded_mainloop_lock ---

    void detachStreamLocked()
    {
        if (stream != nullptr) {
            pa_stream_set_read_callback(stream, nullptr, nullptr);
            pa_stream_set_state_callback(stream, nullptr, nullptr);
            (void)pa_stream_disconnect(stream);
            pa_stream_unref(stream);
            stream = nullptr;
        }
        monitoredSinkInput = PA_INVALID_INDEX;
    }

    void reconcileStreamLocked()
    {
        if (shuttingDown || context == nullptr || pa_context_get_state(context) != PA_CONTEXT_READY) {
            return;
        }
        // Short-circuit /proc scanning when already attached to an active uncorked sink-input.
        if (monitoredSinkInput != PA_INVALID_INDEX) {
            if (const auto it = sinkInputs.find(monitoredSinkInput); it != sinkInputs.end() && !it->second.corked) {
                return;
            }
        }
        std::uint32_t best = PA_INVALID_INDEX;
        bool bestUncorked = false;
        for (const auto& [idx, entry] : sinkInputs) {
            qint64 pid = entry.directPid;
            if (pid <= 0 && entry.client != PA_INVALID_INDEX) {
                if (const auto it = clientPids.find(entry.client); it != clientPids.end()) {
                    pid = it->second;
                }
            }
            if (!belongsToProcessTree(pid, targetPid)) {
                continue;
            }
            const bool uncorked = !entry.corked;
            if (best == PA_INVALID_INDEX || (uncorked && !bestUncorked)) {
                best = idx;
                bestUncorked = uncorked;
            }
        }
        if (best == monitoredSinkInput) {
            return;
        }
        detachStreamLocked();
        if (best == PA_INVALID_INDEX) {
            return;
        }
        pa_sample_spec spec{};
        spec.format = PA_SAMPLE_FLOAT32LE;
        spec.rate = static_cast<std::uint32_t>(kSampleRate);
        spec.channels = 1;
        stream = pa_stream_new(context, "Noctara DRM Visualizer", &spec, nullptr);
        if (stream == nullptr) {
            return;
        }
        if (pa_stream_set_monitor_stream(stream, best) < 0) {
            pa_stream_unref(stream);
            stream = nullptr;
            return;
        }
        pa_stream_set_read_callback(stream, &Impl::onStreamRead, this);
        pa_stream_set_state_callback(stream, &Impl::onStreamState, this);
        pa_buffer_attr attr{};
        attr.maxlength = static_cast<std::uint32_t>(-1);
        attr.tlength = static_cast<std::uint32_t>(-1);
        attr.prebuf = static_cast<std::uint32_t>(-1);
        attr.minreq = static_cast<std::uint32_t>(-1);
        // ~20 ms capture fragments keep FFT responsive without forcing PipeWire out of its power-saving quantum.
        attr.fragsize = static_cast<std::uint32_t>((kSampleRate * static_cast<int>(sizeof(float)) * 20) / 1000);
        if (pa_stream_connect_record(stream, nullptr, &attr, PA_STREAM_NOFLAGS) < 0) {
            detachStreamLocked();
            return;
        }
        monitoredSinkInput = best;
        ring.reset(kSampleRate);
        qCDebug(lcDrm) << "process audio tap attached to sink-input" << best << "for helper pid" << targetPid;
    }

    static void onContextState(pa_context* ctx, void* userdata)
    {
        auto* self = static_cast<Impl*>(userdata);
        if (self->shuttingDown) {
            return;
        }
        const pa_context_state_t st = pa_context_get_state(ctx);
        if (st == PA_CONTEXT_READY) {
            pa_context_set_subscribe_callback(ctx, &Impl::onSubscribeEvent, self);
            // NOLINTBEGIN(clang-analyzer-optin.core.EnumCastOutOfRange): PulseAudio bitmask enum
            const auto mask =
                static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SINK_INPUT | PA_SUBSCRIPTION_MASK_CLIENT);
            // NOLINTEND(clang-analyzer-optin.core.EnumCastOutOfRange)
            if (pa_operation* op = pa_context_subscribe(ctx, mask, nullptr, nullptr)) {
                pa_operation_unref(op);
            }
            if (pa_operation* op = pa_context_get_client_info_list(ctx, &Impl::onClientInfo, self)) {
                pa_operation_unref(op);
            }
            if (pa_operation* op = pa_context_get_sink_input_info_list(ctx, &Impl::onSinkInputInfo, self)) {
                pa_operation_unref(op);
            }
        } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
            self->detachStreamLocked();
            self->active.store(false, std::memory_order_release);
        }
    }

    static void onSubscribeEvent(pa_context* ctx, pa_subscription_event_type_t type, std::uint32_t idx, void* userdata)
    {
        auto* self = static_cast<Impl*>(userdata);
        if (self->shuttingDown) {
            return;
        }
        const auto facility = static_cast<pa_subscription_event_type_t>(type & PA_SUBSCRIPTION_EVENT_FACILITY_MASK);
        const auto opType = static_cast<pa_subscription_event_type_t>(type & PA_SUBSCRIPTION_EVENT_TYPE_MASK);
        if (facility == PA_SUBSCRIPTION_EVENT_CLIENT) {
            if (opType == PA_SUBSCRIPTION_EVENT_REMOVE) {
                self->clientPids.erase(idx);
            } else if (pa_operation* op = pa_context_get_client_info(ctx, idx, &Impl::onClientInfo, self)) {
                pa_operation_unref(op);
            }
        } else if (facility == PA_SUBSCRIPTION_EVENT_SINK_INPUT) {
            if (opType == PA_SUBSCRIPTION_EVENT_REMOVE) {
                self->sinkInputs.erase(idx);
                if (idx == self->monitoredSinkInput) {
                    self->detachStreamLocked();
                }
                self->reconcileStreamLocked();
            } else if (pa_operation* op = pa_context_get_sink_input_info(ctx, idx, &Impl::onSinkInputInfo, self)) {
                pa_operation_unref(op);
            }
        }
    }

    static void onClientInfo(pa_context* /*ctx*/, const pa_client_info* info, int eol, void* userdata)
    {
        auto* self = static_cast<Impl*>(userdata);
        if (self->shuttingDown) {
            return;
        }
        if (eol > 0) {
            self->reconcileStreamLocked();
            return;
        }
        if (eol < 0 || info == nullptr) {
            return;
        }
        if (const qint64 pid = pidFromProplist(info->proplist); pid > 0) {
            self->clientPids[info->index] = pid;
        }
    }

    static void onSinkInputInfo(pa_context* /*ctx*/, const pa_sink_input_info* info, int eol, void* userdata)
    {
        auto* self = static_cast<Impl*>(userdata);
        if (self->shuttingDown) {
            return;
        }
        if (eol > 0) {
            self->reconcileStreamLocked();
            return;
        }
        if (eol < 0 || info == nullptr) {
            return;
        }
        self->sinkInputs[info->index] = SinkInputEntry{
            .client = info->client,
            .directPid = pidFromProplist(info->proplist),
            .corked = info->corked != 0,
        };
    }

    static void onStreamState(pa_stream* s, void* userdata)
    {
        auto* self = static_cast<Impl*>(userdata);
        if (self->shuttingDown || s != self->stream) {
            return;
        }
        const pa_stream_state_t st = pa_stream_get_state(s);
        if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
            self->detachStreamLocked();
        }
    }

    static void onStreamRead(pa_stream* s, std::size_t /*length*/, void* userdata)
    {
        auto* self = static_cast<Impl*>(userdata);
        if (self->shuttingDown || s != self->stream) {
            return;
        }
        const void* data = nullptr;
        std::size_t nbytes = 0;
        while (pa_stream_peek(s, &data, &nbytes) == 0 && nbytes > 0) {
            const std::size_t frames = nbytes / sizeof(float);
            if (data != nullptr && frames > 0) {
                std::array<float, 1024> aligned{};
                const auto* bytes = static_cast<const char*>(data);
                std::size_t done = 0;
                while (done < frames) {
                    const std::size_t chunk = std::min(frames - done, aligned.size());
                    std::memcpy(aligned.data(), bytes + (done * sizeof(float)), chunk * sizeof(float));
                    self->ring.pushMono(std::span<const float>(aligned.data(), chunk));
                    done += chunk;
                }
            } else if (frames > 0) {
                self->ring.pushZeros(frames);
            }
            (void)pa_stream_drop(s);
        }
    }
};

ProcessAudioTap::ProcessAudioTap(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
}

ProcessAudioTap::~ProcessAudioTap()
{
    stop();
}

void ProcessAudioTap::setTarget(qint64 rootPid)
{
    if (rootPid <= 0) {
        stop();
        return;
    }
    if (m_impl->active.load(std::memory_order_acquire) && m_impl->targetPid == rootPid) {
        return;
    }
    m_impl->start(rootPid);
    Q_EMIT permissionStatusChanged();
}

void ProcessAudioTap::stop()
{
    m_impl->stop();
}

bool ProcessAudioTap::active() const noexcept
{
    return m_impl->active.load(std::memory_order_acquire);
}

ProcessAudioTap::PermissionStatus ProcessAudioTap::permissionStatus() const noexcept
{
    return m_impl->status.load(std::memory_order_acquire);
}

void ProcessAudioTap::reportPlaybackAudible(bool /*audible*/) {}

void ProcessAudioTap::clearDeniedState() {}

std::size_t ProcessAudioTap::copySamples(std::span<float> out, int* sampleRate) const noexcept
{
    if (!m_impl->active.load(std::memory_order_acquire)) {
        return 0;
    }
    return m_impl->ring.copyLatest(out, sampleRate);
}

bool ProcessAudioTap::supportsPermissionSettings() noexcept
{
    return false;
}

void ProcessAudioTap::openSystemPermissionSettings() {}

}  // namespace noctara::drm
