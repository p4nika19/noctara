#include "media/MediaSession_macos.hpp"

#include "media/CoverFiles.hpp"
#include "media/PlaybackController.hpp"

#include <QPointer>

#include <AppKit/AppKit.h>
#include <Foundation/Foundation.h>
#include <MediaPlayer/MediaPlayer.h>
#include <algorithm>
#include <cmath>

namespace noctara::media {

struct MacMediaSession::Impl {
    id playTarget = nullptr;
    id pauseTarget = nullptr;
    id toggleTarget = nullptr;
    id nextTarget = nullptr;
    id prevTarget = nullptr;
    id seekTarget = nullptr;
    bool commandsRegistered = false;
    QString cachedArtPath;
    MPMediaItemArtwork* cachedArtwork = nullptr;
};

MacMediaSession::MacMediaSession(PlaybackController& player, CoverFiles* covers, QObject* parent)
    : QObject(parent)
    , m_impl(std::make_unique<Impl>())
    , m_player(player)
    , m_covers(covers)
{
    connect(&m_player, &PlaybackController::trackChanged, this, &MacMediaSession::syncTrack);
    connect(&m_player, &PlaybackController::durationChanged, this, &MacMediaSession::syncNowPlaying);
    connect(&m_player, &PlaybackController::stateChanged, this, &MacMediaSession::syncPlaybackState);
    connect(&m_player, &PlaybackController::queueChanged, this, &MacMediaSession::syncPlaybackState);
    connect(&m_player, &PlaybackController::seeked, this, [this](qint64) { syncNowPlaying(); });
}

MacMediaSession::~MacMediaSession()
{
    setEnabled(false);
}

void MacMediaSession::setEnabled(bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    @autoreleasepool {
        MPRemoteCommandCenter* center = [MPRemoteCommandCenter sharedCommandCenter];
        if (enabled) {
            QPointer<PlaybackController> player(&m_player);
            m_impl->playTarget =
                [center.playCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent*) {
                  if (!player.isNull()) {
                      player->play();
                      return MPRemoteCommandHandlerStatusSuccess;
                  }
                  return MPRemoteCommandHandlerStatusCommandFailed;
                }];
            m_impl->pauseTarget =
                [center.pauseCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent*) {
                  if (!player.isNull()) {
                      player->pause();
                      return MPRemoteCommandHandlerStatusSuccess;
                  }
                  return MPRemoteCommandHandlerStatusCommandFailed;
                }];
            m_impl->toggleTarget = [center.togglePlayPauseCommand
                addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent*) {
                  if (!player.isNull()) {
                      player->playPause();
                      return MPRemoteCommandHandlerStatusSuccess;
                  }
                  return MPRemoteCommandHandlerStatusCommandFailed;
                }];
            m_impl->nextTarget =
                [center.nextTrackCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent*) {
                  if (!player.isNull()) {
                      player->next();
                      return MPRemoteCommandHandlerStatusSuccess;
                  }
                  return MPRemoteCommandHandlerStatusCommandFailed;
                }];
            m_impl->prevTarget =
                [center.previousTrackCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent*) {
                  if (!player.isNull()) {
                      player->previous();
                      return MPRemoteCommandHandlerStatusSuccess;
                  }
                  return MPRemoteCommandHandlerStatusCommandFailed;
                }];
            m_impl->seekTarget = [center.changePlaybackPositionCommand
                addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent* event) {
                  if (player.isNull() || ![event isKindOfClass:[MPChangePlaybackPositionCommandEvent class]]) {
                      return MPRemoteCommandHandlerStatusCommandFailed;
                  }
                  auto* seekEvent = static_cast<MPChangePlaybackPositionCommandEvent*>(event);
                  const double posSec = seekEvent.positionTime;
                  if (!std::isfinite(posSec)) {
                      return MPRemoteCommandHandlerStatusCommandFailed;
                  }
                  constexpr double kMaxSeekSec = 1e12;
                  const double clampedSec = std::clamp(posSec, 0.0, kMaxSeekSec);
                  player->seek(static_cast<qint64>(std::llround(clampedSec * 1000.0)));
                  return MPRemoteCommandHandlerStatusSuccess;
                }];
            m_impl->commandsRegistered = true;
            syncAll();
        } else {
            if (m_impl->commandsRegistered) {
                [center.playCommand removeTarget:m_impl->playTarget];
                [center.pauseCommand removeTarget:m_impl->pauseTarget];
                [center.togglePlayPauseCommand removeTarget:m_impl->toggleTarget];
                [center.nextTrackCommand removeTarget:m_impl->nextTarget];
                [center.previousTrackCommand removeTarget:m_impl->prevTarget];
                [center.changePlaybackPositionCommand removeTarget:m_impl->seekTarget];
                m_impl->playTarget = nullptr;
                m_impl->pauseTarget = nullptr;
                m_impl->toggleTarget = nullptr;
                m_impl->nextTarget = nullptr;
                m_impl->prevTarget = nullptr;
                m_impl->seekTarget = nullptr;
                m_impl->commandsRegistered = false;
            }
            center.playCommand.enabled = NO;
            center.pauseCommand.enabled = NO;
            center.togglePlayPauseCommand.enabled = NO;
            center.nextTrackCommand.enabled = NO;
            center.previousTrackCommand.enabled = NO;
            center.changePlaybackPositionCommand.enabled = NO;
            [MPNowPlayingInfoCenter defaultCenter].nowPlayingInfo = nullptr;
            [MPNowPlayingInfoCenter defaultCenter].playbackState = MPNowPlayingPlaybackStateStopped;
            m_impl->cachedArtPath.clear();
            m_impl->cachedArtwork = nullptr;
        }
    }
}

