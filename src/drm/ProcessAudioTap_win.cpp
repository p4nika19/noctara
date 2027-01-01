#include "core/Log.hpp"
#include "drm/ProcessAudioTap.hpp"

// clang-format off
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propidl.h>
#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#endif
// clang-format on

#include <array>
#include <atomic>
#include <cstdint>
#include <thread>

namespace noctara::drm {

namespace {

#ifndef VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK
constexpr const wchar_t* kProcessLoopbackDevice = L"VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK";
#else
constexpr const wchar_t* kProcessLoopbackDevice = VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK;
#endif

#if !__has_include(<audioclientactivationparams.h>)
enum AUDIOCLIENT_ACTIVATION_TYPE : std::uint32_t {
    AUDIOCLIENT_ACTIVATION_TYPE_DEFAULT = 0,
    AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1,
};

enum PROCESS_LOOPBACK_MODE : std::uint32_t {
    PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE = 0,
    PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1,
};

struct AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS {
    DWORD TargetProcessId;
    PROCESS_LOOPBACK_MODE ProcessLoopbackMode;
};

struct AUDIOCLIENT_ACTIVATION_PARAMS {
    AUDIOCLIENT_ACTIVATION_TYPE ActivationType;
    union {
        AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS ProcessLoopbackParams;
    };
};
#endif

// Standard COM IIDs declared explicitly so MSYS2/mingw-w64 clang builds never depend on MSVC __uuidof extensions.
constexpr GUID kIidAudioClient = {
    0x1cb9ad4cU, 0xdbfaU, 0x4c32U, {0xb1U, 0x78U, 0xc2U, 0xf5U, 0x68U, 0xa7U, 0x03U, 0xb2U}};
constexpr GUID kIidAudioCaptureClient = {
    0xc8adbd64U, 0xe71eU, 0x48a0U, {0xa4U, 0xdeU, 0x18U, 0x5cU, 0x39U, 0x5cU, 0xd3U, 0x17U}};
constexpr GUID kIidActivateAudioInterfaceCompletionHandler = {
    0x41d949abU, 0x9862U, 0x444aU, {0x80U, 0xf6U, 0xc2U, 0x61U, 0x33U, 0x4dU, 0xa5U, 0xebU}};
constexpr GUID kIidAgileObject = {
    0x94ea2b94U, 0xe9ccU, 0x49e0U, {0xc0U, 0xffU, 0xeeU, 0x64U, 0xcaU, 0x8fU, 0x5bU, 0x90U}};
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
constexpr DWORD kStreamFlagAutoConvertPcm = 0x80000000U;
#else
constexpr DWORD kStreamFlagAutoConvertPcm = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
constexpr DWORD kStreamFlagSrcDefaultQuality = 0x08000000U;
#else
constexpr DWORD kStreamFlagSrcDefaultQuality = AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
#endif
constexpr int kCaptureSampleRate = 48000;

class ActivationHandler final : public IActivateAudioInterfaceCompletionHandler {
public:
    explicit ActivationHandler(HANDLE doneEvent)
        : m_done(doneEvent)
    {
    }

    ActivationHandler(const ActivationHandler&) = delete;
    ActivationHandler& operator=(const ActivationHandler&) = delete;
    ActivationHandler(ActivationHandler&&) = delete;
    ActivationHandler& operator=(ActivationHandler&&) = delete;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (ppvObject == nullptr) {
            return E_POINTER;
        }
        if (::IsEqualIID(riid, IID_IUnknown) || ::IsEqualIID(riid, kIidActivateAudioInterfaceCompletionHandler) ||
            ::IsEqualIID(riid, kIidAgileObject)) {
            *ppvObject = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return static_cast<ULONG>(m_refs.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG remaining = static_cast<ULONG>(m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (remaining == 0) {
            delete this;  // NOLINT(cppcoreguidelines-owning-memory): COM refcount self-delete
        }
        return remaining;
    }

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override
    {
        HRESULT activateHr = E_FAIL;
        IUnknown* raw = nullptr;
        if (operation != nullptr && SUCCEEDED(operation->GetActivateResult(&activateHr, &raw)) &&
            SUCCEEDED(activateHr) && raw != nullptr) {
            IAudioClient* client = nullptr;
            if (SUCCEEDED(raw->QueryInterface(kIidAudioClient, reinterpret_cast<void**>(&client)))) {
                m_client = client;
                m_result = S_OK;
            } else {
                m_result = E_NOINTERFACE;
            }
            raw->Release();
        } else {
            m_result = FAILED(activateHr) ? activateHr : E_FAIL;
        }
        if (m_done != nullptr) {
            ::SetEvent(m_done);
        }
        return S_OK;
    }

    [[nodiscard]] HRESULT result() const noexcept { return m_result; }
    [[nodiscard]] IAudioClient* takeClient() noexcept
    {
        IAudioClient* out = m_client;
        m_client = nullptr;
        return out;
    }

private:
    ~ActivationHandler()
    {
        if (m_client != nullptr) {
            m_client->Release();
            m_client = nullptr;
        }
    }

    std::atomic<LONG> m_refs{1};
    HANDLE m_done = nullptr;
    HRESULT m_result = E_FAIL;
    IAudioClient* m_client = nullptr;
};

}  // namespace

struct ProcessAudioTap::Impl {
    ProcessAudioRing ring;
    std::atomic<bool> active{false};
    std::atomic<PermissionStatus> status{PermissionStatus::NotRequired};
    qint64 targetPid = 0;
    HANDLE stopEvent = nullptr;
    std::jthread worker;

    void start(qint64 pid)
    {
        stop();
        if (pid <= 0) {
            return;
        }
        targetPid = pid;
        ring.reset(kCaptureSampleRate);
        stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stopEvent == nullptr) {
            return;
        }
        active.store(true, std::memory_order_release);
        worker = std::jthread([this, pid](const std::stop_token& stopToken) { run(pid, stopToken); });
    }

