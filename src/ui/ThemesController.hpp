#pragma once

#include <QObject>
#include <QUrl>
#include <QVariantList>

namespace noctara::settings {
class SettingsStore;
}
namespace noctara::i18n {
class LanguageManager;
}
namespace noctara::theme {
class Theme;
class ThemeLibrary;
}  // namespace noctara::theme

namespace noctara::ui {

// QML "Themes" singleton: the user theme files for the "Custom theme" picker, with their problems as translated
// messages, and import, export and "open folder".
class ThemesController : public QObject {
    Q_OBJECT
    // [{id, name, description, author, usable, issues: [message…]}]
    Q_PROPERTY(QVariantList themes READ themes NOTIFY themesChanged)
    Q_PROPERTY(QString selected READ selected NOTIFY themesChanged)
    // The selected theme's problems, or that it is missing.
    Q_PROPERTY(QStringList selectedIssues READ selectedIssues NOTIFY themesChanged)
    // The selected theme is the base, with explicit setting overrides on top of it.
    Q_PROPERTY(bool customized READ customized NOTIFY themesChanged)

public:
    ThemesController(theme::ThemeLibrary& library, settings::SettingsStore& settings, i18n::LanguageManager& languages,
                     const theme::Theme* theme = nullptr, QObject* parent = nullptr);

    [[nodiscard]] QVariantList themes() const;
    [[nodiscard]] QString selected() const;
    [[nodiscard]] QStringList selectedIssues() const;
    [[nodiscard]] bool customized() const;

    // "" selects the built-in look.
    Q_INVOKABLE void select(const QString& id);
    Q_INVOKABLE void importFile(const QUrl& file);
    Q_INVOKABLE void exportTheme(const QString& id, const QUrl& file);
    Q_INVOKABLE void openFolder();
    Q_INVOKABLE void beginWatching();
    Q_INVOKABLE void endWatching();

Q_SIGNALS:
    void themesChanged();
    // kind: "info" | "warning" | "error"
    void notice(const QString& kind, const QString& message);

private:
    theme::ThemeLibrary& m_library;
    settings::SettingsStore& m_settings;
    const theme::Theme* m_theme;
};

}  // namespace noctara::ui