void MacMediaSession::syncAll()
{
    syncTrack();
    syncPlaybackState();
}

void MacMediaSession::syncTrack()
{
    if (!m_enabled) {
        return;
    }
    const QString trackId = m_player.trackId();
    if (trackId != m_artFor) {
        m_artFor = trackId;
        m_artFile.clear();
        if (m_covers != nullptr && !m_player.artworkUrl().isEmpty()) {
            QPointer<MacMediaSession> self(this);
            m_covers->request(m_player.artworkUrl(), [self, trackId](const QString& path) {
                if (!self.isNull() && self->m_enabled && self->m_artFor == trackId) {
                    self->m_artFile = path;
                    self->syncNowPlaying();
                }
            });
        }
    }
    syncNowPlaying();
}

void MacMediaSession::syncPlaybackState()
{
    if (!m_enabled) {
        return;
    }
    @autoreleasepool {
        MPRemoteCommandCenter* center = [MPRemoteCommandCenter sharedCommandCenter];
        const bool hasTrack = m_player.hasTrack();
        center.playCommand.enabled = hasTrack ? YES : NO;
        center.pauseCommand.enabled = hasTrack ? YES : NO;
        center.togglePlayPauseCommand.enabled = hasTrack ? YES : NO;
        center.nextTrackCommand.enabled = m_player.canGoNext() ? YES : NO;
        center.previousTrackCommand.enabled = m_player.canGoPrevious() ? YES : NO;
        center.changePlaybackPositionCommand.enabled = hasTrack ? YES : NO;
    }
    syncNowPlaying();
}

void MacMediaSession::syncNowPlaying()
{
    if (!m_enabled) {
        return;
    }
    @autoreleasepool {
        MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
        if (!m_player.hasTrack()) {
            center.nowPlayingInfo = nullptr;
            center.playbackState = MPNowPlayingPlaybackStateStopped;
            return;
        }
        NSMutableDictionary* info = [NSMutableDictionary dictionary];
        info[MPMediaItemPropertyTitle] = m_player.title().toNSString();
        if (!m_player.artist().isEmpty()) {
            info[MPMediaItemPropertyArtist] = m_player.artist().toNSString();
        }
        if (!m_player.context().isEmpty()) {
            info[MPMediaItemPropertyAlbumTitle] = m_player.context().toNSString();
        }
        info[MPMediaItemPropertyPlaybackDuration] = @(static_cast<double>(m_player.duration()) / 1000.0);
        info[MPNowPlayingInfoPropertyElapsedPlaybackTime] = @(static_cast<double>(m_player.position()) / 1000.0);
        info[MPNowPlayingInfoPropertyPlaybackRate] = m_player.playing() ? @(1.0) : @(0.0);
        if (!m_artFile.isEmpty()) {
            if (m_impl->cachedArtPath != m_artFile || m_impl->cachedArtwork == nullptr) {
                m_impl->cachedArtPath = m_artFile;
                m_impl->cachedArtwork = nullptr;
                NSImage* image = [[NSImage alloc] initWithContentsOfFile:m_artFile.toNSString()];
                if (image != nullptr) {
                    const NSSize size = image.size;
                    m_impl->cachedArtwork = [[MPMediaItemArtwork alloc] initWithBoundsSize:size
                                                                            requestHandler:^NSImage*(CGSize) {
                                                                              return image;
                                                                            }];
                }
            }
            if (m_impl->cachedArtwork != nullptr) {
                info[MPMediaItemPropertyArtwork] = m_impl->cachedArtwork;
            }
        } else {
            m_impl->cachedArtPath.clear();
            m_impl->cachedArtwork = nullptr;
        }
        center.nowPlayingInfo = info;
        center.playbackState = m_player.playing() ? MPNowPlayingPlaybackStatePlaying : MPNowPlayingPlaybackStatePaused;
    }
}

}  // namespace noctara::media
