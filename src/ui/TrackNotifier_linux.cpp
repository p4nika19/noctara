#include "core/Paths.hpp"
#include "ui/TrackNotifier.hpp"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QUrl>

namespace noctara::ui {

void TrackNotifier::sendNative(const QString& title, const QString& artist, const QString& cover)
{
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("Notify"));
    QVariantMap hints{{QStringLiteral("desktop-entry"), QString::fromLatin1(kAppId)},
                      {QStringLiteral("category"), QStringLiteral("x-noctara.track")},
                      {QStringLiteral("transient"), true}};
    if (!cover.isEmpty()) {
        hints.insert(QStringLiteral("image-path"), QUrl::fromLocalFile(cover).toString());
    }
    // The body may be shown as markup: SoundCloud text is escaped.
    call << QStringLiteral("Noctara") << m_replaces << QString() << title << artist.toHtmlEscaped() << QStringList()
         << hints << -1;
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): parented, deleted once the reply is in
    const auto* watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher* finished) {
        const QDBusPendingReply<uint> reply = *finished;
        if (reply.isValid()) {
            m_replaces = reply.value();
        }
        finished->deleteLater();
    });
}

}  // namespace noctara::ui
