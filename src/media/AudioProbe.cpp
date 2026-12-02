#include "media/AudioProbe.hpp"

#include "cache/Tagger.hpp"
#include "media/Decoder.hpp"
#include "media/StreamSource.hpp"

#include <QFileInfo>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace noctara::media {

Result<ProbedAudio> probeAudioFile(const QString& path, bool computeWaveform, const std::stop_token& stop,
                                   int waveformBins)
{
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        return fail(ErrorCode::NotFound, "audio file does not exist");
    }
    installFfmpegLogging();

    // Open once through StreamSource + Decoder (custom AVIO with io_open refused), so playlist/container formats
    // like M3U8/DASH/ffconcat can never bypass Noctara's network/proxy/cache layers and files are not probed twice.
    constexpr int kProbeRate = 16000;
    StreamSource source(path, stop);
    Result<std::unique_ptr<Decoder>> decoder = Decoder::open(source, AudioFormat{kProbeRate, 1});
    if (!decoder) {
        return std::unexpected(decoder.error());
    }

    ProbedAudio result;
    const StreamMetadata& meta = (*decoder)->metadata();
    result.codec = meta.codec;
    result.bitrateKbps = meta.bitrateKbps;
    if (const std::optional<std::int64_t> ms = (*decoder)->durationMs(); ms && *ms > 0) {
        result.durationMs = *ms;
    }

    // Tags: TagLib first (handles ID3, MP4, Vorbis + embedded cover), with FFmpeg container metadata as fallback
    // (covers containers TagLib does not parse, such as WebM/Matroska).
    if (Result<cache::TagData> tags = cache::readTags(path); tags) {
        result.title = tags->title;
        result.artist = tags->artist;
        result.album = tags->album;
        result.cover = std::move(tags->cover);
        result.coverMime = tags->coverMime;
    }
    if (result.title.isEmpty()) {
        result.title = cache::sanitizeTagText(meta.title);
    }
    if (result.artist.isEmpty()) {
        result.artist = cache::sanitizeTagText(meta.artist);
    }
    if (result.album.isEmpty()) {
        result.album = cache::sanitizeTagText(meta.album);
    }

    std::vector<float> chunk;
    if (!computeWaveform) {
        // Confirm at least one audio frame decodes cleanly.
        Result<bool> first = (*decoder)->decode(chunk);
        if (!first) {
            return std::unexpected(first.error());
        }
        return result;
    }

    const int bins = std::clamp(waveformBins, 64, 2400);
    // Estimate samples per bin when duration is known and plausible; otherwise collect coarse chunks and resample.
    constexpr std::int64_t kMaxEstimatedDurationMs =
        86'400'000LL * 30;  // 30 days: avoids int64 overflow on corrupt hdr
    const std::int64_t estimatedFrames = (result.durationMs > 0 && result.durationMs <= kMaxEstimatedDurationMs)
                                             ? std::max<std::int64_t>(bins, (result.durationMs * kProbeRate) / 1000)
                                             : 0;
    constexpr int kCoarseBlock = 1024;
    std::vector<float> peaks(estimatedFrames > 0 ? static_cast<std::size_t>(bins) : 0, 0.0F);
    std::vector<float> coarse;
    std::int64_t totalFrames = 0;
    float blockPeak = 0.0F;
    int blockCount = 0;

    while (true) {
        if (stop.stop_requested()) {
            return fail(ErrorCode::Cancelled, "probe cancelled");
        }
        chunk.clear();
        Result<bool> more = (*decoder)->decode(chunk);
        if (!more) {
            if (totalFrames > 0) {
                break;  // tolerate a trailing damaged packet after valid audio
            }
            return std::unexpected(more.error());
        }
        if (!*more) {
            break;
        }
        if (estimatedFrames > 0) {
            for (const float sample : chunk) {
                const float amp = std::abs(sample);
                const std::int64_t idx =
                    std::clamp((totalFrames * bins) / estimatedFrames, std::int64_t{0}, std::int64_t{bins - 1});
                auto& cell = peaks[static_cast<std::size_t>(idx)];
                cell = std::max(cell, amp);
                ++totalFrames;
            }
        } else {
            for (const float sample : chunk) {
                blockPeak = std::max(blockPeak, std::abs(sample));
                ++blockCount;
                ++totalFrames;
                if (blockCount >= kCoarseBlock) {
                    coarse.push_back(blockPeak);
                    blockPeak = 0.0F;
                    blockCount = 0;
                }
            }
        }
    }
    if (totalFrames == 0) {
        return fail(ErrorCode::Unsupported, "audio file contains no decodable frames");
    }
    if (result.durationMs <= 0) {
        result.durationMs = (totalFrames * 1000) / kProbeRate;
    }
    if (estimatedFrames <= 0) {
        if (blockCount > 0) {
            coarse.push_back(blockPeak);
        }
        peaks.assign(static_cast<std::size_t>(bins), 0.0F);
        if (!coarse.empty()) {
            for (std::size_t i = 0; i < coarse.size(); ++i) {
                const std::size_t idx =
                    std::min(static_cast<std::size_t>(bins - 1), (i * static_cast<std::size_t>(bins)) / coarse.size());
                peaks[idx] = std::max(peaks[idx], coarse[i]);
            }
        }
    }
    float maxPeak = 0.0F;
    for (const float p : peaks) {
        maxPeak = std::max(maxPeak, p);
    }
    if (maxPeak > 1e-6F) {
        for (float& p : peaks) {
            p = std::clamp(p / maxPeak, 0.0F, 1.0F);
        }
    }
    result.waveform = std::move(peaks);
    return result;
}

}  // namespace noctara::media
