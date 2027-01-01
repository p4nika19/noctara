#include "ModelTester.hpp"
#include "TestUtil.hpp"
#include "api/LocalSources.hpp"
#include "mock/FakeOrigin.hpp"

#include "cache/FileOps.hpp"
#include "cache/ImageCache.hpp"
#include "gfx/FrameMonitor.hpp"
#include "gfx/GraphicsBootstrap.hpp"
#include "gfx/PowerMonitor.hpp"
#include "gfx/Relaunch.hpp"
#include "i18n/LanguageManager.hpp"
#include "media/PlaybackQueue.hpp"
#include "media/QueueModel.hpp"
#include "models/CollectionFilter.hpp"
#include "models/CollectionModel.hpp"
#include "models/Details.hpp"
#include "settings/ConfigFile.hpp"
#include "settings/Keys.hpp"
#include "settings/SettingsStore.hpp"
#include "theme/Theme.hpp"
#include "ui/AppController.hpp"
#include "ui/CoverImageProvider.hpp"
#include "ui/DiscoveryWaveItem.hpp"
#include "ui/EffectsController.hpp"
#include "ui/FocusDismiss.hpp"
#include "ui/GlobalShortcuts.hpp"
#include "ui/IconProvider.hpp"
#include "ui/LocalTracksController.hpp"
#include "ui/SettingsController.hpp"
#include "ui/SettingsModel.hpp"
#include "ui/SmoothScroll.hpp"
#include "ui/WaveformItem.hpp"

#include <QAbstractItemModelTester>
#include <QBuffer>
#include <QClipboard>
#include <QColor>
#include <QDateTime>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QJSEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>

using namespace noctara;

#ifdef NOCTARA_OS_LINUX
namespace noctara::ui {
struct GlobalShortcutsTestAccess {
    static void openSession(GlobalShortcuts& shortcuts, std::vector<GlobalShortcuts::Action> actions)
    {
        shortcuts.m_enabled = true;
        shortcuts.m_session = QStringLiteral("/org/freedesktop/portal/desktop/session/test");
        shortcuts.m_actions = std::move(actions);
    }
    static bool binding(const GlobalShortcuts& shortcuts) { return !shortcuts.m_pending.isEmpty(); }
    static void bound(GlobalShortcuts& shortcuts) { shortcuts.onBound(0, {}); }
};
}  // namespace noctara::ui

TEST_SUITE("ui.global-shortcuts")
{
    TEST_CASE("changed actions rebind an open session, including while a bind is pending")
    {
        ui::GlobalShortcuts shortcuts;
        ui::GlobalShortcutsTestAccess::openSession(shortcuts, {{QStringLiteral("play"), QStringLiteral("Play")}});
        shortcuts.setEnabled(true, {{QStringLiteral("next"), QStringLiteral("Next")}});
        CHECK(ui::GlobalShortcutsTestAccess::binding(shortcuts));

        shortcuts.setEnabled(true, {{QStringLiteral("previous"), QStringLiteral("Previous")}});
        ui::GlobalShortcutsTestAccess::bound(shortcuts);
        CHECK(ui::GlobalShortcutsTestAccess::binding(shortcuts));
    }
}
#endif

TEST_SUITE("ui.effects")
{
    TEST_CASE("the quality governor keeps measuring at Solid and brings the blur back when there is headroom")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        REQUIRE(store.setUserValue(settings::keys::EnergySaving, QStringLiteral("off")));
        i18n::LanguageManager languages(store);
        ui::SettingsController settingsUi(store, config, languages);
        theme::Theme theme(store, {});
        gfx::PowerMonitor power;
        gfx::FrameMonitor frames;
        gfx::GraphicsDecision decision;
        decision.hardware = true;
        const gfx::GraphicsInfo graphics(decision);
        gfx::GovernorConfig governor;
        governor.upCooldownS = 0.0;  // the controller's clock is real time
        ui::EffectsController effects(store, theme, power, frames, graphics, languages, settingsUi, governor);
        REQUIRE(theme.glass().style == u"kawase");

        gfx::FrameWindowStats overloaded;
        overloaded.frames = 60;
        overloaded.gpuP90Ms = 20.0;
        for (int window = 0; window < 8; ++window) {
            Q_EMIT frames.measured(overloaded, 50.0);
        }
        REQUIRE(effects.tier() == u"solid");
        REQUIRE_FALSE(theme.glass().blurred);

        gfx::FrameWindowStats healthy = overloaded;
        healthy.gpuP90Ms = 2.0;
        for (int window = 0; window < 5; ++window) {
            Q_EMIT frames.measured(healthy, 60.0);
        }
        CHECK(effects.tier() == u"kawase");
        CHECK(theme.glass().style == u"kawase");
    }
}

TEST_SUITE("ui.artwork")
{
    TEST_CASE("artwork actions use the image cache for the clipboard and saving")
    {
        settings::SettingsStore store(settings::Schema::builtin());
        gfx::GraphicsInfo graphics(gfx::GraphicsDecision{});
        gfx::RelaunchGuard relaunch;
        i18n::LanguageManager languages(store);
        test::FakeOrigin origin;
        cache::ImageCache images(origin, cache::FileOps::posix(), 16 << 20);
        ui::AppController app(store, graphics, relaunch, languages);
        app.setImageCache(images);

        QImage source(7, 5, QImage::Format_RGB32);
        source.fill(QColor(QStringLiteral("#3366ff")));
        QByteArray bytes;
        QBuffer buffer(&bytes);
        REQUIRE(buffer.open(QIODevice::WriteOnly));
        REQUIRE(source.save(&buffer, "PNG"));
        const QString url = QStringLiteral("https://cdn.test/artwork.png");
        test::FakeOrigin::Resource resource;
        resource.body = bytes;
        resource.type = "image/png";
        origin.serve(url, resource);
        QSignalSpy toasts(&app, &ui::AppController::toastRequested);

        QGuiApplication::clipboard()->setImage(QImage());
        app.copyArtwork(url);
        REQUIRE(test::waitUntil([] { return !QGuiApplication::clipboard()->image().isNull(); }));
        CHECK(QGuiApplication::clipboard()->image().size() == source.size());
        CHECK(QGuiApplication::clipboard()->image().pixelColor(0, 0) == source.pixelColor(0, 0));

        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("saved artwork.png"));
        app.saveArtwork(url, QUrl::fromLocalFile(path));
        REQUIRE(test::waitUntil([&] { return QFileInfo::exists(path); }));
        const QImage saved(path);
        CHECK(saved.size() == source.size());
        CHECK(saved.pixelColor(0, 0) == source.pixelColor(0, 0));
        CHECK(toasts.count() == 2);
        CHECK(toasts.at(0).at(0).toString() == u"success");
        CHECK(toasts.at(1).at(0).toString() == u"success");
    }

    TEST_CASE("artwork save rejects a non-local destination")
    {
        settings::SettingsStore store(settings::Schema::builtin());
        gfx::GraphicsInfo graphics(gfx::GraphicsDecision{});
        gfx::RelaunchGuard relaunch;
        i18n::LanguageManager languages(store);
        ui::AppController app(store, graphics, relaunch, languages);
        QSignalSpy toasts(&app, &ui::AppController::toastRequested);

        app.saveArtwork(QStringLiteral("https://cdn.test/artwork.png"), QUrl(QStringLiteral("https://example.test/a")));
        REQUIRE(toasts.count() == 1);
        CHECK(toasts.at(0).at(0).toString() == u"error");
    }
}

TEST_SUITE("ui.settings")
{
    TEST_CASE("generated pages cover every schema entry exactly once (no orphan or missing rows)")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);
        controller.setShowAdvanced(true);  // every row, advanced ones included

        std::set<QString> seen;
        for (const QVariant& entry : controller.categories()) {
            const QString id = entry.toMap().value(QStringLiteral("id")).toString();
            CHECK_FALSE(entry.toMap().value(QStringLiteral("label")).toString().isEmpty());
            if (id == u"about") {
                continue;
            }
            ui::SettingsModel* page = controller.page(id);
            REQUIRE(page != nullptr);
            CHECK(page == controller.page(id));  // lazily created once
            for (int row = 0; row < page->rowCount(); ++row) {
                const QString key = page->data(page->index(row), ui::SettingsModel::KeyRole).toString();
                CHECK(seen.insert(key).second);
                CHECK_FALSE(page->data(page->index(row), ui::SettingsModel::LabelRole).toString().isEmpty());
            }
        }
        for (const settings::Definition& def : store.schema().definitions()) {
            if (!def.configOnly()) {
                CHECK(seen.contains(QString::fromLatin1(def.key.data(), static_cast<qsizetype>(def.key.size()))));
            }
        }
    }

    TEST_CASE("an address pasted with stray whitespace or invisible characters is accepted")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);
        const QString key = QStringLiteral("network.dns.doh_url");
        const QString address = QStringLiteral("https://abc123.cloudflare-gateway.com/dns-query");

        CHECK(controller.setValue(key, address).isEmpty());
        CHECK(store.stringValue(settings::keys::DohUrl) == address);
        const QStringList variants{address + u' ',          u' ' + address,          address + u'\t',
                                   address + QChar(0x200B), QChar(0xFEFF) + address, address + QChar(0x00A0)};
        for (const QString& pasted : variants) {
            REQUIRE(controller.setValue(key, QStringLiteral("https://other.example/dns-query")).isEmpty());
            CHECK(controller.setValue(key, pasted).isEmpty());
            CHECK(store.stringValue(settings::keys::DohUrl) == address);
        }
        CHECK_FALSE(controller.setValue(key, QStringLiteral("not an address")).isEmpty());
        CHECK(store.stringValue(settings::keys::DohUrl) == address);
    }

    TEST_CASE("the sidebar lists only categories with a row to show")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);
        const auto ids = [&] {
            std::set<QString> out;
            for (const QVariant& entry : controller.categories()) {
                out.insert(entry.toMap().value(QStringLiteral("id")).toString());
            }
            return out;
        };
        const auto checkEveryPageShowsARow = [&] {
            for (const QString& id : ids()) {
                if (id == u"about" || id == u"accounts") {
                    continue;  // custom panes
                }
                ui::SettingsModel* page = controller.page(id);
                REQUIRE(page != nullptr);
                bool shown = false;
                for (int row = 0; row < page->rowCount(); ++row) {
                    shown = shown || page->data(page->index(row), ui::SettingsModel::ShownRole).toBool();
                }
                CHECK_MESSAGE(shown, id.toStdString());
            }
        };

        checkEveryPageShowsARow();  // e.g. Library & Content, whose only row is advanced, is left out
        const std::size_t basic = ids().size();

        int changes = 0;
        QObject::connect(&controller, &ui::SettingsController::categoriesChanged, [&] { ++changes; });
        controller.setShowAdvanced(true);
        CHECK(changes == 1);
        CHECK(ids().size() > basic);
        checkEveryPageShowsARow();
    }

    TEST_CASE("a value from the system config counts as the default: reset has nothing to undo")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);
        const std::size_t style = *store.schema().indexOf(settings::keys::GlassStyle);
        store.replaceLayer(settings::Layer::System, {{style, QStringLiteral("solid")}});
        ui::SettingsModel* page = controller.page(QStringLiteral("appearance"));
        REQUIRE(page != nullptr);
        const auto isDefault = [page] {
            for (int row = 0; row < page->rowCount(); ++row) {
                if (page->data(page->index(row), ui::SettingsModel::KeyRole).toString() ==
                    QLatin1StringView(settings::keys::GlassStyle)) {
                    return page->data(page->index(row), ui::SettingsModel::IsDefaultRole).toBool();
                }
            }
            FAIL("missing row");
            return false;
        };

        CHECK(isDefault());  // no reset button: resetting would leave "solid" in place
        REQUIRE(store.setUserValue(settings::keys::GlassStyle, QStringLiteral("gaussian")).has_value());
        CHECK_FALSE(isDefault());
        controller.reset(QString::fromLatin1(settings::keys::GlassStyle));
        CHECK(store.stringValue(settings::keys::GlassStyle) == u"solid");
        CHECK(isDefault());
    }

    TEST_CASE("edits, validation messages, search and restart tracking")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);

        CHECK(controller.setValue(QStringLiteral("appearance.text.ui_scale"), 125.0).isEmpty());
        CHECK(store.intValue(settings::keys::UiScale) == 125);
        CHECK_FALSE(controller.setValue(QStringLiteral("appearance.text.ui_scale"), 900.0).isEmpty());
        CHECK_FALSE(
            controller.setValue(QStringLiteral("appearance.text.ui_scale"), std::numeric_limits<double>::infinity())
                .isEmpty());
        CHECK_FALSE(controller.setValue(QStringLiteral("appearance.text.ui_scale"), 1e308).isEmpty());
        CHECK(store.intValue(settings::keys::UiScale) == 125);

        CHECK_FALSE(controller.restartPending());
        CHECK(controller.setValue(QStringLiteral("performance.gpu.acceleration"), QStringLiteral("off")).isEmpty());
        CHECK(controller.restartPending());
        controller.reset(QStringLiteral("performance.gpu.acceleration"));
        CHECK_FALSE(controller.restartPending());

        controller.setSearchText(QStringLiteral("blur"));
        CHECK(controller.searchResults()->rowCount() >= 1);
        controller.setSearchText(QStringLiteral("zzzz-nothing"));
        CHECK(controller.searchResults()->rowCount() == 0);
    }

    TEST_CASE("dependent rows are hidden until their condition holds")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);
        ui::SettingsModel* page = controller.page(QStringLiteral("appearance"));
        REQUIRE(page != nullptr);

        const auto shown = [page](const char* key) {
            for (int row = 0; row < page->rowCount(); ++row) {
                if (page->data(page->index(row), ui::SettingsModel::KeyRole).toString() == QLatin1StringView(key)) {
                    return page->data(page->index(row), ui::SettingsModel::ShownRole).toBool();
                }
            }
            FAIL("missing row");
            return false;
        };
        CHECK_FALSE(shown("appearance.accent.color"));
        REQUIRE(store.setUserValue(settings::keys::AccentAdaptive, false).has_value());
        CHECK(shown("appearance.accent.color"));
        CHECK_FALSE(shown("appearance.text.heading_font"));  // advanced
        controller.setShowAdvanced(true);
        CHECK(shown("appearance.text.heading_font"));
    }

    TEST_CASE("a value change refreshes only value-dependent roles; a language change refreshes every role")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);
        ui::SettingsModel* page = controller.page(QStringLiteral("appearance"));
        REQUIRE(page != nullptr);
        QSignalSpy changed(page, &QAbstractItemModel::dataChanged);

        REQUIRE(store.setUserValue(settings::keys::GlassOpacity, 0.3).has_value());
        REQUIRE(changed.count() == 1);
        const auto roles = changed.at(0).at(2).value<QList<int>>();
        CHECK(std::set<int>(roles.begin(), roles.end()) ==
              std::set<int>{ui::SettingsModel::ValueRole, ui::SettingsModel::IsDefaultRole,
                            ui::SettingsModel::OverriddenRole, ui::SettingsModel::OverrideHintRole,
                            ui::SettingsModel::ShownRole, ui::SettingsModel::SectionStartRole,
                            ui::SettingsModel::ThemeNoteRole});
        CHECK(changed.at(0).at(0).value<QModelIndex>().row() == 0);
        CHECK(changed.at(0).at(1).value<QModelIndex>().row() == page->rowCount() - 1);

        changed.clear();
        const QString other = languages.language() == u"ru" ? QStringLiteral("en") : QStringLiteral("ru");
        REQUIRE(store.setUserValue(settings::keys::Language, other).has_value());
        const bool fullRefresh = std::ranges::any_of(
            changed, [](const QList<QVariant>& args) { return args.at(2).value<QList<int>>().isEmpty(); });
        CHECK(fullRefresh);
    }
}

TEST_SUITE("ui.presets")
{
    TEST_CASE("a row whose parent row is hidden stays hidden (chained conditions)")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);
        ui::SettingsModel* page = controller.page(QStringLiteral("network"));
        REQUIRE(page != nullptr);
        const auto shown = [page](std::string_view key) {
            for (int row = 0; row < page->rowCount(); ++row) {
                if (page->data(page->index(row), ui::SettingsModel::KeyRole).toString() ==
                    QLatin1StringView(key.data(), static_cast<qsizetype>(key.size()))) {
                    return page->data(page->index(row), ui::SettingsModel::ShownRole).toBool();
                }
            }
            FAIL("missing row");
            return false;
        };
        // The server list depends on the preset, which only exists in custom DNS mode.
        REQUIRE(store.setUserValue(settings::keys::DnsServerPreset, QStringLiteral("custom")).has_value());
        CHECK_FALSE(shown(settings::keys::DnsServerPreset));
        CHECK_FALSE(shown(settings::keys::DnsServers));
        REQUIRE(store.setUserValue(settings::keys::DnsMode, QStringLiteral("custom")).has_value());
        CHECK(shown(settings::keys::DnsServerPreset));
        CHECK(shown(settings::keys::DnsServers));
        CHECK_FALSE(shown(settings::keys::DohUrl));
    }

    TEST_CASE("presets apply ordinary settings and are detected from the current values")
    {
        QTemporaryDir dir;
        settings::SettingsStore store(settings::Schema::builtin());
        settings::ConfigFile config(store, dir.filePath(QStringLiteral("config.toml")), {});
        i18n::LanguageManager languages(store);
        ui::SettingsController controller(store, config, languages);

        CHECK(controller.presets().size() == 3);
        CHECK(controller.currentPreset() == QStringLiteral("auto"));  // the default theme mode follows the system

        CHECK(controller.setValue(QStringLiteral("appearance.glass.buttons"), QStringLiteral("liquid")).isEmpty());
        controller.applyPreset(QStringLiteral("frost"));
        CHECK(controller.currentPreset() == QStringLiteral("frost"));
        CHECK(store.stringValue(settings::keys::ThemeMode) == QStringLiteral("light"));
        // Presets change colours only: other appearance settings are left alone.
        CHECK(store.stringValue(settings::keys::ButtonMaterial) == QStringLiteral("liquid"));

        controller.applyPreset(QStringLiteral("midnight"));
        CHECK(controller.currentPreset() == QStringLiteral("midnight"));
        CHECK(controller.setValue(QStringLiteral("appearance.theme.mode"), QStringLiteral("system")).isEmpty());
        CHECK(controller.currentPreset() == QStringLiteral("auto"));

        const QStringList drawerKeys{QStringLiteral("appearance.glow.intensity"),
                                     QStringLiteral("appearance.glass.buttons")};
        ui::SettingsModel* subset = controller.subset(drawerKeys);
        REQUIRE(subset != nullptr);
        CHECK(subset->rowCount() == 2);
        CHECK(subset == controller.subset(drawerKeys));
        controller.resetKeys(drawerKeys);
        CHECK(store.stringValue(settings::keys::ButtonMaterial) == QStringLiteral("frosted"));
    }
}

TEST_SUITE("ui.icons")
{
    TEST_CASE("SVG tinting replaces currentColor and stroke width")
    {
        const QByteArray svg = R"(<svg stroke="currentColor" stroke-width="2"><path d="M0 0"/></svg>)";
        const QByteArray tinted = ui::IconProvider::tintSvg(svg, QColor(QStringLiteral("#336699")), 1.5);
        CHECK(tinted.contains("stroke=\"#336699\""));
        CHECK(tinted.contains("stroke-width=\"1.5\""));
        CHECK_FALSE(tinted.contains("currentColor"));
        const QByteArray translucent = ui::IconProvider::tintSvg(svg, QColor(0x33, 0x66, 0x99, 128), 2.0);
        CHECK(translucent.contains("opacity="));
    }
}

namespace {

namespace stub {

using Factory = std::function<QJSValue(QJSEngine*)>;

std::map<QString, Factory>& factories()
{
    static std::map<QString, Factory> registry;
    return registry;
}

// Makes the Noctara singleton `name` whatever `factory` returns, in every engine created from now on. Each name
// is registered with QML once; later calls only swap the factory.
void singleton(const char* name, Factory factory)
{
    static std::set<QString> registered;
    const QString key = QString::fromLatin1(name);
    factories()[key] = std::move(factory);
    if (registered.insert(key).second) {
        qmlRegisterSingletonType("Noctara", 1, 0, name,
                                 [key](QQmlEngine*, QJSEngine* js) { return factories().at(key)(js); });
    }
}

void singleton(const char* name, const QString& source)
{
    singleton(name, [source](QJSEngine* js) { return js->evaluate(source); });
}

void ensureSingleton(const char* name, const QString& source)
{
    const QString key = QString::fromLatin1(name);
    if (!factories().contains(key)) {
        singleton(name, source);
    }
}

}  // namespace stub

// Solid squares in the requested colour, loaded asynchronously like the real icon provider.
class SolidIconProvider : public QQuickImageProvider {
public:
    SolidIconProvider()
        : QQuickImageProvider(QQuickImageProvider::Image, QQmlImageProviderBase::ForceAsynchronousImageLoading)
    {
    }

    QImage requestImage(const QString& id, QSize* size, const QSize& /*requestedSize*/) override
    {
        const QString colour = QUrl::fromPercentEncoding(id.section(u'=', 1, 1).section(u'&', 0, 0).toLatin1());
        QImage image(4, 4, QImage::Format_ARGB32_Premultiplied);
        image.fill(QColor::fromString(colour));
        if (size != nullptr) {
            *size = image.size();
        }
        return image;
    }
};

// Icon.qml with a stub Theme singleton (only the tokens it reads).
struct IconHarness {
    QQmlEngine engine;
    std::unique_ptr<QObject> icon;

    IconHarness()
    {
        stub::singleton("Theme", QStringLiteral("({targetColors: {iconPrimary: '#101010'}, space: {iconSize: 16}, "
                                                "iconStroke: 1.5, motion: {normal: 0}})"));
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
        engine.addImageProvider(QStringLiteral("icon"), new SolidIconProvider);
        QQmlComponent component(&engine,
                                QUrl::fromLocalFile(QStringLiteral(NOCTARA_SOURCE_DIR "/src/qml/components/Icon.qml")));
        icon.reset(component.createWithInitialProperties({{QStringLiteral("name"), QStringLiteral("play")}}));
        REQUIRE_MESSAGE(icon != nullptr, component.errorString());
    }

    // The colour of the layer that is currently shown (the other one is faded out).
    [[nodiscard]] QColor shownColour() const
    {
        const int current = icon->property("current").toInt();
        int index = 0;
        for (QObject* child : icon->children()) {
            if (child->inherits("QQuickImage") && index++ == current) {
                const QString source = child->property("source").toUrl().toString();
                return QColor::fromString(
                    QUrl::fromPercentEncoding(source.section(u'=', 1, 1).section(u'&', 0, 0).toLatin1()));
            }
        }
        return {};
    }

    void setColour(const char* colour) const
    {
        icon->setProperty("color", QColor::fromString(QLatin1StringView(colour)));
    }
    [[nodiscard]] bool settlesOn(const char* colour) const
    {
        return test::waitUntil([&] { return shownColour() == QColor::fromString(QLatin1StringView(colour)); }, 2000);
    }
};

}  // namespace

TEST_SUITE("ui.icons")
{
    TEST_CASE("an icon always ends up showing its current colour")
    {
        IconHarness harness;
        REQUIRE(harness.settlesOn("#101010"));

        // Cold loads, then returns to colours both layers or the pixmap cache already hold.
        const std::array colours{"#ff0000", "#00ff00", "#ff0000", "#00ff00", "#0000ff", "#ff0000", "#0000ff"};
        for (const char* colour : colours) {
            harness.setColour(colour);
            CHECK_MESSAGE(harness.settlesOn(colour), colour, " shown: ", harness.shownColour().name());
        }
        // Rapid changes (selection moving across items, theme crossfade): only the last colour matters.
        for (int round = 0; round < 20; ++round) {
            for (const char* colour : colours) {
                harness.setColour(colour);
            }
            if (round % 3 == 0) {
                QCoreApplication::processEvents();
            }
            harness.setColour(colours.at(static_cast<std::size_t>(round) % colours.size()));
            CHECK(harness.settlesOn(colours.at(static_cast<std::size_t>(round) % colours.size())));
        }
    }
}

