#pragma once

#include <QObject>
#include <QString>

#include <memory>

namespace noctara::media {

class CoverFiles;
class PlaybackController;

// Publishes playback metadata and handles media keys / Control Center / AirPods commands on macOS
// via MPNowPlayingInfoCenter and MPRemoteCommandCenter (MediaPlayer.framework).
class MacMediaSession : public QObject {
    Q_OBJECT

public:
    MacMediaSession(PlaybackController& player, CoverFiles* covers, QObject* parent = nullptr);
    ~MacMediaSession() override;
    MacMediaSession(const MacMediaSession&) = delete;
    MacMediaSession& operator=(const MacMediaSession&) = delete;
    MacMediaSession(MacMediaSession&&) = delete;
    MacMediaSession& operator=(MacMediaSession&&) = delete;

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
