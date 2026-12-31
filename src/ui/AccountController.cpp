#include "ui/AccountController.hpp"

#include "api/ApiClient.hpp"
#include "api/Endpoints.hpp"
#include "api/Session.hpp"
#include "api/Types.hpp"

#include "auth/SecretStore.hpp"
#include "auth/Token.hpp"
#include "core/Log.hpp"
#include "i18n/ErrorMessages.hpp"

#include <QVariantMap>

#include <algorithm>

namespace noctara::ui {

namespace {

using namespace std::chrono_literals;

// Stable key in the secret store; the user sees `label` in their keyring manager.
constexpr auto kTokenKey = "soundcloud.oauth_token";

// A background check that failed for a non-auth reason (offline, timeout, 5xx) is repeated, backing off.
constexpr std::chrono::milliseconds kFirstRetry = 30s;
constexpr std::chrono::milliseconds kMaxRetry = 10min;

}  // namespace

AccountController::AccountController(api::IApiClient& client, api::Session& session, auth::ISecretStore& secrets,
                                     auth::IBrowserCookieSource* browsers, QObject* parent)
    : QObject(parent)
    , m_client(client)
    , m_session(session)
    , m_secrets(secrets)
    , m_browsers(browsers)
    , m_retryDelay(kFirstRetry)
{
    // A 401 on any request (not just /me) means the stored token stopped working: fall back to Expired so the
    // page asks the user to sign in again. Candidate tokens never cause this (see api::ApiRequest).
    connect(&m_session, &api::Session::rejected, this, &AccountController::onRejected);
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, &AccountController::checkSession);
    m_secrets.onLockStateChanged(this, [this](bool locked) {
        Q_EMIT changed();
        if (!locked && !m_loadingStored && m_state == SignedOut && m_session.token().isEmpty()) {
            loadStored();
        }
    });
    loadStored();
}

bool AccountController::persistent() const
{
    return m_secrets.persistent();
}

bool AccountController::keyringAvailable() const
{
    return m_secrets.keyringBacked();
}

bool AccountController::keyringLocked() const
{
    return m_secrets.keyringLocked();
}

bool AccountController::webSignInActive() const noexcept
{
    return m_webSignIn != nullptr && m_webSignIn->active();
}

bool AccountController::webSignInPreparing() const noexcept
{
    return m_webSignIn != nullptr && m_webSignIn->preparing();
}

QString AccountController::webSignInStatus() const
{
    return m_webSignIn != nullptr ? m_webSignIn->statusText() : QString();
}

QString AccountController::cookieConsentPlatform() const
{
#ifdef Q_OS_WIN
    return QStringLiteral("windows");
#elif defined(Q_OS_MACOS)
    return QStringLiteral("macos");
#else
    return QStringLiteral("linux");
#endif
}

void AccountController::setBrowserSignIn(auth::IBrowserSignIn* signIn)
{
    if (m_webSignIn == signIn) {
        return;
    }
    if (m_webSignIn != nullptr) {
        m_webSignIn->disconnect(this);
    }
    m_webSignIn = signIn;
    if (m_webSignIn != nullptr) {
        connect(m_webSignIn, &auth::IBrowserSignIn::stateChanged, this, &AccountController::webSignInChanged);
        connect(m_webSignIn, &auth::IBrowserSignIn::tokenReceived, this,
                [this](const QByteArray& token) { verifyCandidate(token); });
        connect(m_webSignIn, &auth::IBrowserSignIn::failed, this, [this](const Error& error) {
            qCWarning(lcAuth) << "interactive sign-in window failed:" << QString::fromStdString(error.describe());
            Q_EMIT notice(QStringLiteral("error"), i18n::errorMessage(error.code));
        });
        connect(m_webSignIn, &auth::IBrowserSignIn::cancelled, this, &AccountController::webSignInChanged);
    }
    Q_EMIT webSignInChanged();
}

void AccountController::setWaitForProxyCredentials(bool wait)
{
    m_waitForProxyCredentials = wait;
}

void AccountController::setProxyCredentialsReady()
{
    m_waitForProxyCredentials = false;
    if (m_pendingSessionCheck) {
        m_pendingSessionCheck = false;
        if (m_state == SignedIn && !m_session.token().isEmpty()) {
            checkSession();
        }
    }
}

void AccountController::startWebSignIn()
{
    if (m_webSignIn == nullptr || m_busy || m_browserBusy || m_webSignIn->active()) {
        return;
    }
    m_webSignIn->start();
}