namespace {

// Every token the components read, with quiet values: no blur, flat surfaces, instant motion except `slow`.
// Main buttons are drawn "like other buttons" (not accent-filled).
constexpr auto kThemeStub = R"js(({
    scale: 1, dark: true, coverShape: 'rounded', iconStroke: 1.5,
    colors: {
        accent: '#3366ff', accentContainer: '#223366', accentDeep: '#2244aa', accentLight: '#88aaff',
        accentText: '#6688ff', onAccent: '#ffffff', onAccentContainer: '#ffffff',
        backdrop: '#000000', danger: '#ff4444', divider: '#333333', edge: '#444444', focusRing: '#6688ff',
        outline: '#555555', rimHighlight: '#ffffff', scrim: '#000000', selection: '#334488', shadow: '#000000',
        sheen: '#ffffff', skeletonBase: '#222222', skeletonHighlight: '#333333', solidBase: '#111111',
        solidOverlay: '#1a1a1a', solidRaised: '#161616', stateHover: '#20ffffff', statePressed: '#30ffffff',
        surfaceBase: '#111111', surfaceOverlay: '#1a1a1a', surfaceRaised: '#161616', textPrimary: '#eeeeee',
        textSecondary: '#bbbbbb', textTertiary: '#888888', warning: '#ffaa00'
    },
    targetColors: {
        accent: '#3366ff', onAccent: '#ffffff', onAccentContainer: '#ffffff', iconPrimary: '#eeeeee',
        iconSecondary: '#bbbbbb', danger: '#ff4444', success: '#44ff44', warning: '#ffaa00'
    },
    space: {
        xxs: 2, xs: 4, sm: 8, md: 12, lg: 16, xl: 24, xxl: 32, xxxl: 48, hairline: 1, focusRingWidth: 2,
        controlHeight: 40, controlHeightSmall: 32, iconSize: 20, iconSizeSmall: 16, iconSizeLarge: 28,
        rowHeight: 40, navRailWidth: 72, navRailWidthExpanded: 220, nowPlayingHeight: 80
    },
    radius: { xs: 4, sm: 6, md: 10, lg: 16, button: 20 },
    font: {
        body: Qt.font({pixelSize: 14}), bodyStrong: Qt.font({pixelSize: 14, bold: true}),
        caption: Qt.font({pixelSize: 12}), display: Qt.font({pixelSize: 32}), eyebrow: Qt.font({pixelSize: 11}),
        groupTitle: Qt.font({pixelSize: 11}), headline: Qt.font({pixelSize: 24}), label: Qt.font({pixelSize: 14}), mono: Qt.font({pixelSize: 13}),
        monoSmall: Qt.font({pixelSize: 11}), numeric: Qt.font({pixelSize: 13}), subtitle: Qt.font({pixelSize: 16}),
        title: Qt.font({pixelSize: 20})
    },
    motion: { fast: 0, normal: 0, slow: 400, accent: 0, shimmer: 0, reduced: false, easingStandard: 7,
              easingEmphasized: 7 },
    glass: {
        buttons: 'plain', primary: 'material', primaryOnAccent: false, flat: true, surface: 'flat', style: 'solid',
        blurred: false, translucent: false, backdrop: false, backdropAnimated: false, discoveryAnimated: false,
        discoveryWaveMode: 'ambient', grain: 0, glow: 0,
        glowControls: false, glowCover: false, glowProgress: false, blurDownsample: 1, blurIterations: 0,
        blurOffset: 0, blurSigma: 0, brightnessLift: 0, saturationLift: 0, dispersion: 0, fresnel: 0, lightAngle: 0,
        refraction: 0, rimDarkening: 0, specular: 0, thickness: 0
    }
}))js";

constexpr auto kPlayerStub = R"js(({
    artworkUrl: 'https://example.com/cover.jpg', coverUrl: 'https://example.com/cover.jpg', permalink: '',
    title: 'Title', artist: 'Artist', artistId: 0, context: '',
    duration: 0, position: 0, playing: false, canGoNext: false, shuffle: false, repeat: 0, volume: 1, muted: false,
    preview: false, hasLocalSource: false, canAttachSource: false,
    waveform: [], cachedRanges: [], errorCode: 0, queue: null, hasTrack: false, trackId: '',
    visualizerActive: false, visualizerLevels: [], visualizerPhase: 0,
    visualizerPermissionDenied: false, canOpenVisualizerPermissionSettings: false,
    retryVisualizerPermission: () => {}, openVisualizerPermissionSettings: () => {}
}))js";

void installStubs(stub::Factory player)
{
    static const bool registeredTypes = [] {
        qmlRegisterType<ui::WaveformItem>("Noctara", 1, 0, "WaveformItem");
        qmlRegisterType<ui::DiscoveryWaveItem>("Noctara", 1, 0, "DiscoveryWaveItem");
        qmlRegisterType<ui::FocusDismiss>("Noctara", 1, 0, "FocusDismiss");
        qmlRegisterUncreatableType<ui::SmoothScroll>("Noctara", 1, 0, "SmoothScroll", QStringLiteral("test"));
        qmlRegisterUncreatableType<media::QueueModel>("Noctara", 1, 0, "QueueModel", QStringLiteral("test"));
        return true;
    }();
    (void)registeredTypes;
    stub::singleton("Theme", QString::fromUtf8(kThemeStub));
    stub::ensureSingleton(
        "Account", QStringLiteral("({signedIn: false, userId: 0, state: 0, keyringLocked: false, displayName: '', "
                                  "username: '', avatarUrl: '', subscriptionLabel: '', subscriptionTier: 'free', "
                                  "unlockKeyring: () => {}})"));
    stub::ensureSingleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, toggleLike: id => {}, "
                                                    "ensure: list => {}, query: '', searchKind: 'all', "
                                                    "search: (t, k) => {}, searchNow: () => {}})"));
    stub::singleton(
        "Graphics",
        QStringLiteral("({hardware: false, ndcYUp: true, api: '', deviceName: '', driver: '', safeMode: false})"));
    stub::singleton("Format", QStringLiteral("({revision: 0, duration: ms => '0:00', bytes: b => String(b) + ' B',"
                                             " number: n => String(n), count: n => String(n), error: code => ''})"));
    stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));
    stub::singleton("Layout",
                    QStringLiteral("({fullPlayerQueue: false, fullPlayerArt: 'large', "
                                   "fullPlayerWaveform: false, playerSize: 'normal', playerTime: true, "
                                   "playerWaveform: true, playerVolume: true, playerQueueButton: true, "
                                   "navItems: [], navPosition: 'left', navMode: 'expanded', "
                                   "playerPosition: 'bottom', customDecorations: false, closeToTray: false, "
                                   "rowPlays: true, rowLikes: false, rowReposts: false, rowDuration: true, "
                                   "rowCover: true, density: 'comfortable', views: {}, cardSize: 'medium'})"));
    stub::singleton("Artwork", QStringLiteral("({hasArtwork: false, revision: 0})"));
    stub::singleton("App", QStringLiteral("({copyArtwork: url => {}, saveArtwork: (url, file) => {}, "
                                          "showToast: (kind, text, action, id) => {}, graphicsNotice: ''})"));
    stub::singleton(
        "Cast", QStringLiteral("({enabled: true, connected: false, connecting: false, deviceId: '', "
                               "deviceName: '', deviceModel: '', deviceKind: 'tv', deviceProtocol: 'cast', "
                               "deviceVolume: 1, deviceMuted: false, devices: [], statusText: '', "
                               "refresh: () => {}, connectDevice: id => {}, connectManual: h => {}, "
                               "disconnectDevice: () => {}, setDeviceVolume: v => {}, toggleDeviceMute: () => {}})"));
    if (player) {
        stub::singleton("Player", std::move(player));
    } else {
        stub::singleton("Player", QString::fromUtf8(kPlayerStub));
    }
}

// A shown Window written in `qml`, resolved as if it lived next to the components (so they are found by name),
// with the stub singletons above. The window exposes the items a test looks at as properties.
struct WindowHarness {
    QQmlEngine engine;
    std::unique_ptr<QQuickWindow> window;

    explicit WindowHarness(const QByteArray& qml, QQmlImageProviderBase* cover = nullptr, stub::Factory player = {})
    {
        installStubs(std::move(player));
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
        engine.addImageProvider(QStringLiteral("icon"), new SolidIconProvider);
        if (cover != nullptr) {
            engine.addImageProvider(QStringLiteral("cover"), cover);
        }
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport Noctara\n" + qml,
                          QUrl::fromLocalFile(QStringLiteral(NOCTARA_SOURCE_DIR "/src/qml/components/Harness.qml")));
        QObject* created = component.create();
        window.reset(qobject_cast<QQuickWindow*>(created));
        REQUIRE_MESSAGE(window != nullptr, component.errorString());
        REQUIRE(test::waitUntil([this] { return window->isExposed(); }));
    }

    ~WindowHarness()
    {
        // Destroy the window and flush deferred QML delegate deletions before the engine shuts down.
        window.reset();
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    WindowHarness(const WindowHarness&) = delete;
    WindowHarness& operator=(const WindowHarness&) = delete;
    WindowHarness(WindowHarness&&) = delete;
    WindowHarness& operator=(WindowHarness&&) = delete;

    [[nodiscard]] QObject* object(const char* name) const { return window->property(name).value<QObject*>(); }
    [[nodiscard]] QQuickItem* item(const char* name) const { return qobject_cast<QQuickItem*>(object(name)); }
};

// Counts image://cover requests (decode + mask jobs) and answers each with a small grey square.
class CountingCoverProvider : public QQuickImageProvider {
public:
    explicit CountingCoverProvider(std::atomic<int>& requests)
        : QQuickImageProvider(QQuickImageProvider::Image, QQmlImageProviderBase::ForceAsynchronousImageLoading)
        , m_requests(requests)
    {
    }

    QImage requestImage(const QString& /*id*/, QSize* size, const QSize& /*requestedSize*/) override
    {
        ++m_requests;
        QImage image(8, 8, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::gray);
        if (size != nullptr) {
            *size = image.size();
        }
        return image;
    }

private:
    std::atomic<int>& m_requests;
};

void registerDetailTypes();

std::vector<media::QueueItem> queueItems(int count)
{
    std::vector<media::QueueItem> items;
    for (int i = 0; i < count; ++i) {
        media::QueueItem item;
        item.track.id = i + 1;
        item.track.title = QStringLiteral("Track %1").arg(i);
        items.push_back(std::move(item));
    }
    return items;
}

}  // namespace

