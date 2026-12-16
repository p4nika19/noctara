// noctara-mock-drm-helper: a stand-in for the protected-player helper. It speaks the helper protocol on stdin/stdout
// (electron/protocol.json) and simulates playback with timers. A separate QtCore-only binary: it starts in
// milliseconds, where anything linking the GUI stack pays for the GL driver's initialisation under ASan.
// Environment variables steer it:
//   NOCTARA_MOCK_DRM_WIDEVINE=0        report Widevine as unavailable
//   NOCTARA_MOCK_DRM_VERSION=<n>       report protocol version n
//   NOCTARA_MOCK_DRM_SILENT=1          never answer pings (a hung helper)
//   NOCTARA_MOCK_DRM_CRASH_ON_LOAD=1   abort on every "load"
//   NOCTARA_MOCK_DRM_CRASH_ONCE=<file> abort on "load" unless <file> exists (it is created first)
//   NOCTARA_MOCK_DRM_CHILD=1           start a child process in its group and log "child <pid>"
//   NOCTARA_MOCK_DRM_DURATION_MS=<n>   length of every track (default 3000); emitted as a JSON number
//   NOCTARA_MOCK_DRM_POSITION_MS=<n>   override the emitted position JSON number
//   NOCTARA_MOCK_DRM_OVERLONG_LOG=1    send a log line over 1 MiB, then an "after-overlong" marker
//   NOCTARA_MOCK_DRM_CONFIGURE_ERROR=1 answer "configure" with an error outside a track (empty id)
//   NOCTARA_MOCK_DRM_EXIT_FILE=<name>  on its way out, write <name> into its profile 100 ms later (as Chromium
//                                      writes its profile on exit)
// Every message it receives is echoed back as a "log" message "got <json>"; its arguments as "args <json>".
// A "load" whose URL contains "license-denied" fails with the "drm" error code.

#include "drm/Protocol.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSocketNotifier>
#include <QTimer>

#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#include <io.h>
#include <thread>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

using namespace noctara;

class MockHelper : public QObject {
public:
    MockHelper()
#ifndef _WIN32
        : m_stdin(STDIN_FILENO, QSocketNotifier::Read)
#endif
    {
        m_duration = qEnvironmentVariableIntegerValue("NOCTARA_MOCK_DRM_DURATION_MS").value_or(3000);
#ifdef _WIN32
        m_stdinReader = std::jthread([this] {
            std::array<char, 4096> chunk{};
            while (true) {
                const int got = ::_read(0, chunk.data(), static_cast<unsigned>(chunk.size()));
                if (got <= 0) {
                    QMetaObject::invokeMethod(this, &MockHelper::quit, Qt::QueuedConnection);
                    return;
                }
                const QByteArray bytes(chunk.data(), got);
                QMetaObject::invokeMethod(this, [this, bytes] { consumeInput(bytes); }, Qt::QueuedConnection);
            }
        });
#else
        connect(&m_stdin, &QSocketNotifier::activated, this, &MockHelper::readInput);
#endif
        connect(&m_tick, &QTimer::timeout, this, &MockHelper::tick);
        m_tick.setInterval(50);
        QJsonArray arguments;
        for (const QString& argument : QCoreApplication::arguments()) {
            arguments.append(argument);
        }
        log(QStringLiteral("args ") + QString::fromUtf8(QJsonDocument(arguments).toJson(QJsonDocument::Compact)));
        if (qEnvironmentVariableIntValue("NOCTARA_MOCK_DRM_CHILD") == 1) {
#ifdef _WIN32
            auto* child = new QProcess(this);
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("NOCTARA_MOCK_DRM_SLEEP"), QStringLiteral("1"));
            env.remove(QStringLiteral("NOCTARA_MOCK_DRM_CHILD"));
            child->setProcessEnvironment(env);
            child->start(QCoreApplication::applicationFilePath(), {});
            if (child->waitForStarted(3000)) {
                log(QStringLiteral("child %1").arg(child->processId()));
            }
#else
            const pid_t child = ::fork();
            if (child == 0) {
                for (;;) {
                    ::pause();
                }
            }
            log(QStringLiteral("child %1").arg(child));
#endif
        }
        if (qEnvironmentVariableIntValue("NOCTARA_MOCK_DRM_OVERLONG_LOG") == 1) {
            log(QString(1024 * 1024, u'x'));
            log(QStringLiteral("after-overlong"));
        }
    }

