#include "ui/ElectronSignIn.hpp"

#include "auth/SecureBytes.hpp"
#include "auth/Token.hpp"
#include "core/FileIo.hpp"
#include "core/Log.hpp"
#include "drm/DrmService.hpp"
#include "drm/HelperFiles.hpp"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QTimer>

#ifdef __linux__
#include <csignal>
#include <sys/prctl.h>
#endif
#ifndef NOCTARA_OS_WINDOWS
#include <unistd.h>
#endif

namespace noctara::ui {

namespace {

constexpr qsizetype kMaxStdoutBuffer = qsizetype{256} * 1024;

ErrorCode mapLoadError(const QString& code) noexcept
{
    if (code == u"proxy_connect") {
        return ErrorCode::ProxyConnectFailed;
    }
    if (code == u"proxy_auth") {
        return ErrorCode::ProxyAuthRequired;
    }
    if (code == u"dns") {
        return ErrorCode::DnsResolutionFailed;
    }
    if (code == u"offline") {
        return ErrorCode::Offline;
    }
    if (code == u"refused") {
        return ErrorCode::ConnectionRefused;
    }
    if (code == u"timeout") {
        return ErrorCode::Timeout;
    }
    return ErrorCode::ConnectionFailed;
}

}  // namespace

ElectronSignIn::ElectronSignIn(drm::DrmService& drm, QObject* parent)
    : auth::IBrowserSignIn(parent)
    , m_drm(&drm)
{
    connect(&m_drm->installer(), &drm::HelperInstaller::progressChanged, this, [this] {
        if (m_waitingForInstall) {
            Q_EMIT stateChanged();
        }
    });
    connect(&m_drm->installer(), &drm::HelperInstaller::finished, this, [this](bool ok) {
        if (!m_waitingForInstall) {
            return;
        }
        m_waitingForInstall = false;
        if (!ok) {
            const Error err = m_drm->installer().error();
            Q_EMIT stateChanged();
            Q_EMIT failed(err.code == ErrorCode::Unknown
                              ? Error{ErrorCode::ProtectedPlayerFailed, "sign-in runtime install failed"}
                              : err);
            return;
        }
        const std::optional<drm::HelperCommand> cmd = m_drm->helperCommand();
        if (!cmd) {
            Q_EMIT stateChanged();
            Q_EMIT failed(Error{ErrorCode::ProtectedPlayerMissing, "sign-in runtime missing after install"});
            return;
        }
        launch(*cmd, m_drm->signInNetworkPlan());
    });
}

ElectronSignIn::ElectronSignIn(drm::HelperCommand command, drm::HelperNetwork network, QUrl signinUrl,
                               QString targetHost, bool headless, QObject* parent)
    : auth::IBrowserSignIn(parent)
    , m_overrideCommand(std::move(command))
    , m_overrideNetwork(std::move(network))
    , m_overrideUrl(std::move(signinUrl))
    , m_overrideHost(std::move(targetHost))
    , m_headless(headless)
{
}

ElectronSignIn::~ElectronSignIn()
{
    finishProcess(/*killImmediately=*/true);
    for (QProcess* leftover : findChildren<QProcess*>()) {
        if (leftover->state() != QProcess::NotRunning) {
            leftover->closeWriteChannel();
            leftover->kill();
            leftover->waitForFinished(1000);
        }
    }
}

QString ElectronSignIn::statusText() const
{
    if (m_waitingForInstall && m_drm != nullptr) {
        constexpr double kMegabyte = 1024.0 * 1024.0;
        const auto phase = m_drm->installer().phase();
        if (phase == drm::HelperInstaller::Phase::Downloading) {
            const auto total = static_cast<double>(m_drm->installer().total());
            const auto received = static_cast<double>(m_drm->installer().received());
            //: %1 = percent done, %2 = total size in MB
            return tr("Setting up sign-in window: downloading, %1 % of %2 MB…")
                .arg(total > 0 ? qRound(received * 100.0 / total) : 0)
                .arg(qRound(total / kMegabyte));
        }
        if (phase == drm::HelperInstaller::Phase::Unpacking) {
            return tr("Setting up sign-in window: unpacking…");
        }
        return tr("Setting up sign-in window…");
    }
    if (m_process != nullptr) {
        return tr("Complete sign-in in the SoundCloud window. Close it or click Cancel to abort.");
    }
    return {};
}

void ElectronSignIn::start()
{
    if (active()) {
        return;
    }
    m_outcomeSent = false;

    if (m_overrideCommand && m_overrideNetwork) {
        launch(*m_overrideCommand, *m_overrideNetwork);
        return;
    }
    if (m_drm == nullptr) {
        Q_EMIT failed(Error{ErrorCode::ProtectedPlayerMissing, "sign-in runtime unavailable"});
        return;
    }

    const drm::HelperNetwork network = m_drm->signInNetworkPlan();
    if (network.blocked) {
        Q_EMIT failed(*network.blocked);
        return;
    }

    if (const std::optional<drm::HelperCommand> cmd = m_drm->helperCommand()) {
        launch(*cmd, network);
        return;
    }

    // Install the shared Electron runtime on demand (works even if protected playback is turned off).
    m_waitingForInstall = true;
    Q_EMIT stateChanged();
    if (!m_drm->isInstalling()) {
        m_drm->install(/*force=*/false, /*direct=*/false);
    }
}

void ElectronSignIn::cancel()
{
    if (!active()) {
        return;
    }
    const bool wasWaiting = m_waitingForInstall;
    m_waitingForInstall = false;
    m_outcomeSent = true;
    finishProcess(/*killImmediately=*/false);
    Q_EMIT stateChanged();
    if (wasWaiting || m_process == nullptr) {
        Q_EMIT cancelled();
    }
}

void ElectronSignIn::launch(const drm::HelperCommand& cmd, const drm::HelperNetwork& network)
{
    if (network.blocked) {
        Q_EMIT stateChanged();
        Q_EMIT failed(*network.blocked);
        return;
    }

    auto tempDir = std::make_shared<QTemporaryDir>();
    if (!tempDir->isValid()) {
        Q_EMIT stateChanged();
        Q_EMIT failed(Error{ErrorCode::IoError, "could not create temporary sign-in directory"});
        return;
    }

    // Prefer signin.js from the installed helper app folder; if an older/custom Electron folder lacks it, materialize
    // the embedded signin.js into our private temporary folder.
    QString scriptPath;
    if (!cmd.arguments.isEmpty()) {
        const QString installed = cmd.arguments.constFirst() + QStringLiteral("/signin.js");
        if (QFileInfo::exists(installed)) {
            scriptPath = installed;
        }
    }
    if (scriptPath.isEmpty()) {
        scriptPath = tempDir->filePath(QStringLiteral("signin.js"));
        if (auto written = writeFileAtomic(scriptPath, drm::helperSignInScript(), 0600, Durability::Atomic); !written) {
            Q_EMIT stateChanged();
            Q_EMIT failed(written.error());
            return;
        }
    }

    const QString profileDir = tempDir->filePath(QStringLiteral("profile"));
    QStringList args;
    args << scriptPath << QStringLiteral("--noctara-user-data=") + profileDir
         << QStringLiteral("--noctara-signin-title=") + tr("Sign in to SoundCloud — Noctara");
#ifdef NOCTARA_OS_LINUX
    if (m_headless) {
        args << QStringLiteral("--ozone-platform=headless") << QStringLiteral("--noctara-signin-headless")
             << QStringLiteral("--disable-gpu");
    } else {
        args << QStringLiteral("--ozone-platform-hint=auto");
    }
#else
    if (m_headless) {
        args << QStringLiteral("--noctara-signin-headless") << QStringLiteral("--disable-gpu");
    }
#endif
    if (m_overrideUrl.isValid()) {
        args << QStringLiteral("--noctara-signin-url=") + m_overrideUrl.toString(QUrl::FullyEncoded);
    }
    if (!m_overrideHost.isEmpty()) {
        args << QStringLiteral("--noctara-signin-host=") + m_overrideHost;
    }
    args.append(network.switches);

    m_tempDir = std::move(tempDir);
    m_stdoutBuffer.clear();
    m_outcomeSent = false;

    auto* proc = new QProcess(this);  // NOLINT(cppcoreguidelines-owning-memory): owned by QObject parent
    m_process = proc;
    proc->setProgram(cmd.program);
    proc->setArguments(args);
    proc->setProcessChannelMode(QProcess::SeparateChannels);
#ifndef NOCTARA_OS_WINDOWS
    proc->setChildProcessModifier([] {
        ::setpgid(0, 0);
#ifdef __linux__
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
    });
#endif

    // Send the network/proxy configuration (including any proxy credentials) only over private stdin, never argv.
    const QByteArray configureLine = QJsonDocument(network.configure).toJson(QJsonDocument::Compact) + '\n';
    connect(proc, &QProcess::started, this, [this, proc, configureLine] {
        if (proc != m_process) {
            return;
        }
        proc->write(configureLine);
    });
    connect(proc, &QProcess::readyReadStandardOutput, this, &ElectronSignIn::onStdout);
    connect(proc, &QProcess::readyReadStandardError, this, [proc] {
        // Keep stderr drained so the child never blocks on a full pipe; never log raw content above debug.
        const QByteArray err = proc->readAllStandardError().trimmed();
        if (!err.isEmpty()) {
            qCDebug(lcAuth).noquote() << "sign-in window stderr:" << QString::fromUtf8(err.left(512));
        }
    });
    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError error) {
        if (proc != m_process || m_outcomeSent) {
            return;
        }
        if (error == QProcess::FailedToStart || error == QProcess::Crashed) {
            m_outcomeSent = true;
            const QString detail = proc->errorString();
            finishProcess(/*killImmediately=*/true);
            Q_EMIT stateChanged();
            Q_EMIT failed(Error{ErrorCode::ProtectedPlayerFailed, "sign-in window: " + detail.toStdString()});
        }
    });
    connect(proc, &QProcess::finished, this, [this, proc](int exitCode, QProcess::ExitStatus exitStatus) {
        if (proc != m_process) {
            return;
        }
        onStdout();  // drain any final line before closing
        const bool alreadyReported = m_outcomeSent;
        m_outcomeSent = true;
        finishProcess(/*killImmediately=*/true);
        Q_EMIT stateChanged();
        if (alreadyReported) {
            return;
        }
        if (exitStatus == QProcess::NormalExit && exitCode == 0) {
            Q_EMIT cancelled();
        } else {
            Q_EMIT failed(Error{ErrorCode::ProtectedPlayerFailed,
                                "sign-in window exited unexpectedly (code " + std::to_string(exitCode) + ")"});
        }
    });

    qCInfo(lcAuth) << "opening interactive SoundCloud sign-in window";
    Q_EMIT stateChanged();
    proc->start(QIODevice::ReadWrite);
}

