#include "core/Handoff.hpp"
#include "net/NetworkMonitor.hpp"

#include <QPointer>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <mutex>

// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <netlistmgr.h>
#include <objbase.h>
// clang-format on

namespace noctara::net {

namespace {

struct NetSnapshot {
    Connectivity connectivity = Connectivity::Unknown;
    bool metered = false;
};

NetSnapshot probeNetwork()
{
    NetSnapshot out;
    const HRESULT initHr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(initHr);
    INetworkListManager* nlm = nullptr;
    const HRESULT hr = ::CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_INetworkListManager,
                                          reinterpret_cast<void**>(&nlm));
    if (SUCCEEDED(hr) && nlm != nullptr) {
        NLM_CONNECTIVITY conn = NLM_CONNECTIVITY_DISCONNECTED;
        if (SUCCEEDED(nlm->GetConnectivity(&conn))) {
            const bool internet = (conn & (NLM_CONNECTIVITY_IPV4_INTERNET | NLM_CONNECTIVITY_IPV6_INTERNET)) != 0;
            const bool local = (conn & (NLM_CONNECTIVITY_IPV4_LOCALNETWORK | NLM_CONNECTIVITY_IPV6_LOCALNETWORK |
                                        NLM_CONNECTIVITY_IPV4_SUBNET | NLM_CONNECTIVITY_IPV6_SUBNET)) != 0;
            if (internet) {
                out.connectivity = Connectivity::Full;
            } else if (local) {
                out.connectivity = Connectivity::Limited;
            } else {
                out.connectivity = Connectivity::None;
            }
        }
        INetworkCostManager* costMgr = nullptr;
        if (SUCCEEDED(nlm->QueryInterface(IID_INetworkCostManager, reinterpret_cast<void**>(&costMgr))) &&
            costMgr != nullptr) {
            DWORD cost = 0;
            if (SUCCEEDED(costMgr->GetCost(&cost, nullptr))) {
                const auto meteredMask =
                    static_cast<DWORD>(NLM_CONNECTION_COST_FIXED | NLM_CONNECTION_COST_VARIABLE |
                                       NLM_CONNECTION_COST_OVERDATALIMIT | NLM_CONNECTION_COST_ROAMING);
                out.metered = (cost & meteredMask) != 0;
            }
            costMgr->Release();
        }
        nlm->Release();
    }
    if (needUninit) {
        ::CoUninitialize();
    }
    return out;
}

}  // namespace

struct NetworkMonitor::Impl {
    HANDLE notifyHandle = nullptr;
    std::mutex mutex;
    NetworkMonitor* owner = nullptr;
    QPointer<NetworkMonitor> guard;
    QTimer debounce;
    std::atomic<bool> probeQueued{false};

    static void WINAPI onInterfaceChange(PVOID context, PMIB_IPINTERFACE_ROW /*row*/, MIB_NOTIFICATION_TYPE /*type*/)
    {
        auto* impl = static_cast<Impl*>(context);
        if (impl == nullptr) {
            return;
        }
        const std::scoped_lock lock(impl->mutex);
        if (impl->owner == nullptr) {
            return;
        }
        const QPointer<NetworkMonitor> ownerGuard = impl->guard;
        handoff::post(impl->owner, [ownerGuard, impl] {
            if (!ownerGuard.isNull()) {
                impl->debounce.start();
            }
        });
    }
};

NetworkMonitor::NetworkMonitor(QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->owner = this;
    m_impl->guard = this;
    // Debounce bursts of IP interface notifications during Wi-Fi/VPN switches into a single COM probe.
    m_impl->debounce.setSingleShot(true);
    m_impl->debounce.setTimerType(Qt::CoarseTimer);
    m_impl->debounce.setInterval(250);
    connect(&m_impl->debounce, &QTimer::timeout, this, [this] {
        if (m_impl->probeQueued.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const QPointer<NetworkMonitor> guard(this);
        QThreadPool::globalInstance()->start([guard, impl = m_impl.get()] {
            const NetSnapshot snap = probeNetwork();
            if (!guard.isNull()) {
                handoff::post(guard.data(), [guard, impl, snap] {
                    if (!guard.isNull()) {
                        impl->probeQueued.store(false, std::memory_order_release);
                        guard->updateState(snap.connectivity, snap.metered);
                    }
                });
            }
        });
    });
    const NetSnapshot initial = probeNetwork();
    updateState(initial.connectivity, initial.metered);

    (void)::NotifyIpInterfaceChange(AF_UNSPEC, &Impl::onInterfaceChange, m_impl.get(), FALSE, &m_impl->notifyHandle);
}

NetworkMonitor::~NetworkMonitor()
{
    if (m_impl) {
        {
            const std::scoped_lock lock(m_impl->mutex);
            m_impl->owner = nullptr;
        }
        if (m_impl->notifyHandle != nullptr) {
            (void)::CancelMibChangeNotify2(m_impl->notifyHandle);
            m_impl->notifyHandle = nullptr;
        }
    }
}

void NetworkMonitor::onPropertiesChanged(const QString& /*interface*/, const QVariantMap& /*changed*/,
                                         const QStringList& /*invalidated*/)
{
}

void NetworkMonitor::apply(const QVariantMap& /*properties*/) {}

void NetworkMonitor::updateState(Connectivity connectivity, bool metered)
{
    if (connectivity != m_connectivity || metered != m_metered) {
        m_connectivity = connectivity;
        m_metered = metered;
        Q_EMIT changed();
    }
}

}  // namespace noctara::net
