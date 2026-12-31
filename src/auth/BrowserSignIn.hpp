#pragma once

#include "core/Error.hpp"

#include <QByteArray>
#include <QObject>
#include <QString>

namespace noctara::auth {

// Interactive browser sign-in window (an isolated ephemeral Electron process opening soundcloud.com/signin
// through Noctara's configured proxy, reading only the SoundCloud oauth_token cookie and discarding its in-memory
// session immediately). GUI thread.
class IBrowserSignIn : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;
    ~IBrowserSignIn() override = default;
    IBrowserSignIn(const IBrowserSignIn&) = delete;
    IBrowserSignIn& operator=(const IBrowserSignIn&) = delete;
    IBrowserSignIn(IBrowserSignIn&&) = delete;
    IBrowserSignIn& operator=(IBrowserSignIn&&) = delete;

    // True while either installing the Electron runtime or waiting for the user in the sign-in window.
    [[nodiscard]] virtual bool active() const noexcept = 0;
    // True specifically while downloading/unpacking Electron before the sign-in window can open.
    [[nodiscard]] virtual bool preparing() const noexcept = 0;
    // Short translated status line while preparing/running (e.g. download progress); empty when idle.
    [[nodiscard]] virtual QString statusText() const = 0;

    virtual void start() = 0;
    virtual void cancel() = 0;

Q_SIGNALS:
    void stateChanged();
    void tokenReceived(QByteArray token);
    void failed(noctara::Error error);
    void cancelled();
};

}  // namespace noctara::auth