void ElectronSignIn::onStdout()
{
    if (m_process == nullptr) {
        return;
    }
    m_stdoutBuffer.append(m_process->readAllStandardOutput());
    if (m_stdoutBuffer.size() > kMaxStdoutBuffer) {
        auth::wipe(m_stdoutBuffer);
        return;
    }
    qsizetype newline = -1;
    while ((newline = m_stdoutBuffer.indexOf('\n')) >= 0) {
        QByteArray line = m_stdoutBuffer.left(newline).trimmed();
        m_stdoutBuffer.remove(0, newline + 1);
        if (!line.isEmpty()) {
            handleLine(line);
        }
        auth::wipe(line);
        if (m_outcomeSent) {
            auth::wipe(m_stdoutBuffer);
            return;
        }
    }
}

void ElectronSignIn::handleLine(const QByteArray& line)
{
    const QJsonDocument doc = QJsonDocument::fromJson(line);
    if (!doc.isObject()) {
        return;
    }
    const QJsonObject obj = doc.object();
    const QString type = obj.value(u"type").toString();
    if (type == u"ready") {
        qCDebug(lcAuth) << "interactive sign-in window ready";
        return;
    }
    if (type == u"token") {
        QByteArray token = obj.value(u"value").toString().toUtf8();
        if (!auth::isPlausibleToken(token)) {
            auth::wipe(token);
            return;
        }
        m_outcomeSent = true;
        finishProcess(/*killImmediately=*/false);
        Q_EMIT stateChanged();
        Q_EMIT tokenReceived(std::move(token));
        return;
    }
    if (type == u"cancelled") {
        m_outcomeSent = true;
        finishProcess(/*killImmediately=*/false);
        Q_EMIT stateChanged();
        Q_EMIT cancelled();
        return;
    }
    if (type == u"error") {
        m_outcomeSent = true;
        const QString code = obj.value(u"code").toString();
        const QString detail = obj.value(u"detail").toString();
        finishProcess(/*killImmediately=*/false);
        Q_EMIT stateChanged();
        Q_EMIT failed(Error{mapLoadError(code), "sign-in window: " + detail.toStdString()});
    }
}

void ElectronSignIn::finishProcess(bool killImmediately)
{
    const std::shared_ptr<QTemporaryDir> tempDir = std::move(m_tempDir);
    if (m_process != nullptr) {
        QProcess* proc = std::exchange(m_process, nullptr);
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            if (killImmediately) {
                proc->closeWriteChannel();
                proc->kill();
                proc->waitForFinished(1000);
                proc->deleteLater();
            } else {
                // Ask Electron to exit gracefully without blocking the GUI thread; hold `tempDir` until it exits,
                // with a short fallback kill timer in case Chromium hangs during teardown.
                proc->write("{\"type\":\"shutdown\"}\n");
                proc->closeWriteChannel();
                connect(proc, &QProcess::finished, proc, [proc, tempDir] { proc->deleteLater(); });
                QTimer::singleShot(3000, proc, [guard = QPointer(proc)] {
                    if (guard != nullptr && guard->state() != QProcess::NotRunning) {
                        guard->kill();
                    }
                });
                auth::wipe(m_stdoutBuffer);
                return;
            }
        } else {
            proc->deleteLater();
        }
    }
    auth::wipe(m_stdoutBuffer);
}

}  // namespace noctara::ui