    void stop()
    {
        active.store(false, std::memory_order_release);
        targetPid = 0;
        if (worker.joinable()) {
            worker.request_stop();
            if (stopEvent != nullptr) {
                ::SetEvent(stopEvent);
            }
            worker.join();
        }
        if (stopEvent != nullptr) {
            ::CloseHandle(stopEvent);
            stopEvent = nullptr;
        }
        ring.reset(kCaptureSampleRate);
    }

    void run(qint64 pid, const std::stop_token& stopToken)
    {
        const HRESULT comHr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comInit = SUCCEEDED(comHr);

        HANDLE activateEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE sampleEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        IAudioClient* client = nullptr;
        IAudioCaptureClient* capture = nullptr;

        const auto cleanup = [&] {
            if (capture != nullptr) {
                capture->Release();
                capture = nullptr;
            }
            if (client != nullptr) {
                (void)client->Stop();
                client->Release();
                client = nullptr;
            }
            if (sampleEvent != nullptr) {
                ::CloseHandle(sampleEvent);
                sampleEvent = nullptr;
            }
            if (activateEvent != nullptr) {
                ::CloseHandle(activateEvent);
                activateEvent = nullptr;
            }
            if (comInit) {
                ::CoUninitialize();
            }
        };

        if (activateEvent == nullptr || sampleEvent == nullptr) {
            cleanup();
            return;
        }

        AUDIOCLIENT_ACTIVATION_PARAMS params{};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.TargetProcessId = static_cast<DWORD>(pid);
        params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT activateParams{};
        activateParams.vt = VT_BLOB;
        activateParams.blob.cbSize = static_cast<ULONG>(sizeof(params));
        activateParams.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): COM object managed by AddRef/Release
        auto* handler = new ActivationHandler(activateEvent);
        IActivateAudioInterfaceAsyncOperation* operation = nullptr;
        const HRESULT hr = ::ActivateAudioInterfaceAsync(kProcessLoopbackDevice, kIidAudioClient, &activateParams,
                                                         handler, &operation);
        if (FAILED(hr)) {
            qCDebug(lcDrm) << "WASAPI process loopback unavailable:" << Qt::hex << static_cast<unsigned long>(hr);
            handler->Release();
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
            active.store(false, std::memory_order_release);
            cleanup();
            return;
        }

        const std::array<HANDLE, 2> waitHandles{activateEvent, stopEvent};
        const DWORD waited = ::WaitForMultipleObjects(2, waitHandles.data(), FALSE, 3000);
        if (operation != nullptr) {
            operation->Release();
            operation = nullptr;
        }
        if (waited != static_cast<DWORD>(WAIT_OBJECT_0) || stopToken.stop_requested() || FAILED(handler->result())) {
            if (waited == static_cast<DWORD>(WAIT_OBJECT_0) && FAILED(handler->result())) {
                status.store(PermissionStatus::Unsupported, std::memory_order_release);
            }
            handler->Release();
            active.store(false, std::memory_order_release);
            cleanup();
            return;
        }
        client = handler->takeClient();
        handler->Release();
        if (client == nullptr) {
            active.store(false, std::memory_order_release);
            cleanup();
            return;
        }

        // Request 48 kHz mono float32; fall back to stereo if the audio engine prefers 2 channels.
        WORD channels = 1;
        WAVEFORMATEX format{};
        const auto initWithChannels = [&](WORD ch) -> HRESULT {
            format = WAVEFORMATEX{};
            format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            format.nChannels = ch;
            format.nSamplesPerSec = static_cast<DWORD>(kCaptureSampleRate);
            format.wBitsPerSample = 32;
            format.nBlockAlign = static_cast<WORD>(ch * 4U);
            format.nAvgBytesPerSec = format.nSamplesPerSec * static_cast<DWORD>(format.nBlockAlign);
            constexpr DWORD kFlags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                     kStreamFlagAutoConvertPcm | kStreamFlagSrcDefaultQuality;
            return client->Initialize(AUDCLNT_SHAREMODE_SHARED, kFlags, 200'000, 0, &format, nullptr);
        };
        HRESULT initHr = initWithChannels(1);
        if (FAILED(initHr)) {
            channels = 2;
            initHr = initWithChannels(2);
        }
        if (FAILED(initHr) || FAILED(client->SetEventHandle(sampleEvent)) ||
            FAILED(client->GetService(kIidAudioCaptureClient, reinterpret_cast<void**>(&capture))) ||
            FAILED(client->Start())) {
            qCDebug(lcDrm) << "WASAPI process loopback init failed:" << Qt::hex << static_cast<unsigned long>(initHr);
            status.store(PermissionStatus::Unsupported, std::memory_order_release);
            active.store(false, std::memory_order_release);
            cleanup();
            return;
        }

        ring.reset(kCaptureSampleRate);
        const std::array<HANDLE, 2> loopHandles{sampleEvent, stopEvent};
        while (!stopToken.stop_requested() && active.load(std::memory_order_acquire)) {
            const DWORD res = ::WaitForMultipleObjects(2, loopHandles.data(), FALSE, INFINITE);
            if (res == static_cast<DWORD>(WAIT_OBJECT_0 + 1) || stopToken.stop_requested()) {
                break;
            }
            UINT32 packetFrames = 0;
            while (SUCCEEDED(capture->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                    break;
                }
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                    ring.pushZeros(frames);
                } else {
                    ring.pushInterleaved(reinterpret_cast<const float*>(data), frames, channels);
                }
                (void)capture->ReleaseBuffer(frames);
            }
        }

        cleanup();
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
