#include "core/Log.hpp"
#include "gfx/GpuProbe.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QTimeZone>
#include <QVulkanFunctions>
#include <QVulkanInstance>

#include <memory>
#include <rhi/qrhi.h>
#include <windows.h>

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

void fillFromRhi(ProbeResult& result, const QRhi& rhi)
{
    const QRhiDriverInfo info = rhi.driverInfo();
    result.ok = true;
    result.deviceName = QString::fromUtf8(info.deviceName);
    result.vendorId = info.vendorId;
    result.deviceId = info.deviceId;
    result.kind = kindFrom(info.deviceType);
    if (isSoftwareRasterizer(result.deviceName)) {
        result.kind = DeviceKind::Cpu;
    }
}

ProbeResult probeVulkan(DevicePreference preference)
{
    ProbeResult result;
    result.api = Api::Vulkan;
    const QString platform = QGuiApplication::platformName();
    if (platform == u"offscreen" || platform == u"minimal") {
        result.error = QStringLiteral("the %1 platform has no Vulkan support").arg(platform);
        return result;
    }
    QVulkanInstance instance;
    instance.setExtensions(QRhiVulkanInitParams::preferredInstanceExtensions());
    if (!instance.create()) {
        result.error = QStringLiteral("Vulkan instance creation failed (%1)").arg(instance.errorCode());
        return result;
    }
    QVulkanFunctions* functions = instance.functions();
    if (functions == nullptr) {
        result.error = QStringLiteral("Vulkan instance functions unavailable");
        return result;
    }
    uint32_t count = 0;
    if (const VkResult enumCount = functions->vkEnumeratePhysicalDevices(instance.vkInstance(), &count, nullptr);
        enumCount != VK_SUCCESS) {
        result.error = QStringLiteral("vkEnumeratePhysicalDevices failed (%1)").arg(static_cast<int>(enumCount));
        return result;
    }
    result.adapterCount = static_cast<int>(count);

    if (preference != DevicePreference::Auto && count > 1 &&
        !qEnvironmentVariableIsSet("QT_VK_PHYSICAL_DEVICE_INDEX")) {
        std::vector<VkPhysicalDevice> devices(count);
        const VkResult enumDevices =
            functions->vkEnumeratePhysicalDevices(instance.vkInstance(), &count, devices.data());
        if (enumDevices == VK_SUCCESS || enumDevices == VK_INCOMPLETE) {
            devices.resize(count);
            std::vector<DeviceKind> kinds;
            for (VkPhysicalDevice device : devices) {
                VkPhysicalDeviceProperties properties{};
                functions->vkGetPhysicalDeviceProperties(device, &properties);
                kinds.push_back(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? DeviceKind::Integrated
                                : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? DeviceKind::Discrete
                                : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU          ? DeviceKind::Cpu
                                                                                                : DeviceKind::Unknown);
            }
            result.deviceIndex = preferredDeviceIndex(kinds, preference);
            if (result.deviceIndex >= 0) {
                qputenv("QT_VK_PHYSICAL_DEVICE_INDEX", QByteArray::number(result.deviceIndex));
            }
        }
    }

    QRhiVulkanInitParams params;
    params.inst = &instance;
    const std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::Vulkan, &params));
    if (!rhi) {
        result.error = QStringLiteral("QRhi Vulkan device creation failed");
        return result;
    }
    fillFromRhi(result, *rhi);
    VkPhysicalDeviceProperties properties{};
    const auto* native = static_cast<const QRhiVulkanNativeHandles*>(rhi->nativeHandles());
    if (native != nullptr && native->physDev != VK_NULL_HANDLE) {
        functions->vkGetPhysicalDeviceProperties(native->physDev, &properties);
        const auto apiVersion = properties.apiVersion;
        result.driver = QStringLiteral("Vulkan %1.%2.%3, driver 0x%4")
                            .arg((apiVersion >> 22U) & 0x7FU)
                            .arg((apiVersion >> 12U) & 0x3FFU)
                            .arg(apiVersion & 0xFFFU)
                            .arg(properties.driverVersion, 0, 16);
    }
    return result;
}

ProbeResult probeOpenGl()
{
    ProbeResult result;
    result.api = Api::OpenGL;
    const QString platform = QGuiApplication::platformName();
    if (platform == u"offscreen" || platform == u"minimal") {
        result.error = QStringLiteral("the %1 platform has no OpenGL support").arg(platform);
        return result;
    }
    const std::unique_ptr<QOffscreenSurface> surface(QRhiGles2InitParams::newFallbackSurface());
    QRhiGles2InitParams params;
    params.fallbackSurface = surface.get();
    std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::OpenGLES2, &params));
    if (!rhi) {
        result.error = QStringLiteral("QRhi OpenGL context creation failed");
        return result;
    }
    fillFromRhi(result, *rhi);
    result.adapterCount = 1;
    rhi.reset();  // the context must go before its fallback surface
    return result;
}

void hashFileStat(QCryptographicHash& hash, const QFileInfo& info)
{
    if (!info.exists()) {
        return;
    }
    hash.addData(info.absoluteFilePath().toUtf8());
    hash.addData(QByteArray::number(info.size()));
    hash.addData(QByteArray::number(info.lastModified(QTimeZone::UTC).toMSecsSinceEpoch()));
}

}  // namespace

ProbeResult probeRhi(Api api, DevicePreference preference)
{
    QElapsedTimer timer;
    timer.start();
    ProbeResult result = api == Api::Vulkan ? probeVulkan(preference) : probeOpenGl();
    qCInfo(lcGfx).noquote() << "probed" << apiName(api) << "in" << timer.elapsed()
                            << "ms:" << (result.ok ? result.deviceName : result.error);
    return result;
}

QString graphicsStackFingerprint(const QString& root)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(qVersion());
    hash.addData(QGuiApplication::platformName().toUtf8());
    for (const char* variable : {"QT_VK_PHYSICAL_DEVICE_INDEX", "VK_ICD_FILENAMES", "VK_DRIVER_FILES", "QT_OPENGL"}) {
        hash.addData(variable);
        hash.addData(qgetenv(variable));
    }
    const QString sysRoot = root.isEmpty() ? qEnvironmentVariable("SystemRoot", QStringLiteral("C:/Windows")) : root;
    const QString system32 = sysRoot + QStringLiteral("/System32");
    for (const QString& dll : {QStringLiteral("vulkan-1.dll"), QStringLiteral("opengl32.dll")}) {
        hashFileStat(hash, QFileInfo(system32 + u'/' + dll));
    }
    if (root.isEmpty()) {
        QStringList adapters;
        DISPLAY_DEVICEW device{};
        device.cb = sizeof(device);
        for (DWORD idx = 0; ::EnumDisplayDevicesW(nullptr, idx, &device, 0) != 0; ++idx) {
            adapters.append(QString::fromWCharArray(device.DeviceString) + u'|' +
                            QString::fromWCharArray(device.DeviceID));
            device.cb = sizeof(device);
        }
        adapters.sort();
        for (const QString& entry : adapters) {
            hash.addData(entry.toUtf8());
        }
    }
    return QString::fromLatin1(hash.result().toHex());
}

}  // namespace noctara::gfx