void AccountController::cancelWebSignIn()
{
    if (m_webSignIn != nullptr && m_webSignIn->active()) {
        m_webSignIn->cancel();
    }
}

void AccountController::unlockKeyring()
{
    if (!m_secrets.keyringLocked()) {
        return;
    }
    // The desktop shows its own password prompt; on success the saved token becomes readable and loadStored() picks
    // it up. A failure leaves the account signed out and says so through the same notice as a refused secret.
    m_secrets.unlock(this, [this](const bool unlocked) {
        Q_EMIT changed();
        if (!unlocked) {
            Q_EMIT notice(QStringLiteral("warning"),
                          tr("The desktop keyring is still locked, so the saved session cannot be read."));
            return;
        }
        loadStored();
    });
}

QVariantList AccountController::browserProfiles() const
{
    QVariantList result;
    result.reserve(m_profiles.size());
    for (const auto& profile : m_profiles) {
        // Flatpak and Snap are product names and stay untranslated; they tell apart installs of one browser.
        QString browser = profile.browserName;
        if (profile.install == auth::BrowserInstall::Flatpak) {
            browser = tr("%1 (Flatpak)", "browser installed as a Flatpak").arg(browser);
        } else if (profile.install == auth::BrowserInstall::Snap) {
            browser = tr("%1 (Snap)", "browser installed as a Snap").arg(browser);
        }
        const QString label = profile.profileName.isEmpty()
                                  ? browser
                                  : tr("%1 — %2", "browser, then the profile name").arg(browser, profile.profileName);
        result.append(QVariantMap{{QStringLiteral("id"), profile.id},
                                  {QStringLiteral("browser"), browser},
                                  {QStringLiteral("profile"), profile.profileName},
                                  {QStringLiteral("label"), label},
                                  {QStringLiteral("encrypted"), profile.family == auth::BrowserFamily::Chromium}});
    }
    return result;
}

void AccountController::discoverBrowsers()
{
    if (m_browsers == nullptr || m_browserBusy) {
        return;
    }
    setBrowserBusy(true);
    m_browsers->discover(this, [this](Result<QVector<auth::BrowserProfile>> result) {
        setBrowserBusy(false);
        if (!result) {
            Q_EMIT notice(QStringLiteral("error"), tr("Could not inspect the installed browser profiles."));
            return;
        }
        m_profiles = std::move(*result);
        Q_EMIT browserProfilesChanged();
        if (m_profiles.isEmpty()) {
            Q_EMIT notice(QStringLiteral("info"),
                          tr("No supported browser profiles were found. You can still paste your OAuth token."));
        }
    });
}

void AccountController::importBrowserToken(const QString& profileId)
{
    if (m_browsers == nullptr || m_browserBusy) {
        return;
    }
    const auto profile =
        std::ranges::find_if(m_profiles, [&](const auth::BrowserProfile& entry) { return entry.id == profileId; });
    if (profile == m_profiles.cend()) {
        Q_EMIT notice(QStringLiteral("error"), tr("The selected browser profile is no longer available. Scan again."));
        return;
    }
    const QString profileLabel =
        profile->profileName.isEmpty()
            ? profile->browserName
            : tr("%1 — %2", "browser, then the profile name").arg(profile->browserName, profile->profileName);
    setBrowserBusy(true);
    m_browsers->importToken(*profile, this, [this, profileLabel](Result<QByteArray> result) {
        setBrowserBusy(false);
        if (!result) {
            qCWarning(lcAuth) << "browser cookie import failed:" << QString::fromStdString(result.error().describe());
            QString message;
            switch (result.error().code) {
            case ErrorCode::NotFound:
                message = tr("No SoundCloud session was found in this browser profile. Sign in to SoundCloud in "
                             "that browser first, or paste your OAuth token.");
                break;
            case ErrorCode::BrowserAppBoundEncrypted: Q_EMIT browserAppBoundBlocked(profileLabel); return;
            case ErrorCode::BrowserFileLocked:
                message = tr("This browser's cookie database is locked while it is running. Close the browser "
                             "completely (including background processes in the tray) and try again, or sign in "
                             "with a SoundCloud window.");
                break;
            case ErrorCode::PermissionDenied:
                if (cookieConsentPlatform() == u"windows") {
                    message = tr("Noctara could not decrypt this browser's cookies with Windows DPAPI. Try signing in "
                                 "with a SoundCloud window, or paste your OAuth token.");
                } else if (cookieConsentPlatform() == u"macos") {
                    message = tr("Noctara could not unlock this browser's cookies. Allow Keychain access and try "
                                 "again, or paste your OAuth token.");
                } else {
                    message = tr("Noctara could not unlock this browser's cookies. Unlock your desktop keyring and "
                                 "try again, or paste your OAuth token.");
                }
                break;
            case ErrorCode::BrowserDataBlocked:
#ifdef Q_OS_MACOS
                Q_EMIT browserDataBlocked();
                return;
#else
                message = tr("The system did not allow Noctara to read this browser's cookies. Check the "
                             "browser profile's file permissions, or paste your OAuth token.");
                break;
#endif
            case ErrorCode::Unsupported:
                message = tr("This browser's cookie encryption is not supported yet. Paste your OAuth token "
                             "instead.");
                break;
            default:
                message = tr("Could not read the selected browser profile. You can still paste your OAuth token.");
                break;
            }
            Q_EMIT notice(QStringLiteral("error"), message);
            return;
        }
        verifyCandidate(*result);
    });
}

