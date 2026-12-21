#include "core/Handoff.hpp"
#include "core/Log.hpp"
#include "drm/ProcessAudioTap.hpp"

#include <QElapsedTimer>
#include <QPointer>

#import <AppKit/AppKit.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <libproc.h>
#include <vector>

namespace noctara::drm {

namespace {

constexpr int kDefaultSampleRate = 48000;
// macOS Sequoia can return noErr from AudioHardwareCreateProcessTap while feeding bit-exact 0.0 buffers when the
// user clicked "Don't Allow". Wait for 2.5 s of audible playback + >= 30 silent IOProc callbacks before declaring
// denial so quiet intros never produce false positives.
constexpr qint64 kSilentDenialMs = 2500;
constexpr std::uint64_t kSilentDenialCallbacks = 30;

bool belongsToProcessTree(pid_t pid, pid_t rootPid)
{
    if (pid <= 0 || rootPid <= 0) {
        return false;
    }
    if (pid == rootPid) {
        return true;
    }
    pid_t cur = pid;
    for (int depth = 0; depth < 12 && cur > 1; ++depth) {
        proc_bsdinfo info{};
        const int got = proc_pidinfo(cur, PROC_PIDTBSDINFO, 0, &info, static_cast<int>(sizeof(info)));
        if (got != static_cast<int>(sizeof(info))) {
            return false;
        }
        const auto parent = static_cast<pid_t>(info.pbi_ppid);
        const auto pgid = static_cast<pid_t>(info.pbi_pgid);
        if (parent == rootPid || pgid == rootPid) {
            return true;
        }
        if (parent == cur || parent <= 1) {
            return false;
        }
        cur = parent;
    }
    return false;
}

std::vector<AudioObjectID> findProcessAudioObjects(pid_t rootPid)
{
    std::vector<AudioObjectID> matched;
    if (rootPid <= 0) {
        return matched;
    }
    if (@available(macOS 14.2, *)) {
        AudioObjectPropertyAddress listAddr = {
            kAudioHardwarePropertyProcessObjectList,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        UInt32 dataSize = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &listAddr, 0, nullptr, &dataSize) != noErr ||
            dataSize < sizeof(AudioObjectID)) {
            return matched;
        }
        const std::size_t count = dataSize / sizeof(AudioObjectID);
        std::vector<AudioObjectID> objects(count, kAudioObjectUnknown);
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &listAddr, 0, nullptr, &dataSize, objects.data()) !=
            noErr) {
            return matched;
        }
        AudioObjectPropertyAddress pidAddr = {
            kAudioProcessPropertyPID,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        for (const AudioObjectID obj : objects) {
            pid_t pid = 0;
            UInt32 pidSize = sizeof(pid);
            if (AudioObjectGetPropertyData(obj, &pidAddr, 0, nullptr, &pidSize, &pid) == noErr &&
                belongsToProcessTree(pid, rootPid)) {
                matched.push_back(obj);
            }
        }
        std::ranges::sort(matched);
    }
    return matched;
}

}  // namespace

struct ProcessAudioTap::Impl {
    QPointer<ProcessAudioTap> owner;
    ProcessAudioRing ring;
    std::atomic<bool> active{false};
    std::atomic<bool> ioRunning{false};
    std::atomic<PermissionStatus> status{PermissionStatus::Unknown};
    pid_t targetPid = 0;

    AudioObjectID tapId = kAudioObjectUnknown;
    AudioObjectID aggregateId = kAudioObjectUnknown;
    AudioDeviceIOProcID ioProcId = nullptr;
    std::vector<AudioObjectID> tappedProcesses;
    bool listenerInstalled = false;
    QElapsedTimer silentAudibleTimer;

    explicit Impl(ProcessAudioTap* tap)
        : owner(tap)
    {
    }

