#pragma once

#include "auth/BrowserSignIn.hpp"
#include "drm/DrmHost.hpp"
#include "drm/HelperNetwork.hpp"

#include <QByteArray>
#include <QProcess>
#include <QString>
#include <QTemporaryDir>
#include <QUrl>

#include <memory>
#include <optional>

namespace noctara::drm {
class DrmService;
}

namespace noctara::ui {

// Launches a short-lived, isolated Electron sign-in window (`electron/signin.js`) using the same castlabs Electron
// runtime managed by DrmService. Runs in a separate process with an ephemeral in-memory session and its own
// temporary userData directory (deleted immediately on exit) so it never touches DRM playback state or leaves
// cookies/passwords on disk.
class ElectronSignIn final : public auth::IBrowserSignIn {
    Q_OBJECT

public:
    explicit ElectronSignIn(drm::DrmService& drm, QObject* parent = nullptr);
    // Standalone test constructor: runs a specific helper command against a local loopback URL without DrmService.
    ElectronSignIn(drm::HelperCommand command, drm::HelperNetwork network, QUrl signinUrl, QString targetHost,
                   bool headless = false, QObject* parent = nullptr);
    ~ElectronSignIn() override;

    [[nodiscard]] bool active() const noexcept override { return m_waitingForInstall || m_process != nullptr; }
    [[nodiscard]] bool preparing() const noexcept override { return m_waitingForInstall; }
    [[nodiscard]] QString statusText() const override;

    void start() override;
    void cancel() override;

private:
    void launch(const drm::HelperCommand& cmd, const drm::HelperNetwork& network);
    void onStdout();
    void handleLine(const QByteArray& line);
    void finishProcess(bool killImmediately);

    drm::DrmService* m_drm = nullptr;
    std::optional<drm::HelperCommand> m_overrideCommand;
    std::optional<drm::HelperNetwork> m_overrideNetwork;
    QUrl m_overrideUrl;
    QString m_overrideHost;
    bool m_headless = false;

    bool m_waitingForInstall = false;
    bool m_outcomeSent = false;
    QProcess* m_process = nullptr;
    QByteArray m_stdoutBuffer;
    std::shared_ptr<QTemporaryDir> m_tempDir;
};

}  // namespace noctara::ui
