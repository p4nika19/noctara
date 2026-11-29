#include "media/AudioProbe.hpp"

#include "cache/Tagger.hpp"
#include "media/Decoder.hpp"
#include "media/StreamSource.hpp"

#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <cmath>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}

namespace noctara::media {

namespace {

struct FormatCloser {
    void operator()(AVFormatContext* ctx) const noexcept
    {
        if (ctx != nullptr) {
            avformat_close_input(&ctx);
        }
    }
};

QString dictValue(const AVDictionary* dict, const char* key)
{
    if (dict == nullptr) {
        return {};
    }
    const AVDictionaryEntry* entry = av_dict_get(dict, key, nullptr, 0);
    return entry != nullptr && entry->value != nullptr ? cache::sanitizeTagText(QString::fromUtf8(entry->value))
                                                       : QString();
}

}  // namespace

Result<ProbedAudio> probeAudioFile(const QString& path, bool computeWaveform, const std::stop_token& stop,
                                   int waveformBins)
{
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        return fail(ErrorCode::NotFound, "audio file does not exist");
    }
    installFfmpegLogging();

    AVFormatContext* raw = nullptr;
    const QByteArray encodedPath = QFile::encodeName(path);
    if (avformat_open_input(&raw, encodedPath.constData(), nullptr, nullptr) < 0 || raw == nullptr) {
        return fail(ErrorCode::Unsupported, "cannot open audio file");
    }
    const std::unique_ptr<AVFormatContext, FormatCloser> fmt(raw);
    if (avformat_find_stream_info(fmt.get(), nullptr) < 0) {
        return fail(ErrorCode::Unsupported, "cannot read stream info");
    }
    const int streamIdx = av_find_best_stream(fmt.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (streamIdx < 0) {
        return fail(ErrorCode::Unsupported, "no audio stream in file");
    }

    ProbedAudio result;
    const AVStream* stream = fmt->streams[streamIdx];
    if (stream->codecpar != nullptr) {
        if (const char* name = avcodec_get_name(stream->codecpar->codec_id); name != nullptr) {
            result.codec = QString::fromLatin1(name);
        }
        const std::int64_t rate = stream->codecpar->bit_rate > 0 ? stream->codecpar->bit_rate : fmt->bit_rate;
        if (rate > 0) {
            result.bitrateKbps = static_cast<int>((rate + 500) / 1000);
        }
    }
    // AV_NOPTS_VALUE is INT64_MIN, so `> 0` already excludes unset durations.
    if (fmt->duration > 0) {
        result.durationMs = fmt->duration / (AV_TIME_BASE / 1000);
    } else if (stream->duration > 0 && stream->time_base.den > 0) {
        result.durationMs = av_rescale_q(stream->duration, stream->time_base, AVRational{1, 1000});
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
        result.title = dictValue(fmt->metadata, "title");
    }
    if (result.artist.isEmpty()) {
        result.artist = dictValue(fmt->metadata, "artist");
    }
    if (result.album.isEmpty()) {
        result.album = dictValue(fmt->metadata, "album");
    }

    // Verify decodability and compute peak waveform via our own Decoder (16 kHz mono: fast and accurate).
    constexpr int kProbeRate = 16000;
    StreamSource source(path, stop);
    Result<std::unique_ptr<Decoder>> decoder = Decoder::open(source, AudioFormat{kProbeRate, 1});
    if (!decoder) {
        return std::unexpected(decoder.error());
    }
    if (result.durationMs <= 0) {
        if (const std::optional<std::int64_t> ms = (*decoder)->durationMs(); ms && *ms > 0) {
            result.durationMs = *ms;
        }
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
    // Estimate samples per bin when duration is known; otherwise collect coarse chunks and resample at the end.
    const std::int64_t estimatedFrames =
        result.durationMs > 0 ? std::max<std::int64_t>(bins, (result.durationMs * kProbeRate) / 1000) : 0;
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
