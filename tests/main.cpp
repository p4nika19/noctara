#define DOCTEST_CONFIG_IMPLEMENT
#include "Doctest.hpp"

#include "core/LsanSuppressions.hpp"

#include <QApplication>

#include <csignal>
#include <cstdlib>

// One Qt application (offscreen platform) for the whole run, so Qt-dependent tests can use
// event loops, fonts, QTest keyboard/mouse helpers (which expect QApplication when QtWidgets is linked),
// and the scene graph's software backend.
int main(int argc, char** argv)
{
    // Mock servers write to sockets the client may already have closed.
    (void)std::signal(SIGPIPE, SIG_IGN);
    ::setenv("QT_QPA_PLATFORM", "offscreen", 0);
    ::setenv("QT_QUICK_BACKEND", "software", 0);
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("noctara-tests"));

    doctest::Context context(argc, argv);
    return context.run();
}
