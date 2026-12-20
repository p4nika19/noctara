#include "ui/TrackNotifier.hpp"
#include "ui/TrayIcon.hpp"

#include <QGuiApplication>
#include <QIcon>
#include <QSystemTrayIcon>

namespace noctara::ui {

void TrackNotifier::sendNative(const QString& title, const QString& artist, const QString& cover)
{
    if (QGuiApplication::platformName() == u"offscreen") {
        return;
    }
    if (QSystemTrayIcon* tray = TrayIcon::activeIcon(); tray != nullptr && QSystemTrayIcon::supportsMessages()) {
        const QIcon icon = cover.isEmpty() ? tray->icon() : QIcon(cover);
        tray->showMessage(title, artist, icon, 5000);
    }
}

}  // namespace noctara::ui
