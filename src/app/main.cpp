#include "api/ApiService.hpp"
#include "api/LocalSources.hpp"
#include "api/Session.hpp"
#include "api/Snapshot.hpp"
#include "cast/CastService.hpp"

#include "auth/BrowserCookieSource.hpp"
#include "auth/SecretStore.hpp"
#include "cache/CacheService.hpp"
#include "core/Handoff.hpp"
#include "core/Log.hpp"
#include "core/LsanSuppressions.hpp"
#include "core/Paths.hpp"
#include "core/Trace.hpp"
#include "drm/DrmService.hpp"
#include "gfx/CrashSentinel.hpp"
#include "gfx/FrameMonitor.hpp"
#include "gfx/GraphicsBootstrap.hpp"
#include "gfx/PowerMonitor.hpp"
#include "gfx/Relaunch.hpp"
#include "i18n/ErrorMessages.hpp"
#include "i18n/Formatter.hpp"
#include "i18n/LanguageManager.hpp"
#include "media/AudioOutput.hpp"
#include "media/CoverFiles.hpp"
#ifdef NOCTARA_OS_LINUX
#include "media/Mpris.hpp"
#include "media/OtherPlayers.hpp"
#elif defined(NOCTARA_OS_MACOS)
#include "media/MediaSession_macos.hpp"
#elif defined(NOCTARA_OS_WINDOWS)
#include "media/MediaSession_win.hpp"
#endif
#include "media/NativeBackend.hpp"
#include "media/PlaybackController.hpp"
#include "media/QueueModel.hpp"
#include "models/CollectionFilter.hpp"
#include "net/CurlSupport.hpp"
#include "net/NetworkMonitor.hpp"
#include "net/NetworkService.hpp"
#include "net/ProxyRouter.hpp"
#include "settings/ConfigFile.hpp"
#include "settings/Keys.hpp"
#include "settings/Overrides.hpp"
#include "settings/SchemaDoc.hpp"
#include "settings/SettingsStore.hpp"
#include "theme/AccentEngine.hpp"
#include "theme/FontLoader.hpp"
#include "theme/Theme.hpp"
#include "theme/ThemeLibrary.hpp"
#include "ui/AccountController.hpp"
#include "ui/AppController.hpp"
#include "ui/ArtworkProvider.hpp"
#include "ui/CatalogController.hpp"
#include "ui/CoverImageProvider.hpp"
#include "ui/DiscoveryWaveItem.hpp"
#include "ui/DownloadsController.hpp"
#include "ui/EffectsController.hpp"
#include "ui/ElectronSignIn.hpp"
#include "ui/FocusDismiss.hpp"
#include "ui/IconProvider.hpp"
#include "ui/KeyboardController.hpp"
#include "ui/LayoutController.hpp"
#include "ui/LocalTracksController.hpp"
#include "ui/NetworkController.hpp"
#include "ui/NoiseProvider.hpp"
#include "ui/PowerStatus.hpp"
#include "ui/SettingsController.hpp"
#include "ui/SettingsModel.hpp"
#include "ui/SmoothScroll.hpp"
#include "ui/StorageController.hpp"
#include "ui/ThemesController.hpp"
#include "ui/TrackNotifier.hpp"
#include "ui/TrayIcon.hpp"
#include "ui/WaveformItem.hpp"

#include <QApplication>
#include <QCommandLineParser>
#ifdef NOCTARA_OS_LINUX
#include <QDBusConnection>
#endif
#include <QElapsedTimer>
#include <QHash>
#include <QIcon>
#include <QImage>
#include <QPointer>
#include <QProcessEnvironment>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <memory>
#ifdef NOCTARA_OS_WINDOWS
// clang-format off
#include <windows.h>
#include <dwmapi.h>
#include <io.h>
#include <objbase.h>
// clang-format on
#endif
#include <format>
#include <span>
#include <string>
#include <string_view>

using namespace noctara;