    static OSStatus ioProc(AudioObjectID /*device*/, const AudioTimeStamp* /*now*/, const AudioBufferList* inputData,
                           const AudioTimeStamp* /*inputTime*/, AudioBufferList* /*outputData*/,
                           const AudioTimeStamp* /*outputTime*/, void* clientData)
    {
        auto* self = static_cast<Impl*>(clientData);
        if (inputData == nullptr || !self->active.load(std::memory_order_acquire)) {
            return noErr;
        }
        if (inputData->mNumberBuffers == 0) {
            return noErr;
        }
        const AudioBuffer& first = inputData->mBuffers[0];
        if (first.mData == nullptr || first.mDataByteSize < sizeof(float)) {
            return noErr;
        }
        const std::size_t channels = std::max<std::size_t>(1, first.mNumberChannels);
        const std::size_t frames = first.mDataByteSize / (sizeof(float) * channels);
        if (frames == 0) {
            return noErr;
        }
        if (inputData->mNumberBuffers == 1) {
            self->ring.pushInterleaved(static_cast<const float*>(first.mData), frames, channels);
        } else {
            // Non-interleaved multi-buffer: downmix across buffers into small stack chunks.
            std::array<float, 1024> mono{};
            const float invBuffers = 1.0F / static_cast<float>(inputData->mNumberBuffers);
            std::size_t done = 0;
            while (done < frames) {
                const std::size_t chunk = std::min(frames - done, mono.size());
                mono.fill(0.0F);
                for (UInt32 b = 0; b < inputData->mNumberBuffers; ++b) {
                    const AudioBuffer& buf = inputData->mBuffers[b];
                    if (buf.mData == nullptr || buf.mDataByteSize < (done + chunk) * sizeof(float)) {
                        continue;
                    }
                    const auto* src = static_cast<const float*>(buf.mData) + done;
                    for (std::size_t i = 0; i < chunk; ++i) {
                        mono[i] += src[i] * invBuffers;
                    }
                }
                self->ring.pushMono(std::span<const float>(mono.data(), chunk));
                done += chunk;
            }
        }
        return noErr;
    }

    static OSStatus onProcessListChanged(AudioObjectID /*object*/, UInt32 /*numAddresses*/,
                                         const AudioObjectPropertyAddress* /*addresses*/, void* clientData)
    {
        auto* self = static_cast<Impl*>(clientData);
        QPointer<ProcessAudioTap> target = self->owner;
        if (target.isNull()) {
            return noErr;
        }
        handoff::post(target.data(), [target] {
            if (!target.isNull() && target->m_impl->active.load(std::memory_order_acquire)) {
                target->m_impl->reconcileTap();
            }
        });
        return noErr;
    }

    void teardownTap()
    {
        ioRunning.store(false, std::memory_order_release);
        silentAudibleTimer.invalidate();
        if (aggregateId != kAudioObjectUnknown && ioProcId != nullptr) {
            (void)AudioDeviceStop(aggregateId, ioProcId);
            (void)AudioDeviceDestroyIOProcID(aggregateId, ioProcId);
            ioProcId = nullptr;
        }
        if (aggregateId != kAudioObjectUnknown) {
            (void)AudioHardwareDestroyAggregateDevice(aggregateId);
            aggregateId = kAudioObjectUnknown;
        }
        if (tapId != kAudioObjectUnknown) {
            if (@available(macOS 14.2, *)) {
                (void)AudioHardwareDestroyProcessTap(tapId);
            }
            tapId = kAudioObjectUnknown;
        }
        tappedProcesses.clear();
    }

    void removeListener()
    {
        if (!listenerInstalled) {
            return;
        }
        if (@available(macOS 14.2, *)) {
            AudioObjectPropertyAddress listAddr = {
                kAudioHardwarePropertyProcessObjectList,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            (void)AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &listAddr, &Impl::onProcessListChanged,
                                                    this);
        }
        listenerInstalled = false;
    }

    void markDenied()
    {
        teardownTap();
        removeListener();
        active.store(false, std::memory_order_release);
        status.store(PermissionStatus::Denied, std::memory_order_release);
        if (!owner.isNull()) {
            Q_EMIT owner->permissionStatusChanged();
            Q_EMIT owner->permissionDenied();
        }
    }