private:
    static void send(const QJsonObject& message)
    {
        const QByteArray line = drm::encode(message);
        (void)std::fwrite(line.constData(), 1, static_cast<std::size_t>(line.size()), stdout);
        (void)std::fflush(stdout);
    }

    static void log(const QString& text)
    {
        send({{QStringLiteral("type"), QStringLiteral("log")},
              {QStringLiteral("level"), QStringLiteral("debug")},
              {QStringLiteral("message"), text}});
    }

    void state(const QString& value) const
    {
        send({{QStringLiteral("type"), QStringLiteral("state")},
              {QStringLiteral("id"), m_id},
              {QStringLiteral("state"), value}});
    }

    void position() const
    {
        const double position = qEnvironmentVariableIsSet("NOCTARA_MOCK_DRM_POSITION_MS")
                                    ? qgetenv("NOCTARA_MOCK_DRM_POSITION_MS").toDouble()
                                    : static_cast<double>(currentMs());
        const double duration = qEnvironmentVariableIsSet("NOCTARA_MOCK_DRM_DURATION_MS")
                                    ? qgetenv("NOCTARA_MOCK_DRM_DURATION_MS").toDouble()
                                    : static_cast<double>(m_duration);
        send({{QStringLiteral("type"), QStringLiteral("position")},
              {QStringLiteral("id"), m_id},
              {QStringLiteral("ms"), position},
              {QStringLiteral("durationMs"), duration}});
    }

    [[nodiscard]] qint64 currentMs() const
    {
        return std::min<qint64>(m_duration, m_base + (m_playing ? m_clock.elapsed() : 0));
    }

#ifndef _WIN32
    void readInput()
    {
        std::array<char, 4096> chunk{};
        const ssize_t got = ::read(STDIN_FILENO, chunk.data(), chunk.size());
        if (got <= 0) {
            quit();  // Noctara is gone
            return;
        }
        consumeInput(QByteArray(chunk.data(), got));
    }
