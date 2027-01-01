#pragma once

#include "cache/CacheService.hpp"

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>

namespace noctara::i18n {
class LanguageManager;
}

namespace noctara::ui {

class SettingsController;

// QML "Storage" singleton for the Storage & Cache page: how much each cache uses (per category, for the usage
// meter), where the caches live and why the disk caches might be off, and the Clear actions (the page asks
// for confirmation first). Sizes are formatted in QML with Format.bytes.
class StorageController : public QObject {
    Q_OBJECT
    // [{id: "tracks"|"partial"|"covers"|"images"|"metadata", bytes}], largest share first.
    Q_PROPERTY(QVariantList segments READ segments NOTIFY usageChanged)
    Q_PROPERTY(qint64 totalBytes READ totalBytes NOTIFY usageChanged)
    Q_PROPERTY(qint64 tracksBytes READ tracksBytes NOTIFY usageChanged)
    Q_PROPERTY(qint64 partialBytes READ partialBytes NOTIFY usageChanged)
    Q_PROPERTY(qint64 coverBytes READ coverBytes NOTIFY usageChanged)
    Q_PROPERTY(qint64 audioDiskBytes READ audioDiskBytes NOTIFY usageChanged)
    Q_PROPERTY(qint64 audioDiskBudget READ audioDiskBudget NOTIFY usageChanged)
    Q_PROPERTY(bool audioDiskEnabled READ audioDiskEnabled NOTIFY usageChanged)
    Q_PROPERTY(bool clearOnExit READ clearOnExit NOTIFY usageChanged)
    Q_PROPERTY(qint64 freeBytes READ freeBytes NOTIFY usageChanged)
    Q_PROPERTY(int cachedTracks READ cachedTracks NOTIFY usageChanged)
    Q_PROPERTY(int partialTracks READ partialTracks NOTIFY usageChanged)
    Q_PROPERTY(qint64 memoryBytes READ memoryBytes NOTIFY usageChanged)
    Q_PROPERTY(qint64 memoryBudget READ memoryBudget NOTIFY usageChanged)
    Q_PROPERTY(bool diskFull READ diskFull NOTIFY usageChanged)
    Q_PROPERTY(QString location READ location NOTIFY statusChanged)
    Q_PROPERTY(QString problem READ problem NOTIFY statusChanged)
    Q_PROPERTY(bool clearing READ clearing NOTIFY clearingChanged)

public:
    StorageController(cache::CacheService& service, i18n::LanguageManager& languages, SettingsController& settingsUi,
                      QObject* parent = nullptr);

    [[nodiscard]] QVariantList segments() const;
    [[nodiscard]] qint64 totalBytes() const;
    [[nodiscard]] qint64 tracksBytes() const noexcept { return m_usage.audio.completeBytes; }
    [[nodiscard]] qint64 partialBytes() const noexcept { return m_usage.audio.partialBytes; }
    [[nodiscard]] qint64 coverBytes() const noexcept { return m_usage.audio.coverBytes; }
    [[nodiscard]] qint64 audioDiskBytes() const noexcept
    {
        return m_usage.audio.completeBytes + m_usage.audio.partialBytes + m_usage.audio.coverBytes;
    }
    [[nodiscard]] qint64 audioDiskBudget() const { return m_service.audioDiskBudget(); }
    [[nodiscard]] bool audioDiskEnabled() const { return m_service.audioDiskEnabled(); }
    [[nodiscard]] bool clearOnExit() const { return m_service.clearOnExit(); }
    [[nodiscard]] qint64 freeBytes() const noexcept { return m_usage.freeBytes; }
    [[nodiscard]] int cachedTracks() const noexcept { return m_usage.audio.completeEntries; }
    [[nodiscard]] int partialTracks() const noexcept { return m_usage.audio.partialEntries; }
    [[nodiscard]] qint64 memoryBytes() const noexcept { return m_usage.audioMemory + m_usage.images.memoryBytes; }
    [[nodiscard]] qint64 memoryBudget() const noexcept
    {
        return m_usage.audioMemoryBudget + m_usage.images.memoryBudget;
    }
    [[nodiscard]] bool diskFull() const noexcept { return m_usage.audio.diskStalled; }
    [[nodiscard]] QString location() const;
    [[nodiscard]] QString problem() const;
    [[nodiscard]] bool clearing() const noexcept { return m_clearing > 0; }

    Q_INVOKABLE void refresh();
    Q_INVOKABLE void beginWatching();
    Q_INVOKABLE void endWatching();
    // part: "audio" | "images" | "metadata" | "all"
    Q_INVOKABLE void clear(const QString& part);

Q_SIGNALS:
    void usageChanged();
    void statusChanged();
    void clearingChanged();
    // kind: "success" | "warning" | "error"; for the page's toasts.
    void notice(const QString& kind, const QString& message);
    // "Clear all" was asked for: caches outside the cache service (the protected player's profile) follow.
    void clearingAll();

private:
    void updateRowStatuses();

    cache::CacheService& m_service;
    SettingsController& m_settingsUi;
    cache::CacheUsage m_usage;
    QTimer m_throttle;  // usage is re-read at most once a second
    int m_watchers = 0;
    bool m_loaded = false;
    bool m_dirty = true;
    bool m_refreshPending = false;
    qint64 m_lastBudget = -1;
    bool m_lastDiskEnabled = false;
    bool m_lastClearOnExit = false;
    int m_clearing = 0;
};

}  // namespace noctara::ui