void AccountController::loadStored()
{
    m_loadingStored = true;
    const int generation = m_generation;
    // A startup read may unlock the keyring for us: on GNOME the collection starts locked, and asking the desktop
    // once here means the saved session comes back without the user having to click anything.
    m_secrets.readAtStartup(QString::fromLatin1(kTokenKey), this,
                            [this, generation](Result<std::optional<QByteArray>> stored, bool unlockRefused) {
                                m_loadingStored = false;
                                Q_EMIT changed();  // the store knows its protection level after its first answer
                                if (generation != m_generation) {
                                    return;  // the user signed in or out while the keyring was still answering
                                }
                                if (unlockRefused) {
                                    qCInfo(lcAuth)
                                        << "the desktop keyring is locked and the unlock prompt was dismissed";
                                    return;
                                }
                                if (!stored || !*stored || !auth::isPlausibleToken(**stored)) {
                                    return;  // nothing usable saved: stay signed out
                                }
                                // A saved token is presumed good until SoundCloud says otherwise, so the app is usable
                                // at once; the account details (and any expiry) follow from the background check.
                                m_session.setToken(**stored);
                                setState(SignedIn);
                                Q_EMIT changed();
                                if (m_waitForProxyCredentials) {
                                    m_pendingSessionCheck = true;
                                } else {
                                    checkSession();
                                }
                            });
}

void AccountController::signInWithToken(const QString& token)
{
    const QByteArray trimmed = token.trimmed().toUtf8();
    if (trimmed.isEmpty()) {
        Q_EMIT notice(QStringLiteral("error"), tr("Paste your SoundCloud OAuth token to sign in."));
        return;
    }
    if (!auth::isPlausibleToken(trimmed)) {
        Q_EMIT notice(QStringLiteral("error"),
                      tr("That does not look like an OAuth token. Copy only the oauth_token value, without spaces."));
        return;
    }
    verifyCandidate(trimmed);
}

void AccountController::verifyCandidate(const QByteArray& token)
{
    m_verify.cancel();
    m_check.cancel();
    m_retry.stop();
    const int generation = ++m_generation;
    if (m_state != Verifying) {
        m_beforeVerify = m_state;  // a check that supersedes another one keeps the original state to return to
    }
    setBusy(true);
    setState(Verifying);
    // The session keeps its current token (if any) until the candidate has been accepted.
    m_verify = api::fetch(m_client, api::endpoints::verifyToken(token), this,
                          [this, generation, token](Result<api::User> result) {
                              if (generation != m_generation) {
                                  return;  // a newer sign-in, a sign-out or an expiry superseded this check
                              }
                              setBusy(false);
                              if (result) {
                                  if (m_webSignIn != nullptr && m_webSignIn->active()) {
                                      m_webSignIn->cancel();
                                  }
                                  m_session.setToken(token);
                                  applyUser(*result);
                                  setState(SignedIn);
                                  saveToken(token);
                                  return;
                              }
                              setState(m_beforeVerify);  // an expired session stays visibly expired
                              if (m_state == SignedIn && m_userId == 0) {
                                  checkSession();  // resume the saved session's check that this one cancelled
                              }
                              const ErrorCode code = result.error().code;
                              Q_EMIT notice(QStringLiteral("error"),
                                            code == ErrorCode::Unauthorized || code == ErrorCode::Forbidden
                                                ? tr("That token was not accepted. Copy the whole oauth_token value "
                                                     "and try again.")
                                                : i18n::errorMessage(code));
                          });
}