#endif

    void consumeInput(const QByteArray& chunk)
    {
        m_buffer.append(chunk);
        qsizetype newline = 0;
        while ((newline = m_buffer.indexOf('\n')) >= 0) {
            QByteArray line = m_buffer.left(newline);
            if (line.endsWith('\r')) {
                line.chop(1);
            }
            m_buffer.remove(0, newline + 1);
            if (!m_silent) {
                log(QStringLiteral("got ") + QString::fromUtf8(line));
            }
            if (Result<QJsonObject> message = drm::decode(line, drm::Direction::ToHelper)) {
                handle(*message);
            }
        }
    }

    void handle(const QJsonObject& message)
    {
        const QString type = message.value(u"type").toString();
        if (type == u"hello") {
            send({{QStringLiteral("type"), QStringLiteral("ready")},
                  {QStringLiteral("version"),
                   qEnvironmentVariableIntegerValue("NOCTARA_MOCK_DRM_VERSION").value_or(drm::protocolVersion())},
                  {QStringLiteral("widevine"), qEnvironmentVariable("NOCTARA_MOCK_DRM_WIDEVINE") != u"0"},
                  {QStringLiteral("electron"), QStringLiteral("mock")}});
        } else if (type == u"configure") {
            if (qEnvironmentVariableIntValue("NOCTARA_MOCK_DRM_CONFIGURE_ERROR") == 1) {
                send({{QStringLiteral("type"), QStringLiteral("error")},
                      {QStringLiteral("id"), QString()},
                      {QStringLiteral("code"), QStringLiteral("network")},
                      {QStringLiteral("detail"), QStringLiteral("configure refused")}});
                return;
            }
            send({{QStringLiteral("type"), QStringLiteral("configured")},
                  {QStringLiteral("proxy"), message.value(u"proxy").toObject().value(u"mode").toString()},
                  {QStringLiteral("dns"), message.value(u"dns").toObject().value(u"mode").toString()}});
        } else if (type == u"ping") {
            if (!m_silent) {
                send(
                    {{QStringLiteral("type"), QStringLiteral("pong")}, {QStringLiteral("seq"), message.value(u"seq")}});
            }
        } else if (type == u"shutdown") {
            quit();
        } else if (type == u"load") {
            load(message);
        } else if (type == u"play" && !m_id.isEmpty()) {
            setPlaying(true);
        } else if (type == u"pause" && !m_id.isEmpty()) {
            setPlaying(false);
            state(QStringLiteral("paused"));
        } else if (type == u"seek" && !m_id.isEmpty()) {
            m_base = static_cast<qint64>(message.value(u"ms").toDouble());
            m_clock.restart();
            position();
        } else if (type == u"stop") {
            m_tick.stop();
            m_id.clear();
        }
    }

    void quit()
    {
        const QString exitFile = qEnvironmentVariable("NOCTARA_MOCK_DRM_EXIT_FILE");
        if (exitFile.isEmpty()) {
            QCoreApplication::quit();
            return;
        }
#ifndef _WIN32
        m_stdin.setEnabled(false);
#endif
        if (m_quitting) {
            return;
        }
        m_quitting = true;
        QString profile;
        for (const QString& argument : QCoreApplication::arguments()) {
            if (argument.startsWith(u"--noctara-user-data=")) {
                profile = argument.section(u'=', 1);
            }
        }
        const QString path = profile + u'/' + exitFile;
        QTimer::singleShot(100, this, [path] {
            QFile file(path);
            (void)file.open(QIODevice::WriteOnly);
            file.close();
            QCoreApplication::quit();
        });
    }

    void load(const QJsonObject& message)
    {
        if (qEnvironmentVariableIntValue("NOCTARA_MOCK_DRM_CRASH_ON_LOAD") == 1) {
            std::abort();
        }
        if (const QString marker = qEnvironmentVariable("NOCTARA_MOCK_DRM_CRASH_ONCE"); !marker.isEmpty()) {
            QFile file(marker);
            if (!file.exists()) {
                (void)file.open(QIODevice::WriteOnly);
                file.close();
                std::abort();
            }
        }
        m_id = message.value(u"id").toString();
        m_base = static_cast<qint64>(message.value(u"startMs").toDouble());
        m_playing = false;
        state(QStringLiteral("loading"));
        if (message.value(u"url").toString().contains(u"license-denied")) {
            send({{QStringLiteral("type"), QStringLiteral("error")},
                  {QStringLiteral("id"), m_id},
                  {QStringLiteral("code"), QStringLiteral("drm")},
                  {QStringLiteral("detail"), QStringLiteral("license refused")}});
            return;
        }
        const bool autoplay = message.value(u"autoplay").toBool();
        QTimer::singleShot(30, this, [this, id = m_id, autoplay] {
            if (id != m_id) {
                return;
            }
            position();
            if (autoplay) {
                setPlaying(true);
            } else {
                state(QStringLiteral("paused"));
            }
        });
    }

    void setPlaying(bool playing)
    {
        m_base = currentMs();
        m_clock.restart();
        m_playing = playing;
        if (playing) {
            m_tick.start();
            state(QStringLiteral("playing"));
        } else {
            m_tick.stop();
        }
    }

    void tick()
    {
        position();
        if (currentMs() >= m_duration) {
            m_tick.stop();
            m_playing = false;
            m_base = m_duration;
            state(QStringLiteral("ended"));
        }
    }

#ifdef _WIN32
    std::jthread m_stdinReader;
#else
    QSocketNotifier m_stdin;
#endif
    QByteArray m_buffer;
    QTimer m_tick;
    QElapsedTimer m_clock;
    QString m_id;
    qint64 m_base = 0;
    qint64 m_duration = 3000;
    bool m_playing = false;
    bool m_quitting = false;
    bool m_silent = qEnvironmentVariableIntValue("NOCTARA_MOCK_DRM_SILENT") == 1;  // hung after the handshake
};

}  // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    if (qEnvironmentVariableIntValue("NOCTARA_MOCK_DRM_SLEEP") == 1) {
        ::Sleep(INFINITE);
        return 0;
    }
#endif
    QCoreApplication app(argc, argv);
    MockHelper helper;
    const int code = QCoreApplication::exec();
#ifdef _WIN32
    // The stdin reader thread may still be blocked inside _read(0) if shutdown arrived over stdin before EOF.
    ::ExitProcess(static_cast<UINT>(code));
#else
    return code;
#endif
}