    void reconcileTap()
    {
        if (!active.load(std::memory_order_acquire) || targetPid <= 0) {
            return;
        }
        if (status.load(std::memory_order_acquire) == PermissionStatus::Denied) {
            return;
        }
        if (@available(macOS 14.2, *)) {
            const std::vector<AudioObjectID> matched = findProcessAudioObjects(targetPid);
            if (matched.empty()) {
                if (tapId != kAudioObjectUnknown) {
                    teardownTap();
                }
                return;
            }
            if (matched == tappedProcesses && ioRunning.load(std::memory_order_acquire)) {
                return;
            }
            teardownTap();
            @autoreleasepool {
                NSMutableArray<NSNumber*>* procArray = [NSMutableArray arrayWithCapacity:matched.size()];
                for (const AudioObjectID obj : matched) {
                    [procArray addObject:@(obj)];
                }
                CATapDescription* desc = [[CATapDescription alloc] initMonoMixdownOfProcesses:procArray];
                if (desc == nil) {
                    status.store(PermissionStatus::Unsupported, std::memory_order_release);
                    return;
                }
                NSUUID* tapUuid = [NSUUID UUID];
                desc.name = @"Noctara Visualizer Tap";
                desc.UUID = tapUuid;
                desc.privateTap = YES;
                desc.muteBehavior = CATapUnmuted;

                AudioObjectID createdTap = kAudioObjectUnknown;
                const OSStatus tapStatus = AudioHardwareCreateProcessTap(desc, &createdTap);
                if (tapStatus != noErr || createdTap == kAudioObjectUnknown) {
                    qCWarning(lcDrm) << "macOS CoreAudio process tap denied/failed:" << static_cast<int>(tapStatus);
                    markDenied();
                    return;
                }
                tapId = createdTap;

                NSString* tapUid = [tapUuid UUIDString];
                NSDictionary* subTap = @{
                    @(kAudioSubTapUIDKey) : tapUid,
                    @(kAudioSubTapDriftCompensationKey) : @YES,
                };
                NSDictionary* aggDesc = @{
                    @(kAudioAggregateDeviceNameKey) : @"Noctara Visualizer Aggregate",
                    @(kAudioAggregateDeviceUIDKey) : [[NSUUID UUID] UUIDString],
                    @(kAudioAggregateDeviceTapListKey) : @[ subTap ],
                    @(kAudioAggregateDeviceIsPrivateKey) : @YES,
                    @(kAudioAggregateDeviceIsStackedKey) : @NO,
                };
                AudioObjectID createdAgg = kAudioObjectUnknown;
                const OSStatus aggStatus =
                    AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)aggDesc, &createdAgg);
                if (aggStatus != noErr || createdAgg == kAudioObjectUnknown) {
                    qCWarning(lcDrm) << "macOS aggregate device creation failed:" << static_cast<int>(aggStatus);
                    markDenied();
                    return;
                }
                aggregateId = createdAgg;

                Float64 nominalRate = kDefaultSampleRate;
                UInt32 rateSize = sizeof(nominalRate);
                AudioObjectPropertyAddress rateAddr = {
                    kAudioDevicePropertyNominalSampleRate,
                    kAudioObjectPropertyScopeGlobal,
                    kAudioObjectPropertyElementMain,
                };
                if (AudioObjectGetPropertyData(aggregateId, &rateAddr, 0, nullptr, &rateSize, &nominalRate) == noErr &&
                    nominalRate >= 8000.0 && nominalRate <= 384000.0) {
                    ring.reset(static_cast<int>(std::llround(nominalRate)));
                } else {
                    ring.reset(kDefaultSampleRate);
                }

                const OSStatus ioCreate = AudioDeviceCreateIOProcID(aggregateId, &Impl::ioProc, this, &ioProcId);
                if (ioCreate != noErr || ioProcId == nullptr) {
                    qCWarning(lcDrm) << "macOS CoreAudio IOProc creation failed:" << static_cast<int>(ioCreate);
                    markDenied();
                    return;
                }
                const OSStatus ioStart = AudioDeviceStart(aggregateId, ioProcId);
                if (ioStart != noErr) {
                    qCWarning(lcDrm) << "macOS CoreAudio IOProc start failed:" << static_cast<int>(ioStart);
                    markDenied();
                    return;
                }
                tappedProcesses = matched;
                ioRunning.store(true, std::memory_order_release);
                silentAudibleTimer.invalidate();
                qCDebug(lcDrm) << "macOS CoreAudio process tap started for" << matched.size() << "helper process(es)";
            }
        } else {
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
            active.store(false, std::memory_order_release);
        }
    }

    void start(qint64 pid)
    {
        stop();
        if (pid <= 0) {
            return;
        }
        if (status.load(std::memory_order_acquire) == PermissionStatus::Denied) {
            return;
        }
        if (@available(macOS 14.2, *)) {
            targetPid = static_cast<pid_t>(pid);
            active.store(true, std::memory_order_release);
            AudioObjectPropertyAddress listAddr = {
                kAudioHardwarePropertyProcessObjectList,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &listAddr, &Impl::onProcessListChanged,
                                               this) == noErr) {
                listenerInstalled = true;
            }
            reconcileTap();
        } else {
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
        }
    }

    void stop()
    {
        active.store(false, std::memory_order_release);
        targetPid = 0;
        removeListener();
        teardownTap();
        ring.reset(kDefaultSampleRate);
    }
};