void AccountController::saveToken(const QByteArray& token)
{
    const int generation = m_generation;
    m_secrets.write(QString::fromLatin1(kTokenKey), tr("Noctara SoundCloud session"), token, this,
                    [this, generation](const Result<void>& written) {
                        Q_EMIT changed();  // the protection level may have changed with this write
                        if (generation != m_generation) {
                            return;  // signed out meanwhile: no "saved" message
                        }
                        if (!written || !m_secrets.persistent()) {
                            Q_EMIT notice(QStringLiteral("warning"),
                                          tr("Signed in, but no persistent secret store is available, so you will "
                                             "need to sign in again after Noctara quits."));
                        } else if (m_secrets.keyringBacked()) {
                            Q_EMIT notice(QStringLiteral("success"),
                                          tr("Signed in. Your session is saved in the keyring."));
                        } else {
                            Q_EMIT notice(QStringLiteral("warning"),
                                          tr("Signed in. Your session is saved in Noctara's encrypted local store "
                                             "because no desktop keyring is available."));
                        }
                    });
}

void AccountController::checkSession()
{
    const QByteArray token = m_session.token();
    if (token.isEmpty() || m_state == Verifying) {
        return;
    }
    m_check.cancel();
    m_retry.stop();
    const int generation = m_generation;
    m_check = api::fetch(m_client, api::endpoints::me(), this, [this, generation, token](Result<api::User> result) {
        if (generation != m_generation || m_session.token() != token) {
            return;
        }
        if (result) {
            m_retryDelay = kFirstRetry;
            applyUser(*result);
            Q_EMIT changed();
            return;
        }
        if (result.error().code == ErrorCode::Unauthorized) {
            expire();
            return;
        }
        // Offline, timeout, a server error …: the saved token stays; ask again later.
        m_retry.start(m_retryDelay);
        m_retryDelay = std::min(m_retryDelay * 2, kMaxRetry);
    });
}

void AccountController::endSession(State state)
{
    ++m_generation;
    m_pendingSessionCheck = false;
    if (m_webSignIn != nullptr && m_webSignIn->active()) {
        m_webSignIn->cancel();
    }
    m_verify.cancel();
    m_check.cancel();
    m_retry.stop();
    setBusy(false);
    clearAccount();
    m_session.clear();
    m_secrets.remove(QString::fromLatin1(kTokenKey), this, [this](const Result<void>&) { Q_EMIT changed(); });
    setState(state);
}

void AccountController::expire()
{
    if (m_session.token().isEmpty()) {
        return;
    }
    endSession(Expired);
    Q_EMIT notice(QStringLiteral("warning"), tr("Your SoundCloud session has expired. Please sign in again."),
                  tr("Sign in"), QStringLiteral("open-accounts"));
}

void AccountController::signOut()
{
    endSession(SignedOut);
    Q_EMIT notice(QStringLiteral("info"), tr("Signed out of SoundCloud."));
}

void AccountController::onRejected(const QByteArray& digest)
{
    if (digest != api::Session::digest(m_session.token())) {
        return;  // the rejected token was replaced before this queued report arrived
    }
    expire();  // a no-op once signed out or already expired
}

QString AccountController::subscriptionLabel() const
{
    if (m_subscriptionTier == u"go_plus") {
        return QStringLiteral("SoundCloud Go+");
    }
    if (m_subscriptionTier == u"go") {
        return QStringLiteral("SoundCloud Go");
    }
    if (!m_plan.isEmpty() && m_plan.compare(u"Free", Qt::CaseInsensitive) != 0) {
        return m_plan;
    }
    return tr("Free");
}

void AccountController::applyUser(const api::User& user)
{
    m_username = user.username;
    m_userId = user.id;
    m_displayName = user.fullName.isEmpty() ? user.username : user.fullName;
    m_permalink = user.permalink;
    m_permalinkUrl = user.permalinkUrl;
    m_avatarUrl = QUrl(user.avatarUrl);
    m_plan = user.plan;
    m_subscriptionTier = user.subscriptionTier;
}

void AccountController::clearAccount()
{
    m_username.clear();
    m_userId = 0;
    m_displayName.clear();
    m_permalink.clear();
    m_permalinkUrl.clear();
    m_avatarUrl.clear();
    m_plan.clear();
    m_subscriptionTier.clear();
}

void AccountController::setState(State state)
{
    if (m_state != state) {
        m_state = state;
        Q_EMIT changed();
    }
}

void AccountController::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        Q_EMIT busyChanged();
    }
}

void AccountController::setBrowserBusy(bool busy)
{
    if (m_browserBusy != busy) {
        m_browserBusy = busy;
        Q_EMIT browserBusyChanged();
    }
}

}  // namespace noctara::ui