namespace {

#ifdef NOCTARA_OS_WINDOWS
// Keeps a COM STA apartment alive on the main thread even under QT_QPA_PLATFORM=offscreen (smoke tests),
// preventing QtMultimedia/WASAPI teardown from unloading WinRT factories cached by Qt6Core.
struct ComApartmentGuard {
    bool initialized = false;
    ComApartmentGuard() { initialized = SUCCEEDED(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
    ~ComApartmentGuard()
    {
        if (initialized) {
            ::CoUninitialize();
        }
    }
    ComApartmentGuard(const ComApartmentGuard&) = delete;
    ComApartmentGuard& operator=(const ComApartmentGuard&) = delete;
    ComApartmentGuard(ComApartmentGuard&&) = delete;
    ComApartmentGuard& operator=(ComApartmentGuard&&) = delete;
};
#endif

bool hasFlag(std::span<char*> args, std::string_view flag)
{
    return std::ranges::any_of(args,
                               [flag](const char* arg) { return arg != nullptr && std::string_view(arg) == flag; });
}

struct CommandLine {
    QString configPath;
    bool printConfig = false;
    bool resetConfig = false;
    bool safeMode = false;
    bool pgoScenario = false;
    QString screenshot;                              // dev/testing: render, save the window image, quit
    QString page;                                    // dev/testing: initial page id
    QString navigate;                                // dev/testing: pages to switch to after startup, comma-separated
    QString artwork;                                 // dev/testing: image file used as the current track's artwork
    QString play;                                    // dev/testing: a SoundCloud link to play after startup
    bool smokeTest = false;                          // visit every page and settings category; fail on any warning
    QList<settings::CommandLineOverride> overrides;  // --set and the schema's aliases, in command-line order
};

CommandLine parseCommandLine(const QCoreApplication& app, const settings::Schema& schema)
{
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Noctara: a native SoundCloud client"));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption config(QStringLiteral("config"), QStringLiteral("Use <path> as the user config file."),
                                    QStringLiteral("path"));
    const QCommandLineOption print(QStringLiteral("print-config"),
                                   QStringLiteral("Print the effective configuration with sources and exit."));
    const QCommandLineOption reset(QStringLiteral("reset-config"),
                                   QStringLiteral("Back up the config file, write fresh defaults and exit."));
    const QCommandLineOption safe(QStringLiteral("safe-mode"),
                                  QStringLiteral("Start with software rendering and no shader effects."));
    const QCommandLineOption disableGpu(QStringLiteral("disable-gpu"), QStringLiteral("Same as --gpu=off."));
    const QCommandLineOption set(QStringLiteral("set"),
                                 QStringLiteral("Override a setting: --set key=value (repeatable)."),
                                 QStringLiteral("key=value"));
    QCommandLineOption pgo(QStringLiteral("pgo-scenario"), QStringLiteral("Run the scripted PGO scenario and exit."));
    pgo.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption screenshot(QStringLiteral("screenshot"), QStringLiteral("Save a window capture and exit."),
                                  QStringLiteral("file"));
    screenshot.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption page(QStringLiteral("page"), QStringLiteral("Initial page."), QStringLiteral("id"));
    page.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption smoke(QStringLiteral("smoke-test"), QStringLiteral("Visit all pages and exit."));
    smoke.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption navigate(QStringLiteral("navigate"), QStringLiteral("Switch page after startup."),
                                QStringLiteral("id"));
    navigate.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption artwork(QStringLiteral("artwork"), QStringLiteral("Use an image file as the artwork."),
                               QStringLiteral("file"));
    artwork.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption play(QStringLiteral("play"), QStringLiteral("Play a SoundCloud link."), QStringLiteral("url"));
    play.setFlags(QCommandLineOption::HiddenFromHelp);
    parser.addOptions(
        {config, print, reset, safe, disableGpu, set, pgo, screenshot, page, smoke, navigate, artwork, play});

    std::vector<QCommandLineOption> aliasOptions;
    for (const settings::Definition& def : schema.definitions()) {
        if (!def.cliAlias.empty()) {
            const QString name = QString::fromLatin1(def.cliAlias.data(), static_cast<qsizetype>(def.cliAlias.size()));
            aliasOptions.emplace_back(
                name,
                QStringLiteral("Shortcut for --set %1=<value>.")
                    .arg(QString::fromLatin1(def.key.data(), static_cast<qsizetype>(def.key.size()))),
                QStringLiteral("value"));
            parser.addOption(aliasOptions.back());
        }
    }
    parser.process(app);

    CommandLine cli;
    cli.configPath = parser.value(config);
    cli.printConfig = parser.isSet(print);
    cli.resetConfig = parser.isSet(reset);
    cli.safeMode = parser.isSet(safe);
    cli.pgoScenario = parser.isSet(pgo);
    cli.screenshot = parser.value(screenshot);
    cli.page = parser.value(page);
    cli.smokeTest = parser.isSet(smoke);
    cli.navigate = parser.value(navigate);
    cli.artwork = parser.value(artwork);
    cli.play = parser.value(play);
    // Walk the flags in the order they were given, so the later of two flags for one setting wins.
    using Kind = settings::CommandLineOverride::Kind;
    QHash<QString, qsizetype> occurrence;
    for (const QString& name : parser.optionNames()) {
        const qsizetype nth = occurrence[name]++;
        if (set.names().contains(name)) {
            const QStringList values = parser.values(set);
            if (nth < values.size()) {
                cli.overrides.append({Kind::Set, values.at(nth)});
            }
        } else if (disableGpu.names().contains(name)) {
            cli.overrides.append({Kind::Alias, QStringLiteral("gpu=off")});
        } else if (std::ranges::any_of(
                       aliasOptions, [&](const QCommandLineOption& option) { return option.names().contains(name); })) {
            const QStringList values = parser.values(name);
            if (nth < values.size()) {
                cli.overrides.append({Kind::Alias, name + u'=' + values.at(nth)});
            }
        }
    }
    return cli;
}

void printUtf8(const QString& text)
{
#ifdef NOCTARA_OS_WINDOWS
    if (::_fileno(stdout) < 0) {
        return;
    }
#endif
    const QByteArray bytes = text.toUtf8();
    (void)std::fwrite(bytes.constData(), 1, static_cast<std::size_t>(bytes.size()), stdout);
}

void writeStderrLine(std::string_view text) noexcept
{
#ifdef NOCTARA_OS_WINDOWS
    if (::_fileno(stderr) < 0) {
        return;
    }
#endif
    (void)std::fwrite(text.data(), 1, text.size(), stderr);
    (void)std::fputc('\n', stderr);
    (void)std::fflush(stderr);
}

ui::Availability availability(const gfx::GraphicsDecision& decision, const net::CurlFeatures& curl)
{
    ui::Availability availability;
    if (!curl.http3) {
        availability.disabledOptions[QStringLiteral("network.connection.http_version")].insert(
            QStringLiteral("3"), QT_TRANSLATE_NOOP("Settings", "The installed libcurl was built without HTTP/3."));
    }
    if (!curl.httpsProxy) {
        availability.disabledOptions[QStringLiteral("network.proxy.type")].insert(
            QStringLiteral("https"),
            QT_TRANSLATE_NOOP("Settings", "The installed libcurl was built without support for HTTPS proxies."));
    }
    if (!decision.hardware) {
        static const char* const reason =
            QT_TRANSLATE_NOOP("Settings", "Needs hardware acceleration, which is currently off.");
        auto& glass = availability.disabledOptions[QStringLiteral("appearance.glass.style")];
        glass.insert(QStringLiteral("kawase"), reason);
        glass.insert(QStringLiteral("gaussian"), reason);
        availability.disabledOptions[QStringLiteral("appearance.glass.surface")].insert(QStringLiteral("liquid"),
                                                                                        reason);
        availability.disabledSettings.insert(QStringLiteral("appearance.glass.blur_strength"), reason);
        availability.disabledSettings.insert(QStringLiteral("appearance.backdrop.animate"), reason);
        availability.disabledSettings.insert(QStringLiteral("appearance.glass.quality"), reason);
    } else if (!decision.liquidGlassAllowed) {
        availability.disabledOptions[QStringLiteral("appearance.glass.surface")].insert(
            QStringLiteral("liquid"), QT_TRANSLATE_NOOP("Settings", "Not available on this graphics device."));
    }
    return availability;
}

// Visits every page and settings category, rendering each, then exits with 0 only if nothing logged a
// warning. Used by `xmake smoke` (software and hardware renderers, both themes, both languages).
void runSmokeTest(const QQmlApplicationEngine& engine, const ui::SettingsController& settingsUi)
{
    QObject* root = engine.rootObjects().constFirst();
    auto* window = qobject_cast<QQuickWindow*>(root);
    QStringList steps{QStringLiteral("home"),    QStringLiteral("search"),   QStringLiteral("library"),
                      QStringLiteral("likes"),   QStringLiteral("history"),  QStringLiteral("charts"),
                      QStringLiteral("profile"), QStringLiteral("downloads")};
    for (const QVariant& category : settingsUi.categories()) {
        steps.append(QStringLiteral("settings/") + category.toMap().value(QStringLiteral("id")).toString());
    }
    const int baseline = log::warningCount();
    // The player bar and the queue drawer appear without a track, so their software and GPU paths render too.
    root->setProperty("playerPreview", true);
    steps.append(QStringLiteral("queue"));
    steps.append(QStringLiteral("cheat-sheet"));
    steps.append(QStringLiteral("full-player"));
    steps.append(QStringLiteral("discovery-detail"));
    steps.append(QStringLiteral("track-page"));
    steps.append(QStringLiteral("user-page"));
    const auto index = std::make_shared<qsizetype>(0);
    auto* timer = new QTimer(root);  // NOLINT(cppcoreguidelines-owning-memory): owned by its QObject parent
    timer->setInterval(150);
    QObject::connect(timer, &QTimer::timeout, root, [=] {
        if (window != nullptr) {
            (void)window->grabWindow();  // force a full render of the current step
        }
        if (*index == steps.size()) {
            const int warnings = log::warningCount() - baseline;
            writeStderrLine(std::format("smoke test: {} steps, {} warnings", steps.size(), warnings));
            QCoreApplication::exit(warnings == 0 ? 0 : 2);
            return;
        }
        const QString& step = steps.at((*index)++);
        if (step == u"queue") {
            root->setProperty("queuePanel", true);
            return;
        }
        if (step == u"cheat-sheet") {
            root->setProperty("cheatSheet", true);
            return;
        }
        if (step == u"full-player") {
            root->setProperty("cheatSheet", false);
            root->setProperty("fullPlayer", true);
            return;
        }
        if (step == u"discovery-detail") {
            QMetaObject::invokeMethod(root, "openDiscovery", Q_ARG(QVariant, QStringLiteral("daily-drops")));
            return;
        }
        if (step == u"track-page") {
            // A detail page; without a network or account it shows its error state, which must render cleanly too.
            root->setProperty("fullPlayer", false);
            QMetaObject::invokeMethod(root, "openTrack", Q_ARG(QVariant, QVariant::fromValue<qint64>(1)));
            return;
        }
        if (step == u"user-page") {
            QMetaObject::invokeMethod(root, "openUser", Q_ARG(QVariant, QVariant::fromValue<qint64>(1)));
            return;
        }
        root->setProperty("page", step.section(u'/', 0, 0));
        if (step.contains(u'/')) {
            root->setProperty("settingsCategory", step.section(u'/', 1, 1));
        }
    });
    timer->start();
}

}  // namespace

int main(int argc, char** argv)
{
    QElapsedTimer sinceStart;  // for the "first frame" log line (docs/performance.md)
    sinceStart.start();
    NOCTARA_TRACE_INSTANT("main");
    gfx::RelaunchGuard relaunch;  // destroyed last: performs a requested self-exec after full shutdown
#ifdef NOCTARA_OS_WINDOWS
    const ComApartmentGuard comApartment;
#endif
    // A peer closing a connection must surface as a write error, never terminate the process.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"  // glibc's SIG_IGN
#ifndef NOCTARA_OS_WINDOWS
    (void)std::signal(SIGPIPE, SIG_IGN);
#endif
#pragma clang diagnostic pop
    log::install();
    QCoreApplication::setApplicationName(QString::fromLatin1(kAppId));
    QCoreApplication::setApplicationVersion(QStringLiteral(NOCTARA_VERSION));
    // The desktop file name makes Qt register the app id with the desktop portal, which fails (and logs a
    // warning) unless noctara.desktop is installed, e.g. when running from the build tree.
    if (!QStandardPaths::locate(QStandardPaths::ApplicationsLocation, QString::fromLatin1(kAppId) + u".desktop")
             .isEmpty()) {
        QGuiApplication::setDesktopFileName(QString::fromLatin1(kAppId));
    }

    const std::span<char*> rawArgs(argv, static_cast<std::size_t>(argc));
    // Every spelling of the help and version options (QCommandLineParser also accepts -v and --help-all).
    const bool headless = hasFlag(rawArgs, "--print-config") || hasFlag(rawArgs, "--reset-config") ||
                          hasFlag(rawArgs, "--help") || hasFlag(rawArgs, "--help-all") || hasFlag(rawArgs, "-h") ||
                          hasFlag(rawArgs, "--version") || hasFlag(rawArgs, "-v");
    // QApplication (not QGuiApplication) for the tray icon's menu; the UI itself is Qt Quick.
    const std::unique_ptr<QCoreApplication> app =
        headless ? std::make_unique<QCoreApplication>(argc, argv) : std::make_unique<QApplication>(argc, argv);

    if (auto* pool = QThreadPool::globalInstance()) {
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
        pool->setMaxThreadCount(2);
#else
        pool->setMaxThreadCount(std::clamp(QThread::idealThreadCount() / 2, 2, 4));
#endif
        pool->setExpiryTimeout(10'000);
    }

    const settings::Schema& schema = settings::Schema::builtin();
    const CommandLine cli = parseCommandLine(*app, schema);
    const AppPaths paths = AppPaths::standard();

    settings::SettingsStore store(schema);
    settings::ConfigFile config(store, cli.configPath.isEmpty() ? paths.userConfigFile() : cli.configPath,
                                paths.systemConfigFile);
    if (cli.resetConfig) {
        if (auto reset = config.resetToDefaults(); !reset) {
            writeStderrLine(std::format("reset failed: {}", reset.error().describe()));
            return 1;
        }
        printUtf8(QStringLiteral("Configuration reset; previous file kept as %1.bak\n").arg(config.path()));
        return 0;
    }
    settings::ConfigIssues issues = config.load();
    const auto environment = settings::collectEnvironment(schema, QProcessEnvironment::systemEnvironment());
    const auto commandLine = settings::collectCommandLine(schema, cli.overrides);
    store.replaceLayer(settings::Layer::Environment, environment.values);
    store.replaceLayer(settings::Layer::CommandLine, commandLine.values);
    issues.append(environment.issues);
    issues.append(commandLine.issues);
    for (const auto& issue : environment.issues + commandLine.issues) {
        qCWarning(lcSettings).noquote() << issue.logText();
    }

    if (cli.printConfig) {
        config.flush();
        printUtf8(settings::effectiveConfigReport(store));
        return 0;
    }

    // The transport cannot work without TLS and HTTP/2 in libcurl: refuse to start rather than misbehave.
    const auto curl = net::initialiseCurl();
    if (!curl) {
        writeStderrLine(std::format("noctara: {}", curl.error().describe()));
        return 1;
    }

    QGuiApplication::setWindowIcon(QIcon(QStringLiteral(":/app/noctara.svg")));

    gfx::CrashSentinel sentinel(paths.stateDir + QStringLiteral("/graphics-init.sentinel"));
    const gfx::GraphicsDecision decision = [&] {
        NOCTARA_TRACE_SCOPE("startup: graphics bootstrap");
        return gfx::bootstrapGraphics(store, sentinel, {.cacheDir = paths.cacheDir, .safeModeFlag = cli.safeMode});
    }();
    gfx::GraphicsInfo graphics(decision);

    i18n::LanguageManager languages(store);
    i18n::Formatter formatter(store, languages);
    const theme::FontFamilies fonts = theme::FontLoader::loadBundled();
    theme::Theme theme(store, fonts);
    theme.setBlurAvailable(decision.hardware, decision.liquidGlassAllowed);

    // User themes (<config>/themes/*.toml): data only, hot-reloaded; the selected one overrides tokens.
    theme::ThemeLibrary themeLibrary(store, paths.themesDir());
    QObject::connect(&themeLibrary, &theme::ThemeLibrary::activeChanged, &theme,
                     [&theme, &themeLibrary] { theme.setUserTheme(themeLibrary.active()); });
    theme.setUserTheme(themeLibrary.active(), false);  // read by the constructor: in place before the first frame
    QGuiApplication::setFont(theme.font().body);
    QObject::connect(&theme, &theme::Theme::fontsChanged, &theme,
                     [&theme] { QGuiApplication::setFont(theme.font().body); });

    theme::AccentEngine accent(store);
    accent.setActiveScheme(theme.dark() ? theme::Scheme::Dark : theme::Scheme::Light);
    QObject::connect(&theme, &theme::Theme::schemeChanged, &accent, [&theme, &accent] {
        accent.setActiveScheme(theme.dark() ? theme::Scheme::Dark : theme::Scheme::Light);
    });
    QObject::connect(&accent, &theme::AccentEngine::seedChanged, &theme,
                     [&theme](std::optional<color::OkLch> seed) { theme.setArtworkSeed(seed); });

    ui::SettingsController settingsUi(store, config, languages, &theme);
    settingsUi.setAvailability(availability(decision, *curl));
    gfx::PowerMonitor power;
    const ui::PowerStatusPresenter powerStatus(power, store, languages, settingsUi);
    // Declared before the QML engine: the window's render thread reports to it until the window is gone.
    gfx::FrameMonitor frames;
    ui::EffectsController effects(store, theme, power, frames, graphics, languages, settingsUi);
    ui::AppController appController(store, graphics, relaunch, languages);
    ui::ThemesController themesUi(themeLibrary, store, languages, &theme);
    QObject::connect(
        &themesUi, &ui::ThemesController::notice, &appController,
        [&appController](const QString& kind, const QString& message) { appController.showToast(kind, message); });
    ui::KeyboardController keyboard(store, languages, settingsUi);
    ui::LayoutController layout(store, paths.stateDir + QStringLiteral("/window.json"));
    // All HTTP goes through this service; it runs on its own thread and follows the network settings live.
    net::NetworkService network(store, net::processEnvironment(), true);
    net::NetworkMonitor networkMonitor;
    auth::SecretServiceStore secrets(paths.stateDir + QStringLiteral("/secrets"));
    ui::NetworkController networkUi(network, &networkMonitor, secrets, languages, settingsUi);
    QObject::connect(
        &networkUi, &ui::NetworkController::notice, &appController,
        [&appController](const QString& kind, const QString& message) { appController.showToast(kind, message); });
    // Caches (audio RAM + disk, images, HTTP) on their own thread; the API client will use cache.transport().
    cache::CacheService cache(store, network.transport(), paths.cacheDir);
    appController.setImageCache(cache.images());
    ui::StorageController storageUi(cache, languages, settingsUi);
    QObject::connect(
        &storageUi, &ui::StorageController::notice, &appController,
        [&appController](const QString& kind, const QString& message) { appController.showToast(kind, message); });
    // SoundCloud's api-v2 on its own thread, over the caching transport. The session token comes from auth/ (f).
    api::Session session;
    api::ApiService soundcloud(store, cache.transport(), session, paths.stateDir);
    auth::BrowserCookieSource browserCookies;
    // Browser discovery never reads cookies; Account asks for consent before importing the selected profile.
    ui::AccountController account(soundcloud.client(), session, secrets, &browserCookies);
    if (!networkUi.credentialsLoaded()) {
        account.setWaitForProxyCredentials(true);
        QObject::connect(&networkUi, &ui::NetworkController::credentialsLoadedChanged, &account,
                         [&account] { account.setProxyCredentialsReady(); });
    }
    // Files kept beside the caches, never in a root another instance holds: there, "Clear all" would delete them.
    const auto besideCaches = [&cache](const QString& name) {
        const QString root = cache.privateRoot();
        return root.isEmpty() ? QString() : root + u'/' + name;
    };
    // The account's likes, library and playlists, saved between runs (a cache: "Clear all" and sign-out remove it).
    api::SnapshotStore snapshots(besideCaches(QStringLiteral("library")));
    QObject::connect(&storageUi, &ui::StorageController::clearingAll, &storageUi, [&snapshots] { snapshots.clear(); });
    // User-added alternative sources and standalone custom tracks: permanent app data, untouched by cache clears.
    api::LocalSourceStore localSources(paths.dataDir + QStringLiteral("/sources"));
    ui::CatalogController catalog(soundcloud, account, snapshots, &localSources);
    ui::DownloadsController downloads(cache, soundcloud.client(), &catalog, &localSources);
    ui::LocalTracksController localTracks(localSources, network.transport(), paths.dataDir,
                                          [&network] { return network.config().proxy; });
    QObject::connect(
        &localTracks, &ui::LocalTracksController::notice, &appController,
        [&appController](const QString& kind, const QString& message) { appController.showToast(kind, message); });
    QObject::connect(&account, &ui::AccountController::notice, &appController, &ui::AppController::showToast);
    QObject::connect(
        &catalog, &ui::CatalogController::notice, &appController,
        [&appController](const QString& kind, const QString& message) { appController.showToast(kind, message); });

    // Native playback: the audio cache feeds FFmpeg, the mixer feeds the default output device (opened on the
    // first track). Protected tracks play in the castlabs Electron helper, started on the first one.
    media::QtAudioOutput audioOutput;
    media::NativeBackend nativePlayback(cache.audio(), audioOutput);
    drm::DrmService protectedPlayback(store, network, besideCaches(QStringLiteral("electron")),
                                      QCoreApplication::applicationDirPath(), paths.dataDir);
    ui::ElectronSignIn browserSignIn(protectedPlayback);
    account.setBrowserSignIn(&browserSignIn);
    QObject::connect(&cache, &cache::CacheService::statusChanged, &protectedPlayback,
                     [&snapshots, &protectedPlayback, &besideCaches] {
                         snapshots.setRoot(besideCaches(QStringLiteral("library")));
                         protectedPlayback.setProfileDir(besideCaches(QStringLiteral("electron")));
                     });
    QObject::connect(
        &protectedPlayback, &drm::DrmService::notice, &appController,
        [&appController](const QString& kind, const QString& message) { appController.showToast(kind, message); });
    const auto showProtectedStatus = [&settingsUi, &protectedPlayback] {
        settingsUi.setRowStatus(QString::fromLatin1(settings::keys::ProtectedEnabled), protectedPlayback.statusText());
    };
    showProtectedStatus();
    QObject::connect(&protectedPlayback, &drm::DrmService::statusChanged, &settingsUi, showProtectedStatus);
    QObject::connect(&languages, &i18n::LanguageManager::languageChanged, &settingsUi, showProtectedStatus);
    QObject::connect(&storageUi, &ui::StorageController::clearingAll, &protectedPlayback,
                     &drm::DrmService::clearProfile);
    // Once per session: protected tracks play although some network settings do not apply to them.
    QObject::connect(&protectedPlayback.host(), &drm::DrmHost::ready, &appController,
                     [&appController, &protectedPlayback, warned = false] mutable {
                         if (const QString warning = protectedPlayback.networkWarning();
                             !warning.isEmpty() && !warned) {
                             warned = true;
                             appController.showToast(QStringLiteral("warning"), warning);
                         }
                     });
    cast::CastService castService(store, cache.audio(), &localSources, &network.transport());
    QObject::connect(
        &castService, &cast::CastService::notice, &appController,
        [&appController](const QString& kind, const QString& message) { appController.showToast(kind, message); });
    const auto showCastStatus = [&settingsUi, &castService] {
        settingsUi.setRowStatus(QString::fromLatin1(settings::keys::CastEnabled), castService.statusText());
    };
    showCastStatus();
    QObject::connect(&castService, &cast::CastService::statusChanged, &settingsUi, showCastStatus);
    QObject::connect(&languages, &i18n::LanguageManager::languageChanged, &settingsUi, showCastStatus);

    media::PlaybackController player({.settings = store,
                                      .api = soundcloud.client(),
                                      .cache = &cache,
                                      .native = nativePlayback,
                                      .protectedBackend = &protectedPlayback.backend(),
                                      .castBackend = &castService.backend(),
                                      .localSources = &localSources,
                                      .metered = [&network] { return network.meteredActive(); },
                                      .statePath = paths.stateDir + QStringLiteral("/session.json")});
    QObject::connect(&castService, &cast::CastService::activeChanged, &player,
                     &media::PlaybackController::setCastActive);
    QObject::connect(&castService, &cast::CastService::drmFallbackRequested, &player,
                     &media::PlaybackController::fallbackCastDrmToLocal);
    player.setVisualizerEnergySaving(effects.energySaving());
    QObject::connect(&effects, &ui::EffectsController::stateChanged, &player,
                     [&effects, &player] { player.setVisualizerEnergySaving(effects.energySaving()); });
    QObject::connect(&network, &net::NetworkService::configChanged, &player,
                     [&network, &cache, &player, lastProxy = network.config().proxy] mutable {
                         const net::ProxyConfig& current = network.config().proxy;
                         if (current.mode == lastProxy.mode && current.manual == lastProxy.manual &&
                             current.bypass == lastProxy.bypass && current.bypassLocal == lastProxy.bypassLocal) {
                             return;
                         }
                         lastProxy = current;
                         cache.clear(cache::CacheService::Part::Metadata, &cache, [] {});
                         player.invalidateBlockedTracks();
                     });
    QObject::connect(&player, &media::PlaybackController::problem, &appController, [&appController](int code) {
        appController.showToast(QStringLiteral("error"), i18n::errorMessage(static_cast<ErrorCode>(code)));
    });
    // The current track's cover drives the accent palette and the backdrop. When the window is minimized or hidden
    // in the tray, skip cover decodes and analysis until the window is presented again.
    struct AccentFetchState {
        bool deferred = false;
        net::RequestHandle handle;
    };
    const auto accentFetch = std::make_shared<AccentFetchState>();
    const auto updateAccentArtwork = [&player, &accent, &cache, &localSources, accentFetch] {
        const QString url = player.artworkUrl();
        if (url.isEmpty()) {
            accentFetch->deferred = false;
            accentFetch->handle.cancel();
            return;
        }
        if (!accent.uiVisible()) {
            accentFetch->deferred = true;
            accentFetch->handle.cancel();
            return;
        }
        accentFetch->deferred = false;
        accentFetch->handle.cancel();
        const QUrl parsed(url);
        if (parsed.isLocalFile()) {
            const QString localPath = parsed.toLocalFile();
            if (localSources.ownsCoverFile(localPath)) {
                QThreadPool::globalInstance()->start([&accent, &player, localPath, url] {
                    QImage img(localPath);
                    if (img.isNull()) {
                        return;
                    }
                    handoff::post(&accent, [&accent, &player, url, img = std::move(img)] {
                        if (url == player.artworkUrl()) {
                            accent.setArtwork(url, img);
                        }
                    });
                });
            }
            return;
        }
        accentFetch->handle =
            cache.images().request(parsed, QSize(500, 500), &accent, [&accent, &player, url](Result<QImage> image) {
                if (image && url == player.artworkUrl()) {
                    accent.setArtwork(url, *image);
                }
            });
    };
    QObject::connect(&player, &media::PlaybackController::trackChanged, &accent, updateAccentArtwork);
    QObject::connect(&accent, &theme::AccentEngine::uiVisibleChanged, &accent,
                     [&accent, accentFetch, updateAccentArtwork] {
                         if (accent.uiVisible() && accentFetch->deferred) {
                             updateAccentArtwork();
                         }
                     });
    QString runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtimeDir.isEmpty()) {
        runtimeDir = paths.cacheDir;
    }
    media::CoverFiles coverFiles(cache.images(), runtimeDir + QStringLiteral("/noctara/covers-") +
                                                     QString::number(QCoreApplication::applicationPid()));
    QPointer<QQuickWindow> mainWindow;
    const auto showWindow = [&mainWindow] {
        if (mainWindow) {
            mainWindow->show();
            mainWindow->raise();
            mainWindow->requestActivate();
        }
    };
#ifdef NOCTARA_OS_LINUX
    media::MprisService mpris(player, &coverFiles);
    mpris.setEnabled(store.boolValue(settings::keys::MediaControls));
    QObject::connect(&store, &settings::SettingsStore::valueChanged, &mpris, [&mpris, &store](const QString& key) {
        if (key == QLatin1StringView(settings::keys::MediaControls)) {
            mpris.setEnabled(store.boolValue(settings::keys::MediaControls));
        }
    });
    // Another app (a video in the browser) started playing: pause, when that is wanted.
    // Only stay subscribed to session D-Bus while we are actually playing (zero bus wakeups while paused/idle).
    media::OtherPlayers otherPlayers(QDBusConnection::sessionBus());
    const auto syncOtherPlayers = [&otherPlayers, &store, &player] {
        otherPlayers.setEnabled(store.boolValue(settings::keys::PauseForOthers) && player.playing());
    };
    syncOtherPlayers();
    QObject::connect(&store, &settings::SettingsStore::valueChanged, &otherPlayers,
                     [syncOtherPlayers](const QString& key) {
                         if (key == QLatin1StringView(settings::keys::PauseForOthers)) {
                             syncOtherPlayers();
                         }
                     });
    QObject::connect(&player, &media::PlaybackController::stateChanged, &otherPlayers, syncOtherPlayers);
    QObject::connect(&otherPlayers, &media::OtherPlayers::startedPlaying, &player, [&player] {
        if (player.playing()) {
            player.pause();
        }
    });
    QObject::connect(&mpris, &media::MprisService::raiseRequested, &mpris, showWindow);
#elif defined(NOCTARA_OS_MACOS)
    media::MacMediaSession mediaSession(player, &coverFiles);
    mediaSession.setEnabled(store.boolValue(settings::keys::MediaControls));
    QObject::connect(&store, &settings::SettingsStore::valueChanged, &mediaSession,
                     [&mediaSession, &store](const QString& key) {
                         if (key == QLatin1StringView(settings::keys::MediaControls)) {
                             mediaSession.setEnabled(store.boolValue(settings::keys::MediaControls));
                         }
                     });
    // Clicking the Dock icon while the window is hidden in the menu bar re-opens it.
    class DockReopenFilter final : public QObject {
    public:
        explicit DockReopenFilter(std::function<void()> onReopen, QObject* parent = nullptr)
            : QObject(parent)
            , m_onReopen(std::move(onReopen))
        {
        }

    protected:
        bool eventFilter(QObject* watched, QEvent* event) override
        {
            if (event->type() == QEvent::ApplicationActivate && m_onReopen) {
                m_onReopen();
            }
            return QObject::eventFilter(watched, event);
        }

    private:
        std::function<void()> m_onReopen;
    };
    DockReopenFilter dockReopen([&mainWindow, showWindow] {
        if (mainWindow && !mainWindow->isVisible()) {
            showWindow();
        }
    });
    app->installEventFilter(&dockReopen);
#elif defined(NOCTARA_OS_WINDOWS)
    media::WinMediaSession mediaSession(player, &coverFiles);
    mediaSession.setEnabled(store.boolValue(settings::keys::MediaControls));
    QObject::connect(&store, &settings::SettingsStore::valueChanged, &mediaSession,
                     [&mediaSession, &store](const QString& key) {
                         if (key == QLatin1StringView(settings::keys::MediaControls)) {
                             mediaSession.setEnabled(store.boolValue(settings::keys::MediaControls));
                         }
                     });
#endif
    ui::TrayIcon tray(player, store, languages);
    QObject::connect(&tray, &ui::TrayIcon::showRequested, &tray, showWindow);
    // Hidden in a tray that went away: there would be no way back to the window.
    QObject::connect(&tray, &ui::TrayIcon::lost, &tray, [&mainWindow, showWindow] {
        if (mainWindow && !mainWindow->isVisible()) {
            showWindow();
        }
    });
    QObject::connect(&keyboard, &ui::KeyboardController::globalActivated, &player,
                     [&player, showWindow](const QString& action) {
                         if (action == u"play_pause") {
                             player.playPause();
                         } else if (action == u"next") {
                             player.next();
                         } else if (action == u"previous") {
                             player.previous();
                         } else if (action == u"show") {
                             showWindow();
                         }
                     });
    // Not const: its slots update its own members, which would modify a const object.
    // NOLINTNEXTLINE(misc-const-correctness)
    ui::TrackNotifier notifier(player, store, &coverFiles,
                               [&mainWindow] { return mainWindow && mainWindow->isActive(); });
    QObject::connect(&config, &settings::ConfigFile::reloadIssues, &appController,
                     &ui::AppController::reportConfigIssues);
    QObject::connect(&config, &settings::ConfigFile::saveFailed, &appController,
                     &ui::AppController::reportConfigSaveFailed);
#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    config.setHotReloadEnabled(true);
#endif

    auto engine = std::make_unique<QQmlApplicationEngine>();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
    engine->addImageProvider(QStringLiteral("icon"), new ui::IconProvider);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
    engine->addImageProvider(QStringLiteral("noise"), new ui::NoiseProvider);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
    engine->addImageProvider(QStringLiteral("artwork"), new ui::ArtworkProvider(accent));
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
    engine->addImageProvider(QStringLiteral("cover"), new ui::CoverImageProvider(cache.images(), &localSources));
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Theme", &theme);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Format", &formatter);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "SettingsUi", &settingsUi);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "App", &appController);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Graphics", &graphics);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Language", &languages);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Performance", &effects);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Artwork", &accent);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Network", &networkUi);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Drm", &protectedPlayback);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Cast", &castService);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Storage", &storageUi);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Catalog", &catalog);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Downloads", &downloads);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "LocalTracks", &localTracks);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Account", &account);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Player", &player);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Themes", &themesUi);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Shortcuts", &keyboard);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Layout", &layout);
    qmlRegisterSingletonInstance("Noctara", 1, 0, "Tray", &tray);
    qmlRegisterUncreatableType<models::PlaylistDetail>("Noctara", 1, 0, "PlaylistDetail",
                                                       QStringLiteral("Provided by Catalog"));
    qmlRegisterUncreatableType<models::UserDetail>("Noctara", 1, 0, "UserDetail",
                                                   QStringLiteral("Provided by Catalog"));
    qmlRegisterUncreatableType<models::TrackDetail>("Noctara", 1, 0, "TrackDetail",
                                                    QStringLiteral("Provided by Catalog"));
    qmlRegisterUncreatableType<models::CommentModel>("Noctara", 1, 0, "CommentModel",
                                                     QStringLiteral("Provided by Catalog"));
    qmlRegisterUncreatableType<media::QueueModel>("Noctara", 1, 0, "QueueModel", QStringLiteral("Provided by Player"));
    qmlRegisterType<ui::WaveformItem>("Noctara", 1, 0, "WaveformItem");
    qmlRegisterType<ui::DiscoveryWaveItem>("Noctara", 1, 0, "DiscoveryWaveItem");
    qmlRegisterType<ui::FocusDismiss>("Noctara", 1, 0, "FocusDismiss");
    qmlRegisterUncreatableType<ui::SmoothScroll>("Noctara", 1, 0, "SmoothScroll",
                                                 QStringLiteral("SmoothScroll is an attached property"));
    qmlRegisterType<models::CollectionFilter>("Noctara", 1, 0, "CollectionFilter");
    qmlRegisterUncreatableType<models::CollectionModel>("Noctara", 1, 0, "CollectionModel",
                                                        QStringLiteral("Provided by Catalog"));
    qmlRegisterUncreatableType<ui::SettingsModel>("Noctara", 1, 0, "SettingsModel",
                                                  QStringLiteral("Provided by SettingsUi"));
    // Registered as a type as well so QML can use its State enum (AccountController.SignedIn); the instance is
    // the Account singleton above.
    qmlRegisterUncreatableType<ui::AccountController>("Noctara", 1, 0, "AccountController",
                                                      QStringLiteral("Provided by Account"));
    QObject::connect(&languages, &i18n::LanguageManager::languageChanged, engine.get(), &QQmlEngine::retranslate);

    // Scripted runs (smoke tests, screenshots) start the same way every time.
    const bool scripted = cli.smokeTest || !cli.screenshot.isEmpty();
    {
        // "settings/appearance" opens a settings category directly.
        const QString start = cli.page.isEmpty() ? (scripted ? QStringLiteral("home") : layout.startPage()) : cli.page;
        QVariantMap initial{{QStringLiteral("page"), start.section(u'/', 0, 0)}};
        if (start.contains(u'/')) {
            initial.insert(QStringLiteral("settingsCategory"), start.section(u'/', 1, 1));
        }
        engine->setInitialProperties(initial);
    }
    {
        NOCTARA_TRACE_SCOPE("startup: load Main.qml");
        engine->load(QUrl(QStringLiteral("qrc:/qml/Main.qml")));
    }
    if (engine->rootObjects().isEmpty()) {
        return 1;
    }
    if (auto* window = qobject_cast<QQuickWindow*>(engine->rootObjects().constFirst())) {
        mainWindow = window;
        graphics.watch(window);
        // Main.qml starts hidden so GPU timestamps can be enabled before the scene graph initialises.
        gfx::configureWindow(*window, decision, paths.cacheDir);
        frames.attach(window);
        if (!scripted) {
            layout.restore(*window);
        }
        if (!scripted && layout.startMinimized()) {
            // In the tray when there is one (the window stays hidden), otherwise minimized.
            if (!tray.active()) {
                window->showMinimized();
            }
        } else {
            window->setVisible(true);
        }
#ifdef NOCTARA_OS_WINDOWS
        // Sync Windows 10/11 native title bar dark mode with the active Noctara theme.
        const auto syncTitleBar = [window, &theme] {
            if (QGuiApplication::platformName() != u"windows") {
                return;
            }
            if (auto* hwnd = reinterpret_cast<HWND>(window->winId())) {
                const BOOL dark = theme.dark() ? TRUE : FALSE;
                constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
                (void)::DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
            }
        };
        syncTitleBar();
        QObject::connect(&theme, &theme::Theme::schemeChanged, window, syncTitleBar);
#endif
        QObject::connect(app.get(), &QCoreApplication::aboutToQuit, window, [window, &layout, scripted] {
            if (!scripted) {
                layout.remember(*window, window->property("page").toString());
            }
        });
        // --navigate a,b,c switches every 500 ms (exercises transitions and returning to earlier pages).
        const QStringList steps = cli.navigate.split(u',', Qt::SkipEmptyParts);
        for (qsizetype i = 0; i < steps.size(); ++i) {
            QTimer::singleShot(600 + static_cast<int>(i) * 500, window, [window, target = steps.at(i)] {
                if (target == u"appearance-panel") {
                    window->setProperty("appearancePanel", true);
                    return;
                }
                if (target == u"queue-panel") {
                    window->setProperty("queuePanel", true);
                    return;
                }
                if (target == u"full-player" || target == u"cheat-sheet") {
                    window->setProperty(target == u"full-player" ? "fullPlayer" : "cheatSheet", true);
                    return;
                }
                if (target.startsWith(u"track:")) {  // track:<id> opens that track's page
                    QMetaObject::invokeMethod(
                        window, "openTrack",
                        Q_ARG(QVariant, QVariant::fromValue<qint64>(target.sliced(6).toLongLong())));
                    return;
                }
                if (target.startsWith(u"user:")) {  // user:<id> opens that artist's page
                    QMetaObject::invokeMethod(
                        window, "openUser",
                        Q_ARG(QVariant, QVariant::fromValue<qint64>(target.sliced(5).toLongLong())));
                    return;
                }
                window->setProperty("page", target.section(u'/', 0, 0));
                if (target.contains(u'/')) {
                    window->setProperty("settingsCategory", target.section(u'/', 1, 1));
                }
            });
        }
        if (!cli.screenshot.isEmpty()) {
            const int delay = steps.isEmpty() ? 1500 : 600 + static_cast<int>(steps.size() - 1) * 500 + 900;
            QTimer::singleShot(delay, window, [window, path = cli.screenshot] {
                if (!window->grabWindow().save(path)) {
                    qCWarning(lcUi) << "could not save screenshot to" << path;
                }
                QCoreApplication::quit();
            });
        }
        // Disarmed on the first frame, or at once while the window waits hidden in the tray.
        gfx::coverFirstFrame(sentinel, *window, graphics, [sinceStart] {
            NOCTARA_TRACE_INSTANT("first frame");
            qCInfo(lcGfx) << "first frame" << sinceStart.elapsed() << "ms after start";
        });
    }
    QTimer::singleShot(0, &appController, [&appController, issues] { appController.reportConfigIssues(issues); });
    if (!cli.artwork.isEmpty()) {
        const QImage image(cli.artwork);
        if (image.isNull()) {
            qCWarning(lcUi) << "could not load artwork" << cli.artwork;
        }
        accent.setArtwork(cli.artwork, image);
    }
    if (cli.smokeTest) {
        runSmokeTest(*engine, settingsUi);
    }
    if (!cli.play.isEmpty()) {
        (void)api::fetch(soundcloud.client(), api::endpoints::resolve(QUrl(cli.play)), &player,
                         [&player, &appController](Result<api::Item> item) {
                             if (item) {
                                 player.playItem(*item);
                             } else {
                                 appController.showToast(QStringLiteral("error"),
                                                         i18n::errorMessage(item.error().code));
                             }
                         });
    }
    if (cli.pgoScenario) {
        QTimer::singleShot(5000, app.get(), &QCoreApplication::quit);
    }

    const int code = QCoreApplication::exec();
    // Tear down QML while we can still drain DeferredDelete events posted when in-flight async image responses cancel.
    engine.reset();
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    config.flush();
    QThreadPool::globalInstance()->waitForDone();
    return code;
}
