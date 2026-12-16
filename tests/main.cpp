#define DOCTEST_CONFIG_IMPLEMENT
#include "Doctest.hpp"

#include "core/LsanSuppressions.hpp"

#include <QApplication>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>

// One Qt application (offscreen platform) for the whole run, so Qt-dependent tests can use
// event loops, fonts, QTest keyboard/mouse helpers (which expect QApplication when QtWidgets is linked),
// and the scene graph's software backend.
int main(int argc, char** argv)
{
    (void)std::setvbuf(stdout, nullptr, _IONBF, 0);
    (void)std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;
    // Mock servers write to sockets the client may already have closed.
#ifdef SIGPIPE
    (void)std::signal(SIGPIPE, SIG_IGN);
#endif
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    if (!qEnvironmentVariableIsSet("QT_QUICK_BACKEND")) {
        qputenv("QT_QUICK_BACKEND", "software");
    }
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("noctara-tests"));

    doctest::Context context(argc, argv);
    return context.run();
}
