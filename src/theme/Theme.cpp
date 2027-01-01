#include "theme/Theme.hpp"

#include "core/Log.hpp"
#include "settings/Keys.hpp"
#include "settings/SettingsStore.hpp"

#include <QColor>
#include <QEasingCurve>
#include <QGuiApplication>
#include <QStyleHints>

#include <algorithm>

namespace noctara::theme {

namespace keys = settings::keys;

namespace {

int styleCost(const QString& style)
{
    if (style == u"liquid") {
        return 3;
    }
    if (style == u"gaussian") {
        return 2;
    }
    if (style == u"kawase") {
        return 1;
    }
    return 0;
}

QFont makeFont(const QStringList& families, double pixelSize, int weight, bool tabular = false,
               double letterSpacing = 0.0)
{
    QFont font;
    font.setFamilies(families);
    font.setPixelSize(std::max(1, static_cast<int>(std::lround(pixelSize))));
    font.setWeight(static_cast<QFont::Weight>(weight));
    font.setHintingPreference(QFont::PreferNoHinting);
    if (tabular) {
        font.setFeature(QFont::Tag("tnum"), 1);
    }
    if (letterSpacing != 0.0) {
        font.setLetterSpacing(QFont::AbsoluteSpacing, letterSpacing);
    }
    return font;
}

}  // namespace

Theme::Theme(settings::SettingsStore& settings, FontFamilies bundledFonts, QObject* parent)
    : QObject(parent)
    , m_settings(settings)
    , m_bundledFonts(std::move(bundledFonts))
{
    m_crossfade.setStartValue(0.0);
    m_crossfade.setEndValue(1.0);
    m_crossfade.setEasingCurve(QEasingCurve::OutCubic);
    connect(&m_crossfade, &QVariantAnimation::valueChanged, this,
            [this](const QVariant& value) { applyProgress(value.toDouble()); });

    connect(&m_settings, &settings::SettingsStore::valueChanged, this, &Theme::onSettingChanged);
    if (const auto* hints = QGuiApplication::styleHints()) {
        connect(hints, &QStyleHints::colorSchemeChanged, this, [this] { updateScheme(true); });
    }

    updateMotion();
    updateMetrics();
    updateFonts();
    updateScheme(false);
    updateGlass();
}

QString Theme::schemeName() const
{
    return dark() ? QStringLiteral("dark") : QStringLiteral("light");
}

void Theme::onSettingChanged(const QString& key)
{
    const auto is = [&key](std::string_view candidate) {
        return key == QLatin1StringView(candidate.data(), static_cast<qsizetype>(candidate.size()));
    };
    if (is(keys::ThemeMode)) {
        updateScheme(true);
    } else if (is(keys::AccentAdaptive) || is(keys::AccentColor) || is(keys::EnforceContrast)) {
        updatePalette(m_motion.accent);
    } else if (is(keys::GlowIntensity) || is(keys::GlassOpacity)) {
        updatePalette(0);
        updateGlass();
    } else if (is(keys::ButtonShape) || is(keys::Density) || is(keys::CornerRadius) ||
               is(keys::CornerRadiusMultiplier) || is(keys::IconWeight) || is(keys::CoverArtShape)) {
        updateMetrics();
    } else if (is(keys::ColorTransition)) {
        updateMotion();
    } else if (is(keys::UiScale)) {
        updateMetrics();
        updateFonts();
    } else if (is(keys::FontScale) || is(keys::HeadingFont) || is(keys::BodyFont) || is(keys::MonoFont)) {
        updateFonts();
    } else if (is(keys::ReduceMotion) || is(keys::AnimationSpeed)) {
        updateMotion();
        updateGlass();
    } else if (is(keys::GlassStyle) || is(keys::GlassSurface) || is(keys::GlassBlurStrength) || is(keys::GlassGrain) ||
               is(keys::ReduceTransparency) || is(keys::GlowCover) || is(keys::GlowControls) ||
               is(keys::GlowProgress) || is(keys::ButtonMaterial) || is(keys::PrimaryButtons) ||
               is(keys::BackdropStyle) || is(keys::BackdropAnimate) || is(keys::DiscoveryAnimate) ||
               is(keys::DiscoveryWaveMode)) {
        updateGlass();
    }
}

double Theme::glassOpacity() const
{
    return m_settings.realValue(keys::GlassOpacity);
}

int Theme::animated(int durationMs) const
{
    return !m_animationsPaused && m_motion.enabled && !m_motion.reduced ? durationMs : 0;
}

void Theme::setAnimationsPaused(bool paused)
{
    if (paused == m_animationsPaused) {
        return;
    }
    m_animationsPaused = paused;
    if (m_animationsPaused && m_crossfade.state() == QAbstractAnimation::Running) {
        m_crossfade.stop();
        applyProgress(1.0);
        m_from = m_target;
    }
    Q_EMIT animationsPausedChanged();
}

color::OkLch Theme::currentSeed() const
{
    const bool adaptive = m_settings.boolValue(keys::AccentAdaptive);
    if (adaptive && m_artworkSeed) {
        return *m_artworkSeed;
    }
    if (m_userTheme && m_userTheme->accent) {
        if (adaptive) {
            return *m_userTheme->accent;  // no artwork yet: the theme's accent stands in for it
        }
        const auto accentIndex = m_settings.schema().indexOf(keys::AccentColor);
        const bool explicitAccent = accentIndex && m_settings.effectiveLayer(*accentIndex) != settings::Layer::Default;
        if (!explicitAccent) {
            return *m_userTheme->accent;
        }
    }
    if (!adaptive) {
        const QColor seed = QColor::fromString(m_settings.stringValue(keys::AccentColor));
        if (seed.isValid()) {
            return color::toOkLch(color::Srgb{static_cast<double>(seed.redF()), static_cast<double>(seed.greenF()),
                                              static_cast<double>(seed.blueF())});
        }
    }
    return defaultSeed();
}

void Theme::updateScheme(bool animate)
{
    const QString mode = m_settings.stringValue(keys::ThemeMode);
    Scheme next = Scheme::Dark;
    if (mode == u"light") {
        next = Scheme::Light;
    } else if (mode == u"system") {
        const auto* hints = QGuiApplication::styleHints();
        next = hints != nullptr && hints->colorScheme() == Qt::ColorScheme::Light ? Scheme::Light : Scheme::Dark;
    }
    const bool changed = next != m_scheme;
    m_scheme = next;
    if (changed) {
        Q_EMIT schemeChanged();
        updateGlass();
    }
    updatePalette(animate ? m_motion.theme : 0);
}

void Theme::updatePalette(int durationMs)
{
    const PaletteRequest request{.seed = currentSeed(),
                                 .scheme = m_scheme,
                                 .glassOpacity = glassOpacity(),
                                 .glowIntensity = m_settings.realValue(keys::GlowIntensity)};
    Palette target = generatePalette(request);
    if (m_userTheme) {
        applyColors(*m_userTheme, m_scheme, target);
        if (m_settings.boolValue(keys::EnforceContrast)) {
            target = enforceReadable(target, m_scheme, defaultTones(m_scheme));
        }
    }
    const auto results = checkContrast(target, m_scheme, defaultTones(m_scheme));
    m_contrastOk = std::ranges::all_of(results, [](const ContrastResult& r) { return r.passes(); });
    if (!m_contrastOk) {
        for (const auto& r : results) {
            if (!r.passes()) {
                qCWarning(lcTheme).nospace()
                    << "contrast below AA for " << QByteArrayView(r.role.data(), static_cast<qsizetype>(r.role.size()))
                    << ": " << r.ratio << " < " << r.required;
            }
        }
    }

    if (target == m_target && m_crossfade.state() != QAbstractAnimation::Running) {
        return;
    }
    m_target = target;
    if (const ThemeColors targetColors = ThemeColors::fromPalette(target); !(targetColors == m_targetColors)) {
        m_targetColors = targetColors;
        Q_EMIT targetColorsChanged();
    }
    m_crossfade.stop();
    const int duration = animated(durationMs);
    if (duration <= 0) {
        applyProgress(1.0);
        m_from = m_target;
        return;
    }
    m_from = m_displayed;
    m_crossfade.setDuration(duration);
    m_crossfade.start();
}

void Theme::applyProgress(double t)
{
    m_displayed = t >= 1.0 ? m_target : mix(m_from, m_target, t);
    m_colors = ThemeColors::fromPalette(m_displayed);
    Q_EMIT colorsChanged();
}

void Theme::updateMetrics()
{
    m_scale = static_cast<qreal>(m_settings.intValue(keys::UiScale)) / 100.0;
    // Density scales the gaps between things, not the size of controls.
    const QString density = m_settings.stringValue(keys::Density);
    const double densityFactor = density == u"compact" ? 0.82 : (density == u"airy" ? 1.18 : 1.0);
    SpacingTokens baseSpace;
    if (m_userTheme) {
        applySpace(*m_userTheme, baseSpace);
    }
    SpacingTokens space = baseSpace.scaled(m_scale);
    for (qreal* gap : {&space.sm, &space.md, &space.lg, &space.xl, &space.xxl, &space.xxxl, &space.pageMargin}) {
        *gap *= densityFactor;
    }
    m_space = space;
    m_elevation = ElevationTokens{}.scaled(m_scale);

    const QString cornerMode = m_settings.stringValue(keys::CornerRadius);
    double radiusFactor = 1.0;
    if (cornerMode == u"sharp") {
        radiusFactor = 0.3;
    } else if (cornerMode == u"round") {
        radiusFactor = 1.4;
    } else if (cornerMode == u"custom") {
        radiusFactor = m_settings.realValue(keys::CornerRadiusMultiplier);
    }
    RadiusTokens radius;
    if (m_userTheme) {
        applyRadius(*m_userTheme, radius);
    }
    // A user theme supplies the base values; an explicitly chosen Button shape is an override on top of them.
    // Without that override the theme's own radius.button applies instead of the schema's default "pill".
    const auto buttonShapeIndex = m_settings.schema().indexOf(keys::ButtonShape);
    const bool explicitButtonShape =
        buttonShapeIndex && m_settings.effectiveLayer(*buttonShapeIndex) != settings::Layer::Default;
    if (!m_userTheme || explicitButtonShape) {
        const QString buttonShape = m_settings.stringValue(keys::ButtonShape);
        radius.button = buttonShape == u"soft" ? 14.0 : (buttonShape == u"sharp" ? 6.0 : radius.pill);
    }
    m_radius = radius.scaled(m_scale * radiusFactor);

    const QString weight = m_settings.stringValue(keys::IconWeight);
    m_iconStroke = weight == u"light" ? 1.25 : (weight == u"bold" ? 2.0 : 1.5);
    m_coverShape = m_settings.stringValue(keys::CoverArtShape);
    Q_EMIT metricsChanged();
}

void Theme::updateFonts()
{
    const double factor = m_scale * static_cast<double>(m_settings.intValue(keys::FontScale)) / 100.0;
    // A font chosen in the settings wins over the theme's, which wins over the bundled one.
    const auto chosen = [this](std::string_view key, const QString UserTheme::* themeFont) {
        const QString setting = m_settings.stringValue(key);
        return setting.isEmpty() && m_userTheme ? (*m_userTheme).*themeFont : setting;
    };
    const QString heading =
        FontLoader::resolve(chosen(keys::HeadingFont, &UserTheme::headingFont), m_bundledFonts.heading);
    const QString body = FontLoader::resolve(chosen(keys::BodyFont, &UserTheme::bodyFont), m_bundledFonts.body);
    const QString mono = FontLoader::resolve(chosen(keys::MonoFont, &UserTheme::monoFont), m_bundledFonts.mono);
    const QStringList headingChain = FontLoader::fallbackChain(heading, m_bundledFonts.heading);
    const QStringList bodyChain = FontLoader::fallbackChain(body, m_bundledFonts.body);
    const QStringList monoChain = FontLoader::fallbackChain(mono, m_bundledFonts.mono);

    m_font.display = makeFont(headingChain, 38 * factor, 800, false, -0.5 * factor);
    m_font.headline = makeFont(headingChain, 30 * factor, 800, false, -0.3 * factor);
    m_font.title = makeFont(headingChain, 21 * factor, 700);
    m_font.subtitle = makeFont(headingChain, 17 * factor, 700);
    m_font.body = makeFont(bodyChain, 14 * factor, 400);
    m_font.bodyStrong = makeFont(bodyChain, 14 * factor, 650);
    m_font.label = makeFont(bodyChain, 13 * factor, 600);
    m_font.caption = makeFont(bodyChain, 12 * factor, 450);
    m_font.eyebrow = makeFont(bodyChain, 11 * factor, 800, false, 1.7 * factor);
    m_font.eyebrow.setCapitalization(QFont::AllUppercase);
    m_font.groupTitle = makeFont(monoChain, 11 * factor, 500, false, 1.5 * factor);
    m_font.groupTitle.setCapitalization(QFont::AllUppercase);
    m_font.mono = makeFont(monoChain, 12.5 * factor, 450, true);
    m_font.monoSmall = makeFont(monoChain, 11 * factor, 450, true);
    m_font.numeric = makeFont(bodyChain, 14 * factor, 450, true);
    Q_EMIT fontsChanged();
}

void Theme::updateMotion()
{
    const double speed = m_settings.realValue(keys::AnimationSpeed);
    MotionTokens motion;
    if (m_userTheme) {
        applyMotion(*m_userTheme, motion);
    }
    motion.reduced = m_settings.boolValue(keys::ReduceMotion);
    motion.enabled = speed > 0.0;
    const auto scaled = [&](int base) {
        return motion.enabled ? static_cast<int>(std::lround(base * speed)) : 0;
    };
    motion.fast = scaled(motion.fast);
    motion.normal = scaled(motion.normal);
    motion.slow = scaled(motion.slow);
    // Accent/palette crossfade speed ("Colour transitions").
    const QString transition = m_settings.stringValue(keys::ColorTransition);
    motion.accent = scaled(transition == u"fast" ? 350 : (transition == u"slow" ? 2600 : 1200));
    motion.theme = scaled(motion.theme);
    motion.backdrop = scaled(motion.backdrop);
    motion.shimmer = motion.reduced ? 0 : scaled(motion.shimmer);
    motion.easingStandard = QEasingCurve::OutExpo;
    // Decelerating curves only: nothing travels past its target and springs back.
    motion.easingEmphasized = QEasingCurve::OutQuint;
    m_motion = motion;
    Q_EMIT motionChanged();
}

void Theme::updateGlass()
{
    GlassTokens glass = glassTokensFor(m_scheme);
    if (m_userTheme) {
        applyGlass(*m_userTheme, m_scheme, glass);
    }
    glass.requestedStyle = m_settings.stringValue(keys::GlassStyle);
    glass.blurAvailable = m_blurAvailable;
    glass.blurStrength = m_settings.realValue(keys::GlassBlurStrength);
    glass.tint = glassOpacity();
    // Frost uses less grain than Midnight at the same setting.
    glass.grain = m_settings.realValue(keys::GlassGrain) * (m_scheme == Scheme::Dark ? 1.0 : 0.6);
    glass.buttons = m_settings.stringValue(keys::ButtonMaterial);
    glass.primary = m_settings.stringValue(keys::PrimaryButtons);
    glass.primaryOnAccent = glass.primary == u"filled" || glass.primary == u"gradient";
    glass.backdrop = m_settings.stringValue(keys::BackdropStyle);
    glass.backdropAnimated = m_settings.boolValue(keys::BackdropAnimate) && m_blurAvailable &&
                             !m_settings.boolValue(keys::ReduceMotion) && m_backdropAnimationAllowed;
    // Discovery card wave / visualizer is controlled by the user's motion settings alone; energy saving throttles
    // its update cadence to 30 FPS rather than freezing it.
    glass.discoveryAnimated = m_settings.boolValue(keys::DiscoveryAnimate) && !m_settings.boolValue(keys::ReduceMotion);
    glass.discoveryWaveMode = m_settings.stringValue(keys::DiscoveryWaveMode);
    glass.glow = m_settings.realValue(keys::GlowIntensity);
    glass.glowCover = m_settings.boolValue(keys::GlowCover);
    glass.glowControls = m_settings.boolValue(keys::GlowControls);
    glass.glowProgress = m_settings.boolValue(keys::GlowProgress);
    if (m_settings.boolValue(keys::ReduceTransparency) && (glass.buttons != u"clear")) {
        glass.buttons = QStringLiteral("solid");
    }

    QString style = glass.requestedStyle;
    if (!m_blurAvailable || m_settings.boolValue(keys::ReduceTransparency)) {
        style = QStringLiteral("solid");
    } else if (!m_styleCap.isEmpty() && styleCost(m_styleCap) < styleCost(style)) {
        style = m_styleCap;
    }
    glass.style = style;
    glass.translucent = style != u"solid";
    glass.blurred = styleCost(style) > 0;
    // Liquid Glass bends the blurred backdrop, so it needs a blur; a "kawase" cap (the governor, energy saving)
    // also rules it out. Flat and frosted work over any blur, and over opaque surfaces.
    glass.requestedSurface = m_settings.stringValue(keys::GlassSurface);
    QString surface = glass.requestedSurface;
    if (surface == u"liquid" &&
        (!glass.blurred || !m_liquidGlassAllowed ||
         (!m_styleCap.isEmpty() && styleCost(m_styleCap) < styleCost(QStringLiteral("liquid"))))) {
        surface = QStringLiteral("frosted");
    }
    glass.surface = surface;
    glass.flat = surface == u"flat";
    glass.quality = m_quality;
    // Liquid surfaces keep the background clearer (the lens carries the look): its own Kawase plan.
    const BlurPlan plan = blurPlan(surface == u"liquid" && style == u"kawase" ? QStringLiteral("liquid") : style,
                                   glass.blurStrength, m_quality);
    glass.blurDownsample = plan.downsample;
    glass.blurIterations = plan.iterations;
    glass.blurOffset = plan.offset;
    glass.blurSigma = plan.sigma;
    if (glass == m_glass) {
        return;
    }
    m_glass = std::move(glass);
    Q_EMIT glassChanged();
}

void Theme::setArtworkSeed(std::optional<color::OkLch> seed)
{
    const bool same =
        seed.has_value() == m_artworkSeed.has_value() &&
        (!seed || (seed->L == m_artworkSeed->L && seed->C == m_artworkSeed->C && seed->h == m_artworkSeed->h));
    if (same) {
        return;
    }
    m_artworkSeed = seed;
    if (m_settings.boolValue(keys::AccentAdaptive)) {
        updatePalette(m_motion.accent);
    }
}

void Theme::setUserTheme(std::shared_ptr<const UserTheme> theme, bool animate)
{
    if (theme == m_userTheme) {
        return;
    }
    m_userTheme = std::move(theme);
    updateMetrics();
    updateFonts();
    updateMotion();
    updateGlass();
    updatePalette(animate ? m_motion.theme : 0);
    Q_EMIT userThemeChanged();
}

QVariant Theme::themeValue(std::string_view key) const
{
    if (!m_userTheme) {
        return {};
    }
    const auto is = [&key](std::string_view candidate) {
        return key == candidate;
    };
    if (is(keys::ButtonShape)) {
        if (const auto it = m_userTheme->radius.find("button"); it != m_userTheme->radius.end()) {
            return it->second;
        }
    }
    if (is(keys::HeadingFont) && !m_userTheme->headingFont.isEmpty()) {
        return m_userTheme->headingFont;
    }
    if (is(keys::BodyFont) && !m_userTheme->bodyFont.isEmpty()) {
        return m_userTheme->bodyFont;
    }
    if (is(keys::MonoFont) && !m_userTheme->monoFont.isEmpty()) {
        return m_userTheme->monoFont;
    }
    if (is(keys::AccentColor) && m_userTheme->accent) {
        const color::Srgb c = color::toSrgbGamutMapped(*m_userTheme->accent);
        return QColor::fromRgbF(static_cast<float>(c.r), static_cast<float>(c.g), static_cast<float>(c.b)).name();
    }
    if (is(keys::Density) && !m_userTheme->space.empty()) {
        return true;
    }
    if ((is(keys::CornerRadius) || is(keys::CornerRadiusMultiplier)) && !m_userTheme->radius.empty()) {
        return true;
    }
    if ((is(keys::AnimationSpeed) || is(keys::ReduceMotion)) && !m_userTheme->motion.empty()) {
        return true;
    }
    return {};
}

void Theme::setBlurAvailable(bool available, bool liquidGlassAllowed)
{
    if (available == m_blurAvailable && liquidGlassAllowed == m_liquidGlassAllowed) {
        return;
    }
    m_blurAvailable = available;
    m_liquidGlassAllowed = liquidGlassAllowed;
    updateGlass();
}

void Theme::setGlassLimits(int quality, const QString& styleCap, bool backdropAnimation)
{
    m_quality = std::clamp(quality, 0, 2);
    m_styleCap = styleCap;
    m_backdropAnimationAllowed = backdropAnimation;
    updateGlass();
}

}  // namespace noctara::theme
