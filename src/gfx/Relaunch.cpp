#include "gfx/Relaunch.hpp"

#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>

#include <cerrno>
#include <cstdio>
#include <print>
#include <system_error>

#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <crt_externs.h>
#endif

namespace noctara::gfx {

void RelaunchGuard::request(const QString& program, const QStringList& arguments)
{
    m_program = QFile::encodeName(program).toStdString();
    m_arguments.clear();
    for (const QString& argument : arguments) {
        if (argument == u"--safe-mode" || argument == u"--reset-config") {
            continue;
        }
        m_arguments.push_back(QFile::encodeName(argument).toStdString());
    }
}

RelaunchGuard::RelaunchGuard()
{
#ifdef _WIN32
    for (const QString& entry : QProcessEnvironment::systemEnvironment().toStringList()) {
        m_environment.push_back(entry.toUtf8().toStdString());
    }
#else
#ifdef __APPLE__
    char* const* env = *_NSGetEnviron();
#else
    char* const* env = environ;
#endif
    for (char* const* entry = env; entry != nullptr && *entry != nullptr; ++entry) {
        m_environment.emplace_back(*entry);
    }
#endif
}

RelaunchGuard::~RelaunchGuard()
{
    if (!m_program) {
        return;
    }
    (void)std::fflush(nullptr);
#ifdef _WIN32
    QStringList args;
    args.reserve(static_cast<qsizetype>(m_arguments.size()));
    for (const std::string& argument : m_arguments) {
        args.append(QFile::decodeName(argument.c_str()));
    }
    if (!QProcess::startDetached(QFile::decodeName(m_program->c_str()), args)) {
        std::println(stderr, "relaunch failed");
    }
#else
    std::vector<char*> argv;
    argv.reserve(m_arguments.size() + 2);
    argv.push_back(m_program->data());
    for (std::string& argument : m_arguments) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    std::vector<char*> envp;
    envp.reserve(m_environment.size() + 1);
    for (std::string& entry : m_environment) {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);
    ::execve(m_program->c_str(), argv.data(), envp.data());
    // Only reached on failure; the process exits normally afterwards.
    std::println(stderr, "relaunch failed: {}", std::generic_category().message(errno));
#endif
}

}  // namespace noctara::gfx
