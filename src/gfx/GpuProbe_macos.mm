#include "core/Log.hpp"
#include "gfx/GpuProbe.hpp"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QSysInfo>

#include <Foundation/Foundation.h>
#include <Metal/Metal.h>
#include <array>
#include <memory>
#include <rhi/qrhi.h>
#include <sys/sysctl.h>

namespace noctara::gfx {

namespace {

DeviceKind kindFrom(QRhiDriverInfo::DeviceType type)
{
    switch (type) {
    case QRhiDriverInfo::IntegratedDevice: return DeviceKind::Integrated;
    case QRhiDriverInfo::DiscreteDevice: return DeviceKind::Discrete;
    case QRhiDriverInfo::VirtualDevice: return DeviceKind::Virtual;
    case QRhiDriverInfo::CpuDevice: return DeviceKind::Cpu;
    case QRhiDriverInfo::ExternalDevice:
    case QRhiDriverInfo::UnknownDevice: break;
    }
    return DeviceKind::Unknown;
}

ProbeResult probeMetal()
{
    @autoreleasepool {
        ProbeResult result;
        result.api = Api::Metal;

        const QString platform = QGuiApplication::platformName();
        if (platform == u"offscreen" || platform == u"minimal") {
            result.error = QStringLiteral("the %1 platform has no Metal surface support").arg(platform);
            return result;
        }

        NSArray<id<MTLDevice>>* devices = MTLCopyAllDevices();
        result.adapterCount = static_cast<int>(devices.count);
        id<MTLDevice> defaultDevice = MTLCreateSystemDefaultDevice();
        if (defaultDevice == nullptr) {
            result.error = QStringLiteral("no Metal device available");
            return result;
        }

        QRhiMetalInitParams params;
        const std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::Metal, &params));
        if (!rhi) {
            result.error = QStringLiteral("QRhi Metal device creation failed");
            return result;
        }

        const QRhiDriverInfo info = rhi->driverInfo();
        result.ok = true;
        result.deviceName = QString::fromUtf8(info.deviceName);
        if (result.deviceName.isEmpty() && defaultDevice.name != nullptr) {
            result.deviceName = QString::fromNSString(defaultDevice.name);
        }
        result.vendorId = info.vendorId;
        result.deviceId = info.deviceId != 0 ? info.deviceId : defaultDevice.registryID;
        result.kind = kindFrom(info.deviceType);
        if (result.kind == DeviceKind::Unknown) {
            result.kind = defaultDevice.hasUnifiedMemory ? DeviceKind::Integrated : DeviceKind::Discrete;
        }
        if (isSoftwareRasterizer(result.deviceName)) {
            result.kind = DeviceKind::Cpu;
        }
        result.driver = QStringLiteral("Metal (macOS %1)").arg(QSysInfo::productVersion());
        return result;
    }
}

}  // namespace

ProbeResult probeRhi(Api api, DevicePreference /*preference*/)
{
    QElapsedTimer timer;
    timer.start();
    ProbeResult result;
    if (api == Api::Metal || api == Api::Auto) {
        result = probeMetal();
    } else {
        result.api = api;
        result.error = QStringLiteral("%1 is not supported on macOS; use Metal").arg(apiName(api));
    }
    qCInfo(lcGfx).noquote() << "probed" << apiName(api) << "in" << timer.elapsed()
                            << "ms:" << (result.ok ? result.deviceName : result.error);
    return result;
}

QString graphicsStackFingerprint(const QString& root)
{
    // Identifies the macOS graphics stack without loading Metal/IOGPU drivers (see GpuProbe.hpp):
    // macOS Metal drivers are tied to the OS/kernel version and Mac hardware model.
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(qVersion());
    hash.addData(QGuiApplication::platformName().toUtf8());
    hash.addData(QSysInfo::productVersion().toUtf8());
    hash.addData(QSysInfo::kernelVersion().toUtf8());
    std::array<char, 128> model{};
    std::size_t size = model.size();
    if (::sysctlbyname("hw.model", model.data(), &size, nullptr, 0) == 0 && size > 0) {
        hash.addData(QByteArrayView(model.data(), static_cast<qsizetype>(size)));
    }
    hash.addData(root.toUtf8());
    return QString::fromLatin1(hash.result().toHex());
}

}  // namespace noctara::gfx
