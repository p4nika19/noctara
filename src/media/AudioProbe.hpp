#pragma once

#include "core/Error.hpp"

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <stop_token>
#include <vector>

namespace noctara::media {

struct ProbedAudio {
    std::int64_t durationMs = 0;
    QString codec;
    int bitrateKbps = 0;
    QString title;
    QString artist;
    QString album;
    QByteArray cover;
    QString coverMime;
    std::vector<float> waveform;  // normalized peak heights in [0, 1]
};

// Inspects a local audio file with FFmpeg and TagLib: verifies it contains decodable audio, reads duration/codec/
// bitrate/tags/embedded cover, and optionally computes a normalized peak waveform in a single mono decode pass.
// Blocking (disk + decode): call from a worker thread.
[[nodiscard]] Result<ProbedAudio> probeAudioFile(const QString& path, bool computeWaveform = true,
                                                 const std::stop_token& stop = {}, int waveformBins = 1800);

}  // namespace noctara::media
