#include "cache/Prefetch.hpp"

#include <algorithm>

namespace noctara::cache {

namespace {

constexpr std::int64_t kRamPrefetchBytes = 1024LL * 1024;  // enough for an instant start

}  // namespace

int effectivePrefetchCount(int configured, bool metered, bool audioCacheEnabled) noexcept
{
    if (metered || configured <= 0) {
        return 0;
    }
    return audioCacheEnabled ? configured : std::min(configured, 1);
}

std::int64_t prefetchBytes(bool diskAvailable) noexcept
{
    return diskAvailable ? -1 : kRamPrefetchBytes;
}

Prefetcher::Prefetcher(AudioCache& cache, QObject* parent)
    : QObject(parent)
    , m_cache(cache)
{
}

void Prefetcher::setQueue(std::vector<PrefetchItem> upcoming, int count, std::int64_t maxBytes)
{
    if (count <= 0) {
        cancel();
        return;
    }

    // Build the desired prefetch target list (deduplicated, excluding DRM tracks).
    std::vector<PrefetchItem> desired;
    desired.reserve(static_cast<std::size_t>(count));
    QHash<QByteArray, bool> wantedNames;
    for (PrefetchItem& item : upcoming) {
        if (std::ssize(desired) >= count) {
            break;
        }
        if (item.info.drm) {
            continue;
        }
        const QByteArray name = item.info.key.name();
        if (wantedNames.contains(name)) {
            continue;
        }
        wantedNames.insert(name, true);
        desired.push_back(std::move(item));
    }

    // Drop only readers and pending opens that left the prefetch window; preserve active ones so track changes
    // never restart downloads or re-resolve stream URLs for tracks still in the window.
    std::erase_if(m_readers, [&](const auto& pair) { return !wantedNames.contains(pair.first); });
    for (auto it = m_opening.begin(); it != m_opening.end();) {
        if (!wantedNames.contains(it.key())) {
            it = m_opening.erase(it);
        } else {
            ++it;
        }
    }

    const bool limitChanged = (m_maxBytes != maxBytes);
    m_maxBytes = maxBytes;
    if (limitChanged) {
        for (const auto& [name, reader] : m_readers) {
            reader->prefetch(maxBytes);
        }
    }

    const auto hasReader = [&](const QByteArray& name) {
        return std::ranges::any_of(m_readers, [&](const auto& pair) { return pair.first == name; });
    };

    const std::uint64_t round = ++m_round;
    for (PrefetchItem& item : desired) {
        const QByteArray name = item.info.key.name();
        if (hasReader(name) || m_opening.contains(name)) {
            continue;
        }
        m_opening.insert(name, round);
        m_cache.open(
            item.info, std::move(item.urls), this,
            [this, name, round](Result<AudioReaderPtr> reader) {
                const auto opening = m_opening.find(name);
                if (opening == m_opening.end() || opening.value() != round) {
                    return;
                }
                m_opening.erase(opening);
                if (reader) {
                    (*reader)->prefetch(m_maxBytes);
                    m_readers.emplace_back(name, std::move(*reader));
                }
            },
            true);
    }
}

void Prefetcher::cancel()
{
    ++m_round;
    m_opening.clear();
    m_readers.clear();  // closing the readers stops their background fetches
}

}  // namespace noctara::cache