TEST_SUITE("ui.components")
{
    TEST_CASE("a primary button's icon is accent-coloured when Main buttons are not accent-filled")
    {
        const WindowHarness harness(R"(Window {
            width: 300; height: 100; visible: true
            property Item button: button
            Button { id: button; variant: "primary"; iconName: "play"; text: "Play" }
        })");
        const auto* row = harness.item("button")->property("contentItem").value<QQuickItem*>();
        REQUIRE(row != nullptr);
        REQUIRE_FALSE(row->childItems().isEmpty());
        // The label is accentText here, the icon must not be onAccent (white on the button material).
        CHECK(row->childItems().at(0)->property("color").value<QColor>() == QColor(QStringLiteral("#3366ff")));
    }

    TEST_CASE("a dropdown keeps following currentId after a disabled entry was activated")
    {
        const WindowHarness harness(R"(Window {
            id: window
            width: 300; height: 100; visible: true
            property Item combo: combo
            property int picks: 0
            ComboBox {
                id: combo
                model: [{id: "a", label: "A"}, {id: "b", label: "B", enabled: false}, {id: "c", label: "C"}]
                currentId: "a"
                onPicked: window.picks++
            }
        })");
        QQuickItem* combo = harness.item("combo");
        REQUIRE(combo->property("currentIndex").toInt() == 0);
        harness.window->requestActivate();
        combo->forceActiveFocus();
        REQUIRE(test::waitUntil([&] { return combo->hasActiveFocus(); }));
        QTest::keyClick(harness.window.get(), Qt::Key_Down);  // activates "b", which is refused
        CHECK(harness.window->property("picks").toInt() == 0);
        CHECK(combo->property("currentIndex").toInt() == 0);

        combo->setProperty("currentId", QStringLiteral("c"));  // e.g. a section reset or a preset
        CHECK(combo->property("currentIndex").toInt() == 2);
    }

    TEST_CASE("a button's tooltip appears after its delay above the button and goes when the pointer leaves")
    {
        const WindowHarness harness(R"(Window {
            width: 400; height: 300; visible: true
            property Item button: button
            IconButton { id: button; x: 150; y: 150; iconName: "heart"; text: "Like this track" }
        })");
        QQuickItem* button = harness.item("button");
        const auto tooltip = [&]() -> QObject* {
            for (QObject* child : button->findChildren<QObject*>()) {
                if (child->inherits("QQuickToolTip")) {
                    return child;
                }
            }
            return nullptr;
        };
        QTest::mouseMove(harness.window.get(), QPoint(10, 10));
        QElapsedTimer clock;
        clock.start();
        QTest::mouseMove(harness.window.get(), button->mapToScene(QPointF(10, 10)).toPoint());
        REQUIRE(test::waitUntil([&] { return button->property("hovered").toBool(); }));
        QTest::qWait(300);
        CHECK((tooltip() == nullptr || !tooltip()->property("opened").toBool()));
        REQUIRE(test::waitUntil([&] { return tooltip() != nullptr && tooltip()->property("opened").toBool(); }, 3000));
        CHECK(clock.elapsed() >= 550);
        QObject* tip = tooltip();
        CHECK(tip->property("text").toString() == u"Like this track");
        CHECK(tip->property("x").toReal() ==
              doctest::Approx((button->width() - tip->property("implicitWidth").toReal()) / 2));
        CHECK(tip->property("y").toReal() < 0);
        QTest::mouseMove(harness.window.get(), QPoint(10, 10));
        CHECK(test::waitUntil([&] { return !tip->property("visible").toBool(); }, 3000));
        // A second hover shows the same tooltip again, after the delay again.
        clock.restart();
        QTest::mouseMove(harness.window.get(), button->mapToScene(QPointF(12, 12)).toPoint());
        REQUIRE(test::waitUntil([&] { return tip->property("opened").toBool(); }, 3000));
        CHECK(clock.elapsed() >= 550);
        CHECK(tooltip() == tip);
    }

    TEST_CASE("a context menu opened near the bottom stays inside the window")
    {
        const WindowHarness harness(R"(Window {
            width: 400; height: 400; visible: true
            property QtObject menu: menu
            ContextMenu { id: menu }
        })");
        QObject* menu = harness.object("menu");
        QVariantList actions;
        for (int i = 0; i < 10; ++i) {
            actions.append(QVariantMap{{QStringLiteral("text"), QStringLiteral("Action %1").arg(i)}});
        }
        QVariant item = QVariant::fromValue<QObject*>(harness.window->contentItem());
        REQUIRE(QMetaObject::invokeMethod(menu, "show", Q_ARG(QVariant, QVariant(actions)), Q_ARG(QVariant, item),
                                          Q_ARG(QVariant, QVariant(QPointF(10, 390)))));
        REQUIRE(test::waitUntil([&] { return menu->property("height").toReal() > 300; }));
        CHECK(menu->property("y").toReal() + menu->property("height").toReal() <= 400);
        CHECK(menu->property("y").toReal() >= 0);
    }

    TEST_CASE("a context menu longer than the window scrolls, and the keyboard keeps the highlight in view")
    {
        const WindowHarness harness(R"(Window {
            width: 400; height: 400; visible: true
            property QtObject menu: menu
            ContextMenu { id: menu }
        })");
        QObject* menu = harness.object("menu");
        QVariantList actions;
        for (int i = 0; i < 40; ++i) {
            actions.append(QVariantMap{{QStringLiteral("text"), QStringLiteral("Playlist %1").arg(i)}});
        }
        QTest::mouseMove(harness.window.get(), QPoint(395, 5));  // the pointer of earlier tests must not hover it
        QVariant item = QVariant::fromValue<QObject*>(harness.window->contentItem());
        REQUIRE(QMetaObject::invokeMethod(menu, "show", Q_ARG(QVariant, QVariant(actions)), Q_ARG(QVariant, item),
                                          Q_ARG(QVariant, QVariant(QPointF(10, 10)))));
        REQUIRE(test::waitUntil([&] { return menu->property("opened").toBool(); }));
        CHECK(menu->property("y").toReal() >= 0);
        CHECK(menu->property("y").toReal() + menu->property("height").toReal() <= 400);
        auto* scroller = menu->property("contentItem").value<QQuickItem*>();
        REQUIRE(scroller != nullptr);
        CHECK(scroller->property("contentHeight").toReal() > scroller->height());
        REQUIRE(QMetaObject::invokeMethod(menu, "step", Q_ARG(QVariant, QVariant(-1))));
        CHECK(menu->property("highlighted").toInt() == 39);
        CHECK(scroller->property("contentY").toReal() > 0);
    }

    TEST_CASE("Up in a context menu with nothing highlighted highlights the last entry")
    {
        const WindowHarness harness(R"(Window {
            width: 400; height: 400; visible: true
            property QtObject menu: menu
            ContextMenu { id: menu }
        })");
        QObject* menu = harness.object("menu");
        QVariantList actions;
        for (int i = 0; i < 3; ++i) {
            actions.append(QVariantMap{{QStringLiteral("text"), QStringLiteral("Action %1").arg(i)}});
        }
        QVariant item = QVariant::fromValue<QObject*>(harness.window->contentItem());
        REQUIRE(QMetaObject::invokeMethod(menu, "show", Q_ARG(QVariant, QVariant(actions)), Q_ARG(QVariant, item),
                                          Q_ARG(QVariant, QVariant(QPointF(10, 10)))));
        REQUIRE(menu->property("highlighted").toInt() == -1);
        REQUIRE(QMetaObject::invokeMethod(menu, "step", Q_ARG(QVariant, QVariant(-1))));
        CHECK(menu->property("highlighted").toInt() == 2);
    }

    TEST_CASE("hovering a context menu entry highlights it and leaving the menu clears the highlight")
    {
        const WindowHarness harness(R"(Window {
            width: 500; height: 500; visible: true
            property QtObject menu: menu
            ContextMenu { id: menu }
        })");
        QObject* menu = harness.object("menu");
        QVariantList actions;
        for (int i = 0; i < 3; ++i) {
            actions.append(QVariantMap{{QStringLiteral("text"), QStringLiteral("Action %1").arg(i)}});
        }
        QVariant item = QVariant::fromValue<QObject*>(harness.window->contentItem());
        REQUIRE(QMetaObject::invokeMethod(menu, "show", Q_ARG(QVariant, QVariant(actions)), Q_ARG(QVariant, item),
                                          Q_ARG(QVariant, QVariant(QPointF(20, 20)))));
        REQUIRE(test::waitUntil([&] { return menu->property("opened").toBool(); }));
        auto* list = menu->property("contentItem").value<QQuickItem*>();
        REQUIRE(list != nullptr);
        // The first entry's highlight (entries come in order).
        const std::function<QQuickItem*(QQuickItem*)> find = [&](QQuickItem* parent) -> QQuickItem* {
            for (QQuickItem* child : parent->childItems()) {
                if (child->objectName() == u"highlight") {
                    return child;
                }
                if (QQuickItem* found = find(child)) {
                    return found;
                }
            }
            return nullptr;
        };
        REQUIRE(test::waitUntil([&] { return find(list) != nullptr && find(list)->height() > 0; }));
        QQuickItem* first = find(list);
        QTest::mouseMove(harness.window.get(),
                         first->mapToScene(QPointF(first->width() / 2, first->height() / 2)).toPoint());
        CHECK(test::waitUntil([&] { return menu->property("highlighted").toInt() == 0; }));
        QTest::mouseMove(harness.window.get(), QPoint(480, 480));
        CHECK(test::waitUntil([&] { return menu->property("highlighted").toInt() == -1; }));
    }

    TEST_CASE("a context menu's rows follow its corners and stay inside them at large radii")
    {
        installStubs({});
        QString theme = QString::fromUtf8(kThemeStub);
        theme.replace(QStringLiteral("md: 10"), QStringLiteral("md: 40"));
        stub::singleton("Theme", theme);
        QQmlEngine engine;
        engine.addImageProvider(QStringLiteral("icon"), new SolidIconProvider);  // NOLINT: owned by the engine
        QQmlComponent component(&engine);
        component.setData(R"(import QtQuick
        import Noctara
        Window {
            width: 500; height: 500; visible: true
            property QtObject menu: menu
            ContextMenu { id: menu }
        })",
                          QUrl::fromLocalFile(QStringLiteral(NOCTARA_SOURCE_DIR "/src/qml/components/Harness.qml")));
        std::unique_ptr<QObject> window(component.create());
        REQUIRE_MESSAGE(window != nullptr, component.errorString());
        QObject* menu = window->property("menu").value<QObject*>();
        const QVariantList actions{QVariantMap{{QStringLiteral("text"), QStringLiteral("Play")}}};
        QVariant item = QVariant::fromValue<QObject*>(qobject_cast<QQuickWindow*>(window.get())->contentItem());
        REQUIRE(QMetaObject::invokeMethod(menu, "show", Q_ARG(QVariant, QVariant(actions)), Q_ARG(QVariant, item),
                                          Q_ARG(QVariant, QVariant(QPointF(20, 20)))));
        auto* list = menu->property("contentItem").value<QQuickItem*>();
        const std::function<QQuickItem*(QQuickItem*)> find = [&](QQuickItem* parent) -> QQuickItem* {
            for (QQuickItem* child : parent->childItems()) {
                if (child->objectName() == u"highlight") {
                    return child;
                }
                if (QQuickItem* found = find(child)) {
                    return found;
                }
            }
            return nullptr;
        };
        REQUIRE(test::waitUntil([&] { return find(list) != nullptr && find(list)->height() > 0; }));
        const QQuickItem* highlight = find(list);
        const double outer = 40;
        const double padding = menu->property("padding").toDouble();
        const double radius = highlight->property("radius").toDouble();
        const double height = highlight->height();
        CHECK(radius == doctest::Approx(std::min(height / 2, outer - padding)));
        CHECK(radius > 6);  // grew with the menu's corners (it used to stay at the small token)
        // The row's corner arc stays inside the menu's corner arc.
        CHECK(std::sqrt(2.0) * (outer - padding - radius) + radius <= outer + 1e-6);
    }

    TEST_CASE("a wide cover is cropped to the item's shape before its corners are rounded")
    {
        QImage wide(200, 100, QImage::Format_ARGB32_Premultiplied);
        wide.fill(Qt::red);
        const QImage square = ui::maskedCover(wide, 0.25, QSize(50, 50));
        REQUIRE(square.size() == QSize(100, 100));  // the centre of the wide image, as the item shows it
        for (const QPoint corner : {QPoint(1, 1), QPoint(98, 1), QPoint(1, 98), QPoint(98, 98)}) {
            INFO(corner.x() << "," << corner.y());
            CHECK(qAlpha(square.pixel(corner)) == 0);
        }
        CHECK(qAlpha(square.pixel(50, 50)) == 255);
        CHECK(qAlpha(square.pixel(50, 1)) == 255);  // the straight part of the edge stays
        // Square shape (no rounding) and an unknown size leave the image as it is.
        CHECK(ui::maskedCover(wide, 0, QSize(50, 50)).size() == wide.size());
        CHECK(ui::maskedCover(wide, 0.25, QSize()).size() == wide.size());
    }

    TEST_CASE("a context menu is as wide as its own entries, not as the widest earlier menu")
    {
        const WindowHarness harness(R"(Window {
            width: 800; height: 400; visible: true
            property QtObject menu: menu
            ContextMenu { id: menu }
        })");
        QObject* menu = harness.object("menu");
        QVariant item = QVariant::fromValue<QObject*>(harness.window->contentItem());
        const auto show = [&](const QString& text) {
            const QVariantList actions{QVariantMap{{QStringLiteral("text"), text}}};
            REQUIRE(QMetaObject::invokeMethod(menu, "show", Q_ARG(QVariant, QVariant(actions)), Q_ARG(QVariant, item),
                                              Q_ARG(QVariant, QVariant(QPointF(10, 10)))));
            QCoreApplication::processEvents();
        };
        show(QStringLiteral("Play"));
        const qreal narrow = menu->property("implicitWidth").toReal();
        CHECK(narrow == 220);
        QMetaObject::invokeMethod(menu, "close");
        show(QStringLiteral("A rather long menu entry that needs much more room than the others"));
        REQUIRE(menu->property("implicitWidth").toReal() > narrow);
        QMetaObject::invokeMethod(menu, "close");
        show(QStringLiteral("Play"));
        CHECK(menu->property("implicitWidth").toReal() == narrow);
    }

    TEST_CASE("the full player's flying cover is decoded once, not on every animation frame")
    {
        std::atomic<int> requests = 0;
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
        auto* cover = new CountingCoverProvider(requests);
        const WindowHarness harness(R"(Window {
            width: 1000; height: 800; visible: true
            property Item player: player
            FullPlayer { id: player; anchors.fill: parent; sourceRect: Qt.rect(20, 720, 64, 64) }
        })",
                                    cover);
        QQuickItem* player = harness.item("player");
        REQUIRE(test::waitUntil([&] { return requests > 0; }));
        QTest::qWait(200);
        const int before = requests;
        player->setProperty("open", true);
        REQUIRE(test::waitUntil([&] { return player->property("shown").toReal() == 1.0; }));
        QTest::qWait(200);
        CHECK_MESSAGE(requests - before <= 1, "cover requests during the flight: ", requests - before);
    }

    TEST_CASE("the wheel changes the full player's volume, except over the queue")
    {
        const WindowHarness harness(R"(Window {
            width: 1000; height: 800; visible: true
            property Item player: player
            function currentVolume() { return Player.volume }
            FullPlayer { id: player; anchors.fill: parent; sourceRect: Qt.rect(20, 720, 64, 64) }
        })");
        QQuickItem* player = harness.item("player");
        player->setProperty("open", true);
        REQUIRE(test::waitUntil([&] { return player->property("shown").toReal() == 1.0; }));
        auto* queue = player->findChild<QQuickItem*>(QStringLiteral("fullPlayerQueue"));
        REQUIRE(queue != nullptr);
        queue->setVisible(true);  // the stub's layout hides it; the empty list scrolls nowhere, like a list at its end
        const auto scrollAt = [&](QPointF point) {
            QWheelEvent wheel(point, harness.window->mapToGlobal(point), QPoint(), QPoint(0, -120), Qt::NoButton,
                              Qt::NoModifier, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(harness.window.get(), &wheel);
            QVariant volume;
            REQUIRE(QMetaObject::invokeMethod(harness.window.get(), "currentVolume", Q_RETURN_ARG(QVariant, volume)));
            return volume.toDouble();
        };
        CHECK(scrollAt(queue->mapToScene(QPointF(queue->width() / 2, queue->height() / 2))) == doctest::Approx(1.0));
        CHECK(scrollAt(QPointF(100, 100)) == doctest::Approx(0.9));
    }

    TEST_CASE("the full player's cover requests the artwork context menu")
    {
        const WindowHarness harness(R"(Window {
            width: 1000; height: 800; visible: true
            property Item player: player
            property bool artworkMenu: false
            function showPlayerMenu(item, point, artwork) { artworkMenu = artwork }
            FullPlayer { id: player; anchors.fill: parent; sourceRect: Qt.rect(20, 720, 64, 64) }
        })");
        QQuickItem* player = harness.item("player");
        player->setProperty("open", true);
        REQUIRE(test::waitUntil([&] { return player->property("shown").toReal() == 1.0; }));
        auto* flyer = player->findChild<QQuickItem*>(QStringLiteral("flyingCover"));
        REQUIRE(flyer != nullptr);
        QTest::mouseClick(harness.window.get(), Qt::RightButton, Qt::NoModifier,
                          flyer->mapToScene(QPointF(flyer->width() / 2, flyer->height() / 2)).toPoint());
        CHECK(harness.window->property("artworkMenu").toBool());
    }

    TEST_CASE("the full player's volume slider and scrubber are centred on the play button")
    {
        const WindowHarness harness(R"(Window {
            width: 1000; height: 800; visible: true
            property Item player: player
            FullPlayer { id: player; anchors.fill: parent; sourceRect: Qt.rect(20, 720, 64, 64) }
        })");
        QQuickItem* player = harness.item("player");
        player->setProperty("open", true);
        REQUIRE(test::waitUntil([&] { return player->property("shown").toReal() == 1.0; }));
        const auto centre = [&](const char* name) {
            const auto* item = player->findChild<QQuickItem*>(QString::fromLatin1(name));
            REQUIRE(item != nullptr);
            return item->mapToScene(QPointF(item->width() / 2, 0)).x();
        };
        const double axis = centre("playButton");
        CHECK(centre("volumeSlider") == doctest::Approx(axis).epsilon(0.002));
        CHECK(centre("scrubber") == doctest::Approx(axis).epsilon(0.002));
    }

    TEST_CASE("the full player's flying cover starts on the bar's cover when the player sits below a title bar")
    {
        const WindowHarness harness(R"(Window {
            width: 1000; height: 800; visible: true
            property Item player: player
            FullPlayer {
                id: player
                anchors.fill: parent
                anchors.topMargin: 48  // the custom title bar
                sourceRect: Qt.rect(20, 720, 64, 64)  // window coordinates
            }
        })");
        QQuickItem* player = harness.item("player");
        auto* flyer = player->findChild<QQuickItem*>(QStringLiteral("flyingCover"));
        REQUIRE(flyer != nullptr);
        REQUIRE(player->property("shown").toReal() == 0.0);
        const QPointF start = flyer->mapToScene(QPointF(0, 0));
        CHECK(start.x() == doctest::Approx(20));
        CHECK(start.y() == doctest::Approx(720));
    }

    TEST_CASE("a narrow player bar keeps room for the scrubber and never overlaps the times")
    {
        // 612 px: the minimum window width with the expanded navigation rail.
        const WindowHarness harness(R"(Window {
            width: 900; height: 200; visible: true
            property Item bar: bar
            NowPlayingBar { id: bar; width: 612; height: 80 }
        })");
        QQuickItem* bar = harness.item("bar");
        const auto child = [&](const char* id) {
            // The ids inside NowPlayingBar.qml live in the context of its own items.
            QQmlContext* context = qmlContext(bar->property("coverItem").value<QObject*>());
            REQUIRE(context != nullptr);
            auto* item = qobject_cast<QQuickItem*>(context->objectForName(QString::fromLatin1(id)));
            REQUIRE(item != nullptr);
            return item;
        };
        const auto check = [&] {
            QQuickItem* waveform = child("waveform");
            QQuickItem* elapsed = child("elapsed");
            QQuickItem* total = child("total");
            CHECK(waveform->width() >= 48);
            if (elapsed->isVisible() && total->isVisible()) {
                CHECK(elapsed->x() + elapsed->width() <= total->x());
            }
            CHECK(waveform->x() + waveform->width() <= total->x() + (total->isVisible() ? 0 : total->width()));
        };
        check();
        bar->setWidth(1200);  // wide again: the times come back
        CHECK(child("elapsed")->isVisible());
        CHECK(child("total")->isVisible());
        check();
    }

    TEST_CASE("clicking the artist name in the now playing bar opens the artist profile")
    {
        QString player = QString::fromUtf8(kPlayerStub);
        player.replace(QStringLiteral("artistId: 0"), QStringLiteral("artistId: 42"))
            .replace(QStringLiteral("errorCode: 0"), QStringLiteral("errorCode: -1"))
            .replace(QStringLiteral("hasTrack: false"), QStringLiteral("hasTrack: true"));
        const WindowHarness harness(
            R"(Window {
                id: root
                width: 1000; height: 200; visible: true
                property var openedUser: 0
                property Item bar: bar
                function openUser(id) { openedUser = id }
                NowPlayingBar { id: bar; width: 960; height: 80 }
            })",
            nullptr, [player](QJSEngine* js) { return js->evaluate(player); });
        QQuickItem* bar = harness.item("bar");
        REQUIRE(bar != nullptr);
        auto* artistArea = bar->findChild<QQuickItem*>(QStringLiteral("nowPlayingArtistArea"));
        REQUIRE(artistArea != nullptr);
        CHECK(artistArea->property("enabled").toBool());
        const QPoint center =
            artistArea->mapToScene(QPointF(artistArea->width() / 2, artistArea->height() / 2)).toPoint();
        QTest::mouseClick(harness.window.get(), Qt::LeftButton, {}, center);
        CHECK(harness.window->property("openedUser").toLongLong() == 42);
    }

    TEST_CASE("closing the full player always restores its flight target and leaves full screen")
    {
        registerDetailTypes();
        stub::singleton("Account", QStringLiteral("({keyringLocked: false, signedIn: false})"));
        stub::singleton("SettingsUi", QStringLiteral("({presets: [], currentPreset: 'auto', subset: keys => null})"));
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {}, cheatSheet: []})"));
        stub::singleton("Tray", QStringLiteral("({active: false})"));
        const WindowHarness harness(
            R"(import QtQuick.Window
import "../" as Root
Root.Main {
    visible: true
    page: ""  // keep the page Loaders inactive; this test exercises only the window's overlays
    playerPreview: true
})",
            nullptr, [](QJSEngine* js) {
                return js->evaluate(
                    QStringLiteral("({artworkUrl: '', coverUrl: '', title: 'Title', artist: 'Artist', artistId: 0, "
                                   "context: '', duration: 0, position: 0, playing: false, canGoNext: false, "
                                   "shuffle: false, repeat: 'off', volume: 1, muted: false, waveform: [], "
                                   "cachedRanges: [], errorCode: 0, queue: {count: 0, currentIndex: -1}, "
                                   "hasTrack: true, trackId: '1'})"));
            });
        QQmlContext* context = qmlContext(harness.window.get());
        REQUIRE(context != nullptr);
        const auto named = [&](const QString& id) -> QQuickItem* {
            for (QQmlContext* child : context->childContexts()) {
                if (auto* item = qobject_cast<QQuickItem*>(child->objectForName(id))) {
                    return item;
                }
            }
            return nullptr;
        };
        QQuickItem* bar = named(QStringLiteral("player"));
        QQuickItem* full = named(QStringLiteral("fullPlayerView"));
        REQUIRE(bar != nullptr);
        REQUIRE(full != nullptr);
        auto* cover = qobject_cast<QQuickItem*>(bar->property("coverItem").value<QObject*>());
        REQUIRE(cover != nullptr);
        REQUIRE(cover->width() > 0);
        const QRectF target(cover->mapToScene(QPointF(0, 0)), cover->size());

        const auto checkClose = [&](bool direct) {
            full->setProperty("sourceRect", QRectF(1, 2, 3, 4));
            harness.window->setProperty("fullPlayer", true);
            harness.window->setVisibility(QWindow::FullScreen);
            REQUIRE(harness.window->visibility() == QWindow::FullScreen);
            if (direct) {
                // Navigation and page requests assign fullPlayer directly rather than calling closeFullPlayer().
                harness.window->setProperty("fullPlayer", false);
            } else {
                REQUIRE(QMetaObject::invokeMethod(harness.window.get(), "goBack"));
            }
            CHECK_FALSE(harness.window->property("fullPlayer").toBool());
            CHECK(harness.window->visibility() == QWindow::Windowed);
            CHECK(full->property("sourceRect").toRectF() == target);
        };
        checkClose(false);  // Back / Escape through goBack()
        checkClose(true);   // every direct fullPlayer = false path
    }

    TEST_CASE("recording a shortcut overrides window play/pause keys only while recording")
    {
        stub::singleton("Shortcuts", QStringLiteral("({fromKeyEvent: key => key === Qt.Key_Space ? 'Space' "
                                                    ": key === Qt.Key_Return ? 'Return' : 'Enter', "
                                                    "display: text => text})"));
        const WindowHarness harness(R"(Window {
            id: window
            width: 300; height: 100; visible: true
            property Item recorder: recorder
            property Item other: other
            property int playPauses: 0
            property var picks: []
            Shortcut {
                sequences: ["Space", "Return", "Enter"]
                onActivated: window.playPauses++
            }
            ShortcutRecorder {
                id: recorder
                onPicked: sequence => window.picks = window.picks.concat([sequence])
            }
            Item { id: other; focus: true }
        })");
        QQuickItem* recorder = harness.item("recorder");
        QQuickItem* other = harness.item("other");
        REQUIRE(recorder != nullptr);
        REQUIRE(other != nullptr);
        harness.window->requestActivate();
        for (const auto key : {Qt::Key_Space, Qt::Key_Return, Qt::Key_Enter}) {
            recorder->forceActiveFocus();
            REQUIRE(test::waitUntil([&] { return recorder->hasActiveFocus(); }));
            recorder->setProperty("recording", true);
            QTest::keyClick(harness.window.get(), key);
            CHECK_FALSE(recorder->property("recording").toBool());
            CHECK(harness.window->property("playPauses").toInt() == 0);
        }
        const QStringList expected{QStringLiteral("Space"), QStringLiteral("Return"), QStringLiteral("Enter")};
        CHECK(harness.window->property("picks").toStringList() == expected);

        other->forceActiveFocus();
        REQUIRE(test::waitUntil([&] { return other->hasActiveFocus(); }));
        QTest::keyClick(harness.window.get(), Qt::Key_Space);
        CHECK(harness.window->property("playPauses").toInt() == 1);
        CHECK_FALSE(recorder->property("recording").toBool());
    }

    TEST_CASE("the keypad Delete key clears a shortcut like the main Delete key")
    {
        // Like the real KeyboardController: only Ctrl/Shift/Alt/Meta count, so keypad Delete would read as "Del".
        stub::singleton("Shortcuts", QStringLiteral("({fromKeyEvent: (key, mods) => key === Qt.Key_Delete ? 'Del' "
                                                    ": 'Key' + key, display: text => text})"));
        const WindowHarness harness(R"(Window {
            id: window
            width: 300; height: 100; visible: true
            property Item recorder: recorder
            property var picks: []
            ShortcutRecorder {
                id: recorder
                value: "Ctrl+K"
                onPicked: sequence => window.picks = window.picks.concat([sequence])
            }
        })");
        QQuickItem* recorder = harness.item("recorder");
        harness.window->requestActivate();
        recorder->forceActiveFocus();
        REQUIRE(test::waitUntil([&] { return recorder->hasActiveFocus(); }));
        for (const auto modifiers : {Qt::KeyboardModifiers(Qt::KeypadModifier), Qt::KeyboardModifiers()}) {
            recorder->setProperty("recording", true);
            QTest::keyClick(harness.window.get(), Qt::Key_Delete, modifiers);
            CHECK_FALSE(recorder->property("recording").toBool());
        }
        const QStringList picks = harness.window->property("picks").toStringList();
        const QStringList cleared{QString(), QString()};
        CHECK_MESSAGE(picks == cleared, "picked: ", picks.join(u',').toStdString());
    }

    TEST_CASE("a toast with a long message and an action keeps its buttons inside the panel")
    {
        const WindowHarness harness(R"(Window {
            width: 800; height: 300; visible: true
            property Item toast: toast
            Toast {
                id: toast
                kind: "error"
                message: "The graphics driver stopped responding. ".repeat(5)
                actionLabel: "Restart now"
            }
        })");
        QQuickItem* toast = harness.item("toast");
        QQuickItem* row = nullptr;
        for (auto* child : toast->findChildren<QQuickItem*>()) {
            if (QByteArrayView(child->metaObject()->className()) == "QQuickRow" && child->childItems().size() == 4) {
                row = child;  // icon, message, action, dismiss
            }
        }
        REQUIRE(row != nullptr);
        QCoreApplication::processEvents();
        CHECK(toast->width() <= 480);
        CHECK(row->x() + row->width() <= toast->width() - 16);
    }

    TEST_CASE("the navigation pill is hidden while the current page is not in the rail")
    {
        const WindowHarness harness(R"(Window {
            width: 100; height: 400; visible: true
            property Item rail: rail
            NavRail {
                id: rail
                width: 72; height: 400
                destinations: [{id: "library", icon: "library", label: "Library"}]
                footer: [{id: "settings", icon: "settings", label: "Settings"}]
                current: "library"
            }
        })");
        QQuickItem* rail = harness.item("rail");
        auto* pill = rail->findChild<QQuickItem*>(QStringLiteral("selectionPill"));
        REQUIRE(pill != nullptr);
        CHECK(pill->isVisible());
        rail->setProperty("current", QStringLiteral("home"));  // hidden from the rail by the user
        CHECK_FALSE(pill->isVisible());
        rail->setProperty("current", QStringLiteral("settings"));
        CHECK(pill->isVisible());
    }

    TEST_CASE("a locked keyring puts an accent badge on the Settings rail entry")
    {
        // The badge is data-driven: Main.qml binds footer.badge to Account.keyringLocked, and NavRail shows the dot
        // for that flag. Check both ends without relying on inline-delegate objectName lookup in the QML harness.
        const auto read = [](const char* path) {
            QFile file(QStringLiteral(NOCTARA_SOURCE_DIR "/") + QString::fromLatin1(path));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        const QByteArray main = read("src/qml/Main.qml");
        REQUIRE_FALSE(main.isEmpty());
        CHECK(main.contains("badge: Account.keyringLocked"));
        const QByteArray rail = read("src/qml/components/NavRail.qml");
        REQUIRE_FALSE(rail.isEmpty());
        CHECK(rail.contains("visible: item.modelData.badge === true"));
    }

    TEST_CASE("queue edits keep the queue list's scroll position")
    {
        media::PlaybackQueue queue;
        media::QueueModel model(queue);
        queue.replace(queueItems(200), 0);
        model.reload();
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::Warning);
        QQmlEngine::setObjectOwnership(&model, QQmlEngine::CppOwnership);
        const WindowHarness harness(R"(Window {
            width: 300; height: 400; visible: true
            property Item list: list
            QueueList { id: list; anchors.fill: parent }
        })",
                                    nullptr, [&model](QJSEngine* js) {
                                        QJSValue player = js->newObject();
                                        player.setProperty(QStringLiteral("queue"), js->newQObject(&model));
                                        return player;
                                    });
        QQuickItem* list = harness.item("list");
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 200; }));
        // The track at the top of the view (its number in the title).
        const auto topTrack = [&] {
            int row = -1;
            QMetaObject::invokeMethod(list, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 10),
                                      Q_ARG(qreal, list->property("contentY").toReal() + 1));
            return model.data(model.index(row), media::QueueModel::TitleRole).toString().section(u' ', 1).toInt();
        };
        list->setProperty("contentY", 150 * 40);
        QCoreApplication::processEvents();
        REQUIRE(topTrack() == 150);

        // The view stays where it is; a row added or removed above shifts the content by that row only.
        const auto stays = [&](int expected) {
            QCoreApplication::processEvents();
            CHECK(list->property("contentY").toReal() == 150 * 40);
            CHECK(std::abs(topTrack() - expected) <= 1);
        };
        REQUIRE(queue.remove(160));  // the hover "x" on a row below
        model.reload();
        stays(150);
        REQUIRE(queue.move(170, 1));  // "Play next"
        model.reload();
        stays(150);
        REQUIRE(queue.remove(5));  // above the visible rows
        model.reload();
        stays(150);
        queue.append(queueItems(3));
        model.reload();
        stays(150);
        CHECK(model.data(model.index(model.rowCount() - 1), media::QueueModel::TitleRole).toString() ==
              QStringLiteral("Track 2"));

        // A new queue still brings its current item into view.
        list->setProperty("contentY", 0);
        queue.replace(queueItems(200), 120);
        model.reload();
        CHECK(test::waitUntil([&] {
            const qreal top = list->property("contentY").toReal();
            return top <= 120 * 40 && 121 * 40 <= top + 400;
        }));
    }

    TEST_CASE(
        "the list search field opens on its key, Escape and outside clicks unfocus without clearing, and X clears")
    {
        registerDetailTypes();
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: text => text, "
                                                    "fromKeyEvent: (key, mods) => ''})"));
        const WindowHarness harness(R"(Window {
            width: 400; height: 120; visible: true
            property Item field: field
            property QtObject filter: listFilter
            property int summons: 0
            property int outsideClicks: 0
            Rectangle {
                anchors.fill: parent
                color: "transparent"
                MouseArea {
                    anchors.fill: parent
                    onClicked: outsideClicks++
                }
            }
            CollectionFilter { id: listFilter }
            FilterField { id: field; x: 10; y: 10; filter: listFilter; prompt: "Search"; onSummoned: summons++ }
        })");
        QQuickWindow* window = harness.window.get();
        window->requestActivate();
        REQUIRE(test::waitUntil([&] { return QGuiApplication::focusWindow() == window; }));
        QQuickItem* field = harness.item("field");
        QObject* filter = harness.object("filter");
        const auto type = [&](const char* text) {
            for (const char* c = text; *c != '\0'; ++c) {  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                QTest::keyClick(window, *c);
            }
        };

        // Closed: only the hint, as wide as it needs (font metrics differ between machines).
        const qreal collapsedWidth = field->property("collapsedWidth").toReal();
        const qreal openWidth = std::max(field->property("openWidth").toReal(), collapsedWidth);
        CHECK_FALSE(field->property("open").toBool());
        CHECK(field->property("placeholderText").toString() != u"Search");
        CHECK(field->property("chrome").toReal() == 0);
        CHECK(field->width() == collapsedWidth);

        // Its key opens it (and is not typed into it).
        QTest::keyClick(window, Qt::Key_Slash);
        REQUIRE(field->hasActiveFocus());
        CHECK(field->property("open").toBool());
        CHECK(window->property("summons").toInt() == 1);
        CHECK(field->property("placeholderText").toString() == u"Search");
        CHECK(test::waitUntil([&] { return field->width() == openWidth; }));
        CHECK(test::waitUntil([&] { return field->property("chrome").toReal() == 1; }));
        type("neon");
        CHECK(filter->property("text").toString() == u"neon");

        // Escape removes focus WITHOUT clearing the search text.
        QTest::keyClick(window, Qt::Key_Escape);
        CHECK_FALSE(field->hasActiveFocus());
        CHECK(filter->property("text").toString() == u"neon");
        CHECK(field->property("text").toString() == u"neon");
        CHECK(field->property("open").toBool());

        // Refocusing and clicking outside the field removes focus without clearing AND lets the outside click land.
        QTest::keyClick(window, Qt::Key_Slash);
        REQUIRE(field->hasActiveFocus());
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, QPoint(380, 100));
        QCoreApplication::processEvents();
        CHECK_FALSE(field->hasActiveFocus());
        CHECK(filter->property("text").toString() == u"neon");
        CHECK(window->property("outsideClicks").toInt() == 1);

        // Clicking the clear ("x") button empties the search and collapses the unfocused field.
        auto* clearBtn = field->findChild<QQuickItem*>(QStringLiteral("clearButton"));
        REQUIRE(clearBtn != nullptr);
        REQUIRE(clearBtn->isVisible());
        const QPoint clearCenter =
            clearBtn->mapToScene(QPointF(clearBtn->width() / 2, clearBtn->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, clearCenter);
        QCoreApplication::processEvents();
        CHECK(filter->property("text").toString().isEmpty());
        CHECK(field->property("text").toString().isEmpty());
        CHECK_FALSE(field->property("open").toBool());

        // A search set while it is closed keeps it open; emptied from outside (another playlist opened in the same
        // page), it follows and closes again.
        filter->setProperty("text", QStringLiteral("drive"));
        CHECK(field->property("text").toString() == u"drive");
        CHECK(field->property("open").toBool());
        filter->setProperty("text", QString());
        CHECK(field->property("text").toString().isEmpty());
        CHECK_FALSE(field->property("open").toBool());

        // A hint wider than the open field (a long translation, a large font): opening never narrows it.
        field->setProperty("openWidth", collapsedWidth / 2);
        QTest::keyClick(window, Qt::Key_Slash);
        REQUIRE(field->hasActiveFocus());
        CHECK(field->width() == collapsedWidth);
    }

    TEST_CASE("dragging a queue row moves it once, where it is dropped; a click still plays")
    {
        media::PlaybackQueue queue;
        media::QueueModel model(queue);
        queue.replace(queueItems(6), 0);
        model.reload();
        QQmlEngine::setObjectOwnership(&model, QQmlEngine::CppOwnership);
        QJSValue player;
        const WindowHarness harness(R"(Window {
            width: 300; height: 400; visible: true
            property Item list: list
            QueueList { id: list; anchors.fill: parent }
        })",
                                    nullptr, [&model, &player](QJSEngine* js) {
                                        player = js->evaluate(
                                            QStringLiteral("({ moves: [], played: [],"
                                                           "   moveQueueItem(from, to) { this.moves.push([from, to]) },"
                                                           "   playQueueItem(index) { this.played.push(index) } })"));
                                        player.setProperty(QStringLiteral("queue"), js->newQObject(&model));
                                        return player;
                                    });
        QQuickItem* list = harness.item("list");
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 6; }));
        QQuickWindow* window = harness.window.get();
        const auto moves = [&] {
            return player.property(QStringLiteral("moves")).toVariant().toList();
        };

        // Row 0 (y 0..40) dragged down by a little over two rows: it lands at index 2.
        QTest::mousePress(window, Qt::LeftButton, {}, QPoint(100, 20));
        for (int y = 24; y <= 108; y += 4) {
            QTest::mouseMove(window, QPoint(100, y));
        }
        CHECK(list->property("dragFrom").toInt() == 0);
        CHECK(list->property("dragTo").toInt() == 2);
        CHECK(moves().isEmpty());  // the queue changes only on drop
        QTest::mouseRelease(window, Qt::LeftButton, {}, QPoint(100, 108));
        CHECK(list->property("dragFrom").toInt() == -1);
        REQUIRE(moves().size() == 1);
        CHECK(moves().front().toList() == QVariantList{0, 2});
        CHECK(player.property(QStringLiteral("played")).property(QStringLiteral("length")).toInt() == 0);

        // Dropped where it started: nothing moves. A plain click plays the row.
        QTest::mousePress(window, Qt::LeftButton, {}, QPoint(100, 100));
        for (int y = 104; y <= 120; y += 4) {
            QTest::mouseMove(window, QPoint(100, y));
        }
        QTest::mouseRelease(window, Qt::LeftButton, {}, QPoint(100, 105));
        CHECK(moves().size() == 1);
        QTest::mouseClick(window, Qt::LeftButton, {}, QPoint(100, 60));
        CHECK(player.property(QStringLiteral("played")).toVariant().toList() == QVariantList{1});
        QTest::mouseMove(window, QPoint(295, 395));
    }

    TEST_CASE("dragged queue row stays visible while auto-scrolling far up and down")
    {
        media::PlaybackQueue queue;
        media::QueueModel model(queue);
        queue.replace(queueItems(30), 0);
        model.reload();
        QQmlEngine::setObjectOwnership(&model, QQmlEngine::CppOwnership);
        QJSValue player;
        const WindowHarness harness(R"(Window {
            width: 300; height: 200; visible: true
            property Item list: list
            QueueList { id: list; anchors.fill: parent }
        })",
                                    nullptr, [&model, &player](QJSEngine* js) {
                                        player = js->evaluate(
                                            QStringLiteral("({ moves: [],"
                                                           "   moveQueueItem(from, to) { this.moves.push([from, to]) },"
                                                           "   playQueueItem(index) {} })"));
                                        player.setProperty(QStringLiteral("queue"), js->newQObject(&model));
                                        return player;
                                    });
        QQuickItem* list = harness.item("list");
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 30; }));
        QQuickItem* proxy = list->findChild<QQuickItem*>(QStringLiteral("dragProxy"));
        REQUIRE(proxy != nullptr);
        CHECK(proxy->parentItem() == list);
        CHECK_FALSE(proxy->isVisible());

        QQuickWindow* window = harness.window.get();
        const auto moves = [&] {
            return player.property(QStringLiteral("moves")).toVariant().toList();
        };

        // 1. Scroll near the bottom, grab a row and drag it up past multiple viewports to index 0.
        const double rowH = list->property("rowHeight").toDouble();
        list->setProperty("contentY", 22.0 * rowH);
        REQUIRE(test::waitUntil([&] { return list->property("contentY").toDouble() >= 20.0 * rowH; }));
        QTest::mousePress(window, Qt::LeftButton, {}, QPoint(100, 140));
        for (int y = 136; y >= 4; y -= 6) {
            QTest::mouseMove(window, QPoint(100, y));
        }
        const int draggedFrom = list->property("dragFrom").toInt();
        REQUIRE(draggedFrom >= 20);
        REQUIRE(test::waitUntil([&] { return list->property("dragTo").toInt() == 0; }, 4000));
        CHECK(list->property("dragFrom").toInt() == draggedFrom);
        CHECK(proxy->isVisible());
        CHECK(proxy->y() >= 0.0);
        CHECK(proxy->y() + proxy->height() <= list->height() + 0.5);
        QTest::mouseRelease(window, Qt::LeftButton, {}, QPoint(100, 4));
        CHECK(list->property("dragFrom").toInt() == -1);
        CHECK_FALSE(proxy->isVisible());
        REQUIRE(moves().size() == 1);
        CHECK(moves().front().toList() == QVariantList{draggedFrom, 0});

        // 2. From the top, grab row 0 and drag down past multiple viewports.
        list->setProperty("contentY", 0.0);
        QTest::mousePress(window, Qt::LeftButton, {}, QPoint(100, 20));
        for (int y = 26; y <= 196; y += 6) {
            QTest::mouseMove(window, QPoint(100, y));
        }
        REQUIRE(list->property("dragFrom").toInt() == 0);
        REQUIRE(test::waitUntil([&] { return list->property("dragTo").toInt() >= 15; }, 4000));
        CHECK(list->property("dragFrom").toInt() == 0);
        CHECK(proxy->isVisible());
        CHECK(proxy->y() >= 0.0);
        CHECK(proxy->y() + proxy->height() <= list->height() + 0.5);
        const int landed = list->property("dragTo").toInt();
        QTest::mouseRelease(window, Qt::LeftButton, {}, QPoint(100, 196));
        CHECK(list->property("dragFrom").toInt() == -1);
        REQUIRE(moves().size() == 2);
        CHECK(moves().back().toList() == QVariantList{0, landed});
    }
}

