#include "models/CollectionFilter.hpp"

#include <QMetaObject>

#include <algorithm>

namespace noctara::models {

namespace {

bool hasAll(const QString& haystack, const QStringList& words)
{
    return std::ranges::all_of(words, [&haystack](const QString& word) { return haystack.contains(word); });
}

QString entryHaystack(const api::Entry& entry)
{
    const QChar gap(u'\n');  // a word never spans two fields
    if (const auto* track = std::get_if<api::Track>(&entry.item)) {
        if (track->stub) {
            return {};
        }
        QString haystack = track->title + gap + track->artist();
        if (!track->publisherArtist.isEmpty()) {
            haystack += gap + track->user.username;
        }
        if (!track->publisherAlbum.isEmpty()) {
            haystack += gap + track->publisherAlbum;
        }
        if (!track->genre.isEmpty()) {
            haystack += gap + track->genre;
        }
        return haystack;
    }
    if (const auto* playlist = std::get_if<api::Playlist>(&entry.item)) {
        return playlist->title + gap + playlist->user.username + gap + playlist->genre;
    }
    if (const auto* user = std::get_if<api::User>(&entry.item)) {
        return user->username + gap + user->fullName + gap + user->city;
    }
    return {};
}

bool affectsSearch(const QList<int>& roles)
{
    if (roles.isEmpty()) {
        return true;
    }
    for (const int role : roles) {
        switch (role) {
        case CollectionModel::KindRole:
        case CollectionModel::TitleRole:
        case CollectionModel::SubtitleRole:
        case CollectionModel::GenreRole:
        case CollectionModel::PendingRole: return true;
        default: break;
        }
    }
    return false;
}

QString foldedHaystack(const api::Entry& entry)
{
    const QString raw = entryHaystack(entry);
    return raw.isEmpty() ? QString() : CollectionFilter::fold(raw);
}

}  // namespace

CollectionFilter::CollectionFilter(QObject* parent)
    : QObject(parent)
{
}

QString CollectionFilter::fold(const QString& text)
{
    bool ascii = true;
    for (const QChar c : text) {
        if (c.unicode() >= 0x80U) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        QString out;
        out.resize(text.size());
        for (qsizetype i = 0; i < text.size(); ++i) {
            const ushort u = text[i].unicode();
            out[i] = (u >= 'A' && u <= 'Z') ? QChar(static_cast<ushort>(u - 'A' + 'a')) : text[i];
        }
        return out;
    }
    const QString decomposed = text.normalized(QString::NormalizationForm_KD);
    QString folded;
    folded.reserve(decomposed.size());
    for (const QChar c : decomposed) {
        const QChar::Category category = c.category();
        if (category != QChar::Mark_NonSpacing && category != QChar::Mark_SpacingCombining &&
            category != QChar::Mark_Enclosing) {
            folded.append(c);
        }
    }
    return folded.toCaseFolded();
}

QStringList CollectionFilter::words(const QString& text)
{
    return fold(text).split(u' ', Qt::SkipEmptyParts);
}

bool CollectionFilter::matches(const api::Entry& entry, const QStringList& words)
{
    if (words.isEmpty()) {
        return true;
    }
    const QString haystack = entryHaystack(entry);
    if (haystack.isEmpty()) {
        return false;
    }
    return hasAll(fold(haystack), words);
}

CollectionModel* CollectionFilter::model() const noexcept
{
    return active() && m_matches != nullptr ? m_matches : m_source.data();
}

void CollectionFilter::setSource(CollectionModel* source)
{
    if (source == m_source) {
        return;
    }
    for (const QMetaObject::Connection& connection : std::as_const(m_connections)) {
        disconnect(connection);
    }
    m_connections.clear();
    m_source = source;
    m_hydrating = false;
    m_stubsChecked = false;
    std::vector<QString>().swap(m_folded);
    m_foldedDirty = true;
    if (m_source) {
        const auto resetFolded = [this] {
            m_stubsChecked = false;
            m_foldedDirty = true;
            scheduleRefilter();
        };
        m_connections = {
            connect(m_source, &QAbstractItemModel::dataChanged, this,
                    [this](const QModelIndex& topLeft, const QModelIndex& bottomRight, const QList<int>& roles) {
                        if (!active()) {
                            return;
                        }
                        if (affectsSearch(roles)) {
                            const std::vector<api::Entry>& entries = m_source->entries();
                            if (!m_foldedDirty && m_folded.size() == entries.size() && topLeft.isValid() &&
                                bottomRight.isValid() && topLeft.row() >= 0 &&
                                static_cast<std::size_t>(bottomRight.row()) < entries.size()) {
                                for (int r = topLeft.row(); r <= bottomRight.row(); ++r) {
                                    const auto idx = static_cast<std::size_t>(r);
                                    m_folded[idx] = foldedHaystack(entries[idx]);
                                }
                            } else {
                                m_foldedDirty = true;
                            }
                        }
                        scheduleRefilter();
                    }),
            connect(m_source, &QAbstractItemModel::rowsInserted, this,
                    [this](const QModelIndex& parent, int first, int last) {
                        m_stubsChecked = false;
                        if (!active()) {
                            return;
                        }
                        const std::vector<api::Entry>& entries = m_source->entries();
                        const int inserted = last - first + 1;
                        if (!m_foldedDirty && !parent.isValid() && first >= 0 && inserted > 0 &&
                            static_cast<std::size_t>(first) <= m_folded.size() &&
                            m_folded.size() + static_cast<std::size_t>(inserted) == entries.size()) {
                            std::vector<QString> added;
                            added.reserve(static_cast<std::size_t>(inserted));
                            for (int r = first; r <= last; ++r) {
                                added.push_back(foldedHaystack(entries[static_cast<std::size_t>(r)]));
                            }
                            m_folded.insert(m_folded.begin() + first, std::make_move_iterator(added.begin()),
                                            std::make_move_iterator(added.end()));
                        } else {
                            m_foldedDirty = true;
                        }
                        scheduleRefilter();
                    }),
            connect(m_source, &QAbstractItemModel::rowsRemoved, this,
                    [this](const QModelIndex& parent, int first, int last) {
                        if (!active()) {
                            return;
                        }
                        if (!m_foldedDirty && !parent.isValid() && first >= 0 && last >= first &&
                            static_cast<std::size_t>(last) < m_folded.size() &&
                            m_folded.size() - static_cast<std::size_t>(last - first + 1) ==
                                m_source->entries().size()) {
                            m_folded.erase(m_folded.begin() + first, m_folded.begin() + last + 1);
                        } else {
                            m_foldedDirty = true;
                        }
                        scheduleRefilter();
                    }),
            connect(m_source, &QAbstractItemModel::rowsMoved, this, resetFolded),
            connect(m_source, &QAbstractItemModel::modelReset, this, resetFolded),
            connect(m_source, &QAbstractItemModel::layoutChanged, this, resetFolded),
            // The source now shows another list: so do the matches (a queue playing them lets go).
            connect(m_source, &CollectionModel::sourceReset, this,
                    [this] {
                        m_hydrating = false;
                        m_stubsChecked = false;
                        m_foldedDirty = true;
                        if (m_matches != nullptr) {
                            m_matches->announceReset();
                        }
                    }),
            connect(m_source, &QObject::destroyed, this,
                    [this] {
                        m_source.clear();
                        m_connections.clear();
                        m_hydrating = false;
                        m_stubsChecked = false;
                        std::vector<QString>().swap(m_folded);
                        m_foldedDirty = true;
                        if (m_matches != nullptr) {
                            m_matches->announceReset();
                            if (m_matches->count() > 0) {
                                m_matches->clear();
                            }
                        }
                        Q_EMIT sourceChanged();
                        Q_EMIT modelChanged();
                    }),
        };
    }
    if (m_matches != nullptr) {
        m_matches->announceReset();
    }
    refilter();
    Q_EMIT sourceChanged();
    Q_EMIT modelChanged();
}

void CollectionFilter::setText(const QString& text)
{
    if (text == m_text) {
        return;
    }
    const bool wasActive = active();
    m_text = text;
    QStringList words = CollectionFilter::words(text);
    const bool sameWords = words == m_words;
    m_words = std::move(words);
    Q_EMIT textChanged();
    if (sameWords) {
        return;  // only spacing changed
    }
    if (m_matches != nullptr) {
        m_matches->announceReset();  // other matches: a queue started from the last ones stops following them
    }
    refilter();
    if (active() != wasActive) {
        Q_EMIT modelChanged();
        // The source becomes visible only after modelChanged; then ask its views to refresh. A layout change must be
        // announced in pairs, or views remap persistent indexes against a stale set and keep showing old rows.
        if (!active() && m_source != nullptr) {
            m_source->announceLayoutChanged();
        }
    }
}

void CollectionFilter::ensureModel()
{
    if (m_matches != nullptr && &m_matches->client() != &m_source->client()) {
        m_matches->deleteLater();
        m_matches = nullptr;
    }
    if (m_matches == nullptr) {
        m_matches = new CollectionModel(m_source->client(), this);  // NOLINT(cppcoreguidelines-owning-memory)
    }
}

void CollectionFilter::scheduleRefilter()
{
    if (!active() || m_queued) {
        return;
    }
    // A sync or a batch of fetched tracks changes the source many times in a row.
    m_queued = true;
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_queued = false;
            refilter();
        },
        Qt::QueuedConnection);
}

