#include "core/Log.hpp"

#include <QDateTime>
#include <QLoggingCategory>

#include <atomic>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <io.h>
#endif

Q_LOGGING_CATEGORY(lcCore, "noctara.core")
Q_LOGGING_CATEGORY(lcSettings, "noctara.settings")
Q_LOGGING_CATEGORY(lcGfx, "noctara.gfx")
Q_LOGGING_CATEGORY(lcTheme, "noctara.theme")
Q_LOGGING_CATEGORY(lcI18n, "noctara.i18n")
Q_LOGGING_CATEGORY(lcUi, "noctara.ui")
Q_LOGGING_CATEGORY(lcNet, "noctara.net")
Q_LOGGING_CATEGORY(lcCache, "noctara.cache")
Q_LOGGING_CATEGORY(lcApi, "noctara.api")
Q_LOGGING_CATEGORY(lcMedia, "noctara.media")
Q_LOGGING_CATEGORY(lcAuth, "noctara.auth")
Q_LOGGING_CATEGORY(lcDrm, "noctara.drm")
Q_LOGGING_CATEGORY(lcCast, "noctara.cast")

namespace noctara::log {

namespace {

std::atomic<int> g_warnings{0};

const char* levelTag(QtMsgType type)
{
    switch (type) {
    case QtDebugMsg: return "debug";
    case QtInfoMsg: return "info ";
    case QtWarningMsg: return "warn ";
    case QtCriticalMsg: return "error";
    case QtFatalMsg: return "fatal";
    }
    return "?";
}

void writeStderr(std::string_view text) noexcept
{
#ifdef _WIN32
    // Windows GUI executables (-mwindows) launched from Explorer have no attached console (_fileno(stderr) == -2);
    // std::println would throw std::system_error and terminate before the first window opens.
    if (::_fileno(stderr) < 0) {
        return;
    }
#endif
    (void)std::fwrite(text.data(), 1, text.size(), stderr);
    (void)std::fflush(stderr);
}

void handler(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    if (type != QtDebugMsg && type != QtInfoMsg) {
        g_warnings.fetch_add(1, std::memory_order_relaxed);
    }
    const QByteArray time = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz")).toUtf8();
    const QByteArray text = message.toUtf8();
    const std::string line = std::format("{} {} [{}] {}\n", time.constData(), levelTag(type),
                                         context.category != nullptr ? context.category : "default", text.constData());
    writeStderr(line);
}

}  // namespace

void install()
{
    qInstallMessageHandler(handler);
    // Known Qt Wayland bug: text-input-v3 logs "Trying to disable ... but 0x0 is focused" whenever focus leaves
    // a text field. Harmless and not actionable; QT_LOGGING_RULES can still turn it back on.
    QLoggingCategory::setFilterRules(QStringLiteral("qt.qpa.wayland.textinput.warning=false"));
}

int warningCount() noexcept
{
    return g_warnings.load(std::memory_order_relaxed);
}

QString redactUrlCredentials(QStringView url)
{
    const auto isAuthorityTerminator = [](QChar ch) noexcept {
        return ch == u'/' || ch == u'?' || ch == u'#' || ch == u'"' || ch == u'\'' || ch == u',' || ch == u']' ||
               ch == u')' || ch == u'>' || ch.isSpace();
    };
    QString out = url.toString();
    qsizetype pos = out.indexOf(u"://");
    if (pos < 0) {
        qsizetype end = 0;
        while (end < out.size() && !isAuthorityTerminator(out[end])) {
            ++end;
        }
        const qsizetype at = out.lastIndexOf(u'@', end - 1);
        if (at >= 0) {
            out.replace(0, at, redacted());
        }
        return out;
    }
    while (pos >= 0) {
        const qsizetype authorityStart = pos + 3;
        qsizetype authorityEnd = authorityStart;
        while (authorityEnd < out.size() && !isAuthorityTerminator(out[authorityEnd])) {
            ++authorityEnd;
        }
        if (authorityEnd > authorityStart) {
            const qsizetype at = out.lastIndexOf(u'@', authorityEnd - 1);
            if (at >= authorityStart) {
                const QString replacement = redacted();
                out.replace(authorityStart, at - authorityStart, replacement);
                authorityEnd = authorityStart + replacement.size() + (authorityEnd - at);
            }
        }
        pos = out.indexOf(u"://", authorityEnd);
    }
    return out;
}

}  // namespace noctara::log
