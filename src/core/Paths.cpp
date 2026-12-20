#include "core/Paths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QStringList>

namespace noctara {

namespace {

#ifndef Q_OS_LINUX
QString appDirName()
{
    const QString app = QCoreApplication::applicationName();
    return app.isEmpty() ? QStringLiteral("noctara") : app;
}
#endif

QString envOverride(const char* directVar, const char* xdgVar)
{
    const QString direct = qEnvironmentVariable(directVar);
    if (!direct.isEmpty()) {
        return QDir::cleanPath(direct);
    }
#ifndef Q_OS_LINUX
    // On Linux Qt's QStandardPaths already honours XDG_*_HOME; on macOS/Windows it does not,
    // so honour them explicitly when set (used by smoke tests and isolated dev runs).
    const QString xdg = qEnvironmentVariable(xdgVar);
    if (!xdg.isEmpty()) {
        return QDir::cleanPath(xdg + u'/' + appDirName());
    }
#else
    (void)xdgVar;
#endif
    return {};
}

QString resolveDir(const char* directVar, const char* xdgVar, QStandardPaths::StandardLocation fallback)
{
    if (const QString overrideDir = envOverride(directVar, xdgVar); !overrideDir.isEmpty()) {
        return overrideDir;
    }
    return QStandardPaths::writableLocation(fallback);
}

}  // namespace

AppPaths AppPaths::standard()
{
    AppPaths paths;
    paths.configDir = resolveDir("NOCTARA_CONFIG_DIR", "XDG_CONFIG_HOME", QStandardPaths::AppConfigLocation);
    paths.cacheDir = resolveDir("NOCTARA_CACHE_DIR", "XDG_CACHE_HOME", QStandardPaths::CacheLocation);
    paths.stateDir = resolveDir("NOCTARA_STATE_DIR", "XDG_STATE_HOME", QStandardPaths::StateLocation);
    paths.dataDir = resolveDir("NOCTARA_DATA_DIR", "XDG_DATA_HOME", QStandardPaths::AppDataLocation);

    // The system layer is the first non-user entry of the config search path that has a config file.
    // Sessions prepend their own directories (Plasma ~/.config/kdedefaults, Ubuntu /etc/xdg/xdg-ubuntu),
    // so /etc/xdg is rarely first. Without any file, the first system directory is named.
    QStringList configDirs;
#ifndef Q_OS_LINUX
    if (const QString xdgDirs = qEnvironmentVariable("XDG_CONFIG_DIRS"); !xdgDirs.isEmpty()) {
        const QString app = appDirName();
        for (const QString& entry : xdgDirs.split(QDir::listSeparator(), Qt::SkipEmptyParts)) {
            configDirs.append(QDir::cleanPath(entry + u'/' + app));
        }
    }
#endif
    if (configDirs.isEmpty()) {
        configDirs = QStandardPaths::standardLocations(QStandardPaths::AppConfigLocation);
    }
    for (const QString& dir : configDirs) {
        if (dir == paths.configDir) {
            continue;
        }
        const QString file = dir + QStringLiteral("/config.toml");
        if (paths.systemConfigFile.isEmpty()) {
            paths.systemConfigFile = file;
        }
        if (QFileInfo::exists(file)) {
            paths.systemConfigFile = file;
            break;
        }
    }
    return paths;
}

}  // namespace noctara