namespace {

// An API client that records the URLs it is asked for and never answers (the lists stay loading).
class RecordingClient : public api::IApiClient {
public:
    net::RequestHandle send(api::ApiRequest request, QObject* /*context*/, api::Decoder /*decode*/) override
    {
        urls.push_back(request.url);
        return {};
    }
    net::RequestHandle lookupTracks(std::vector<api::Id> /*ids*/, QObject* /*context*/,
                                    std::function<void(Result<std::vector<api::Track>>)> /*done*/) override
    {
        return {};
    }
    [[nodiscard]] bool asked(const QString& path) const
    {
        return std::ranges::any_of(urls, [&](const QUrl& url) { return url.path() == path; });
    }

    std::vector<QUrl> urls;
};

void registerDetailTypes()
{
    static const bool registered = [] {
        qmlRegisterUncreatableType<models::UserDetail>("Noctara", 1, 0, "UserDetail", QStringLiteral("test"));
        qmlRegisterUncreatableType<models::PlaylistDetail>("Noctara", 1, 0, "PlaylistDetail", QStringLiteral("test"));
        qmlRegisterUncreatableType<models::CollectionModel>("Noctara", 1, 0, "CollectionModel", QStringLiteral("test"));
        qmlRegisterType<models::CollectionFilter>("Noctara", 1, 0, "CollectionFilter");
        qmlRegisterUncreatableType<models::TrackDetail>("Noctara", 1, 0, "TrackDetail", QStringLiteral("test"));
        qmlRegisterUncreatableType<models::CommentModel>("Noctara", 1, 0, "CommentModel", QStringLiteral("test"));
        qmlRegisterUncreatableType<media::QueueModel>("Noctara", 1, 0, "QueueModel", QStringLiteral("test"));
        return true;
    }();
    (void)registered;
}

}  // namespace

TEST_SUITE("ui.pages")
{
    TEST_CASE("clicking a Home discovery card opens its track list")
    {
        registerDetailTypes();
        RecordingClient client;
        models::CollectionModel history(client);
        models::CollectionModel feed(client);
        models::CollectionModel daily(client);
        models::CollectionModel weekly(client);
        const auto entries = [] {
            api::Track track;
            track.id = 7;
            track.title = QStringLiteral("Discovery track");
            track.artworkUrl = QStringLiteral("https://i1.sndcdn.com/artworks-a-large.jpg");
            return std::vector<api::Entry>{{.item = track, .at = {}, .repostedBy = std::nullopt}};
        };
        for (models::CollectionModel* model : {&history, &feed, &daily, &weekly}) {
            model->setEntries(entries());
            QQmlEngine::setObjectOwnership(model, QQmlEngine::CppOwnership);
        }
        stub::singleton("Account", QStringLiteral("({signedIn: true})"));
        stub::singleton("Catalog", [&](QJSEngine* js) {
            QJSValue catalog = js->evaluate(QStringLiteral("({ensure: list => {}})"));
            catalog.setProperty(QStringLiteral("history"), js->newQObject(&history));
            catalog.setProperty(QStringLiteral("feed"), js->newQObject(&feed));
            catalog.setProperty(QStringLiteral("dailyDrops"), js->newQObject(&daily));
            catalog.setProperty(QStringLiteral("weeklyWave"), js->newQObject(&weekly));
            return catalog;
        });
        stub::singleton("Layout",
                        QStringLiteral("({views: {charts: 'list'}, cardSize: 'medium', playerTime: true,"
                                       " playerWaveform: true, playerVolume: true, playerQueueButton: true})"));
        QJSValue playerObj;
        const WindowHarness harness(
            R"(import "../pages"
        Window {
            width: 1100; height: 800; visible: true
            property string opened: ""
            function openDiscovery(kind) { opened = kind }
            function openDiscoveryPlaylist(kind, model) {}
            function openPlaylist(id) {}
            function openUser(id) {}
            function openTrack(id) {}
            HomePage { anchors.fill: parent }
        })",
            nullptr, [&playerObj](QJSEngine* js) {
                playerObj = js->evaluate(QString::fromUtf8(kPlayerStub));
                playerObj.setProperty(QStringLiteral("playCalls"), 0);
                playerObj.setProperty(QStringLiteral("shuffleCalls"), 0);
                js->evaluate(QStringLiteral("(function(p) {"
                                            "   p.playCollection = function(m, i, c) { this.playCalls++ };"
                                            "   p.shufflePlay = function(m, c) { this.shuffleCalls++ };"
                                            "})"))
                    .call({playerObj});
                return playerObj;
            });
        REQUIRE(test::waitUntil([&] { return daily.count() == 1 && weekly.count() == 1; }));
        QQuickWindow* window = harness.window.get();
        window->requestActivate();
        REQUIRE(test::waitUntil([&] { return QGuiApplication::focusWindow() == window; }));

        // Clicking Play on the daily-drops card starts playback and does NOT open the track list.
        auto* playButton = window->findChild<QQuickItem*>(QStringLiteral("discoveryPlayButton"));
        REQUIRE(playButton != nullptr);
        const QPoint playCenter =
            playButton->mapToScene(QPointF(playButton->width() / 2, playButton->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, {}, playCenter);
        CHECK(playerObj.property(QStringLiteral("playCalls")).toInt() == 1);
        CHECK(window->property("opened").toString().isEmpty());

        // Clicking Shuffle on the daily-drops card shuffles and does NOT open the track list.
        auto* shuffleButton = window->findChild<QQuickItem*>(QStringLiteral("discoveryShuffleButton"));
        REQUIRE(shuffleButton != nullptr);
        const QPoint shuffleCenter =
            shuffleButton->mapToScene(QPointF(shuffleButton->width() / 2, shuffleButton->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, {}, shuffleCenter);
        CHECK(playerObj.property(QStringLiteral("shuffleCalls")).toInt() == 1);
        CHECK(window->property("opened").toString().isEmpty());

        // Clicking the card itself away from the buttons opens the full track list.
        auto* dailyCard = window->findChild<QQuickItem*>(QStringLiteral("discoveryCard_daily-drops"));
        REQUIRE(dailyCard != nullptr);
        const QPoint cardPoint = dailyCard->mapToScene(QPointF(dailyCard->width() / 2, 50)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, {}, cardPoint);
        CHECK(window->property("opened").toString() == QStringLiteral("daily-drops"));
    }

    TEST_CASE("a user page reused for another user loads profile data and lazy tabs cleanly")
    {
        registerDetailTypes();
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));
        RecordingClient client;
        models::UserDetail first(client, 1, 20);
        models::UserDetail second(client, 2, 20);
        QQmlEngine::setObjectOwnership(&first, QQmlEngine::CppOwnership);
        QQmlEngine::setObjectOwnership(&second, QQmlEngine::CppOwnership);
        CHECK(client.asked(QStringLiteral("/users/1")));
        CHECK(client.asked(QStringLiteral("/users/soundcloud:users:1/web-profiles")));
        CHECK(client.asked(QStringLiteral("/users/1/spotlight")));
        CHECK(client.asked(QStringLiteral("/users/1/tracks")));
        CHECK_FALSE(client.asked(QStringLiteral("/users/1/albums")));
        CHECK_FALSE(client.asked(QStringLiteral("/users/1/playlists_without_albums")));
        // Like Main.qml's detail Loader: one user detail replacing another keeps the same UserPage.
        const WindowHarness harness(R"(import "../pages"
        Window {
            id: root
            width: 960; height: 700; visible: true
            property string pageName: ""
            property var detail: null
            property QtObject user: null
            property Item page: loader.item
            Loader {
                id: loader
                anchors.fill: parent
                active: root.user !== null
                sourceComponent: Component { UserPage { detail: root.user } }
            }
        })");
        harness.window->setProperty("user", QVariant::fromValue<QObject*>(&first));
        REQUIRE(test::waitUntil([&] { return harness.item("page") != nullptr; }));
        QQuickItem* page = harness.item("page");
        // Default tab ("all") loads the user's activity stream on first show.
        CHECK(client.asked(QStringLiteral("/stream/users/1")));

        page->setProperty("tab", QStringLiteral("popular"));
        CHECK(client.asked(QStringLiteral("/users/1/toptracks")));
        page->setProperty("tab", QStringLiteral("albums"));
        CHECK(client.asked(QStringLiteral("/users/1/albums")));
        page->setProperty("tab", QStringLiteral("reposts"));
        CHECK(client.asked(QStringLiteral("/stream/users/1/reposts")));
        page->setProperty("tab", QStringLiteral("likes"));
        CHECK(client.asked(QStringLiteral("/users/1/track_likes")));
        page->setProperty("tab", QStringLiteral("following"));
        CHECK(client.asked(QStringLiteral("/users/1/followings")));
        page->setProperty("tab", QStringLiteral("followers"));
        CHECK(client.asked(QStringLiteral("/users/1/followers")));
        page->setProperty("tab", QStringLiteral("playlists"));
        CHECK(client.asked(QStringLiteral("/users/1/playlists_without_albums")));

        harness.window->setProperty("user", QVariant::fromValue<QObject*>(&second));
        REQUIRE(harness.item("page") == page);
        CHECK(page->property("tab").toString() == QStringLiteral("playlists"));
        CHECK(test::waitUntil([&] { return client.asked(QStringLiteral("/users/2/playlists_without_albums")); }, 1000));
    }

    TEST_CASE("a track page reused for another track loads that track's comments on the Comments tab")
    {
        registerDetailTypes();
        stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, ensure: list => {}, "
                                                  "toggleLike: id => {}})"));
        stub::singleton("Account", QStringLiteral("({signedIn: false})"));
        RecordingClient client;
        models::TrackDetail first(client, 1, 20);
        models::TrackDetail second(client, 2, 20);
        QQmlEngine::setObjectOwnership(&first, QQmlEngine::CppOwnership);
        QQmlEngine::setObjectOwnership(&second, QQmlEngine::CppOwnership);
        CHECK(client.asked(QStringLiteral("/tracks/1")));
        CHECK(client.asked(QStringLiteral("/tracks/1/related")));
        const WindowHarness harness(R"(import "../pages"
        Window {
            id: root
            width: 900; height: 700; visible: true
            property QtObject track: null
            property Item page: loader.item
            Loader {
                id: loader
                anchors.fill: parent
                active: root.track !== null
                sourceComponent: Component { TrackPage { detail: root.track } }
            }
        })");
        harness.window->setProperty("track", QVariant::fromValue<QObject*>(&first));
        REQUIRE(test::waitUntil([&] { return harness.item("page") != nullptr; }));
        QQuickItem* page = harness.item("page");
        CHECK_FALSE(client.asked(QStringLiteral("/tracks/1/comments")));  // only on demand
        page->setProperty("tab", QStringLiteral("comments"));
        CHECK(client.asked(QStringLiteral("/tracks/1/comments")));

        harness.window->setProperty("track", QVariant::fromValue<QObject*>(&second));
        REQUIRE(harness.item("page") == page);
        CHECK(page->property("tab").toString() == QStringLiteral("comments"));
        CHECK(test::waitUntil([&] { return client.asked(QStringLiteral("/tracks/2/comments")); }, 1000));
    }

    TEST_CASE("the home page's date and greeting are current again when the page is shown")
    {
        registerDetailTypes();
        RecordingClient client;
        models::CollectionModel history(client);
        models::CollectionModel feed(client);
        models::CollectionModel charts(client);
        for (models::CollectionModel* model : {&history, &feed, &charts}) {
            QQmlEngine::setObjectOwnership(model, QQmlEngine::CppOwnership);
        }
        stub::singleton("Catalog", [&](QJSEngine* js) {
            QJSValue catalog =
                js->evaluate(QStringLiteral("({ensure: name => {}, likedRevision: 0, isLiked: id => false, "
                                            "toggleLike: id => {}})"));
            catalog.setProperty(QStringLiteral("history"), js->newQObject(&history));
            catalog.setProperty(QStringLiteral("feed"), js->newQObject(&feed));
            catalog.setProperty(QStringLiteral("charts"), js->newQObject(&charts));
            return catalog;
        });
        stub::singleton("Account", QStringLiteral("({signedIn: false})"));
        stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));
        const WindowHarness harness(R"(import "../pages"
        Window {
            width: 800; height: 600; visible: true
            property Item page: page
            HomePage { id: page; anchors.fill: parent }
        })");
        QQuickItem* page = harness.item("page");
        REQUIRE(page != nullptr);
        // Pages stay alive while hidden: coming back hours or days later must not show the old date and greeting.
        QTest::qWait(50);
        const QDateTime before = QDateTime::currentDateTime();
        page->setVisible(false);
        page->setVisible(true);
        CHECK(page->property("now").toDateTime() >= before);

        // All 9 time-of-day slots x 4 variants produce distinct non-empty greetings.
        auto* greeting = page->findChild<QQuickItem*>(QStringLiteral("homeGreeting"));
        REQUIRE(greeting != nullptr);
        std::set<QString> distinct;
        for (const int hour : {1, 4, 6, 8, 11, 13, 16, 19, 22}) {
            page->setProperty("now", QDateTime(QDate(2026, 6, 15), QTime(hour, 15)));
            for (const int seed : {0x00000, 0x15555, 0x2AAAA, 0x3FFFF}) {
                page->setProperty("greetingSeed", seed);
                const QString text = greeting->property("text").toString();
                CHECK_FALSE(text.isEmpty());
                distinct.insert(text);
            }
        }
        CHECK(distinct.size() == 36);
    }
}

