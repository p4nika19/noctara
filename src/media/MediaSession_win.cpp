#include "media/MediaSession_win.hpp"

#include "core/Handoff.hpp"
#include "media/CoverFiles.hpp"
#include "media/PlaybackController.hpp"

#include <QGuiApplication>
#include <QPointer>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
// clang-format off
#include <windows.h>
#include <objbase.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>
// clang-format on

namespace noctara::media {

namespace {

// Official frozen WinRT ABI GUIDs & minimal vtable definitions for SystemMediaTransportControls
// (avoids MinGW-w64 IDL header version discrepancies while matching the exact Windows 10/11 ABI).
constexpr GUID kIidSmtcInterop = {0xddb0472d, 0xc911, 0x4a1f, {0x86, 0xd9, 0xdc, 0x3d, 0x71, 0xa9, 0x5f, 0x5a}};
constexpr GUID kIidSmtc = {0x99fa3ff4, 0x1742, 0x42a6, {0x90, 0x2e, 0x08, 0x7d, 0x41, 0xf9, 0x65, 0xec}};
constexpr GUID kIidButtonPressedHandler = {
    0x0557e996, 0x7b23, 0x5bae, {0xaa, 0x81, 0xea, 0x0d, 0x67, 0x11, 0x43, 0xa4}};

struct EventToken {
    std::int64_t value = 0;
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnon-virtual-dtor"

struct IMusicDisplayPropertiesAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Title(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Title(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AlbumArtist(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AlbumArtist(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Artist(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Artist(HSTRING value) = 0;
};

struct IDisplayUpdaterAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Type(int* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Type(int value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AppMediaId(HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AppMediaId(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Thumbnail(IUnknown** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Thumbnail(IUnknown* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_MusicProperties(IMusicDisplayPropertiesAbi** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_VideoProperties(IUnknown** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ImageProperties(IUnknown** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CopyFromFileAsync(int type, IUnknown* source, IUnknown** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearAll() = 0;
    virtual HRESULT STDMETHODCALLTYPE Update() = 0;
};

struct IButtonPressedArgsAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Button(int* value) = 0;
};

struct ISmtcAbi;

struct IButtonPressedHandlerAbi : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(ISmtcAbi* sender, IButtonPressedArgsAbi* args) = 0;
};

struct ISmtcAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_PlaybackStatus(int* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_PlaybackStatus(int value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DisplayUpdater(IDisplayUpdaterAbi** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SoundLevel(int* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsPlayEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsPlayEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsStopEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsStopEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsPauseEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsPauseEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsRecordEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsRecordEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsFastForwardEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsFastForwardEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsRewindEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsRewindEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsPreviousEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsPreviousEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsNextEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsNextEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsChannelUpEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsChannelUpEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsChannelDownEnabled(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsChannelDownEnabled(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ButtonPressed(IButtonPressedHandlerAbi* handler, EventToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ButtonPressed(EventToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_PropertyChanged(IUnknown* handler, EventToken* token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_PropertyChanged(EventToken token) = 0;
};

struct ISmtcInteropAbi : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetForWindow(HWND appWindow, REFIID riid, void** mediaTransportControl) = 0;
};

constexpr int kMediaTypeMusic = 1;
constexpr int kStatusClosed = 0;
constexpr int kStatusStopped = 2;
constexpr int kStatusPlaying = 3;
constexpr int kStatusPaused = 4;

constexpr int kButtonPlay = 0;
constexpr int kButtonPause = 1;
constexpr int kButtonStop = 2;
constexpr int kButtonNext = 6;
constexpr int kButtonPrevious = 7;

class HStringGuard {
public:
    explicit HStringGuard(const QString& text)
    {
        const std::wstring wide = text.toStdWString();
        (void)::WindowsCreateString(wide.c_str(), static_cast<UINT32>(wide.size()), &m_handle);
    }
    ~HStringGuard()
    {
        if (m_handle != nullptr) {
            (void)::WindowsDeleteString(m_handle);
        }
    }
    HStringGuard(const HStringGuard&) = delete;
    HStringGuard& operator=(const HStringGuard&) = delete;
    HStringGuard(HStringGuard&&) = delete;
    HStringGuard& operator=(HStringGuard&&) = delete;

    [[nodiscard]] HSTRING get() const noexcept { return m_handle; }

private:
    HSTRING m_handle = nullptr;
};

struct PlayerTarget {
    std::mutex mutex;
    PlaybackController* player = nullptr;
    QPointer<PlaybackController> guard;
};

class ButtonHandler final : public IButtonPressedHandlerAbi {
public:
    explicit ButtonHandler(std::shared_ptr<PlayerTarget> target)
        : m_target(std::move(target))
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (::IsEqualIID(riid, IID_IUnknown) || ::IsEqualIID(riid, kIidButtonPressedHandler)) {
            *ppv = static_cast<IButtonPressedHandlerAbi*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = --m_refs;
        if (remaining == 0) {
            delete this;  // NOLINT(cppcoreguidelines-owning-memory): COM refcount self-delete
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE Invoke(ISmtcAbi* /*sender*/, IButtonPressedArgsAbi* args) override
    {
        if (args == nullptr) {
            return S_OK;
        }
        int button = -1;
        if (FAILED(args->get_Button(&button))) {
            return S_OK;
        }
        if (!m_target) {
            return S_OK;
        }
        const std::scoped_lock lock(m_target->mutex);
        PlaybackController* rawPlayer = m_target->player;
        if (rawPlayer == nullptr) {
            return S_OK;
        }
        const QPointer<PlaybackController> player = m_target->guard;
        handoff::post(rawPlayer, [player, button] {
            if (player.isNull()) {
                return;
            }
            switch (button) {
            case kButtonPlay: player->play(); break;
            case kButtonPause: player->pause(); break;
            case kButtonStop: player->stop(); break;
            case kButtonNext: player->next(); break;
            case kButtonPrevious: player->previous(); break;
            default: break;
            }
        });
        return S_OK;
    }

private:
    std::atomic<ULONG> m_refs{1};
    std::shared_ptr<PlayerTarget> m_target;
};

#pragma clang diagnostic pop

constexpr boolean kWinTrue = 1;
constexpr boolean kWinFalse = 0;

}  // namespace

struct WinMediaSession::Impl {
    HWND hwnd = nullptr;
    ISmtcAbi* smtc = nullptr;
    IDisplayUpdaterAbi* updater = nullptr;
    ButtonHandler* handler = nullptr;
    std::shared_ptr<PlayerTarget> target;
    EventToken buttonToken{};
    bool roInitialized = false;

    void teardown()
    {
        if (target) {
            const std::scoped_lock lock(target->mutex);
            target->player = nullptr;
        }
        if (smtc != nullptr) {
            if (buttonToken.value != 0) {
                (void)smtc->remove_ButtonPressed(buttonToken);
                buttonToken.value = 0;
            }
            (void)smtc->put_IsEnabled(kWinFalse);
            (void)smtc->put_PlaybackStatus(kStatusClosed);
            smtc->Release();
            smtc = nullptr;
        }
        if (updater != nullptr) {
            updater->Release();
            updater = nullptr;
        }
        if (handler != nullptr) {
            handler->Release();
            handler = nullptr;
        }
        target.reset();
        if (hwnd != nullptr) {
            ::DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        if (roInitialized) {
            ::RoUninitialize();
            roInitialized = false;
        }
    }

    bool init(PlaybackController* player)
    {
        if (smtc != nullptr) {
            return true;
        }
        if (QGuiApplication::platformName() == u"offscreen") {
            return false;
        }
        const HRESULT roHr = ::RoInitialize(RO_INIT_SINGLETHREADED);
        roInitialized = SUCCEEDED(roHr);

        // Hidden top-level helper window: SMTC requires a valid top-level HWND owned by this process.
        hwnd = ::CreateWindowExW(0, L"STATIC", L"Noctara", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr,
                                 ::GetModuleHandleW(nullptr), nullptr);
        if (hwnd == nullptr) {
            teardown();
            return false;
        }

        const HStringGuard className(QStringLiteral("Windows.Media.SystemMediaTransportControls"));
        ISmtcInteropAbi* interop = nullptr;
        if (FAILED(::RoGetActivationFactory(className.get(), kIidSmtcInterop, reinterpret_cast<void**>(&interop))) ||
            interop == nullptr) {
            teardown();
            return false;
        }
        const HRESULT hr = interop->GetForWindow(hwnd, kIidSmtc, reinterpret_cast<void**>(&smtc));
        interop->Release();
        if (FAILED(hr) || smtc == nullptr) {
            teardown();
            return false;
        }
        (void)smtc->get_DisplayUpdater(&updater);
        target = std::make_shared<PlayerTarget>();
        target->player = player;
        target->guard = player;
        handler = new ButtonHandler(target);  // NOLINT(cppcoreguidelines-owning-memory): COM refcounted
        (void)smtc->add_ButtonPressed(handler, &buttonToken);
        return true;
    }
};

WinMediaSession::WinMediaSession(PlaybackController& player, CoverFiles* covers, QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
    , m_player(player)
    , m_covers(covers)
{
    connect(&m_player, &PlaybackController::trackChanged, this, &WinMediaSession::syncTrack);
    connect(&m_player, &PlaybackController::durationChanged, this, &WinMediaSession::syncNowPlaying);
    connect(&m_player, &PlaybackController::stateChanged, this, &WinMediaSession::syncPlaybackState);
    connect(&m_player, &PlaybackController::queueChanged, this, &WinMediaSession::syncPlaybackState);
    connect(&m_player, &QObject::destroyed, this, [this] {
        if (m_impl) {
            m_impl->teardown();
        }
    });
}

WinMediaSession::~WinMediaSession()
{
    setEnabled(false);
    if (m_impl) {
        m_impl->teardown();
    }
}

void WinMediaSession::setEnabled(bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    if (enabled) {
        if (m_impl->init(&m_player)) {
            syncAll();
        }
    } else if (m_impl && m_impl->smtc != nullptr) {
        (void)m_impl->smtc->put_IsEnabled(kWinFalse);
        (void)m_impl->smtc->put_PlaybackStatus(kStatusClosed);
        if (m_impl->updater != nullptr) {
            (void)m_impl->updater->ClearAll();
            (void)m_impl->updater->Update();
        }
    }
}

void WinMediaSession::syncAll()
{
    syncTrack();
    syncPlaybackState();
}

void WinMediaSession::syncTrack()
{
    if (!m_enabled || !m_impl || m_impl->smtc == nullptr) {
        return;
    }
    const QString trackId = m_player.trackId();
    if (trackId != m_artFor) {
        m_artFor = trackId;
        m_artFile.clear();
        if (m_covers != nullptr && !m_player.artworkUrl().isEmpty()) {
            const QPointer<WinMediaSession> self(this);
            m_covers->request(m_player.artworkUrl(), [self, trackId](const QString& path) {
                if (!self.isNull() && self->m_enabled && self->m_artFor == trackId) {
                    self->m_artFile = path;
                    self->syncNowPlaying();
                }
            });
        }
    }
    syncNowPlaying();
}

void WinMediaSession::syncPlaybackState()
{
    if (!m_enabled || !m_impl || m_impl->smtc == nullptr) {
        return;
    }
    const bool hasTrack = m_player.hasTrack();
    (void)m_impl->smtc->put_IsEnabled(hasTrack ? kWinTrue : kWinFalse);
    (void)m_impl->smtc->put_IsPlayEnabled(hasTrack ? kWinTrue : kWinFalse);
    (void)m_impl->smtc->put_IsPauseEnabled(hasTrack ? kWinTrue : kWinFalse);
    (void)m_impl->smtc->put_IsStopEnabled(hasTrack ? kWinTrue : kWinFalse);
    (void)m_impl->smtc->put_IsNextEnabled(m_player.canGoNext() ? kWinTrue : kWinFalse);
    (void)m_impl->smtc->put_IsPreviousEnabled(m_player.canGoPrevious() ? kWinTrue : kWinFalse);
    (void)m_impl->smtc->put_PlaybackStatus(!hasTrack            ? kStatusStopped
                                           : m_player.playing() ? kStatusPlaying
                                                                : kStatusPaused);
    syncNowPlaying();
}

void WinMediaSession::syncNowPlaying()
{
    if (!m_enabled || !m_impl || m_impl->smtc == nullptr || m_impl->updater == nullptr) {
        return;
    }
    if (!m_player.hasTrack()) {
        (void)m_impl->updater->ClearAll();
        (void)m_impl->updater->Update();
        return;
    }
    (void)m_impl->updater->put_Type(kMediaTypeMusic);
    IMusicDisplayPropertiesAbi* props = nullptr;
    if (SUCCEEDED(m_impl->updater->get_MusicProperties(&props)) && props != nullptr) {
        const HStringGuard title(m_player.title());
        const HStringGuard artist(m_player.artist());
        const HStringGuard albumArtist(m_player.context());
        (void)props->put_Title(title.get());
        (void)props->put_Artist(artist.get());
        (void)props->put_AlbumArtist(albumArtist.get());
        props->Release();
    }
    (void)m_impl->updater->Update();
}

}  // namespace noctara::media