void CollectionFilter::refilter()
{
    if (!active()) {
        if (!m_folded.empty()) {
            std::vector<QString>().swap(m_folded);
            m_foldedDirty = true;
        }
        if (m_matches != nullptr && m_matches->count() > 0) {
            m_matches->clear();
        }
        return;
    }
    const bool fresh = m_matches == nullptr || &m_matches->client() != &m_source->client();
    ensureModel();
    if (!m_hydrating && !m_stubsChecked) {
        // Tracks known only by id (a long playlist's later ones) have no title to search yet.
        m_stubsChecked = true;
        const bool stubs = std::ranges::any_of(m_source->entries(), [](const api::Entry& entry) {
            const auto* track = std::get_if<api::Track>(&entry.item);
            return track != nullptr && track->stub;
        });
        if (stubs) {
            m_hydrating = true;
            m_source->hydrateAll();
        }
    }
    const std::vector<api::Entry>& entries = m_source->entries();
    if (m_foldedDirty || m_folded.size() != entries.size()) {
        m_folded.resize(entries.size());
        for (std::size_t i = 0; i < entries.size(); ++i) {
            m_folded[i] = foldedHaystack(entries[i]);
        }
        m_foldedDirty = false;
    }
    std::vector<api::Entry> matching;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!m_folded[i].isEmpty() && hasAll(m_folded[i], m_words)) {
            matching.push_back(entries[i]);
        }
    }
    m_matches->applyEntries(std::move(matching));
    if (fresh) {
        Q_EMIT modelChanged();
    }
}

bool affectsSearch(const QList<int>& roles)
{
    if (roles.isEmpty()) {
        return true;
    }
    for (const int role : roles) {
        switch (role) {
        case CollectionModel::KindRole:
        case CollectionModel::TitleRole:
        case CollectionModel::SubtitleRole:
        case CollectionModel::GenreRole:
        case CollectionModel::PendingRole: return true;
        default: break;
        }
    }
    return false;
}

QString foldedHaystack(const api::Entry& entry)
{
    const QString raw = entryHaystack(entry);
    return raw.isEmpty() ? QString() : CollectionFilter::fold(raw);
}

}  // namespace noctara::models