TEST_SUITE("ui.settings-panes")
{
    TEST_CASE("theme names and issue lines from a theme file are shown as plain text")
    {
        // A theme's name and its (raw TOML key) issue lines are untrusted: rich text would load <img> sources.
        stub::singleton("Themes", QStringLiteral(R"js(({
            themes: [{id: 'a', name: "<img src='image://cover/name'>Aurora", usable: true},
                     {id: 'b', name: "<img src='image://cover/unusable'>Broken", usable: false}],
            selected: 'a',
            selectedIssues: ["<img src='image://cover/issue'> is not a known token"],
            select: id => {}, importFile: url => {}, exportTheme: (id, url) => {}, openFolder: () => {}
        }))js"));
        std::atomic<int> requests = 0;
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): QQmlEngine takes ownership of image providers
        auto* cover = new CountingCoverProvider(requests);
        const WindowHarness harness(R"(import "../settings"
        Window {
            width: 600; height: 400; visible: true
            property Item picker: picker
            ThemePicker { id: picker }
        })",
                                    cover);
        QQuickItem* combo = nullptr;
        for (auto* child : harness.item("picker")->findChildren<QQuickItem*>()) {
            if (child->inherits("QQuickComboBox")) {
                combo = child;
            }
        }
        REQUIRE(combo != nullptr);
        REQUIRE(combo->property("displayText").toString().contains(QStringLiteral("Aurora")));
        auto* popup = combo->property("popup").value<QObject*>();
        REQUIRE(popup != nullptr);
        REQUIRE(QMetaObject::invokeMethod(popup, "open"));
        REQUIRE(test::waitUntil([&] { return popup->property("opened").toBool(); }));
        QTest::qWait(300);
        CHECK_MESSAGE(requests == 0, "image requests from theme text: ", requests.load());
    }

    TEST_CASE("Enter in the empty proxy password field keeps the saved credentials")
    {
        stub::singleton("Network", QStringLiteral(R"js((function() {
            const network = {proxyUsername: 'u', hasProxyCredentials: true, keyringAvailable: true,
                             secretsPersistent: true, calls: []};
            network.saveProxyCredentials = (user, password) => network.calls.push('save ' + user + ':' + password);
            network.forgetProxyCredentials = () => network.calls.push('forget');
            return network;
        })())js"));
        const WindowHarness harness(R"(import "../settings/network"
        Window {
            width: 600; height: 300; visible: true
            property Item credentials: credentials
            function calls() { return Network.calls.join(',') }
            ProxyCredentials { id: credentials; width: 600 }
        })");
        QQuickItem* password = nullptr;
        for (auto* child : harness.item("credentials")->findChildren<QQuickItem*>()) {
            if (child->inherits("QQuickTextField") && child->property("echoMode").toInt() == 2) {  // Password
                password = child;
            }
        }
        REQUIRE(password != nullptr);
        REQUIRE(password->property("text").toString().isEmpty());
        REQUIRE(QMetaObject::invokeMethod(password, "accepted"));
        QVariant calls;
        REQUIRE(QMetaObject::invokeMethod(harness.window.get(), "calls", Q_RETURN_ARG(QVariant, calls)));
        CHECK_MESSAGE(calls.toString().isEmpty(), "credential calls: ", calls.toString());

        password->setProperty("text", QStringLiteral("secret"));  // a typed password is still saved on Enter
        REQUIRE(QMetaObject::invokeMethod(password, "accepted"));
        REQUIRE(QMetaObject::invokeMethod(harness.window.get(), "calls", Q_RETURN_ARG(QVariant, calls)));
        CHECK(calls.toString() == QStringLiteral("save u:secret"));
    }

    // Measurement, skipped by default: what one committed slider step costs a settings page that is on screen
    // (every row of the Appearance page as a delegate). Run with --no-skip -tc="settings page slider step*".
    TEST_CASE("settings page slider step benchmark" * doctest::skip())
    {
        stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));
        stub::singleton("SettingsUi", QStringLiteral("({setValue: (key, value) => '', reset: key => {}})"));
        stub::singleton("App", QStringLiteral("({showToast: (kind, text, action, id) => {}})"));
        settings::SettingsStore store{settings::Schema::builtin()};
        QTemporaryDir dir;
        settings::ConfigFile config{store, dir.filePath(QStringLiteral("config.toml")), {}};
        i18n::LanguageManager languages{store};
        ui::SettingsController controller{store, config, languages};
        ui::SettingsModel* model = controller.page(QStringLiteral("appearance"));
        REQUIRE(model != nullptr);
        const WindowHarness harness(R"(import "../settings"
        Window {
            id: win
            width: 900; height: 4000; visible: true
            property var rows
            property Item list: list
            ListView {
                id: list
                anchors.fill: parent
                model: win.rows
                delegate: SettingsRow { width: 900 }
            }
        })");
        harness.window->setProperty("rows", QVariant::fromValue<QObject*>(model));
        QQuickItem* list = harness.item("list");
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() > 10; }));
        QCoreApplication::processEvents();
        constexpr int kSteps = 60;
        QElapsedTimer clock;
        clock.start();
        for (int step = 0; step < kSteps; ++step) {
            REQUIRE(store.setUserValue(settings::keys::GlassOpacity, 0.2 + 0.01 * step));
            QCoreApplication::processEvents();
        }
        const double perStep = static_cast<double>(clock.nsecsElapsed()) / 1e6 / kSteps;
        MESSAGE("rows: " << list->property("count").toInt() << ", one slider step: " << perStep << " ms");
    }

    // Measurement, skipped by default: one frame of an accent crossfade for 150 buttons (glass buttons with the
    // control glow on, a third of them primary or active). Run with --no-skip -tc="button accent crossfade*".
    TEST_CASE("button accent crossfade benchmark" * doctest::skip())
    {
        installStubs({});
        QString theme = QString::fromUtf8(kThemeStub);
        theme.replace(QStringLiteral("glowControls: false"), QStringLiteral("glowControls: true"))
            .replace(QStringLiteral("glow: 0,"), QStringLiteral("glow: 0.5,"))
            .replace(QStringLiteral("normal: 0,"), QStringLiteral("normal: 250,"))
            .replace(QStringLiteral("buttons: 'plain'"), QStringLiteral("buttons: 'frosted'"))
            .replace(QStringLiteral("flat: true"), QStringLiteral("flat: false"));
        stub::singleton("Theme", theme);
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(import QtQuick
        import Noctara
        Window {
            id: win
            width: 1200; height: 800; visible: true
            property color tone: "#3366ff"
            Flow {
                anchors.fill: parent
                Repeater {
                    model: 150
                    ButtonSurface {
                        required property int index
                        width: 70; height: 36
                        accent: win.tone
                        material: index % 3 === 0 ? "primary" : (index % 3 === 1 ? "frosted" : "flat")
                        active: index % 5 === 0
                    }
                }
            }
        })",
                          QUrl::fromLocalFile(QStringLiteral(NOCTARA_SOURCE_DIR "/src/qml/components/Harness.qml")));
        std::unique_ptr<QObject> window(component.create());
        REQUIRE_MESSAGE(window != nullptr, component.errorString());
        QCoreApplication::processEvents();
        constexpr int kFrames = 90;
        QElapsedTimer clock;
        clock.start();
        for (int frame = 0; frame < kFrames; ++frame) {
            const double t = static_cast<double>(frame) / kFrames;
            window->setProperty(
                "tone", QColor::fromRgbF(static_cast<float>(0.2 + 0.6 * t), 0.4F, static_cast<float>(1.0 - 0.6 * t)));
            QCoreApplication::processEvents();
        }
        const double perFrame = static_cast<double>(clock.nsecsElapsed()) / 1e6 / kFrames;
        MESSAGE("150 buttons, one crossfade frame: " << perFrame << " ms");
    }

    // Measurement, skipped by default: a list row taking another track's numbers, as when the list reuses it while
    // scrolling (plays, likes and reposts change one after the other). Run with --no-skip -tc="row reuse*".
    TEST_CASE("row reuse benchmark" * doctest::skip())
    {
        installStubs({});
        stub::singleton("Layout",
                        QStringLiteral("({rowPlays: true, rowLikes: true, rowReposts: true, rowDuration: true,"
                                       " rowCover: true, density: 'comfortable'})"));
        stub::singleton("Format", QStringLiteral("({revision: 0, duration: ms => '0:00', error: code => '',"
                                                 " count: n => String(n)})"));
        QQmlEngine engine;
        engine.addImageProvider(QStringLiteral("icon"), new SolidIconProvider);  // NOLINT: owned by the engine
        QQmlComponent component(&engine);
        component.setData(R"(import QtQuick
        import Noctara
        Window {
            id: win
            width: 900; height: 200; visible: true
            property int plays: 1
            property int likes: 1
            property int reposts: 1
            CatalogRow {
                width: 900
                index: 0; kind: "track"; itemId: 1; ownerId: 2; permalink: ""; title: "Title"; subtitle: "Artist"
                thumbnail: ""; duration: 1000; followers: undefined; trackCount: undefined; repostedBy: ""
                protectedMedia: false; preview: false; verified: false; album: false; pending: false
                plays: win.plays; likes: win.likes; reposts: win.reposts
            }
        })",
                          QUrl::fromLocalFile(QStringLiteral(NOCTARA_SOURCE_DIR "/src/qml/components/Harness.qml")));
        std::unique_ptr<QObject> window(component.create());
        REQUIRE_MESSAGE(window != nullptr, component.errorString());
        QCoreApplication::processEvents();
        constexpr int kReuses = 300;
        QElapsedTimer clock;
        clock.start();
        for (int reuse = 0; reuse < kReuses; ++reuse) {
            window->setProperty("plays", 1000 + reuse);
            window->setProperty("likes", 100 + reuse);
            window->setProperty("reposts", 10 + reuse);
            QCoreApplication::processEvents();
        }
        const double perReuse = static_cast<double>(clock.nsecsElapsed()) / 1e3 / kReuses;
        MESSAGE("one row reuse: " << perReuse << " us");
    }

    // Measurement, skipped by default: creating 300 icon buttons and tags (what a list page's rows carry), each with
    // a tooltip that is almost never shown. Run with --no-skip -tc="tooltip hosts*".
    TEST_CASE("tooltip hosts benchmark" * doctest::skip())
    {
        installStubs({});
        QQmlEngine engine;
        engine.addImageProvider(QStringLiteral("icon"), new SolidIconProvider);  // NOLINT: owned by the engine
        QQmlComponent component(&engine);
        component.setData(R"(import QtQuick
        import Noctara
        Item {
            width: 1200; height: 800
            Flow {
                anchors.fill: parent
                Repeater {
                    model: 150
                    Row {
                        IconButton { iconName: "heart"; text: "Like" }
                        Tag { text: "Preview"; tooltip: "Only a preview" }
                    }
                }
            }
        })",
                          QUrl::fromLocalFile(QStringLiteral(NOCTARA_SOURCE_DIR "/src/qml/components/Harness.qml")));
        REQUIRE_MESSAGE(component.isReady(), component.errorString());
        constexpr int kRounds = 10;
        QElapsedTimer clock;
        qint64 total = 0;
        for (int round = 0; round < kRounds; ++round) {
            clock.start();
            std::unique_ptr<QObject> root(component.create());
            REQUIRE(root != nullptr);
            total += clock.nsecsElapsed();
        }
        MESSAGE("creating 300 tooltip hosts: " << static_cast<double>(total) / 1e6 / kRounds << " ms");
    }

    // Reported: after clearing a search in Likes or a playlist the rows showed the old, filtered content until the
    // list was scrolled. CollectionFilter asked the source's views to re-read by emitting layoutChanged() alone,
    // which breaks QAbstractItemModel's protocol (layoutChanged must follow layoutAboutToBeChanged), so views
    // remapped their persistent indexes against a stale set and kept the rows they had.
    TEST_CASE("clearing a list search re-reads the rows and keeps the model protocol")
    {
        registerDetailTypes();
        stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, ensure: l => {}, "
                                                  "toggleLike: id => {}})"));
        stub::singleton("Account", QStringLiteral("({signedIn: true})"));
        stub::singleton("Format", QStringLiteral("({revision: 0, duration: ms => '0:00', error: code => '', "
                                                 "count: n => String(n)})"));
        stub::singleton("Layout",
                        QStringLiteral("({rowPlays: false, rowLikes: false, rowReposts: false, rowDuration: false,"
                                       " rowCover: true, density: 'comfortable', views: {}, cardSize: 'medium'})"));
        RecordingClient client;
        models::CollectionModel source(client);
        std::vector<api::Entry> entries;
        const auto titleOf = [](int i) {
            return QStringLiteral("Track %1").arg(i, 3, 10, QLatin1Char('0'));
        };
        for (int i = 0; i < 60; ++i) {
            api::Track track;
            track.id = i + 1;
            track.title = i == 45 ? QStringLiteral("Ya boleyu") : titleOf(i);
            track.user.username = QStringLiteral("artist");
            entries.push_back({.item = track, .at = {}, .repostedBy = std::nullopt});
        }
        source.setEntries(entries);
        QQmlEngine::setObjectOwnership(&source, QQmlEngine::CppOwnership);
        const WindowHarness harness(R"(Window {
            width: 500; height: 400; visible: true
            property QtObject filter: listFilter
            property Item view: view
            property QtObject src: null
            CollectionFilter { id: listFilter; source: src }
            CollectionView { id: view; anchors.fill: parent; model: listFilter.model; underPlayer: false }
        })");
        harness.window->setProperty("src", QVariant::fromValue<QObject*>(&source));
        QQuickItem* view = harness.item("view");
        QObject* filter = harness.object("filter");
        QQuickItem* list = nullptr;
        for (QQuickItem* child : view->findChildren<QQuickItem*>()) {
            if (QByteArrayView(child->metaObject()->className()).startsWith("QQuickListView")) {
                list = child;
            }
        }
        REQUIRE(list != nullptr);
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 60; }));
        // Every signal the filter emits on the source must obey the model protocol, in particular the paired
        // layoutAboutToBeChanged/layoutChanged it uses to make the rows re-read.
        test::ModelTester tester(&source);
        const auto rowTitle = [list](int row) {
            QQuickItem* item = nullptr;
            (void)QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, row));
            return item != nullptr ? item->property("title").toString() : QStringLiteral("<not created>");
        };

        // Scrolled down, as when browsing a long Likes list.
        list->setProperty("contentY", 40.0 * 40.0);
        REQUIRE(test::waitUntil([&] { return rowTitle(40) == titleOf(40); }));

        filter->setProperty("text", QStringLiteral("boleyu"));
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 1; }));
        REQUIRE(test::waitUntil([&] { return rowTitle(0) == u"Ya boleyu"; }));

        filter->setProperty("text", QString());
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 60; }));
        // Whatever row the view sits on, the delegates there show that row of the source list.
        REQUIRE(test::waitUntil([&] {
            const int top = std::max(0, static_cast<int>(list->property("contentY").toReal() / 40.0));
            for (int row = top; row < std::min(60, top + 8); ++row) {
                if (rowTitle(row) != titleOf(row)) {
                    return false;
                }
            }
            return true;
        }));
    }

    TEST_CASE("a number-field settings row shows its unit")
    {
        stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));
        stub::singleton("SettingsUi", QStringLiteral("({setValue: (key, value) => '', reset: key => {}})"));
        stub::singleton("App", QStringLiteral("({showToast: (kind, text, action, id) => {}})"));
        // 0..102400 MB in steps of 256 is too many steps for a slider, so the row edits it in a number field.
        const WindowHarness harness(R"(import "../settings"
        Window {
            width: 600; height: 200; visible: true
            property Item row: row
            SettingsRow {
                id: row
                width: 600
                key: "storage.audio.max_size_mb"; type: "int"; label: "Disk space for tracks"; description: ""
                value: 2048; isDefault: true; options: []; minimum: 0; maximum: 102400; step: 256; unit: "MB"
                requiresRestart: false; overridden: false; overrideHint: ""; shown: true; disabledReason: ""
                section: "audio"; sectionLabel: "Audio"; sectionDescription: ""; categoryLabel: "Storage"
                sectionStart: false; status: ""
            }
        })");
        QQuickItem* row = harness.item("row");
        REQUIRE(row->property("numberField").toBool());
        bool unitShown = false;
        for (auto* child : row->findChildren<QQuickItem*>()) {
            if (child->isVisible() && child->inherits("QQuickText") &&
                child->property("text").toString().contains(QStringLiteral("MB"))) {
                unitShown = true;
            }
        }
        CHECK(unitShown);
    }

    TEST_CASE("the accounts pane preselects a browser profile found before it was created")
    {
        // The settings Loader recreates the pane on every category switch; the profiles from an earlier scan stay.
        stub::singleton("Account", QStringLiteral(R"js(({
            signedIn: false, state: 0, busy: false, browserBusy: false, persistent: true,
            keyringAvailable: true, displayName: '', username: '', avatarUrl: '', permalinkUrl: '',
            browserProfiles: [{id: 'p1', label: 'Firefox', encrypted: false}],
            discoverBrowsers: () => {}, importBrowserToken: id => {}, signInWithToken: token => {}, signOut: () => {}
        }))js"));
        const WindowHarness harness(R"(import "../settings"
        Window {
            width: 700; height: 800; visible: true
            property Item pane: pane
            AccountsPane { id: pane; anchors.fill: parent }
        })");
        QQuickItem* import = nullptr;
        for (auto* child : harness.item("pane")->findChildren<QQuickItem*>()) {
            if (child->property("text").toString() == QStringLiteral("Import session…") &&
                child->property("variant").toString() == QStringLiteral("primary")) {
                import = child;
            }
        }
        REQUIRE(import != nullptr);
        CHECK(import->isEnabled());
    }

    TEST_CASE("the accounts pane exposes the interactive sign-in window, collapsible token guide and v20 dialog")
    {
        stub::singleton("Account", [&](QJSEngine* js) {
            return js->evaluate(QStringLiteral(R"js((function() {
                const obj = {
                    signedIn: false, state: 0, busy: false, browserBusy: false, persistent: true,
                    keyringAvailable: true, keyringLocked: false,
                    webSignInAvailable: true, webSignInActive: false, webSignInPreparing: false,
                    webSignInStatus: '', cookieConsentPlatform: 'windows',
                    displayName: '', username: '', avatarUrl: '', permalinkUrl: '',
                    browserProfiles: [{id: 'p1', label: 'Google Chrome — Default', encrypted: true}],
                    webStarts: 0,
                    discoverBrowsers: () => {}, importBrowserToken: id => {},
                    signInWithToken: token => {}, signOut: () => {},
                    startWebSignIn: function() { this.webStarts += 1 },
                    cancelWebSignIn: () => {}
                };
                return obj;
            })())js"));
        });
        const WindowHarness harness(R"(import "../settings"
        Window {
            width: 700; height: 900; visible: true
            property Item pane: pane
            AccountsPane { id: pane; anchors.fill: parent }
        })");
        QQuickItem* pane = harness.item("pane");
        REQUIRE(pane != nullptr);

        auto* webBtn = pane->findChild<QQuickItem*>(QStringLiteral("webSignInButton"));
        REQUIRE(webBtn != nullptr);
        CHECK(webBtn->isVisible());
        CHECK(webBtn->isEnabled());
        CHECK(webBtn->property("variant").toString() == QStringLiteral("primary"));

        auto* helpToggle = pane->findChild<QQuickItem*>(QStringLiteral("tokenHelpToggle"));
        auto* helpCard = pane->findChild<QQuickItem*>(QStringLiteral("tokenHelpCard"));
        REQUIRE(helpToggle != nullptr);
        REQUIRE(helpCard != nullptr);
        CHECK_FALSE(helpCard->isVisible());
        QMetaObject::invokeMethod(helpToggle, "clicked");
        QCoreApplication::processEvents();
        CHECK(helpCard->isVisible());

        // Triggering the v20 dialog and clicking "Paste token manually" (reject) reveals the token guide.
        QMetaObject::invokeMethod(helpToggle, "clicked");
        QCoreApplication::processEvents();
        CHECK_FALSE(helpCard->isVisible());
        auto* appBound = pane->findChild<QObject*>(QStringLiteral("appBoundDialog"));
        REQUIRE(appBound != nullptr);
        appBound->setProperty("profileLabel", QStringLiteral("Google Chrome — Default"));
        QMetaObject::invokeMethod(appBound, "open");
        QCoreApplication::processEvents();
        CHECK(appBound->property("opened").toBool());
        QMetaObject::invokeMethod(appBound, "reject");
        QCoreApplication::processEvents();
        CHECK(helpCard->isVisible());
    }

    TEST_CASE("the about page names the glass blur and surface instead of showing their ids")
    {
        stub::singleton("App", QStringLiteral("({version: '1.0', licenseText: id => ''})"));
        stub::singleton("SettingsUi", QStringLiteral("({configPath: '/tmp/config.toml', openConfigFile: () => {}})"));
        const WindowHarness harness(R"(import "../settings"
        Window {
            width: 700; height: 800; visible: true
            property Item pane: pane
            AboutPane { id: pane; anchors.fill: parent }
        })");
        // The Theme stub uses the 'solid' blur and the 'flat' surface.
        bool named = false;
        for (auto* child : harness.item("pane")->findChildren<QQuickItem*>()) {
            const QString text = child->inherits("QQuickText") ? child->property("text").toString() : QString();
            CHECK_FALSE(text.contains(QStringLiteral("solid / flat")));
            named = named || text.contains(QStringLiteral("Solid (no blur)"));
        }
        CHECK(named);
    }

    TEST_CASE("the glass names on the about page follow a live language switch")
    {
        stub::singleton("App", QStringLiteral("({version: '1.0', licenseText: id => ''})"));
        stub::singleton("SettingsUi", QStringLiteral("({configPath: '/tmp/config.toml', openConfigFile: () => {}})"));
        settings::SettingsStore store{settings::Schema::builtin()};
        REQUIRE(store.setUserValue(settings::keys::Language, QStringLiteral("en")).has_value());
        i18n::LanguageManager languages{store};
        WindowHarness harness(R"(import "../settings"
        Window {
            width: 700; height: 800; visible: true
            property Item pane: pane
            AboutPane { id: pane; anchors.fill: parent }
        })");
        const auto shows = [&](const QString& needle) {
            const auto children = harness.item("pane")->findChildren<QQuickItem*>();
            return std::ranges::any_of(children, [&](QQuickItem* child) {
                return child->inherits("QQuickText") && child->property("text").toString().contains(needle);
            });
        };
        CHECK(shows(QStringLiteral("Solid (no blur) / flat")));
        REQUIRE(store.setUserValue(settings::keys::Language, QStringLiteral("ru")).has_value());
        harness.engine.retranslate();
        CHECK(shows(QStringLiteral("Сплошной (без размытия) / плоский")));
        REQUIRE(store.setUserValue(settings::keys::Language, QStringLiteral("en")).has_value());
        harness.engine.retranslate();
        CHECK(shows(QStringLiteral("Solid (no blur) / flat")));
    }

    TEST_CASE("a narrow player bar replaces the inline volume slider with a vertical hover popover")
    {
        stub::singleton("Layout",
                        QStringLiteral("({playerSize: 'regular', playerPosition: 'bottom', playerWaveform: false,"
                                       " playerTime: true, playerVolume: true, playerQueueButton: true})"));
        QJSValue playerObj;
        const WindowHarness harness(
            R"(Window {
                id: root
                width: 1040; height: 600; visible: true
                property alias bar: bar
                NowPlayingBar {
                    id: bar
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.margins: 16
                    height: implicitHeight
                }
            })",
            nullptr, [&playerObj](QJSEngine* js) {
                playerObj = js->evaluate(QString::fromUtf8(kPlayerStub));
                return playerObj;
            });
        QQuickWindow* window = harness.window.get();
        QQuickItem* bar = harness.item("bar");
        REQUIRE(bar != nullptr);
        auto* muteButton = bar->findChild<QQuickItem*>(QStringLiteral("volumeMuteButton"));
        auto* inlineSlider = bar->findChild<QQuickItem*>(QStringLiteral("volumeInlineSlider"));
        auto* volumePopup = bar->findChild<QObject*>(QStringLiteral("volumePopup"));
        auto* popupSlider = bar->findChild<QQuickItem*>(QStringLiteral("volumePopupSlider"));
        REQUIRE(muteButton != nullptr);
        REQUIRE(inlineSlider != nullptr);
        REQUIRE(volumePopup != nullptr);
        REQUIRE(popupSlider != nullptr);

        // Wide window: inline slider is shown, hovering the mute icon does not open the popover.
        CHECK(inlineSlider->isVisible());
        const auto moveTo = [window](QQuickItem* item) {
            const QPoint center = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
            QTest::mouseMove(window, center);
        };
        moveTo(muteButton);
        QCoreApplication::processEvents();
        CHECK_FALSE(volumePopup->property("visible").toBool());

        // Narrow/square window: inline slider hides, hovering the mute button opens the vertical slider above the bar.
        window->resize(640, 640);
        REQUIRE(test::waitUntil([&] { return !inlineSlider->isVisible(); }));
        QTest::mouseMove(window, QPoint(4, 4));
        QCoreApplication::processEvents();
        moveTo(muteButton);
        REQUIRE(test::waitUntil([&] { return volumePopup->property("visible").toBool(); }));
        CHECK(popupSlider->property("orientation").toInt() == Qt::Vertical);
        const qreal barTop = bar->mapToScene(QPointF(0, 0)).y();
        CHECK(volumePopup->property("y").toReal() + volumePopup->property("height").toReal() <= barTop);

        // Moving the pointer elsewhere inside the window closes the popover after its short hover grace period.
        QTest::mouseMove(window, QPoint(12, 12));
        REQUIRE(test::waitUntil([&] { return !volumePopup->property("visible").toBool(); }, 1000));

        // Re-open, press and drag the vertical slider outside the popover, release inside the window: must stay open
        // during the drag and close once released away from the popover.
        moveTo(muteButton);
        REQUIRE(test::waitUntil([&] { return volumePopup->property("visible").toBool(); }));
        const QPoint sliderPos =
            popupSlider->mapToScene(QPointF(popupSlider->width() / 2, popupSlider->height() * 0.65)).toPoint();
        QTest::mouseMove(window, sliderPos);
        QTest::mousePress(window, Qt::LeftButton, {}, sliderPos);
        const QPoint outsideInsideWindow(12, 12);
        QTest::mouseMove(window, outsideInsideWindow);
        QCoreApplication::processEvents();
        CHECK(volumePopup->property("visible").toBool());
        QTest::mouseRelease(window, Qt::LeftButton, {}, outsideInsideWindow);
        CHECK(playerObj.property(QStringLiteral("volume")).toNumber() != doctest::Approx(0.8));

        REQUIRE(test::waitUntil([&] { return !volumePopup->property("visible").toBool(); }, 1000));

        // Widening the window restores the inline slider and closes an open popover immediately.
        moveTo(muteButton);
        REQUIRE(test::waitUntil([&] { return volumePopup->property("visible").toBool(); }));
        window->resize(1040, 640);
        REQUIRE(
            test::waitUntil([&] { return inlineSlider->isVisible() && !volumePopup->property("visible").toBool(); }));
    }

    TEST_CASE("protected and regular track rows both offer a single Play next button")
    {
        stub::singleton("Layout",
                        QStringLiteral("({rowPlays: true, rowLikes: false, rowReposts: false, rowDuration: true,"
                                       " rowCover: true, density: 'comfortable'})"));
        stub::singleton("Format", QStringLiteral("({revision: 0, duration: ms => '1:43', error: code => '',"
                                                 " count: n => String(n)})"));
        const WindowHarness harness(R"(Window {
            id: root
            width: 720; height: 160; visible: true
            property alias row: row
            property int playNextCalls: 0
            CatalogRow {
                id: row
                width: root.width
                index: 0; kind: "track"; itemId: 1; ownerId: 2; permalink: ""; title: "Protected"; subtitle: "Artist"
                thumbnail: ""; duration: 103000; plays: 3800; likes: 0; reposts: 0; followers: undefined
                trackCount: undefined; repostedBy: ""; protectedMedia: true; preview: false; verified: false
                album: false; pending: false
                onPlayNextRequested: root.playNextCalls++
            }
        })");
        QQuickWindow* window = harness.window.get();
        QQuickItem* row = harness.item("row");
        REQUIRE(row != nullptr);
        auto* playNext = row->findChild<QQuickItem*>(QStringLiteral("rowPlayNextButton"));
        REQUIRE(playNext != nullptr);
        CHECK(row->findChild<QQuickItem*>(QStringLiteral("rowEnqueueButton")) == nullptr);
        // The button reserves space on protected ("Not cacheable") rows just like regular tracks.
        CHECK(playNext->isVisible());

        // Hovering the row reveals the Play next button and clicking it fires playNextRequested.
        const QPoint center = playNext->mapToScene(QPointF(playNext->width() / 2, playNext->height() / 2)).toPoint();
        QTest::mouseMove(window, center);
        REQUIRE(test::waitUntil([&] { return playNext->isEnabled(); }));
        QTest::mouseClick(window, Qt::LeftButton, {}, center);
        CHECK(window->property("playNextCalls").toInt() == 1);
    }

    TEST_CASE("DownloadsPage renders the cache info panel and switches between All, Likes and Custom tabs")
    {
        registerDetailTypes();
        RecordingClient client;
        models::CollectionModel allTracks(client);
        models::CollectionModel likedTracks(client);
        models::CollectionModel customTracks(client);
        models::CollectionModel catalogLikes(client);
        const auto makeTrack = [](qint64 id, const QString& title, qint64 durationMs) {
            api::Track t;
            t.id = id;
            t.title = title;
            t.user.username = QStringLiteral("artist");
            t.durationMs = durationMs;
            return api::Entry{.item = std::move(t), .at = {}, .repostedBy = std::nullopt};
        };
        allTracks.setEntries({makeTrack(1, QStringLiteral("Liked Song"), 180'000),
                              makeTrack(2, QStringLiteral("Random Song"), 120'000),
                              makeTrack(-1, QStringLiteral("My Local Song"), 200'000)});
        likedTracks.setEntries({makeTrack(1, QStringLiteral("Liked Song"), 180'000)});
        customTracks.setEntries({makeTrack(-1, QStringLiteral("My Local Song"), 200'000)});
        for (models::CollectionModel* m : {&allTracks, &likedTracks, &customTracks, &catalogLikes}) {
            QQmlEngine::setObjectOwnership(m, QQmlEngine::CppOwnership);
        }
        stub::singleton("Account", QStringLiteral("({signedIn: true})"));
        stub::singleton("Catalog", [&](QJSEngine* js) {
            QJSValue catalog =
                js->evaluate(QStringLiteral("({ensure: list => {}, likedRevision: 0, isLiked: id => id === 1,"
                                            " toggleLike: id => {}})"));
            catalog.setProperty(QStringLiteral("likes"), js->newQObject(&catalogLikes));
            return catalog;
        });
        stub::singleton("Downloads", [&](QJSEngine* js) {
            QJSValue dl = js->evaluate(
                QStringLiteral("({loaded: true, watching: false, totalDurationMs: 500000, likedDurationMs: 180000,"
                               " customDurationMs: 200000, customBytes: 4200000, customCount: 1,"
                               " refresh: () => {}, remove: id => {}})"));
            dl.setProperty(QStringLiteral("tracks"), js->newQObject(&allTracks));
            dl.setProperty(QStringLiteral("likedTracks"), js->newQObject(&likedTracks));
            dl.setProperty(QStringLiteral("customTracks"), js->newQObject(&customTracks));
            return dl;
        });
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));
        stub::singleton("Storage",
                        QStringLiteral("({tracksBytes: 12000000, partialBytes: 500000, coverBytes: 200000,"
                                       " audioDiskBytes: 12700000, audioDiskBudget: 2147483648, audioDiskEnabled: true,"
                                       " clearOnExit: false, totalBytes: 15000000, freeBytes: 50000000000,"
                                       " cachedTracks: 2, partialTracks: 1, memoryBytes: 4000000,"
                                       " memoryBudget: 33554432, diskFull: false, location: '/tmp/noctara-cache',"
                                       " problem: '', clearing: false, refresh: () => {}, clear: part => {}})"));

        const WindowHarness harness(R"(import "../pages"
        Window {
            id: root
            width: 960; height: 720; visible: true
            property alias page: downloadsPage
            property string settingsCategory: ""
            property string activePage: "downloads"
            property int addOpened: 0
            function openAddLocalTrack() { addOpened++ }
            DownloadsPage {
                id: downloadsPage
                anchors.fill: parent
            }
        })");

        QQuickItem* page = harness.item("page");
        REQUIRE(page != nullptr);
        auto* cachePanel = page->findChild<QQuickItem*>(QStringLiteral("downloadsCachePanel"));
        auto* tabSwitch = page->findChild<QQuickItem*>(QStringLiteral("downloadsTabSwitch"));
        auto* addBtn = page->findChild<QQuickItem*>(QStringLiteral("downloadsAddCustomButton"));
        REQUIRE(cachePanel != nullptr);
        REQUIRE(tabSwitch != nullptr);
        REQUIRE(addBtn != nullptr);
        CHECK(cachePanel->isVisible());
        CHECK(cachePanel->height() > 80);
        CHECK(addBtn->isVisible());

        QQuickItem* list = nullptr;
        for (QQuickItem* child : page->findChildren<QQuickItem*>()) {
            if (QByteArrayView(child->metaObject()->className()).startsWith("QQuickListView")) {
                list = child;
            }
        }
        REQUIRE(list != nullptr);

        // Default "all" tab shows all 3 tracks.
        CHECK(page->property("tab").toString() == u"all");
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 3; }));

        // Switching to "likes" shows only the liked track.
        page->setProperty("tab", QStringLiteral("likes"));
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 1; }));
        CHECK(tabSwitch->property("currentId").toString() == u"likes");

        // Switching to "custom" shows only the custom track.
        page->setProperty("tab", QStringLiteral("custom"));
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 1; }));
        CHECK(tabSwitch->property("currentId").toString() == u"custom");

        // Switching back to "all" restores the full list.
        page->setProperty("tab", QStringLiteral("all"));
        REQUIRE(test::waitUntil([&] { return list->property("count").toInt() == 3; }));
    }

    TEST_CASE("typing in PlaylistPage's FilterField keeps active focus as the filtered list changes")
    {
        registerDetailTypes();
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));
        stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, toggleLike: id => {}})"));
        stub::singleton("Account", QStringLiteral("({signedIn: false})"));

        RecordingClient client;
        models::PlaylistDetail detail(client, 77);
        QQmlEngine::setObjectOwnership(&detail, QQmlEngine::CppOwnership);
        auto makeTrack = [](api::Id id, const char* title) {
            api::Track t;
            t.id = id;
            t.title = QString::fromLatin1(title);
            t.user.id = 1;
            t.user.username = QStringLiteral("Artist");
            t.durationMs = 180000;
            api::Entry e;
            e.item = std::move(t);
            return e;
        };
        detail.tracks()->applyEntries({
            makeTrack(1, "Alpha One"),
            makeTrack(2, "Beta Two"),
            makeTrack(3, "Gamma Three"),
            makeTrack(4, "Delta Four"),
        });

        const WindowHarness harness(R"(import "../pages"
        Window {
            id: root
            width: 960; height: 700; visible: true
            property string page: "library"
            property var detail: ({ kind: "playlist", id: 77 })
            property QtObject playlist: null
            property Item playlistPage: page
            PlaylistPage {
                id: page
                anchors.fill: parent
                detail: root.playlist
            }
        })");
        harness.window->setProperty("playlist", QVariant::fromValue<QObject*>(&detail));
        QQuickWindow* window = harness.window.get();
        window->requestActivate();
        REQUIRE(test::waitUntil([&] { return QGuiApplication::focusWindow() == window; }));

        QQuickItem* page = harness.item("playlistPage");
        REQUIRE(page != nullptr);

        QQuickItem* field = nullptr;
        REQUIRE(test::waitUntil([&] {
            for (QQuickItem* child : page->findChildren<QQuickItem*>()) {
                if (QByteArrayView(child->metaObject()->className()).startsWith("FilterField_QMLTYPE")) {
                    field = child;
                    return true;
                }
            }
            return false;
        }));
        REQUIRE(field != nullptr);

        // Open the playlist filter with '/' and type a query that drops row 0, narrows further, hits empty, then
        // backspaces.
        QTest::keyClick(window, Qt::Key_Slash);
        REQUIRE(field->hasActiveFocus());

        for (const char ch : {'g', 'a', 'm', 'z'}) {
            QTest::keyClick(window, ch);
            QCoreApplication::processEvents();
            CHECK_MESSAGE(field->hasActiveFocus(), "lost focus after typing '", ch, "'");
        }
        CHECK(field->property("text").toString() == u"gamz");

        QTest::keyClick(window, Qt::Key_Backspace);
        QCoreApplication::processEvents();
        CHECK(field->hasActiveFocus());
        CHECK(field->property("text").toString() == u"gam");
    }

    TEST_CASE("NowPlayingBar swallows left clicks on empty areas so tracks behind it are not activated")
    {
        stub::singleton(
            "Player",
            QStringLiteral("({hasTrack: true, trackId: 42, artistId: 7, title: 'Track', artist: 'Art', "
                           "coverUrl: '', preview: false, errorCode: -1, playing: false, loading: false, "
                           "canGoNext: false, shuffle: false, repeat: 'off', position: 0, duration: 1000, "
                           "volume: 0.8, muted: false, waveform: [], cachedRanges: [], "
                           "toggleShuffle: () => {}, previous: () => {}, playPause: () => {}, next: () => {}, "
                           "cycleRepeat: () => {}, seek: ms => {}, toggleMute: () => {}})"));
        stub::singleton("Cast", QStringLiteral("({enabled: false, connected: false, deviceName: ''})"));

        const WindowHarness harness(R"(Window {
            id: root
            width: 960; height: 200; visible: true
            property int behindClicks: 0
            property int menuCalls: 0
            property Item bar: bar
            function showPlayerMenu(item, pos) { menuCalls++ }

            Rectangle {
                anchors.fill: parent
                MouseArea {
                    anchors.fill: parent
                    onClicked: root.behindClicks++
                }
            }
            NowPlayingBar {
                id: bar
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                z: 1
            }
        })");
        QQuickWindow* window = harness.window.get();
        window->requestActivate();
        REQUIRE(test::waitUntil([&] { return QGuiApplication::focusWindow() == window; }));

        QQuickItem* bar = harness.item("bar");
        REQUIRE(bar != nullptr);
        auto* artistArea = bar->findChild<QQuickItem*>(QStringLiteral("nowPlayingArtistArea"));
        REQUIRE(artistArea != nullptr);

        // Left-click right below the artist label inside the player bar: must not fall through to the layer behind.
        const QPointF belowArtist = artistArea->mapToScene(QPointF(8, artistArea->height() + 6));
        REQUIRE(belowArtist.y() < bar->mapToScene(QPointF(0, bar->height())).y());
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, belowArtist.toPoint());
        QCoreApplication::processEvents();
        CHECK(window->property("behindClicks").toInt() == 0);
        CHECK(window->property("menuCalls").toInt() == 0);

        // Right-click in the same spot still opens the player context menu.
        QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, belowArtist.toPoint());
        QCoreApplication::processEvents();
        CHECK(window->property("behindClicks").toInt() == 0);
        CHECK(window->property("menuCalls").toInt() == 1);
    }

    TEST_CASE("SettingsRow restores Switch and Slider controls when commit is rejected")
    {
        stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));
        stub::singleton("SettingsUi",
                        QStringLiteral("({setValue: (key, value) => 'rejected by validation', reset: key => {}})"));
        stub::singleton("App", QStringLiteral("({showToast: (kind, text, action, id) => {}})"));

        const WindowHarness harness(R"(import "../settings"
        Window {
            id: root
            width: 640; height: 320; visible: true
            property bool boolVal: false
            property int sliderVal: 50
            property Item boolRow: boolRow
            property Item sliderRow: sliderRow
            Column {
                width: 600
                SettingsRow {
                    id: boolRow
                    width: 600
                    key: "test.flag"; type: "bool"; label: "Flag"; description: ""
                    value: root.boolVal; isDefault: true; options: []; minimum: 0; maximum: 0; step: 0; unit: ""
                    requiresRestart: false; overridden: false; overrideHint: ""; shown: true; disabledReason: ""
                    section: "s"; sectionLabel: "S"; sectionDescription: ""; categoryLabel: "C"
                    sectionStart: false; status: ""
                }
                SettingsRow {
                    id: sliderRow
                    width: 600
                    key: "test.level"; type: "int"; label: "Level"; description: ""
                    value: root.sliderVal; isDefault: true; options: []; minimum: 0; maximum: 100; step: 10; unit: "%"
                    requiresRestart: false; overridden: false; overrideHint: ""; shown: true; disabledReason: ""
                    section: "s"; sectionLabel: "S"; sectionDescription: ""; categoryLabel: "C"
                    sectionStart: false; status: ""
                }
            }
        })");

        QQuickItem* boolRow = harness.item("boolRow");
        QQuickItem* sliderRow = harness.item("sliderRow");
        REQUIRE(boolRow != nullptr);
        REQUIRE(sliderRow != nullptr);

        QQuickItem* sw = nullptr;
        for (QQuickItem* child : boolRow->findChildren<QQuickItem*>()) {
            if (QByteArrayView(child->metaObject()->className()).startsWith("Switch_QMLTYPE")) {
                sw = child;
                break;
            }
        }
        QQuickItem* slider = nullptr;
        for (QQuickItem* child : sliderRow->findChildren<QQuickItem*>()) {
            if (QByteArrayView(child->metaObject()->className()).startsWith("Slider_QMLTYPE")) {
                slider = child;
                break;
            }
        }
        REQUIRE(sw != nullptr);
        REQUIRE(slider != nullptr);
        CHECK_FALSE(sw->property("checked").toBool());
        CHECK(slider->property("value").toDouble() == doctest::Approx(50.0));

        // Simulate a user toggle/drag whose commit is rejected: both controls must snap back AND remain bound.
        sw->setProperty("checked", true);
        QMetaObject::invokeMethod(sw, "toggled");
        CHECK_FALSE(sw->property("checked").toBool());
        harness.window->setProperty("boolVal", true);
        CHECK(sw->property("checked").toBool());

        slider->setProperty("value", 80.0);
        QMetaObject::invokeMethod(slider, "moved");
        CHECK(slider->property("value").toDouble() == doctest::Approx(50.0));
        harness.window->setProperty("sliderVal", 70);
        CHECK(slider->property("value").toDouble() == doctest::Approx(70.0));
    }

    TEST_CASE("SettingsRow opens visualizer permission dialog when retrying after denial")
    {
        stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));
        stub::singleton("SettingsUi", QStringLiteral("({commits: 0, setValue: function(key, value) { "
                                                     "this.commits += 1; return ''; }, reset: key => {}})"));
        stub::singleton("App", QStringLiteral("({showToast: (kind, text, action, id) => {}})"));

        const WindowHarness harness(
            R"(import "../settings"
            Window {
                id: root
                width: 640; height: 240; visible: true
                property int dialogCalls: 0
                property int commits: SettingsUi.commits
                property string waveVal: "ambient"
                property Item waveRow: waveRow
                function openVisualizerPermissionDialog() { dialogCalls += 1 }
                SettingsRow {
                    id: waveRow
                    width: 600
                    key: "appearance.motion.discovery_wave"; type: "enum"; label: "Discovery card wave"; description: ""
                    value: root.waveVal; isDefault: true
                    options: [{id: "ambient", label: "Ambient wave"}, {id: "visualizer", label: "Audio visualizer"}]
                    minimum: 0; maximum: 0; step: 0; unit: ""
                    requiresRestart: false; overridden: false; overrideHint: ""; shown: true; disabledReason: ""
                    section: "motion"; sectionLabel: "Motion"; sectionDescription: ""; categoryLabel: "Appearance"
                    sectionStart: false; status: ""
                }
            })",
            nullptr, [](QJSEngine* js) {
                return js->evaluate(QStringLiteral(
                    "({visualizerPermissionDenied: true, canOpenVisualizerPermissionSettings: true, "
                    "retryVisualizerPermission: () => {}, openVisualizerPermissionSettings: () => {}})"));
            });

        QQuickItem* waveRow = harness.item("waveRow");
        REQUIRE(waveRow != nullptr);
        QVariant accepted;
        REQUIRE(QMetaObject::invokeMethod(waveRow, "commit", Q_RETURN_ARG(QVariant, accepted),
                                          Q_ARG(QVariant, QStringLiteral("visualizer"))));
        CHECK_FALSE(accepted.toBool());
        CHECK(harness.window->property("dialogCalls").toInt() == 1);
        CHECK(harness.window->property("commits").toInt() == 0);
    }

    TEST_CASE("LocalTracksController sweeps stale tmp files on startup and fails updateMetadata on unreadable cover")
    {
        QTemporaryDir dir;
        api::LocalSourceStore store(dir.filePath(QStringLiteral("sources")));
        REQUIRE(QDir().mkpath(store.tmpDir()));
        const QString orphan = store.tmpDir() + QStringLiteral("/stale-preview.jpg");
        {
            QFile f(orphan);
            REQUIRE(f.open(QIODevice::WriteOnly));
            REQUIRE(f.write("leftover") > 0);
        }

        test::FakeOrigin origin;
        ui::LocalTracksController controller(store, origin, dir.path());
        CHECK_FALSE(QFileInfo::exists(orphan));

        api::LocalSource src;
        src.trackId = store.allocateLocalId();
        src.audioFile = QStringLiteral("a.mp3");
        src.title = QStringLiteral("Original");
        src.artist = QStringLiteral("Artist");
        src.origin = QStringLiteral("file");
        REQUIRE(store.upsert(src));

        QSignalSpy savedSpy(&controller, &ui::LocalTracksController::saved);
        controller.updateMetadata(src.trackId, QStringLiteral("Updated"), QStringLiteral("Artist"), {},
                                  dir.filePath(QStringLiteral("does-not-exist.png")));
        CHECK(savedSpy.isEmpty());
        CHECK_FALSE(controller.errorText().isEmpty());
        const std::optional<api::LocalSource> unchanged = store.find(src.trackId);
        REQUIRE(unchanged.has_value());
        CHECK(unchanged->title == u"Original");
    }

    TEST_CASE("QueueDrawer opens centered on the currently playing track and re-centers on reopen")
    {
        media::PlaybackQueue queue;
        media::QueueModel model(queue);
        queue.replace(queueItems(200), 120);
        model.reload();
        QQmlEngine::setObjectOwnership(&model, QQmlEngine::CppOwnership);
        const WindowHarness harness(R"(Window {
            width: 420; height: 480; visible: true
            property Item drawer: drawer
            QueueDrawer {
                id: drawer
                anchors.fill: parent
                open: false
            }
        })",
                                    nullptr, [&model](QJSEngine* js) {
                                        QJSValue player = js->evaluate(QString::fromUtf8(kPlayerStub));
                                        player.setProperty(QStringLiteral("queue"), js->newQObject(&model));
                                        return player;
                                    });
        QQuickItem* drawer = harness.item("drawer");
        REQUIRE(drawer != nullptr);

        auto findQueueList = [&]() -> QQuickItem* {
            for (QQuickItem* child : drawer->findChildren<QQuickItem*>()) {
                if (QByteArrayView(child->metaObject()->className()).startsWith("QueueList_QMLTYPE")) {
                    return child;
                }
            }
            return nullptr;
        };
        QQuickItem* list = findQueueList();
        REQUIRE(list != nullptr);

        // Open the queue drawer: current item (120) must be centered inside the viewport.
        drawer->setProperty("open", true);
        REQUIRE(test::waitUntil([&] {
            const qreal y = list->property("contentY").toReal();
            const qreal h = list->height();
            const qreal rowY = 120.0 * 40.0;
            return h > 0 && y <= rowY && rowY + 40.0 <= y + h;
        }));

        // Close, advance playback to track 165, and reopen: must center on track 165.
        drawer->setProperty("open", false);
        REQUIRE(test::waitUntil([&] { return !list->property("active").toBool(); }));
        REQUIRE(queue.jump(165));
        model.reload();
        drawer->setProperty("open", true);
        REQUIRE(test::waitUntil([&] {
            const qreal y = list->property("contentY").toReal();
            const qreal h = list->height();
            const qreal rowY = 165.0 * 40.0;
            return h > 0 && y <= rowY && rowY + 40.0 <= y + h;
        }));
    }

    TEST_CASE("SearchPage search box blurs on Escape and outside click without clearing, and clears via X")
    {
        registerDetailTypes();
        RecordingClient client;
        models::CollectionModel searchResults(client);
        QQmlEngine::setObjectOwnership(&searchResults, QQmlEngine::CppOwnership);
        QJSValue catalogObj;
        stub::singleton("Catalog", [&](QJSEngine* js) {
            catalogObj = js->evaluate(QStringLiteral(
                "({query: '', searchKind: 'all', likedRevision: 0, isLiked: id => false, toggleLike: id => {},"
                "  search: function(t, k) { this.query = t; this.searchKind = k }, searchNow: () => {}})"));
            catalogObj.setProperty(QStringLiteral("searchResults"), js->newQObject(&searchResults));
            return catalogObj;
        });
        const WindowHarness harness(R"(import "../pages"
        Window {
            width: 800; height: 500; visible: true
            property Item page: page
            SearchPage { id: page; anchors.fill: parent }
        })");
        QQuickWindow* window = harness.window.get();
        window->requestActivate();
        REQUIRE(test::waitUntil([&] { return QGuiApplication::focusWindow() == window; }));
        QQuickItem* page = harness.item("page");
        REQUIRE(page != nullptr);

        QQuickItem* field = nullptr;
        for (QQuickItem* child : page->findChildren<QQuickItem*>()) {
            if (QByteArrayView(child->metaObject()->className()).startsWith("TextField_QMLTYPE")) {
                field = child;
                break;
            }
        }
        REQUIRE(field != nullptr);
        QMetaObject::invokeMethod(page, "focusField");
        REQUIRE(field->hasActiveFocus());
        for (const char ch : {'a', 'b', 'c'}) {
            QTest::keyClick(window, ch);
        }
        CHECK(field->property("text").toString() == u"abc");

        // Escape blurs without clearing.
        QTest::keyClick(window, Qt::Key_Escape);
        CHECK_FALSE(field->hasActiveFocus());
        CHECK(field->property("text").toString() == u"abc");

        // Refocus and click outside blurs without clearing.
        QMetaObject::invokeMethod(page, "focusField");
        REQUIRE(field->hasActiveFocus());
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, QPoint(750, 450));
        QCoreApplication::processEvents();
        CHECK_FALSE(field->hasActiveFocus());
        CHECK(field->property("text").toString() == u"abc");

        // Clear ("x") button clears text and search query.
        auto* clearBtn = field->findChild<QQuickItem*>(QStringLiteral("clearButton"));
        REQUIRE(clearBtn != nullptr);
        REQUIRE(clearBtn->isVisible());
        const QPoint center = clearBtn->mapToScene(QPointF(clearBtn->width() / 2, clearBtn->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, center);
        QCoreApplication::processEvents();
        CHECK(field->property("text").toString().isEmpty());
        CHECK(catalogObj.property(QStringLiteral("query")).toString().isEmpty());
    }

    TEST_CASE("CatalogRow and NowPlayingBar expose inline like buttons without right-clicking")
    {
        QJSValue catalogObj;
        stub::singleton("Account", QStringLiteral("({signedIn: true, userId: 1})"));
        stub::singleton("Catalog", [&](QJSEngine* js) {
            catalogObj = js->evaluate(QStringLiteral(
                "({likedRevision: 0, toggled: [], likedIds: {}, "
                "  isLiked: function(id) { return !!this.likedIds[id] }, "
                "  toggleLike: function(id) { this.toggled.push(id); this.likedIds[id] = !this.likedIds[id]; "
                "                             this.likedRevision++ }})"));
            return catalogObj;
        });

        const WindowHarness harness(R"(Window {
            id: root
            width: 960; height: 260; visible: true
            property alias row: row
            property alias bar: bar
            property int rowLikes: 0
            CatalogRow {
                id: row
                width: root.width
                index: 0; kind: "track"; itemId: 42; ownerId: 2; permalink: ""; title: "Song"; subtitle: "Artist"
                thumbnail: ""; duration: 180000; plays: 100; likes: 5; reposts: 0; followers: undefined
                trackCount: undefined; repostedBy: ""; protectedMedia: false; preview: false; verified: false
                album: false; pending: false; canLike: true; liked: false
                onLikeRequested: {
                    root.rowLikes++
                    liked = !liked
                }
            }
            NowPlayingBar {
                id: bar
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
            }
        })",
                                    nullptr, [](QJSEngine* js) {
                                        return js->evaluate(QStringLiteral(
                                            "({hasTrack: true, trackId: '42', artistId: 7, title: 'Song', "
                                            "artist: 'Artist', coverUrl: '', preview: false, errorCode: -1, "
                                            "playing: false, loading: false, canGoNext: false, shuffle: false, "
                                            "repeat: 'off', position: 0, duration: 1000, volume: 0.8, muted: false, "
                                            "waveform: [], cachedRanges: [], toggleShuffle: () => {}, "
                                            "previous: () => {}, playPause: () => {}, next: () => {}, "
                                            "cycleRepeat: () => {}, seek: ms => {}, toggleMute: () => {}})"));
                                    });
        QQuickWindow* window = harness.window.get();
        window->requestActivate();
        REQUIRE(test::waitUntil([&] { return QGuiApplication::focusWindow() == window; }));

        QQuickItem* row = harness.item("row");
        REQUIRE(row != nullptr);
        auto* rowLike = row->findChild<QQuickItem*>(QStringLiteral("rowLikeButton"));
        REQUIRE(rowLike != nullptr);
        // Move the pointer clear of earlier tests' coordinates so the row starts unhovered.
        QTest::mouseMove(window, QPoint(5, 140));
        REQUIRE(test::waitUntil([&] { return rowLike->opacity() < 0.01; }));
        CHECK(rowLike->opacity() == doctest::Approx(0.0));

        // Hover reveals the row like button; clicking emits likeRequested and keeps it visible in filled state.
        const QPoint rowLikePos = rowLike->mapToScene(QPointF(rowLike->width() / 2, rowLike->height() / 2)).toPoint();
        QTest::mouseMove(window, rowLikePos);
        REQUIRE(test::waitUntil([&] { return rowLike->isEnabled() && rowLike->opacity() > 0.9; }));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, rowLikePos);
        CHECK(window->property("rowLikes").toInt() == 1);
        CHECK(rowLike->property("iconName").toString() == u"heart-filled");
        QTest::mouseMove(window, QPoint(5, 250));
        QCoreApplication::processEvents();
        CHECK(rowLike->opacity() > 0.9);  // stays visible while liked even without hover

        // NowPlayingBar inline like button toggles Catalog.toggleLike directly.
        QQuickItem* bar = harness.item("bar");
        REQUIRE(bar != nullptr);
        auto* barLike = bar->findChild<QQuickItem*>(QStringLiteral("nowPlayingLikeButton"));
        REQUIRE(barLike != nullptr);
        REQUIRE(barLike->isVisible());
        const QPoint barLikePos = barLike->mapToScene(QPointF(barLike->width() / 2, barLike->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, barLikePos);
        QCoreApplication::processEvents();
        CHECK(catalogObj.property(QStringLiteral("toggled")).property(QStringLiteral("length")).toInt() == 1);
        CHECK(catalogObj.property(QStringLiteral("toggled")).property(0).toInt() == 42);
    }

    TEST_CASE("DiscoveryWaveItem produces continuous audio-reactive curves across both discovery cards")
    {
        ui::DiscoveryWaveItem left;
        left.setSize(QSizeF(500, 164));
        left.setCardIndex(0);
        left.setTotalRowWidth(1016);
        left.setRowSpacing(16);

        ui::DiscoveryWaveItem right;
        right.setSize(QSizeF(500, 164));
        right.setCardIndex(1);
        right.setTotalRowWidth(1016);
        right.setRowSpacing(16);

        const auto idleLeft = left.sampleCurves(32);
        REQUIRE(idleLeft.x.size() == 32);

        // Idle (paused/silent) mode still gently drifts as phase advances, never freezing statically.
        left.setPhase(0.25);
        const auto idleMoved = left.sampleCurves(32);
        float idleShift = 0.0F;
        for (std::size_t i = 0; i < idleLeft.y1.size(); ++i) {
            idleShift = std::max(idleShift, std::abs(idleMoved.y1[i] - idleLeft.y1[i]));
        }
        CHECK(idleShift > 4.0F);
        left.setPhase(0.0);

        QList<float> active(32, 0.85F);
        left.setLevels(active);
        right.setLevels(active);
        const auto activeLeft = left.sampleCurves(32);
        const auto activeRight = right.sampleCurves(32);
        REQUIRE(activeLeft.y1.size() == 32);
        REQUIRE(activeRight.y1.size() == 32);

        // Active music visibly moves the wave relative to silence, and stays safely within card bounds.
        float maxDelta = 0.0F;
        for (std::size_t i = 0; i < activeLeft.y1.size(); ++i) {
            maxDelta = std::max(maxDelta, std::abs(activeLeft.y1[i] - idleLeft.y1[i]));
            CHECK(activeLeft.y1[i] >= 0.0F);
            CHECK(activeLeft.y1[i] <= 164.0F);
            CHECK(activeRight.y1[i] >= 0.0F);
            CHECK(activeRight.y1[i] <= 164.0F);
        }
        CHECK(maxDelta > 8.0F);
        // Right edge of Daily Drops meets left edge of Weekly Wave continuously across the small row gap.
        CHECK(std::abs(activeLeft.y1.back() - activeRight.y1.front()) < 14.0F);

        // Phase wrap 1.0 -> 0.0 must be completely seamless (no jump/teleportation on either ribbon).
        left.setPhase(0.9999);
        const auto beforeWrap = left.sampleCurves(32);
        left.setPhase(0.0001);
        const auto afterWrap = left.sampleCurves(32);
        for (std::size_t i = 0; i < beforeWrap.y1.size(); ++i) {
            CHECK(std::abs(beforeWrap.y1[i] - afterWrap.y1[i]) < 0.5F);
            CHECK(std::abs(beforeWrap.y2[i] - afterWrap.y2[i]) < 0.5F);
        }

        // Ambient mode renders continuous decorative ribbons across both cards, ignores audio levels, and wraps
        // seamlessly.
        left.setVisualizerMode(false);
        right.setVisualizerMode(false);
        left.setPhase(0.0);
        right.setPhase(0.0);
        const auto ambientWithAudio = left.sampleCurves(32);
        left.setLevels({});
        const auto ambientSilent = left.sampleCurves(32);
        for (std::size_t i = 0; i < ambientSilent.y1.size(); ++i) {
            CHECK(static_cast<double>(ambientWithAudio.y1[i]) ==
                  doctest::Approx(static_cast<double>(ambientSilent.y1[i])));
            CHECK(static_cast<double>(ambientWithAudio.y2[i]) ==
                  doctest::Approx(static_cast<double>(ambientSilent.y2[i])));
        }
        const auto ambientRight = right.sampleCurves(32);
        CHECK(std::abs(ambientSilent.y1.back() - ambientRight.y1.front()) < 14.0F);

        left.setPhase(0.9999);
        const auto ambientBefore = left.sampleCurves(32);
        left.setPhase(0.0001);
        const auto ambientAfter = left.sampleCurves(32);
        for (std::size_t i = 0; i < ambientBefore.y1.size(); ++i) {
            CHECK(std::abs(ambientBefore.y1[i] - ambientAfter.y1[i]) < 0.5F);
            CHECK(std::abs(ambientBefore.y2[i] - ambientAfter.y2[i]) < 0.5F);
        }
    }

    TEST_CASE("HomePage mounts unified DiscoveryWaveItem for both modes and pauses wave when scrolled off-screen")
    {
        registerDetailTypes();
        RecordingClient client;
        models::CollectionModel daily(client);
        models::CollectionModel weekly(client);
        models::CollectionModel history(client);
        models::CollectionModel feed(client);
        models::CollectionModel charts(client);
        for (models::CollectionModel* model : {&daily, &weekly, &history, &feed, &charts}) {
            QQmlEngine::setObjectOwnership(model, QQmlEngine::CppOwnership);
        }
        stub::singleton("Catalog", [&](QJSEngine* js) {
            QJSValue catalog =
                js->evaluate(QStringLiteral("({ensure: name => {}, likedRevision: 0, isLiked: id => false, "
                                            "toggleLike: id => {}})"));
            catalog.setProperty(QStringLiteral("dailyDrops"), js->newQObject(&daily));
            catalog.setProperty(QStringLiteral("weeklyWave"), js->newQObject(&weekly));
            catalog.setProperty(QStringLiteral("history"), js->newQObject(&history));
            catalog.setProperty(QStringLiteral("feed"), js->newQObject(&feed));
            catalog.setProperty(QStringLiteral("charts"), js->newQObject(&charts));
            return catalog;
        });
        stub::singleton("Account", QStringLiteral("({signedIn: true})"));
        stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));

        const WindowHarness harness(R"(import "../pages"
        Window {
            width: 1000; height: 700; visible: true
            property string page: "home"
            property var detail: null
            property bool fullPlayer: false
            property Item home: home
            HomePage { id: home; anchors.fill: parent }
        })");
        QQuickItem* home = harness.item("home");
        REQUIRE(home != nullptr);
        QCoreApplication::processEvents();

        const auto waves = home->findChildren<ui::DiscoveryWaveItem*>(QStringLiteral("discoveryWaveVisualizer"));
        REQUIRE(waves.size() == 2);
        CHECK_FALSE(waves[0]->visualizerMode());
        CHECK_FALSE(waves[1]->visualizerMode());

        // Scrolling down past the discovery cards marks them outside the viewport so wave/visualizer pause.
        auto* dailyCard = home->findChild<QQuickItem*>(QStringLiteral("discoveryCard_daily-drops"));
        REQUIRE(dailyCard != nullptr);
        QQuickItem* discoveryRow = dailyCard->parentItem();
        REQUIRE(discoveryRow != nullptr);
        CHECK(discoveryRow->property("inViewport").toBool());
        home->setProperty("contentY", 1200.0);
        QCoreApplication::processEvents();
        CHECK_FALSE(discoveryRow->property("inViewport").toBool());
        CHECK_FALSE(discoveryRow->property("visualizerRunning").toBool());
        CHECK_FALSE(discoveryRow->property("ambientRunning").toBool());

        // Reset global singletons so no stack-local model pointer outlives this test case.
        stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, toggleLike: id => {}, "
                                                  "ensure: list => {}, query: '', searchKind: 'all', "
                                                  "search: (t, k) => {}, searchNow: () => {}})"));
        stub::singleton("Account", QStringLiteral("({signedIn: false})"));
    }

    TEST_CASE("DownloadsPage stretches the All / Likes / Custom tabs equally across available width")
    {
        registerDetailTypes();
        RecordingClient client;
        models::CollectionModel tracks(client);
        QQmlEngine::setObjectOwnership(&tracks, QQmlEngine::CppOwnership);
        stub::singleton("Account", QStringLiteral("({signedIn: false})"));
        stub::singleton("Downloads", [&](QJSEngine* js) {
            QJSValue dl = js->evaluate(
                QStringLiteral("({loaded: true, watching: false, totalDurationMs: 0, likedDurationMs: 0,"
                               " customDurationMs: 0, customBytes: 0, customCount: 0, refresh: () => {}})"));
            dl.setProperty(QStringLiteral("tracks"), js->newQObject(&tracks));
            dl.setProperty(QStringLiteral("likedTracks"), js->newQObject(&tracks));
            dl.setProperty(QStringLiteral("customTracks"), js->newQObject(&tracks));
            return dl;
        });
        stub::singleton("Storage",
                        QStringLiteral("({tracksBytes: 0, partialBytes: 0, coverBytes: 0, audioDiskBytes: 0,"
                                       " audioDiskBudget: 1000000, audioDiskEnabled: true, memoryBytes: 0,"
                                       " memoryBudget: 1000000, freeBytes: 1000000, totalBytes: 0, cachedTracks: 0,"
                                       " partialTracks: 0, clearOnExit: false, diskFull: false, clearing: false,"
                                       " problem: '', location: '', refresh: () => {}, clear: p => {}})"));
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));

        const WindowHarness harness(R"(import "../pages"
        Window {
            width: 960; height: 700; visible: true
            property Item page: page
            DownloadsPage { id: page; anchors.fill: parent }
        })");
        QQuickItem* page = harness.item("page");
        REQUIRE(page != nullptr);
        auto* tabSwitch = page->findChild<QQuickItem*>(QStringLiteral("downloadsTabSwitch"));
        REQUIRE(tabSwitch != nullptr);
        REQUIRE(test::waitUntil([&] { return tabSwitch->width() > tabSwitch->implicitWidth() + 100.0; }));
        const QVariantList widths = tabSwitch->property("segmentWidths").toList();
        REQUIRE(widths.size() == 3);
        CHECK(widths[0].toDouble() == doctest::Approx(widths[1].toDouble()).epsilon(0.01));
        CHECK(widths[1].toDouble() == doctest::Approx(widths[2].toDouble()).epsilon(0.01));
    }

    TEST_CASE("ProfilePage invites sign-in when signed out and opens the user's own UserPage when signed in")
    {
        registerDetailTypes();
        RecordingClient client;
        models::UserDetail me(client, 77, 10);
        QQmlEngine::setObjectOwnership(&me, QQmlEngine::CppOwnership);

        // Signed out: shows the invitation card and sends Sign in to Settings -> Accounts.
        stub::singleton("Account",
                        QStringLiteral("({signedIn: false, userId: 0, displayName: '', avatarUrl: '',"
                                       " keyringLocked: false, subscriptionLabel: '', subscriptionTier: 'free',"
                                       " unlockKeyring: () => {}})"));
        stub::singleton("Catalog", [&](QJSEngine* js) {
            QJSValue cat = js->evaluate(QStringLiteral("({user: () => null})"));
            return cat;
        });
        {
            const WindowHarness harness(R"(import "../pages"
            Window {
                id: root
                width: 960; height: 700; visible: true
                property string page: "profile"
                property string settingsCategory: "general"
                property Item profile: profile
                ProfilePage { id: profile; anchors.fill: parent }
            })");
            QQuickItem* profile = harness.item("profile");
            REQUIRE(profile != nullptr);
            CHECK_FALSE(profile->property("ready").toBool());
            // Find the "Sign in" button and click it.
            QQuickItem* signInBtn = nullptr;
            for (QQuickItem* child : profile->findChildren<QQuickItem*>()) {
                if (child->property("text").toString() == u"Sign in") {
                    signInBtn = child;
                    break;
                }
            }
            REQUIRE(signInBtn != nullptr);
            const QPoint center =
                signInBtn->mapToScene(QPointF(signInBtn->width() / 2, signInBtn->height() / 2)).toPoint();
            QTest::mouseClick(harness.window.get(), Qt::LeftButton, Qt::NoModifier, center);
            QCoreApplication::processEvents();
            CHECK(harness.window->property("page").toString() == u"settings");
            CHECK(harness.window->property("settingsCategory").toString() == u"accounts");
        }

        // Signed in: loads UserPage with isSelf and the account's subscription metadata.
        stub::singleton("Account", QStringLiteral("({signedIn: true, userId: 77, displayName: 'Alex', avatarUrl: '',"
                                                  " keyringLocked: false, subscriptionLabel: 'SoundCloud Go+',"
                                                  " subscriptionTier: 'go_plus', unlockKeyring: () => {}})"));
        stub::singleton("Catalog", [&](QJSEngine* js) {
            QJSValue cat =
                js->evaluate(QStringLiteral("({likedRevision: 0, isLiked: () => false, toggleLike: () => {}})"));
            QJSValue fn =
                js->evaluate(QStringLiteral("(function(d) { return function(id) { return id === 77 ? d : null; }; })"));
            cat.setProperty(QStringLiteral("user"), fn.call({js->newQObject(&me)}));
            return cat;
        });
        stub::singleton("Layout",
                        QStringLiteral("({rowPlays: true, rowLikes: false, rowReposts: false, rowDuration: true,"
                                       " rowCover: true, density: 'comfortable', collectionView: 'list'})"));
        stub::singleton("Format", QStringLiteral("({revision: 0, duration: ms => '1:00', error: code => '',"
                                                 " count: n => String(n)})"));
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));
        {
            const WindowHarness harness(R"(import "../pages"
            Window {
                id: root
                width: 960; height: 700; visible: true
                property string page: "profile"
                property string settingsCategory: "general"
                property var detail: null
                property Item profile: profile
                ProfilePage { id: profile; anchors.fill: parent }
            })");
            QQuickItem* profile = harness.item("profile");
            REQUIRE(profile != nullptr);
            CHECK(profile->property("ready").toBool());
            // The Loader inside ProfilePage mounts a UserPage with isSelf: true and the Go+ label.
            QQuickItem* userPage = nullptr;
            REQUIRE(test::waitUntil([&] {
                for (QQuickItem* child : profile->findChildren<QQuickItem*>()) {
                    if (child->property("isSelf").isValid() && child->property("isSelf").toBool()) {
                        userPage = child;
                        return true;
                    }
                }
                return false;
            }));
            REQUIRE(userPage != nullptr);
            CHECK(userPage->property("subscriptionLabel").toString() == u"SoundCloud Go+");
            CHECK(userPage->property("subscriptionTier").toString() == u"go_plus");
        }
        // Reset Catalog singleton so the stack-local `me` capture cannot outlive this test case.
        stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, toggleLike: id => {}, "
                                                  "ensure: list => {}, query: '', searchKind: 'all', "
                                                  "search: (t, k) => {}, searchNow: () => {}})"));
    }

    TEST_CASE("FullPlayer right-click opens context menus on title, artist, waveform, backdrop and cover")
    {
        stub::Factory playerStub = [](QJSEngine* js) {
            return js->evaluate(
                QStringLiteral("({hasTrack: true, trackId: '42', artistId: 7, title: 'Magic City', artist: 'LSP',"
                               " context: 'Likes', coverUrl: '', artworkUrl: 'https://example.com/art.jpg',"
                               " permalink: 'https://soundcloud.com/a/b', preview: false, errorCode: -1,"
                               " playing: false, loading: false, canGoNext: true, shuffle: false, repeat: 'off',"
                               " position: 15000, duration: 120000, volume: 0.8, muted: false,"
                               " waveform: [0.2, 0.5, 0.8, 0.4], cachedRanges: [],"
                               " hasLocalSource: false, canAttachSource: false,"
                               " playPause: () => {}, next: () => {}, previous: () => {}, seek: ms => {},"
                               " toggleShuffle: () => {}, cycleRepeat: () => {}, toggleMute: () => {}})"));
        };
        stub::singleton("Layout",
                        QStringLiteral("({fullPlayerQueue: false, fullPlayerArt: 'large', fullPlayerWaveform: true})"));
        stub::singleton("Format", QStringLiteral("({revision: 0, duration: ms => '0:15', error: code => ''})"));
        stub::singleton("Cast", QStringLiteral("({enabled: false, connected: false, deviceName: ''})"));
        stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, toggleLike: id => {}, "
                                                  "ensure: list => {}})"));

        const WindowHarness harness(R"(Window {
            width: 1000; height: 800; visible: true
            property Item player: player
            property int playerMenuCalls: 0
            property string lastMenuSource: ""
            property bool lastArtworkMenu: false
            property int waveformMenuCalls: 0
            property real lastWaveformFraction: -1
            property int openedTrack: 0
            property int openedUser: 0
            function showPlayerMenu(item, point, artwork) {
                playerMenuCalls++
                lastMenuSource = item ? item.objectName : ""
                lastArtworkMenu = artwork === true
            }
            function showWaveformMenu(fraction, item, point) {
                waveformMenuCalls++
                lastWaveformFraction = fraction
            }
            function openTrack(id) { openedTrack = id }
            function openUser(id) { openedUser = id }
            FullPlayer { id: player; anchors.fill: parent; sourceRect: Qt.rect(20, 720, 64, 64) }
        })",
                                    nullptr, std::move(playerStub));
        QQuickItem* player = harness.item("player");
        player->setProperty("open", true);
        REQUIRE(test::waitUntil([&] { return player->property("shown").toReal() == 1.0; }));

        const auto clickAt = [&](QQuickItem* item, Qt::MouseButton button) {
            REQUIRE(item != nullptr);
            REQUIRE(item->width() > 0);
            REQUIRE(item->height() > 0);
            const QPoint pt = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
            QTest::mouseClick(harness.window.get(), button, Qt::NoModifier, pt);
            QCoreApplication::processEvents();
        };

        auto* titleArea = player->findChild<QQuickItem*>(QStringLiteral("fullPlayerTitleArea"));
        auto* artistArea = player->findChild<QQuickItem*>(QStringLiteral("fullPlayerArtistArea"));
        auto* scrubber = player->findChild<QQuickItem*>(QStringLiteral("scrubber"));
        auto* flyer = player->findChild<QQuickItem*>(QStringLiteral("flyingCover"));
        REQUIRE(titleArea != nullptr);
        REQUIRE(artistArea != nullptr);
        REQUIRE(scrubber != nullptr);
        REQUIRE(flyer != nullptr);

        // Right-click on title opens player menu (not artwork menu) and does not navigate.
        clickAt(titleArea, Qt::RightButton);
        CHECK(harness.window->property("playerMenuCalls").toInt() == 1);
        CHECK(harness.window->property("lastMenuSource").toString() == u"fullPlayerTitleArea");
        CHECK_FALSE(harness.window->property("lastArtworkMenu").toBool());
        CHECK(harness.window->property("openedTrack").toInt() == 0);

        // Right-click on artist opens player menu (not artwork menu) and does not navigate.
        clickAt(artistArea, Qt::RightButton);
        CHECK(harness.window->property("playerMenuCalls").toInt() == 2);
        CHECK(harness.window->property("lastMenuSource").toString() == u"fullPlayerArtistArea");
        CHECK_FALSE(harness.window->property("lastArtworkMenu").toBool());
        CHECK(harness.window->property("openedUser").toInt() == 0);

        // Right-click on waveform opens waveform time menu.
        clickAt(scrubber, Qt::RightButton);
        CHECK(harness.window->property("waveformMenuCalls").toInt() == 1);
        CHECK(harness.window->property("lastWaveformFraction").toReal() == doctest::Approx(0.5).epsilon(0.05));

        // Right-click on empty backdrop opens player menu.
        QTest::mouseClick(harness.window.get(), Qt::RightButton, Qt::NoModifier, QPoint(40, 300));
        QCoreApplication::processEvents();
        CHECK(harness.window->property("playerMenuCalls").toInt() == 3);
        CHECK(harness.window->property("lastMenuSource").toString() == u"fullPlayerBackdropArea");
        CHECK_FALSE(harness.window->property("lastArtworkMenu").toBool());

        // Right-click on cover opens player menu with artwork actions.
        clickAt(flyer, Qt::RightButton);
        CHECK(harness.window->property("playerMenuCalls").toInt() == 4);
        CHECK(harness.window->property("lastMenuSource").toString() == u"flyingCover");
        CHECK(harness.window->property("lastArtworkMenu").toBool());

        // Left-click on title/artist still navigates normally.
        clickAt(titleArea, Qt::LeftButton);
        CHECK(harness.window->property("openedTrack").toInt() == 42);
        clickAt(artistArea, Qt::LeftButton);
        CHECK(harness.window->property("openedUser").toInt() == 7);
    }

    TEST_CASE("detail pages bleed header glow past left/top edges and float above scrolling content")
    {
        registerDetailTypes();
        RecordingClient client;
        models::PlaylistDetail playlist(client, 88);
        QQmlEngine::setObjectOwnership(&playlist, QQmlEngine::CppOwnership);
        auto makeTrack = [](api::Id id, const char* title) {
            api::Track t;
            t.id = id;
            t.title = QString::fromLatin1(title);
            t.user.username = QStringLiteral("Artist");
            t.streamable = true;
            api::Entry e;
            e.item = std::move(t);
            return e;
        };
        std::vector<api::Entry> tracks;
        tracks.reserve(25);
        for (int i = 1; i <= 25; ++i) {
            tracks.push_back(makeTrack(i, "Track"));
        }
        playlist.tracks()->applyEntries(std::move(tracks));

        models::TrackDetail track(client, 99, 20);
        QQmlEngine::setObjectOwnership(&track, QQmlEngine::CppOwnership);

        stub::singleton("Layout",
                        QStringLiteral("({rowPlays: true, rowLikes: false, rowReposts: false, rowDuration: true,"
                                       " rowCover: true, density: 'comfortable', collectionView: 'list'})"));
        stub::singleton("Format",
                        QStringLiteral("({revision: 0, duration: ms => '3:00', error: code => '',"
                                       " date: d => '2026', count: n => String(n), relativeTime: d => '1d'})"));
        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));

        // 1. PlaylistPage: header clip extends left/right past coverBox for full cover glow, and upward by topOverhang.
        {
            const WindowHarness harness(R"(import "../pages"
            Window {
                id: root
                width: 960; height: 700; visible: true
                property real contentOverhang: 0
                property QtObject playlist: null
                property Item page: page
                Item {
                    x: 100; y: 24; width: 800; height: 640
                    PlaylistPage {
                        id: page
                        anchors.fill: parent
                        detail: root.playlist
                        topInset: 48
                        topOverhang: 24
                    }
                }
            })");
            harness.window->setProperty("playlist", QVariant::fromValue<QObject*>(&playlist));
            QQuickItem* page = harness.item("page");
            REQUIRE(page != nullptr);

            QQuickItem* coverBox = nullptr;
            QQuickItem* headerClip = nullptr;
            REQUIRE(test::waitUntil([&] {
                coverBox = page->findChild<QQuickItem*>(QStringLiteral("playlistCoverBox"));
                headerClip = page->findChild<QQuickItem*>(QStringLiteral("collectionHeaderClip"));
                return coverBox != nullptr && headerClip != nullptr && coverBox->width() > 0;
            }));

            const QPointF coverPos = coverBox->mapToScene(QPointF(0, 0));
            const QPointF clipPos = headerClip->mapToScene(QPointF(0, 0));
            // At rest: cover clears the floating Back button (y = page.y + topInset = 24 + 48 = 72).
            CHECK(coverPos.y() == doctest::Approx(72.0).epsilon(1.0));
            // Clip extends well left of cover (side bleed) and up to the top overhang (y = 0).
            CHECK(clipPos.x() <= coverPos.x() - 120.0);
            CHECK(clipPos.y() == doctest::Approx(0.0).epsilon(1.0));
            CHECK(coverPos.y() - clipPos.y() >= 68.0);

            // Scrolling down moves the cover upward into the floating Back region instead of clipping at y=72.
            QQuickItem* listView = nullptr;
            for (QQuickItem* child : page->findChildren<QQuickItem*>()) {
                if (QByteArrayView(child->metaObject()->className()).startsWith("QQuickListView")) {
                    listView = child;
                    break;
                }
            }
            REQUIRE(listView != nullptr);
            const qreal startY = listView->property("contentY").toReal();
            listView->setProperty("contentY", startY + 50.0);
            QCoreApplication::processEvents();
            CHECK(coverBox->mapToScene(QPointF(0, 0)).y() == doctest::Approx(22.0).epsilon(1.0));
        }

        // 2. TrackPage: both CollectionView (related) and Comments tab bleed the cover glow left and upward.
        {
            const WindowHarness harness(R"(import "../pages"
            Window {
                id: root
                width: 960; height: 700; visible: true
                property real contentOverhang: 0
                property QtObject track: null
                property Item page: page
                Item {
                    x: 100; y: 24; width: 800; height: 640
                    TrackPage {
                        id: page
                        anchors.fill: parent
                        detail: root.track
                        topInset: 48
                        topOverhang: 24
                    }
                }
            })");
            harness.window->setProperty("track", QVariant::fromValue<QObject*>(&track));
            QQuickItem* page = harness.item("page");
            REQUIRE(page != nullptr);

            const auto checkActiveClip = [&](const char* clipName) {
                QQuickItem* clipItem = nullptr;
                QQuickItem* coverBox = nullptr;
                REQUIRE(test::waitUntil([&] {
                    clipItem = page->findChild<QQuickItem*>(QString::fromLatin1(clipName));
                    coverBox = clipItem ? clipItem->findChild<QQuickItem*>(QStringLiteral("trackCoverBox")) : nullptr;
                    return clipItem != nullptr && clipItem->isVisible() && coverBox != nullptr && coverBox->width() > 0;
                }));
                const QPointF coverPos = coverBox->mapToScene(QPointF(0, 0));
                const QPointF clipPos = clipItem->mapToScene(QPointF(0, 0));
                CHECK(coverPos.y() == doctest::Approx(72.0).epsilon(1.0));
                CHECK(clipPos.x() <= coverPos.x() - 120.0);
                CHECK(clipPos.y() == doctest::Approx(0.0).epsilon(1.0));
                CHECK(coverPos.y() - clipPos.y() >= 68.0);
            };

            checkActiveClip("collectionHeaderClip");
            page->setProperty("tab", QStringLiteral("comments"));
            checkActiveClip("commentsHeaderClip");
        }
    }

    TEST_CASE("settings, home, collection and profile clip containers leave shadow and glow gutters unclipped")
    {
        // 1. SettingsView + AccountsPane: accountCard has full left/right gutters inside settingsPaneClip,
        //    inline banners use level 1 (matching accountCard), and categoriesClip bleeds horizontally.
        {
            stub::singleton(
                "SettingsUi",
                QStringLiteral("({searchText: '', showAdvanced: false, restartPending: false,"
                               " categories: [{id: 'general', label: 'General', icon: 'sliders-horizontal'},"
                               "              {id: 'accounts', label: 'Accounts', icon: 'user'}],"
                               " page: id => null, searchResults: null, resetCategory: id => {}})"));
            stub::singleton(
                "Account",
                QStringLiteral("({signedIn: true, state: 2, busy: false, browserBusy: false, persistent: true,"
                               " keyringAvailable: true, keyringLocked: false, webSignInAvailable: false,"
                               " webSignInActive: false, webSignInPreparing: false, webSignInStatus: '',"
                               " cookieConsentPlatform: 'linux', displayName: 'Tester', username: 'tester',"
                               " avatarUrl: '', permalinkUrl: '', browserProfiles: [],"
                               " discoverBrowsers: () => {}, importBrowserToken: id => {}, signInWithToken: t => {},"
                               " signOut: () => {}, unlockKeyring: () => {}, startWebSignIn: () => {},"
                               " cancelWebSignIn: () => {}})"));
            stub::singleton("App", QStringLiteral("({openLink: u => {}, restart: () => {}})"));

            const WindowHarness harness(R"(import "../settings"
            Window {
                width: 1000; height: 700; visible: true
                property Item view: view
                SettingsView {
                    id: view
                    x: 40; y: 20; width: 920; height: 640
                    category: "accounts"
                }
            })");
            QQuickItem* view = harness.item("view");
            REQUIRE(view != nullptr);

            QQuickItem* paneClip = nullptr;
            QQuickItem* accountCard = nullptr;
            QQuickItem* categoriesClip = nullptr;
            REQUIRE(test::waitUntil([&] {
                paneClip = view->findChild<QQuickItem*>(QStringLiteral("settingsPaneClip"));
                accountCard = view->findChild<QQuickItem*>(QStringLiteral("accountCard"));
                categoriesClip = view->findChild<QQuickItem*>(QStringLiteral("settingsCategoriesClip"));
                return paneClip != nullptr && accountCard != nullptr && categoriesClip != nullptr &&
                       accountCard->width() > 0;
            }));
            CHECK(paneClip->clip());
            const QPointF clipPos = paneClip->mapToScene(QPointF(0, 0));
            const QPointF cardPos = accountCard->mapToScene(QPointF(0, 0));
            // Both left and right edges of accountCard keep >= 20 px of unclipped room inside paneClip.
            CHECK(cardPos.x() - clipPos.x() >= 20.0);
            CHECK((clipPos.x() + paneClip->width()) - (cardPos.x() + accountCard->width()) >= 20.0);
            // Categories clip extends horizontally past the sidebar's left edge for selected-pill glow.
            CHECK(categoriesClip->clip());
            CHECK(categoriesClip->mapToScene(QPointF(0, 0)).x() <= view->mapToScene(QPointF(0, 0)).x() - 20.0);

            auto* helpCard = view->findChild<QQuickItem*>(QStringLiteral("tokenHelpCard"));
            REQUIRE(helpCard != nullptr);
            CHECK(helpCard->property("level").toInt() == 1);
        }

        // 2. HomePage: homePageClip bleeds horizontally past the hero panel so shadows and cover glow never clip.
        {
            registerDetailTypes();
            RecordingClient client;
            models::CollectionModel daily(client);
            models::CollectionModel weekly(client);
            models::CollectionModel history(client);
            models::CollectionModel feed(client);
            models::CollectionModel charts(client);
            for (models::CollectionModel* model : {&daily, &weekly, &history, &feed, &charts}) {
                QQmlEngine::setObjectOwnership(model, QQmlEngine::CppOwnership);
            }
            stub::singleton("Catalog", [&](QJSEngine* js) {
                QJSValue catalog =
                    js->evaluate(QStringLiteral("({ensure: name => {}, likedRevision: 0, isLiked: id => false,"
                                                " toggleLike: id => {}})"));
                catalog.setProperty(QStringLiteral("dailyDrops"), js->newQObject(&daily));
                catalog.setProperty(QStringLiteral("weeklyWave"), js->newQObject(&weekly));
                catalog.setProperty(QStringLiteral("history"), js->newQObject(&history));
                catalog.setProperty(QStringLiteral("feed"), js->newQObject(&feed));
                catalog.setProperty(QStringLiteral("charts"), js->newQObject(&charts));
                return catalog;
            });
            stub::singleton("Account", QStringLiteral("({signedIn: false})"));
            stub::singleton("Language", QStringLiteral("({localeName: 'en_US'})"));

            const WindowHarness harness(R"(import "../pages"
            Window {
                width: 1000; height: 700; visible: true
                property Item home: home
                HomePage { id: home; x: 80; y: 20; width: 840; height: 640 }
            })");
            QQuickItem* home = harness.item("home");
            REQUIRE(home != nullptr);

            auto* clipBox = home->findChild<QQuickItem*>(QStringLiteral("homePageClip"));
            auto* hero = home->findChild<QQuickItem*>(QStringLiteral("homeHeroPanel"));
            REQUIRE(clipBox != nullptr);
            REQUIRE(hero != nullptr);
            CHECK(clipBox->clip());
            const QPointF clipPos = clipBox->mapToScene(QPointF(0, 0));
            const QPointF heroPos = hero->mapToScene(QPointF(0, 0));
            CHECK(heroPos.x() - clipPos.x() >= 60.0);
            CHECK((clipPos.x() + clipBox->width()) - (heroPos.x() + hero->width()) >= 60.0);

            stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, toggleLike: id => {},"
                                                      " ensure: list => {}, query: '', searchKind: 'all',"
                                                      " search: (t, k) => {}, searchNow: () => {}})"));
        }

        // 3. CollectionView: full-page lists/grids bleed horizontally & upward; panel lists stay flush.
        {
            registerDetailTypes();
            RecordingClient client;
            models::CollectionModel items(client);
            QQmlEngine::setObjectOwnership(&items, QQmlEngine::CppOwnership);
            const WindowHarness harness(R"(
            Window {
                id: root
                width: 960; height: 700; visible: true
                property real contentOverhang: 0
                property QtObject items: null
                property Item fullView: fullView
                property Item panelView: panelView
                CollectionView {
                    id: fullView
                    x: 80; y: 40; width: 800; height: 300
                    model: root.items
                    underPlayer: true
                    mode: "grid"
                }
                CollectionView {
                    id: panelView
                    x: 80; y: 360; width: 800; height: 300
                    model: root.items
                    underPlayer: false
                    mode: "list"
                }
            })");
            harness.window->setProperty("items", QVariant::fromValue<QObject*>(&items));
            QCoreApplication::processEvents();

            QQuickItem* fullView = harness.item("fullView");
            QQuickItem* panelView = harness.item("panelView");
            REQUIRE(fullView != nullptr);
            REQUIRE(panelView != nullptr);

            auto* gridClip = fullView->findChild<QQuickItem*>(QStringLiteral("collectionGridClip"));
            auto* panelClip = panelView->findChild<QQuickItem*>(QStringLiteral("collectionListClip"));
            REQUIRE(gridClip != nullptr);
            REQUIRE(panelClip != nullptr);
            CHECK(gridClip->clip());
            CHECK(gridClip->mapToScene(QPointF(0, 0)).x() <= fullView->mapToScene(QPointF(0, 0)).x() - 40.0);
            CHECK(gridClip->mapToScene(QPointF(0, 0)).y() <= fullView->mapToScene(QPointF(0, 0)).y() - 10.0);
            CHECK(panelClip->mapToScene(QPointF(0, 0)).x() ==
                  doctest::Approx(panelView->mapToScene(QPointF(0, 0)).x()).epsilon(0.5));
            CHECK(panelClip->mapToScene(QPointF(0, 0)).y() ==
                  doctest::Approx(panelView->mapToScene(QPointF(0, 0)).y()).epsilon(0.5));
        }

        // 4. UserPage ProfileTabBar & async header growth: tabFlick bleeds vertically, skips clipping when wide,
        //    and growing the profile header + populating tracks keeps the banner at page.y (never glued to y = 0).
        {
            registerDetailTypes();
            class DeliveringClient : public RecordingClient {
            public:
                net::RequestHandle send(api::ApiRequest request, QObject* /*context*/, api::Decoder decode) override
                {
                    urls.push_back(request.url);
                    pending.emplace_back(request.url.path(), std::move(decode));
                    return {};
                }
                void deliver(const QString& path, const QByteArray& body)
                {
                    for (auto it = pending.begin(); it != pending.end();) {
                        if (it->first == path) {
                            auto fn = std::move(it->second);
                            it = pending.erase(it);
                            if (auto apply = fn(api::Payload{.body = body, .stale = false})) {
                                apply();
                            }
                        } else {
                            ++it;
                        }
                    }
                }
                std::vector<std::pair<QString, api::Decoder>> pending;
            };
            DeliveringClient client;
            models::UserDetail user(client, 42, 20);
            QQmlEngine::setObjectOwnership(&user, QQmlEngine::CppOwnership);
            stub::singleton("Account", QStringLiteral("({signedIn: false, userId: 0})"));
            stub::singleton("Catalog", QStringLiteral("({likedRevision: 0, isLiked: id => false, toggleLike: id => {},"
                                                      " ensure: list => {}, query: '', searchKind: 'all',"
                                                      " search: (t, k) => {}, searchNow: () => {}})"));
            stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));

            const WindowHarness harness(R"(import "../pages"
            Window {
                id: root
                width: 1100; height: 760; visible: true
                property real contentOverhang: 0
                property QtObject user: null
                property Item page: page
                UserPage {
                    id: page
                    x: 40; y: 20; width: 1020; height: 720
                    topOverhang: 20
                    detail: root.user
                }
            })");
            harness.window->setProperty("user", QVariant::fromValue<QObject*>(&user));
            QQuickItem* page = harness.item("page");
            REQUIRE(page != nullptr);

            QQuickItem* tabFlick = nullptr;
            QQuickItem* hero = nullptr;
            REQUIRE(test::waitUntil([&] {
                tabFlick = page->findChild<QQuickItem*>(QStringLiteral("profileTabFlick"));
                hero = page->findChild<QQuickItem*>(QStringLiteral("userHeroBanner"));
                return tabFlick != nullptr && tabFlick->width() > 0 && hero != nullptr && hero->height() > 0;
            }));
            REQUIRE(tabFlick->parentItem() != nullptr);
            CHECK(tabFlick->height() >= tabFlick->parentItem()->height() + 32.0);
            CHECK_FALSE(tabFlick->clip());
            // At rest, hero stays at page.y (20) rather than sticking to y = 0 of the overhang viewport.
            CHECK(hero->mapToScene(QPointF(0, 0)).y() == doctest::Approx(20.0).epsilon(1.0));

            // Simulate async profile load: banner, bio, spotlight & tracks arrive, growing the header and list.
            client.deliver(QStringLiteral("/users/42"), QByteArrayLiteral(R"json({
                    "id": 42,
                    "username": "tester",
                    "permalink": "tester",
                    "description": "Line 1\nLine 2\nLine 3\nLine 4\nLine 5\nLine 6",
                    "followers_count": 120,
                    "track_count": 2,
                    "visuals": {"enabled": true, "visuals": [{"visual_url": "https://i1.sndcdn.com/visuals-1.jpg"}]}
                })json"));
            api::Track t1;
            t1.id = 101;
            t1.title = QStringLiteral("Track One");
            t1.user.username = QStringLiteral("tester");
            t1.durationMs = 180000;
            api::Track t2;
            t2.id = 102;
            t2.title = QStringLiteral("Track Two");
            t2.user.username = QStringLiteral("tester");
            t2.durationMs = 200000;
            const std::vector<api::Entry> entries{
                {.item = t1, .at = {}, .repostedBy = std::nullopt},
                {.item = t2, .at = {}, .repostedBy = std::nullopt},
            };
            user.spotlight()->setEntries(entries);
            user.all()->setEntries(entries);
            REQUIRE(test::waitUntil([&] { return !user.banner().isEmpty() && user.all()->count() == 2; }));
            QCoreApplication::processEvents();
            CHECK(hero->mapToScene(QPointF(0, 0)).y() == doctest::Approx(20.0).epsilon(1.0));

            // Calling scrollToStart() after scrolling down also restores hero to page.y (20), not y = 0.
            QQuickItem* listView = nullptr;
            for (QQuickItem* child : page->findChildren<QQuickItem*>()) {
                if (QByteArrayView(child->metaObject()->className()).startsWith("QQuickListView")) {
                    listView = child;
                    break;
                }
            }
            REQUIRE(listView != nullptr);
            listView->setProperty("contentY", listView->property("contentY").toReal() + 120.0);
            QCoreApplication::processEvents();
            CHECK(hero->mapToScene(QPointF(0, 0)).y() < 0.0);
            QMetaObject::invokeMethod(listView, "scrollToStart");
            QCoreApplication::processEvents();
            CHECK(hero->mapToScene(QPointF(0, 0)).y() == doctest::Approx(20.0).epsilon(1.0));
        }
    }

    TEST_CASE("Liquid Glass stays opt-in for floating chrome and liquid buttons gate their shader on GPU blur")
    {
        const auto runCase = [](bool hardware, const auto& check) {
            installStubs({});
            stub::singleton(
                "Theme",
                QStringLiteral(
                    "({dark: true, scale: 1, iconStroke: 1.5, coverShape: 'rounded',"
                    " colors: {backdrop: '#0b0d17', edge: '#22ffffff', divider: '#18ffffff', outline: '#28ffffff',"
                    "          sheen: '#12ffffff', rimHighlight: '#2effffff', shadow: '#a6000000', accent: '#6774f9',"
                    "          accentLight: '#8a82ff', surfaceBase: '#1a202438', surfaceRaised: '#2b202438',"
                    "          surfaceOverlay: '#db1b1f2e', solidBase: '#1a1d2b', solidRaised: '#222636',"
                    "          solidOverlay: '#262a3c', stateHover: '#12ffffff', focusRing: '#6774f9'},"
                    " targetColors: {accent: '#6774f9'},"
                    " space: {hairline: 1, button: 20},"
                    " radius: {lg: 28, button: 9999},"
                    " motion: {fast: 0, normal: 0},"
                    " glass: {style: 'kawase', surface: 'liquid', flat: false, blurred: true, translucent: true,"
                    "         buttons: 'liquid', primary: 'filled', glow: 0.3, glowControls: true,"
                    "         refraction: 10, thickness: 11, dispersion: 0.045, specular: 0.38, fresnel: 0.09,"
                    "         rimDarkening: 0.06, saturationLift: 0.24, brightnessLift: 0.015, lightAngle: 135,"
                    "         grain: 0}})"));
            stub::singleton("Graphics", hardware ? QStringLiteral("({hardware: true, ndcYUp: false})")
                                                 : QStringLiteral("({hardware: false, ndcYUp: false})"));

            QQmlEngine engine;
            QQmlComponent component(&engine);
            component.setData(
                R"(import QtQuick
            import Noctara
            Window {
                width: 640; height: 480; visible: true
                property Item backdropTexture: fakeBackdrop
                property Item contentPanel: contentPanel
                property Item chromePanel: chromePanel
                property Item liquidBtn: liquidBtn
                property Item frostedBtn: frostedBtn
                Item { id: fakeBackdrop; width: 640; height: 480 }
                GlassPanel { id: contentPanel; width: 200; height: 100 }
                GlassPanel { id: chromePanel; liquid: true; width: 200; height: 100 }
                ButtonSurface { id: liquidBtn; material: "liquid"; width: 120; height: 40 }
                ButtonSurface { id: frostedBtn; material: "frosted"; width: 120; height: 40 }
            })",
                QUrl::fromLocalFile(QStringLiteral(NOCTARA_SOURCE_DIR "/src/qml/components/Harness.qml")));
            std::unique_ptr<QQuickWindow> window(qobject_cast<QQuickWindow*>(component.create()));
            REQUIRE_MESSAGE(window != nullptr, component.errorString());
            QCoreApplication::processEvents();
            check(window.get());
            window.reset();
            QCoreApplication::processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        };

        runCase(true, [](QQuickWindow* win) {
            auto* contentPanel = win->property("contentPanel").value<QQuickItem*>();
            auto* chromePanel = win->property("chromePanel").value<QQuickItem*>();
            auto* liquidBtn = win->property("liquidBtn").value<QQuickItem*>();
            auto* frostedBtn = win->property("frostedBtn").value<QQuickItem*>();
            REQUIRE(contentPanel != nullptr);
            REQUIRE(chromePanel != nullptr);
            REQUIRE(liquidBtn != nullptr);
            REQUIRE(frostedBtn != nullptr);

            // Layer hierarchy: content GlassPanels default to frosted (liquid: false); floating chrome opts in.
            CHECK_FALSE(contentPanel->property("liquid").toBool());
            CHECK_FALSE(contentPanel->property("liquidActive").toBool());
            CHECK(chromePanel->property("liquid").toBool());
            CHECK(chromePanel->property("liquidActive").toBool());

            // Liquid buttons load the optical shader when GPU blur is available; frosted buttons do not.
            auto* liquidLoader = liquidBtn->findChild<QQuickItem*>(QStringLiteral("liquidButtonShader"));
            auto* frostedLoader = frostedBtn->findChild<QQuickItem*>(QStringLiteral("liquidButtonShader"));
            REQUIRE(liquidLoader != nullptr);
            REQUIRE(frostedLoader != nullptr);
            CHECK(liquidLoader->property("active").toBool());
            CHECK_FALSE(frostedLoader->property("active").toBool());
        });

        // Software fallback (no GPU): liquid button shader stays inactive cleanly without errors.
        runCase(false, [](QQuickWindow* win) {
            auto* liquidBtn = win->property("liquidBtn").value<QQuickItem*>();
            REQUIRE(liquidBtn != nullptr);
            auto* swLoader = liquidBtn->findChild<QQuickItem*>(QStringLiteral("liquidButtonShader"));
            REQUIRE(swLoader != nullptr);
            CHECK_FALSE(swLoader->property("active").toBool());
        });
    }

    TEST_CASE("SmoothScroll glides mouse wheels smoothly, respects touchpads, nested axes and external jumps")
    {
        const WindowHarness harness(R"(Window {
            width: 500; height: 400; visible: true
            property Flickable vert: vert
            property Flickable horiz: horiz
            Flickable {
                id: vert
                anchors.fill: parent
                contentWidth: width
                contentHeight: 3000
                boundsBehavior: Flickable.StopAtBounds
                SmoothScroll.enabled: true
                SmoothScroll.scale: 1.0
                SmoothScroll.animated: true
                ScrollBar.vertical: ScrollBar { objectName: "vertBar" }
                Flickable {
                    id: horiz
                    x: 20; y: 140; width: 300; height: 120
                    contentWidth: 1600
                    contentHeight: height
                    boundsBehavior: Flickable.StopAtBounds
                    SmoothScroll.enabled: true
                    SmoothScroll.orientation: Qt.Horizontal
                    SmoothScroll.scale: 1.0
                    SmoothScroll.animated: true
                }
            }
        })");
        auto* vert = harness.window->property("vert").value<QQuickItem*>();
        auto* horiz = harness.window->property("horiz").value<QQuickItem*>();
        auto* vertBar = vert->findChild<QQuickItem*>(QStringLiteral("vertBar"));
        REQUIRE(vert != nullptr);
        REQUIRE(horiz != nullptr);
        REQUIRE(vertBar != nullptr);

        const auto sendWheel = [&](QPointF scenePos, QPoint pixelDelta, QPoint angleDelta,
                                   Qt::KeyboardModifiers mods = Qt::NoModifier,
                                   Qt::ScrollPhase phase = Qt::NoScrollPhase) {
            QWheelEvent wheel(scenePos, harness.window->mapToGlobal(scenePos), pixelDelta, angleDelta, Qt::NoButton,
                              mods, phase, false);
            QCoreApplication::sendEvent(harness.window.get(), &wheel);
            return wheel.isAccepted();
        };

        // 1. Plain vertical mouse wheel over the nested horizontal row bubbles cleanly to the vertical Flickable
        //    and glides smoothly rather than jumping in one frame.
        CHECK(sendWheel(horiz->mapToScene(QPointF(100, 60)), QPoint(), QPoint(0, -120)));
        CHECK(horiz->property("contentX").toDouble() == doctest::Approx(0.0));
        CHECK(vertBar->property("smoothScrollActive").toBool());
        REQUIRE(test::waitUntil([&] { return vert->property("contentY").toDouble() > 5.0; }, 300));
        const double midY = vert->property("contentY").toDouble();
        CHECK(midY < 108.0);  // still gliding, not teleported in one frame
        REQUIRE(test::waitUntil([&] { return !vertBar->property("smoothScrollActive").toBool(); }, 1500));
        const double settledY = vert->property("contentY").toDouble();
        CHECK(settledY == doctest::Approx(108.0).epsilon(1.5));

        // 2. Shift + vertical wheel over the horizontal Flickable scrolls it horizontally with inertia.
        CHECK(sendWheel(horiz->mapToScene(QPointF(100, 60)), QPoint(), QPoint(0, -120), Qt::ShiftModifier));
        REQUIRE(test::waitUntil([&] { return horiz->property("contentX").toDouble() > 95.0; }, 1500));
        CHECK(vert->property("contentY").toDouble() == doctest::Approx(settledY).epsilon(1.0));

        // 3. Rapid multi-notch wheel spin builds momentum boost (> 3 × base step) and settles cleanly.
        const double beforeSpin = vert->property("contentY").toDouble();
        for (int i = 0; i < 4; ++i) {
            CHECK(sendWheel(QPointF(400, 300), QPoint(), QPoint(0, -120)));
        }
        REQUIRE(test::waitUntil([&] { return !vertBar->property("smoothScrollActive").toBool(); }, 2000));
        CHECK(vert->property("contentY").toDouble() - beforeSpin > 450.0);

        // 4. External jump (e.g. scrollToStart / scrollbar drag) aborts an active glide immediately.
        CHECK(sendWheel(QPointF(400, 300), QPoint(), QPoint(0, -240)));
        REQUIRE(test::waitUntil([&] { return vertBar->property("smoothScrollActive").toBool(); }, 200));
        vert->setProperty("contentY", 0.0);
        REQUIRE(test::waitUntil([&] { return !vertBar->property("smoothScrollActive").toBool(); }, 300));
        CHECK(vert->property("contentY").toDouble() == doctest::Approx(0.0));

        // 5. Precision touchpad scroll (non-NoScrollPhase) is NOT hijacked into wheel glide.
        sendWheel(QPointF(400, 300), QPoint(0, -30), QPoint(0, -30), Qt::NoModifier, Qt::ScrollUpdate);
        CHECK_FALSE(vertBar->property("smoothScrollActive").toBool());
    }

    TEST_CASE("SelectableText supports drag selection, Ctrl+C, right-click Copy menu, and clickable links")
    {
        const WindowHarness harness(R"(Window {
            width: 600; height: 400; visible: true
            property Item titleField: titleField
            property Item artistField: artistField
            property string copiedViaMenu: ""
            property string copiedViaApp: ""
            property int menuCalls: 0
            property int artistClicks: 0
            property var pendingClose: null
            function showTextMenu(selected, item, point, extra, onClosed) {
                menuCalls += 1
                copiedViaMenu = selected
                pendingClose = onClosed
            }
            Column {
                x: 20; y: 20; width: 400; spacing: 16
                SelectableText {
                    id: titleField
                    width: parent.width
                    text: "Midnight Aurora Song"
                    font: Theme.font.headline
                }
                SelectableText {
                    id: artistField
                    width: parent.width
                    text: "NightOwlArtist"
                    font: Theme.font.bodyStrong
                    clickable: true
                    onActivated: artistClicks += 1
                }
            }
        })");
        auto* titleField = harness.window->property("titleField").value<QQuickItem*>();
        auto* artistField = harness.window->property("artistField").value<QQuickItem*>();
        REQUIRE(titleField != nullptr);
        REQUIRE(artistField != nullptr);
        auto* titleEdit = titleField->findChild<QQuickItem*>(QStringLiteral("selectableTextEdit"));
        auto* artistEdit = artistField->findChild<QQuickItem*>(QStringLiteral("selectableTextEdit"));
        REQUIRE(titleEdit != nullptr);
        REQUIRE(artistEdit != nullptr);

        // 1. Plain left-click on clickable artist opens profile without selecting.
        const QPoint artistPt = artistField->mapToScene(QPointF(24, artistField->height() / 2)).toPoint();
        QTest::mouseClick(harness.window.get(), Qt::LeftButton, Qt::NoModifier, artistPt);
        QCoreApplication::processEvents();
        CHECK(harness.window->property("artistClicks").toInt() == 1);
        CHECK(artistField->property("selectedText").toString().isEmpty());

        // 2. Drag-selecting across the clickable artist selects text and does NOT trigger navigation.
        const QPoint dragStart = artistField->mapToScene(QPointF(2, artistField->height() / 2)).toPoint();
        const QPoint dragEnd = artistField->mapToScene(QPointF(90, artistField->height() / 2)).toPoint();
        QTest::mousePress(harness.window.get(), Qt::LeftButton, Qt::NoModifier, dragStart);
        QTest::mouseMove(harness.window.get(), dragEnd);
        QTest::mouseRelease(harness.window.get(), Qt::LeftButton, Qt::NoModifier, dragEnd);
        QCoreApplication::processEvents();
        CHECK(harness.window->property("artistClicks").toInt() == 1);
        CHECK_FALSE(artistField->property("selectedText").toString().isEmpty());

        // 3. Right-click with NO selection on title does NOT open the text copy menu.
        const QPoint titlePt = titleField->mapToScene(QPointF(20, titleField->height() / 2)).toPoint();
        QTest::mouseClick(harness.window.get(), Qt::RightButton, Qt::NoModifier, titlePt);
        QCoreApplication::processEvents();
        CHECK(harness.window->property("menuCalls").toInt() == 0);

        // 4. Select text on title, right-click opens Copy menu with exact selection; Ctrl+C copies to clipboard.
        titleEdit->forceActiveFocus();
        REQUIRE(QMetaObject::invokeMethod(titleEdit, "select", Q_ARG(int, 0), Q_ARG(int, 8)));
        QCoreApplication::processEvents();
        CHECK(titleField->property("selectedText").toString() == u"Midnight");

        QTest::mouseClick(harness.window.get(), Qt::RightButton, Qt::NoModifier, titlePt);
        QCoreApplication::processEvents();
        CHECK(harness.window->property("menuCalls").toInt() == 1);
        CHECK(harness.window->property("copiedViaMenu").toString() == u"Midnight");

        QGuiApplication::clipboard()->clear();
        QTest::keyClick(harness.window.get(), Qt::Key_C, Qt::ControlModifier);
        QCoreApplication::processEvents();
        CHECK(QGuiApplication::clipboard()->text() == u"Midnight");

        // 5. Escape deselects cleanly.
        QTest::keyClick(harness.window.get(), Qt::Key_Escape);
        QCoreApplication::processEvents();
        CHECK(titleField->property("selectedText").toString().isEmpty());
    }

    TEST_CASE("PlaylistPage renders selectable title, owner and collapsible description")
    {
        registerDetailTypes();
        class PlaylistClient : public RecordingClient {
        public:
            net::RequestHandle send(api::ApiRequest request, QObject* /*context*/, api::Decoder decode) override
            {
                urls.push_back(request.url);
                if (request.url.path() == u"/playlists/77") {
                    const QByteArray body = QByteArrayLiteral(
                        R"({"id":77,"kind":"playlist","title":"Late Night Synth","description":"First line of playlist notes.\nSecond line.\nThird line.\nFourth line.\nFifth line overflows.","user":{"id":9,"username":"CuratorOne"},"tracks":[]})");
                    if (auto apply = decode(api::Payload{.body = body, .stale = false})) {
                        apply();
                    }
                }
                return {};
            }
        };
        PlaylistClient client;
        models::PlaylistDetail detail(client, 77);
        QQmlEngine::setObjectOwnership(&detail, QQmlEngine::CppOwnership);
        REQUIRE(detail.title() == u"Late Night Synth");
        CHECK(detail.description().startsWith(u"First line of playlist notes."));

        stub::singleton("Shortcuts", QStringLiteral("({sequences: {find_in_list: '/'}, display: s => s})"));
        const WindowHarness harness(R"(import "../pages"
        Window {
            id: root
            width: 900; height: 700; visible: true
            property real contentOverhang: 0
            property QtObject detailObj: null
            PlaylistPage { id: page; anchors.fill: parent; detail: root.detailObj }
        })");
        harness.window->setProperty("detailObj", QVariant::fromValue(&detail));
        QCoreApplication::processEvents();

        auto* titleItem = harness.window->findChild<QQuickItem*>(QStringLiteral("playlistTitleText"));
        auto* ownerItem = harness.window->findChild<QQuickItem*>(QStringLiteral("playlistOwnerText"));
        auto* descItem = harness.window->findChild<QQuickItem*>(QStringLiteral("playlistDescriptionText"));
        REQUIRE(titleItem != nullptr);
        REQUIRE(ownerItem != nullptr);
        REQUIRE(descItem != nullptr);
        CHECK(titleItem->property("text").toString() == u"Late Night Synth");
        CHECK(ownerItem->property("text").toString() == u"CuratorOne");
        CHECK(ownerItem->property("clickable").toBool());
        CHECK(descItem->isVisible());
        CHECK(descItem->property("truncated").toBool());
    }
}
