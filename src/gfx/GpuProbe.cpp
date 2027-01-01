#include "gfx/GpuProbe.hpp"

#include "core/FileIo.hpp"
#include "core/Log.hpp"

#include <QJsonDocument>
#include <QJsonObject>

namespace noctara::gfx {

DevicePreference parseDevicePreference(const QString& text) noexcept
{
    if (text == u"integrated") {
        return DevicePreference::Integrated;
    }
    return text == u"discrete" ? DevicePreference::Discrete : DevicePreference::Auto;
}

int preferredDeviceIndex(const std::vector<DeviceKind>& devices, DevicePreference preference) noexcept
{
    if (preference == DevicePreference::Auto) {
        return -1;
    }
    const DeviceKind wanted =
        preference == DevicePreference::Integrated ? DeviceKind::Integrated : DeviceKind::Discrete;
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (devices[i] == wanted) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

ProbeCache::ProbeCache(QString path, const QString& variant)
    : m_path(std::move(path))
    , m_fingerprint(variant.isEmpty() ? graphicsStackFingerprint() : graphicsStackFingerprint() + u'-' + variant)
{
    const auto content = readWholeFile(m_path);
    if (!content) {
        return;
    }
    const QJsonObject root = QJsonDocument::fromJson(*content).object();
    if (root.value(QStringLiteral("fingerprint")).toString() != m_fingerprint) {
        qCInfo(lcGfx) << "graphics stack changed; probe cache invalidated";
        return;
    }
    const QJsonObject results = root.value(QStringLiteral("results")).toObject();
    for (auto it = results.begin(); it != results.end(); ++it) {
        const ProbeResult result = ProbeResult::fromJson(it.value().toObject());
        m_results[result.api] = result;
    }
}

std::optional<ProbeResult> ProbeCache::lookup(Api api) const
{
    const auto it = m_results.find(api);
    if (it == m_results.end()) {
        return std::nullopt;
    }
    return it->second;
}

void ProbeCache::store(const ProbeResult& result)
{
    m_results[result.api] = result;
    m_dirty = true;
}

void ProbeCache::save() const
{
    if (!m_dirty) {
        return;
    }
    QJsonObject results;
    for (const auto& [api, result] : m_results) {
        results.insert(apiName(api), result.toJson());
    }
    const QJsonObject root{{QStringLiteral("fingerprint"), m_fingerprint}, {QStringLiteral("results"), results}};
    if (auto written =
            writeFileAtomic(m_path, QJsonDocument(root).toJson(QJsonDocument::Compact), 0600, Durability::Atomic);
        !written) {
        qCInfo(lcGfx).noquote() << "could not save probe cache:" << QString::fromStdString(written.error().describe());
    }
}

}  // namespace noctara::gfx
