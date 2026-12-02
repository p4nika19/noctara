#include "ui/TrackNotifier.hpp"

#include "media/CoverFiles.hpp"
#include "media/PlaybackController.hpp"
#include "settings/Keys.hpp"
#include "settings/SettingsStore.hpp"

#include <QPointer>

namespace noctara::ui {

TrackNotifier::TrackNotifier(media::PlaybackController& player, settings::SettingsStore& settings,
                             media::CoverFiles* covers, std::function<bool()> windowActive, QObject* parent)
    : QObject(parent)
    , m_player(player)
    , m_settings(settings)
    , m_covers(covers)
    , m_windowActive(std::move(windowActive))
{
    connect(&m_player, &media::PlaybackController::trackChanged, this, &TrackNotifier::trackChanged);
}

void TrackNotifier::trackChanged()
{
    const QString id = m_player.trackId();
    if (id.isEmpty() || id == m_shownFor || !m_player.playing() ||
        !m_settings.boolValue(settings::keys::TrackNotifications) || (m_windowActive && m_windowActive())) {
        return;
    }
    // A track known only by id has no title yet: its trackChanged after the lookup announces it.
    if (m_player.title().isEmpty()) {
        return;
    }
    m_shownFor = id;
    const QString title = m_player.title();
    const QString artist = m_player.artist();
    if (m_covers == nullptr) {
        send(title, artist, {});
        return;
    }
    m_covers->request(m_player.artworkUrl(), [self = QPointer(this), id, title, artist](const QString& path) {
        if (self && id == self->m_player.trackId()) {
            self->send(title, artist, path);
        }
    });
}

void TrackNotifier::send(const QString& title, const QString& artist, const QString& cover)
{
    if (m_sender) {
        m_sender(title, artist, cover);
        return;
    }
    sendNative(title, artist, cover);
}

}  // namespace noctara::ui