ProcessAudioTap::ProcessAudioTap(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>(this))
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
    if (m_impl->active.load(std::memory_order_acquire) && m_impl->targetPid == static_cast<pid_t>(rootPid)) {
        m_impl->reconcileTap();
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

void ProcessAudioTap::reportPlaybackAudible(bool audible)
{
    if (!m_impl->active.load(std::memory_order_acquire) || !m_impl->ioRunning.load(std::memory_order_acquire)) {
        m_impl->silentAudibleTimer.invalidate();
        return;
    }
    if (m_impl->ring.hasSignal()) {
        if (m_impl->status.load(std::memory_order_acquire) != PermissionStatus::Granted) {
            m_impl->status.store(PermissionStatus::Granted, std::memory_order_release);
            Q_EMIT permissionStatusChanged();
        }
        m_impl->silentAudibleTimer.invalidate();
        return;
    }
    if (!audible) {
        m_impl->silentAudibleTimer.invalidate();
        return;
    }
    if (m_impl->status.load(std::memory_order_acquire) == PermissionStatus::Granted) {
        return;
    }
    if (!m_impl->silentAudibleTimer.isValid()) {
        m_impl->silentAudibleTimer.start();
        return;
    }
    if (m_impl->ring.callbacks() >= kSilentDenialCallbacks && m_impl->silentAudibleTimer.elapsed() >= kSilentDenialMs) {
        qCWarning(lcDrm) << "macOS CoreAudio process tap returned sustained silence during audible playback; "
                            "treating system audio recording permission as denied";
        m_impl->markDenied();
    }
}

void ProcessAudioTap::clearDeniedState()
{
    if (m_impl->status.load(std::memory_order_acquire) == PermissionStatus::Denied) {
        m_impl->status.store(PermissionStatus::Unknown, std::memory_order_release);
        Q_EMIT permissionStatusChanged();
    }
}

std::size_t ProcessAudioTap::copySamples(std::span<float> out, int* sampleRate) const noexcept
{
    if (!m_impl->active.load(std::memory_order_acquire) || !m_impl->ioRunning.load(std::memory_order_acquire)) {
        return 0;
    }
    return m_impl->ring.copyLatest(out, sampleRate);
}

bool ProcessAudioTap::supportsPermissionSettings() noexcept
{
    return true;
}

void ProcessAudioTap::openSystemPermissionSettings()
{
    @autoreleasepool {
        NSURL* url =
            [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"];
        if (url != nil) {
            [[NSWorkspace sharedWorkspace] openURL:url];
        }
    }
}

}  // namespace noctara::drm
