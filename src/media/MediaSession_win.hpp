#pragma once

#include <QObject>
#include <QString>

#include <memory>

namespace noctara::media {

class CoverFiles;
class PlaybackController;

// Publishes playback metadata and handles hardware media keys / Windows 10 & 11 media flyout commands
// via System Media Transport Controls (ISystemMediaTransportControls WinRT/COM interop).
class WinMediaSession : public QObject {
    Q_OBJECT

public:
    WinMediaSession(PlaybackController& player, CoverFiles* covers, QObject* parent = nullptr);
    ~WinMediaSession() override;
    WinMediaSession(const WinMediaSession&) = delete;
    WinMediaSession& operator=(const WinMediaSession&) = delete;
    WinMediaSession(WinMediaSession&&) = delete;
    WinMediaSession& operator=(WinMediaSession&&) = delete;

    void setEnabled(bool enabled);

private:
    void syncAll();
    void syncPlaybackState();
    void syncTrack();
    void syncNowPlaying();

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    PlaybackController& m_player;
    CoverFiles* m_covers;
    bool m_enabled = false;
    QString m_artFile;
    QString m_artFor;
};

}  // namespace noctara::media
