// Native playback: the queue, the PCM ring and the mixer (pure), FFmpeg decoding through StreamSource from the
// audio cache (progressive and HLS fixtures), the backend driven by a fake audio device, the controller over fake
// API and backend doubles, MPRIS metadata, the persisted player state and the waveform's bar layout.
#include "TestUtil.hpp"
#include "api/ApiClient.hpp"
#include "api/Streams.hpp"
#include "mock/FakeOrigin.hpp"
#include "mock/MockServers.hpp"

#include "cache/AudioCache.hpp"
#include "cache/CacheLayout.hpp"
#include "cache/FileOps.hpp"
#include "cache/ImageCache.hpp"
#include "cache/MemoryTier.hpp"
#include "core/FileIo.hpp"
#include "media/CoverFiles.hpp"
#include "media/Decoder.hpp"
#include "media/LoudnessNormalizer.hpp"
#include "media/Mixer.hpp"
#include "media/SpectrumAnalyzer.hpp"
#ifdef NOCTARA_OS_LINUX
#include "media/Mpris.hpp"
#include "media/OtherPlayers.hpp"
#endif
#include "media/NativeBackend.hpp"
#include "media/PcmRing.hpp"
#include "media/PlaybackController.hpp"
#include "media/PlaybackQueue.hpp"
#include "media/SessionState.hpp"
#include "media/StreamSource.hpp"
#include "models/CollectionModel.hpp"
#include "settings/Keys.hpp"
#include "settings/SettingsStore.hpp"
#include "ui/TrackNotifier.hpp"
#include "ui/WaveformItem.hpp"

#include <QBuffer>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QPointer>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <thread>

using namespace noctara;
using namespace noctara::media;
using namespace std::chrono_literals;

// Test doubles name only the fields that matter.
#pragma clang diagnostic ignored "-Wmissing-designated-field-initializers"

namespace {

constexpr AudioFormat kDevice{.sampleRate = 48000, .channels = 2};

QString fixturePath(const QString& name)
{
    return QStringLiteral(NOCTARA_SOURCE_DIR "/tests/fixtures/audio/") + name;
}

QByteArray fixture(const QString& name)
{
    Result<QByteArray> data = readWholeFile(fixturePath(name));
    REQUIRE(data);
    return *data;
}

// --- Audio cache over a fake origin --------------------------------------------------------------

struct Cache {
    QTemporaryDir dir;
    test::FakeOrigin origin;
    cache::MemoryTier memory{64LL << 20};
    cache::CacheLayout layout;
    std::unique_ptr<cache::AudioCache> audio;

    Cache()
        : layout(*cache::prepareLayout(dir.filePath(QStringLiteral("cache"))))
    {
        audio = std::make_unique<cache::AudioCache>(origin, memory, cache::FileOps::posix());
        audio->setLayout(layout);
        cache::AudioCacheConfig config;
        config.embedTags = false;
        audio->setConfig(config);
        audio->loadIndex();
    }

    static cache::UrlProvider urls(const QString& url)
    {
        return [url](bool, cache::UrlCallback done) {
            done(QUrl(url));
        };
    }

    cache::AudioReaderPtr open(const cache::TrackInfo& info, const QString& url)
    {
        QObject context;
        std::optional<Result<cache::AudioReaderPtr>> out;
        audio->open(info, urls(url), &context, [&](Result<cache::AudioReaderPtr> r) { out = std::move(r); });
        REQUIRE(test::waitUntil([&] { return out.has_value(); }));
        REQUIRE(*out);
        return **out;
    }
};

cache::TrackInfo trackInfo(const QString& id, cache::StreamProtocol protocol, const QString& mime)
{
    cache::TrackInfo info;
    info.key = {id, protocol == cache::StreamProtocol::Hls ? QStringLiteral("hls/x/sq")
                                                           : QStringLiteral("progressive/x/sq")};
    info.title = QStringLiteral("Track ") + id;
    info.protocol = protocol;
    info.mimeType = mime;
    return info;
}

// Serves tests/fixtures/audio/<name>/ (playlist.m3u8 and its pieces) under https://cdn.test/<name>/.
QString serveHls(test::FakeOrigin& origin, const QString& name)
{
    const QDir dir(fixturePath(name));
    for (const QString& file : dir.entryList(QDir::Files)) {
        origin.serve(QStringLiteral("https://cdn.test/") + name + u'/' + file, {.body = fixture(name + u'/' + file)});
    }
    return QStringLiteral("https://cdn.test/") + name + QStringLiteral("/playlist.m3u8");
}

struct Decoded {
    std::int64_t frames = 0;
    std::int64_t firstPosition = -1;  // the decoder's position before the first chunk
    float peak = 0;
    std::optional<Error> error;
};

// Decodes on a thread of its own (reads block; the cache answers on this thread's event loop).
Decoded decodeAll(const cache::AudioReaderPtr& reader, int segment = 0, DecoderStart start = {},
                  std::optional<std::int64_t> seekFrame = std::nullopt)
{
    Decoded out;
    std::atomic<bool> done{false};
    std::jthread worker([&] {
        StreamSource source(reader, {}, segment);
        Result<std::unique_ptr<Decoder>> decoder = Decoder::open(source, kDevice, start);
        if (decoder && seekFrame) {
            if (Result<void> sought = (*decoder)->seek(*seekFrame); !sought) {
                decoder = std::unexpected(sought.error());
            }
        }
        if (!decoder) {
            out.error = decoder.error();
            done = true;
            return;
        }
        out.firstPosition = (*decoder)->position();
        std::vector<float> chunk;
        while (true) {
            chunk.clear();
            Result<bool> more = (*decoder)->decode(chunk);
            if (!more) {
                out.error = more.error();
                break;
            }
            if (!*more) {
                break;
            }
            out.frames += static_cast<std::int64_t>(chunk.size()) / kDevice.channels;
            for (const float sample : chunk) {
                out.peak = std::max(out.peak, std::abs(sample));
            }
        }
        done = true;
    });
    REQUIRE(test::waitUntil([&] { return done.load(); }, 15000));
    worker.join();
    return out;
}

// --- Doubles -------------------------------------------------------------------------------------

// An audio device the test drives: pull() calls the render function like the audio thread would.
class FakeOutput : public IAudioOutput {
public:
    explicit FakeOutput(AudioFormat format = kDevice)
        : m_format(format)
    {
    }

    Result<AudioFormat> preferredFormat() override
    {
        if (unavailable) {
            return fail(ErrorCode::AudioOutputFailed, "no output device");
        }
        return m_format;
    }
    Result<void> start(AudioFormat format, RenderFunction render) override
    {
        m_format = format;
        m_render = std::move(render);
        m_running = true;
        ++starts;
        return {};
    }
    void suspend() override { suspended = true; }
    void resume() override { suspended = false; }
    void stop() override
    {
        m_running = false;
        m_render = nullptr;
    }
    [[nodiscard]] bool running() const override { return m_running; }
    [[nodiscard]] std::int64_t latencyFrames() const override { return 0; }

    // Renders `frames` frames; returns how many of them carried sound.
    std::int64_t pull(std::int64_t frames)
    {
        if (!m_render) {
            return 0;
        }
        std::vector<float> buffer(static_cast<std::size_t>(frames * m_format.channels));
        m_render(buffer);
        std::int64_t audible = 0;
        for (std::int64_t f = 0; f < frames; ++f) {
            if (std::abs(buffer[static_cast<std::size_t>(f * m_format.channels)]) > 1e-4F) {
                ++audible;
            }
        }
        return audible;
    }

    // The device went away (or changed): the backend's lost handler runs, as QtAudioOutput would call it.
    void loseDevice() const { lost(); }
    // The default device now prefers `format`.
    void setFormat(AudioFormat format) { m_format = format; }

    bool suspended = false;
    bool unavailable = false;  // no device: preferredFormat() fails
    int starts = 0;

private:
    AudioFormat m_format;
    RenderFunction m_render;
    bool m_running = false;
};

// Pulls audio in 10 ms steps, about as fast as a device would (the backend checks its state every 100 ms), while
// keeping the event loop going, until `until` holds.
template <class Until>
bool pump(FakeOutput& output, Until until, std::int64_t* audible = nullptr, int timeoutMs = 15000)
{
    QElapsedTimer pace;
    pace.start();
    return test::waitUntil(
        [&] {
            if (pace.elapsed() >= 5) {
                pace.restart();
                const std::int64_t got = output.pull(480);
                if (audible != nullptr) {
                    *audible += got;
                }
            }
            return until();
        },
        timeoutMs);
}

// IApiClient answering from a handler on the caller's context, recording requests; lookupTracks from a table.
class FakeClient : public api::IApiClient {
public:
    using Handler = std::function<Result<QByteArray>(const api::ApiRequest&)>;

    net::RequestHandle send(api::ApiRequest request, QObject* context, api::Decoder decode) override
    {
        requests.push_back(request.url);
        Result<QByteArray> body = handler ? handler(request) : fail(ErrorCode::NotFound, "no handler");
        Result<api::Payload> payload =
            body ? Result<api::Payload>(api::Payload{.body = *body}) : std::unexpected(body.error());
        std::function<void()> deliver = decode(std::move(payload));
        QMetaObject::invokeMethod(context, std::move(deliver), Qt::QueuedConnection);
        return {};
    }

    net::RequestHandle lookupTracks(std::vector<api::Id> ids, QObject* context,
                                    std::function<void(Result<std::vector<api::Track>>)> done) override
    {
        ++lookups;
        std::vector<api::Track> found;
        for (const api::Id id : ids) {
            if (const auto it = known.find(id); it != known.end()) {
                found.push_back(it->second);
            }
        }
        QMetaObject::invokeMethod(
            context,
            [this, done = std::move(done), found = std::move(found)] {
                if (failLookups) {
                    done(fail(ErrorCode::Offline, "offline"));
                } else {
                    done(found);
                }
            },
            Qt::QueuedConnection);
        return {};
    }

    Handler handler;
    std::map<api::Id, api::Track> known;
    bool failLookups = false;  // read when the answer is delivered
    std::vector<QUrl> requests;
    int lookups = 0;
};

class FakeBackend : public IPlaybackBackend {
public:
    FakeBackend() = default;
    FakeBackend(const FakeBackend&) = delete;
    FakeBackend& operator=(const FakeBackend&) = delete;
    FakeBackend(FakeBackend&&) = delete;
    FakeBackend& operator=(FakeBackend&&) = delete;
    // The controller calls its backends from its destructor: it must be gone before they are.
    ~FakeBackend() override { CHECK_MESSAGE(usedBy.isNull(), "a backend was destroyed before its controller"); }

    void load(const PlaybackSource& source, std::int64_t startMs, bool paused) override
    {
        loads.push_back(source);
        startPositions.push_back(startMs);
        m_position = startMs;
        m_state = paused ? BackendState::Paused : BackendState::Playing;
        Q_EMIT stateChanged();
    }
    void setNext(const std::optional<PlaybackSource>& source) override { next = source; }
    void play() override { setState(BackendState::Playing); }
    void pause() override { setState(BackendState::Paused); }
    void stop() override { setState(BackendState::Idle); }
    void seek(std::int64_t ms) override
    {
        seeks.push_back(ms);
        m_position = ms;
    }
    void setGain(double value) override { gain = value; }
    void setCrossfade(std::int64_t ms) override { crossfade = ms; }
    void setVisualizerEnabled(bool enabled) override { visualizerEnabled = enabled; }
    [[nodiscard]] bool supportsAudioSamples() const override { return audioSamplesAvailable; }
    void retryVisualizerPermission() override { ++retryPermissionCalls; }
    [[nodiscard]] bool supportsVisualizerPermissionSettings() const override { return supportsPermSettings; }
    void openVisualizerPermissionSettings() override { ++openPermissionSettingsCalls; }
    [[nodiscard]] BackendState state() const override { return m_state; }
    [[nodiscard]] std::int64_t position() const override { return m_position; }
    [[nodiscard]] bool buffering() const override { return false; }
    [[nodiscard]] std::vector<std::pair<double, double>> cachedRanges() const override { return {}; }

    void setPosition(std::int64_t ms)
    {
        m_position = ms;
        Q_EMIT positionChanged();
    }
    void setState(BackendState state)
    {
        m_state = state;
        Q_EMIT stateChanged();
    }
    void emitVisualizerPermissionDenied() { Q_EMIT visualizerPermissionDenied(); }

    std::vector<PlaybackSource> loads;
    std::vector<std::int64_t> startPositions;
    std::vector<std::int64_t> seeks;
    std::optional<PlaybackSource> next;
    double gain = -1;
    std::int64_t crossfade = -1;
    bool visualizerEnabled = false;
    bool audioSamplesAvailable = false;
    bool supportsPermSettings = false;
    int retryPermissionCalls = 0;
    int openPermissionSettingsCalls = 0;
    QPointer<QObject> usedBy;

private:
    BackendState m_state = BackendState::Idle;
    std::int64_t m_position = 0;
};

api::Track apiTrack(api::Id id, bool drm = false)
{
    api::Track track;
    track.id = id;
    track.title = QStringLiteral("Track %1").arg(id);
    track.user.username = QStringLiteral("Artist");
    track.durationMs = 200'000;
    track.trackAuthorization = QStringLiteral("auth-%1").arg(id);
    api::Transcoding transcoding;
    transcoding.url = QStringLiteral("https://api-v2.soundcloud.com/media/soundcloud:tracks:%1/x/stream/hls").arg(id);
    transcoding.protocolName = drm ? QStringLiteral("ctr-encrypted-hls") : QStringLiteral("hls");
    transcoding.protocol = cache::StreamProtocol::Hls;
    transcoding.preset = QStringLiteral("aac_160k");
    transcoding.mimeType = QStringLiteral("audio/mp4");
    transcoding.quality = QStringLiteral("hq");
    transcoding.encrypted = drm;
    track.transcodings.push_back(transcoding);
    return track;
}

struct Player {
    settings::SettingsStore store{settings::Schema::builtin()};
    FakeClient client;
    FakeBackend backend;
    FakeBackend protectedBackend;
    std::unique_ptr<PlaybackController> controller;  // destroyed first: its destructor stops the backends

    explicit Player(const QString& statePath = {}, std::map<api::Id, api::Track> known = {}, bool withProtected = false)
    {
        client.known = std::move(known);
        controller = std::make_unique<PlaybackController>(
            PlaybackController::Dependencies{.settings = store,
                                             .api = client,
                                             .cache = nullptr,
                                             .native = backend,
                                             .protectedBackend = withProtected ? &protectedBackend : nullptr,
                                             .statePath = statePath});
        backend.usedBy = controller.get();
        protectedBackend.usedBy = controller.get();
    }
    [[nodiscard]] QString loadedId(std::size_t index) const { return backend.loads.at(index).info.key.trackId; }
};

std::shared_ptr<PcmRing> ringOf(std::int64_t frames, float value, bool finished, int channels = 1)
{
    auto ring = std::make_shared<PcmRing>(channels, std::max<std::int64_t>(frames, 1) + 16);
    REQUIRE(ring->write(std::vector<float>(static_cast<std::size_t>(frames * channels), value), {}));
    if (finished) {
        ring->finish();
    }
    return ring;
}

std::vector<float> render(Mixer& mixer, std::int64_t frames)
{
    std::vector<float> out(static_cast<std::size_t>(frames * mixer.format().channels));
    mixer.render(out);
    return out;
}

}  // namespace

// --- Queue ---------------------------------------------------------------------------------------

namespace {

std::vector<QueueItem> items(std::initializer_list<api::Id> ids)
{
    std::vector<QueueItem> out;
    for (const api::Id id : ids) {
        out.push_back({.track = apiTrack(id)});
    }
    return out;
}

std::vector<api::Id> order(const PlaybackQueue& queue)
{
    std::vector<api::Id> out;
    for (const QueueItem& item : queue.items()) {
        out.push_back(item.track.id);
    }
    return out;
}

}  // namespace

TEST_SUITE("media.queue")
{
    TEST_CASE("repeat decides what follows the last item")
    {
        PlaybackQueue queue;
        queue.replace(items({1, 2, 3}), 2);
        CHECK(queue.current() == 2);
        CHECK_FALSE(queue.following().has_value());
        CHECK_FALSE(queue.hasNext());
        queue.setRepeat(Repeat::All);
        CHECK(queue.following() == 0);
        CHECK(queue.hasNext());
        queue.setRepeat(Repeat::One);
        CHECK(queue.following() == 2);
        // A skip moves on even with Repeat One; an automatic advance repeats.
        CHECK(queue.advance(false) == 2);
        CHECK(queue.advance(true) == 0);
    }

    TEST_CASE("previous wraps around only while repeating")
    {
        PlaybackQueue queue;
        queue.replace(items({1, 2}), 0);
        CHECK_FALSE(queue.previous().has_value());
        CHECK(queue.current() == 0);
        queue.setRepeat(Repeat::All);
        CHECK(queue.previous() == 1);
        CHECK(queue.previous() == 0);
    }

    TEST_CASE("removing and moving items keeps the current one current")
    {
        PlaybackQueue queue;
        queue.replace(items({1, 2, 3, 4}), 2);
        REQUIRE(queue.remove(0));
        CHECK(queue.current() == 1);
        CHECK(queue.currentItem()->track.id == 3);
        REQUIRE(queue.move(2, 0));  // 4 to the front
        CHECK(order(queue) == std::vector<api::Id>{4, 2, 3});
        CHECK(queue.currentItem()->track.id == 3);
        REQUIRE(queue.remove(2));  // the current, last item: the one before becomes current
        CHECK(queue.currentItem()->track.id == 2);
        queue.clear();
        CHECK(queue.current() == -1);
        CHECK(queue.currentItem() == nullptr);
    }

    TEST_CASE("shuffle keeps the current item, shuffles the rest and returns to the original order")
    {
        PlaybackQueue queue;
        std::vector<QueueItem> many;
        for (api::Id id = 1; id <= 30; ++id) {
            many.push_back({.track = apiTrack(id)});
        }
        queue.replace(std::move(many), 4);
        queue.setShuffle(true);
        CHECK(queue.currentItem()->track.id == 5);
        std::vector<api::Id> shuffled = order(queue);
        CHECK(std::vector<api::Id>(shuffled.begin(), shuffled.begin() + 5) == std::vector<api::Id>{1, 2, 3, 4, 5});
        CHECK_FALSE(std::ranges::is_sorted(shuffled));
        REQUIRE(queue.advance(false));
        const api::Id playing = queue.currentItem()->track.id;
        queue.setShuffle(false);
        CHECK(std::ranges::is_sorted(order(queue)));
        CHECK(queue.currentItem()->track.id == playing);

        // A new queue while shuffling starts with the chosen item.
        queue.setShuffle(true);
        queue.replace(items({10, 11, 12, 13}), 2);
        CHECK(queue.current() == 0);
        CHECK(queue.currentItem()->track.id == 12);
        queue.setShuffle(false);
        CHECK(order(queue) == std::vector<api::Id>{10, 11, 12, 13});
        CHECK(queue.currentItem()->track.id == 12);
    }

    TEST_CASE("every shuffle draws fresh randomness: the same queue shuffles differently each time")
    {
        const auto shuffled = [] {
            PlaybackQueue queue;
            std::vector<QueueItem> many;
            for (api::Id id = 1; id <= 30; ++id) {
                many.push_back({.track = apiTrack(id)});
            }
            queue.replace(std::move(many), 0);
            queue.setShuffle(true);
            return order(queue);
        };
        const std::vector<api::Id> first = shuffled();
        const std::vector<api::Id> second = shuffled();
        // Both keep the current item first and are permutations of the same items.
        CHECK(first.front() == 1);
        CHECK(second.front() == 1);
        CHECK(std::ranges::is_permutation(first, second));
        // Identical orders by chance: 1 in 29! (about 1e-31).
        CHECK(first != second);
    }

    TEST_CASE("play next lands after the current item, also in the original order")
    {
        PlaybackQueue queue;
        queue.replace(items({1, 2, 3}), 0);
        queue.setShuffle(true);
        queue.insertNext(items({9}));
        CHECK(order(queue)[1] == 9);
        queue.setShuffle(false);
        CHECK(order(queue) == std::vector<api::Id>{1, 9, 2, 3});
    }
}

// --- PCM ring --------------------------------------------------------------------------------------

TEST_SUITE("media.ring")
{
    TEST_CASE("frames come out in order across the wrap; the position follows what was read")
    {
        PcmRing ring(2, 8);
        ring.reset(100);
        const std::vector<float> first{1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6};
        REQUIRE(ring.write(first, {}));
        std::vector<float> out(8);
        CHECK(ring.read(out) == 4);
        CHECK(out == std::vector<float>{1, 1, 2, 2, 3, 3, 4, 4});
        CHECK(ring.position() == 104);
        const std::vector<float> second{7, 7, 8, 8, 9, 9, 10, 10};
        REQUIRE(ring.write(second, {}));  // wraps around the end of the buffer
        std::vector<float> rest(12);
        CHECK(ring.read(rest) == 6);
        CHECK(rest == std::vector<float>{5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10});
        CHECK(ring.position() == 110);
        CHECK(ring.origin() == 100);
        CHECK_FALSE(ring.drained());
        ring.finish();
        CHECK(ring.drained());
    }

    TEST_CASE("a full ring holds the producer back until the consumer reads; stopping releases it")
    {
        PcmRing ring(1, 4);
        ring.reset(0);
        std::atomic<bool> written{false};
        std::jthread producer([&] {
            const std::vector<float> samples(10, 1.0F);
            written = ring.write(samples, {});
        });
        std::this_thread::sleep_for(20ms);
        CHECK_FALSE(written.load());
        std::vector<float> out(4);
        std::int64_t total = 0;
        REQUIRE(test::waitUntil([&] {
            total += ring.read(out);
            return written.load();
        }));
        producer.join();
        total += ring.read(out);
        CHECK(total == 10);

        std::stop_source stop;
        std::atomic<int> result{-1};
        REQUIRE(ring.write(std::vector<float>(4, 1.0F), {}));
        std::jthread blocked([&] { result = ring.write(std::vector<float>(4, 1.0F), stop.get_token()) ? 1 : 0; });
        std::this_thread::sleep_for(20ms);
        stop.request_stop();
        blocked.join();
        CHECK(result.load() == 0);
    }

    TEST_CASE("hold hides the data until the next reset, which restarts the position")
    {
        PcmRing ring(1, 16);
        ring.reset(0);
        REQUIRE(ring.write(std::vector<float>(8, 1.0F), {}));
        ring.hold();
        std::vector<float> out(8);
        CHECK(ring.read(out) == 0);
        CHECK(ring.available() == 0);
        ring.reset(500);
        CHECK_FALSE(ring.held());
        CHECK(ring.available() == 0);
        CHECK(ring.position() == 500);
    }
}

// --- Mixer ---------------------------------------------------------------------------------------

TEST_SUITE("media.mixer")
{
    // 1 kHz mono keeps the numbers readable: the ramps are 15 frames.
    constexpr AudioFormat kSlow{.sampleRate = 1000, .channels = 1};

    TEST_CASE("the next voice takes over without a gap, then the mixer reports the end")
    {
        Mixer mixer(kSlow);
        auto first = ringOf(1000, 0.5F, true);
        auto second = ringOf(1000, 0.25F, true);
        mixer.setVoices(first, nullptr);
        REQUIRE(mixer.replaceNext(second, 0));
        std::vector<float> out;
        for (int i = 0; i < 8; ++i) {
            const std::vector<float> block = render(mixer, 250);
            out.insert(out.end(), block.begin(), block.end());
        }
        CHECK(static_cast<double>(out[500]) == doctest::Approx(0.5));
        CHECK(static_cast<double>(out[999]) == doctest::Approx(0.5));
        CHECK(static_cast<double>(out[1000]) == doctest::Approx(0.25));  // no fade, no silence at the seam
        CHECK(static_cast<double>(out[1999]) == doctest::Approx(0.25));
        CHECK(mixer.advances() == 1);
        CHECK_FALSE(mixer.ended());
        (void)render(mixer, 10);
        CHECK(mixer.ended());
        // An armed voice is refused once the mixer moved past the advance the caller knows about.
        CHECK_FALSE(mixer.replaceNext(nullptr, 0));
        CHECK(mixer.replaceNext(nullptr, 1));
    }

    TEST_CASE("a crossfade blends the end of one voice into the next with equal power")
    {
        Mixer mixer(kSlow);
        mixer.setCrossfadeFrames(200);
        auto first = ringOf(1000, 1.0F, true);
        auto second = ringOf(1000, 0.0F, true);
        mixer.setVoices(first, nullptr);
        REQUIRE(mixer.replaceNext(second, 0));
        std::vector<float> out;
        for (int i = 0; i < 4; ++i) {
            const std::vector<float> block = render(mixer, 250);
            out.insert(out.end(), block.begin(), block.end());
        }
        CHECK(static_cast<double>(out[799]) == doctest::Approx(1.0));
        CHECK(out[900] == doctest::Approx(std::cos(std::numbers::pi / 4)).epsilon(0.02));
        CHECK(out[999] < 0.02F);
        CHECK(mixer.advances() == 1);
        CHECK(second->position() == 1000 - 800);  // the next voice already played through the blend
    }

    TEST_CASE("volume and pause change smoothly; nothing is consumed once paused")
    {
        Mixer mixer(kSlow);
        auto ring = ringOf(5000, 1.0F, false);
        mixer.setVoices(ring, nullptr);
        (void)render(mixer, 50);  // past the fade-in
        mixer.setGain(0.5F);
        const std::vector<float> softer = render(mixer, 50);
        float steepest = 0;
        for (std::size_t i = 1; i < softer.size(); ++i) {
            steepest = std::max(steepest, std::abs(softer[i] - softer[i - 1]));
        }
        CHECK(steepest <= 1.0F / 15 + 1e-4F);
        CHECK(static_cast<double>(softer.back()) == doctest::Approx(0.5));

        mixer.setPaused(true);
        const std::vector<float> fading = render(mixer, 50);
        CHECK(static_cast<double>(fading.back()) == doctest::Approx(0.0));
        (void)render(mixer, 10);
        CHECK(mixer.silent());
        const std::int64_t at = ring->position();
        (void)render(mixer, 100);
        CHECK(ring->position() == at);

        mixer.setPaused(false);
        const std::vector<float> resumed = render(mixer, 50);
        CHECK(resumed.front() < 0.1F);
        CHECK(static_cast<double>(resumed.back()) == doctest::Approx(0.5));
    }

    TEST_CASE("a gain that is not a number is ignored instead of driving the output past full scale")
    {
        Mixer mixer(kSlow);
        auto ring = ringOf(5000, 0.5F, false);
        mixer.setVoices(ring, nullptr);
        (void)render(mixer, 50);
        mixer.setGain(std::numeric_limits<float>::quiet_NaN());
        const std::vector<float> out = render(mixer, 1000);
        CHECK(std::ranges::all_of(out, [](float sample) { return std::isfinite(sample) && std::abs(sample) <= 1.0F; }));
        CHECK(static_cast<double>(out.back()) == doctest::Approx(0.5));
    }

    TEST_CASE("a starving voice is reported and fades back in")
    {
        Mixer mixer(kSlow);
        auto ring = std::make_shared<PcmRing>(1, 1000);
        ring->reset(0);
        mixer.setVoices(ring, nullptr);
        (void)render(mixer, 20);
        CHECK(mixer.starved());
        REQUIRE(ring->write(std::vector<float>(500, 1.0F), {}));
        const std::vector<float> out = render(mixer, 40);
        CHECK_FALSE(mixer.starved());
        CHECK(out.front() < 0.1F);
        CHECK(static_cast<double>(out.back()) == doctest::Approx(1.0));
    }
}

// --- Decoding --------------------------------------------------------------------------------------

TEST_SUITE("media.decoder")
{
    TEST_CASE("MP3, AAC and Opus decode from the cache into the device format")
    {
        Cache cache;
        for (const auto& [file, mime] : {std::pair{"sine.mp3", "audio/mpeg"}, std::pair{"sine.m4a", "audio/mp4"},
                                         std::pair{"sine.opus", "audio/ogg; codecs=\"opus\""}}) {
            CAPTURE(file);
            const QString url = QStringLiteral("https://cdn.test/") + QLatin1StringView(file);
            cache.origin.serve(url, {.body = fixture(QLatin1StringView(file))});
            const auto reader = cache.open(
                trackInfo(QLatin1StringView(file), cache::StreamProtocol::Progressive, QLatin1StringView(mime)), url);
            const Decoded decoded = decodeAll(reader);
            REQUIRE_MESSAGE(!decoded.error, test::describe(decoded.error));
            CHECK(decoded.frames == doctest::Approx(2.0 * kDevice.sampleRate).epsilon(0.03));
            CHECK(decoded.peak > 0.05F);  // the fixtures are quiet sines
        }
    }

    TEST_CASE("seeking starts exactly at the target")
    {
        Cache cache;
        const QString url = QStringLiteral("https://cdn.test/seek.mp3");
        cache.origin.serve(url, {.body = fixture(QStringLiteral("sine.mp3"))});
        const auto reader = cache.open(
            trackInfo(QStringLiteral("seek"), cache::StreamProtocol::Progressive, QStringLiteral("audio/mpeg")), url);
        const Decoded decoded = decodeAll(reader, 0, {}, kDevice.sampleRate);
        REQUIRE_MESSAGE(!decoded.error, test::describe(decoded.error));
        CHECK(decoded.firstPosition == kDevice.sampleRate);
        CHECK(decoded.frames == doctest::Approx(1.0 * kDevice.sampleRate).epsilon(0.05));
    }

    TEST_CASE("HLS segments play as one stream: MP3 segments and fragmented MP4 with an init segment")
    {
        Cache cache;
        for (const char* name : {"hls-mp3", "hls-aac"}) {
            CAPTURE(name);
            const QString playlist = serveHls(cache.origin, QLatin1StringView(name));
            const auto reader = cache.open(
                trackInfo(QLatin1StringView(name), cache::StreamProtocol::Hls, QStringLiteral("audio/mpeg")), playlist);
            const Decoded whole = decodeAll(reader);
            REQUIRE_MESSAGE(!whole.error, test::describe(whole.error));
            CHECK(whole.frames == doctest::Approx(2.0 * kDevice.sampleRate).epsilon(0.04));

            // A seek opens the stream at the segment holding the target and drops what lies before it.
            REQUIRE(reader->playlist().has_value());
            const std::vector<cache::HlsSegment> segments = reader->playlist()->segments;
            const std::int64_t target = 1200 * kDevice.sampleRate / 1000;
            double start = 0;
            int segment = 0;
            while (start + segments[static_cast<std::size_t>(segment)].duration <= 1.2) {
                start += segments[static_cast<std::size_t>(segment++)].duration;
            }
            const Decoded tail = decodeAll(
                reader, segment, {.frame = static_cast<std::int64_t>(start * kDevice.sampleRate), .trimTo = target});
            REQUIRE_MESSAGE(!tail.error, test::describe(tail.error));
            CHECK(tail.frames == doctest::Approx(0.8 * kDevice.sampleRate).epsilon(0.08));
        }
    }

    TEST_CASE("data that is not audio fails with DecodeFailed")
    {
        Cache cache;
        const QString url = QStringLiteral("https://cdn.test/junk.mp3");
        cache.origin.serve(url, {.body = QByteArray(20000, 'x')});
        const auto reader = cache.open(
            trackInfo(QStringLiteral("junk"), cache::StreamProtocol::Progressive, QStringLiteral("audio/mpeg")), url);
        const Decoded decoded = decodeAll(reader);
        REQUIRE(decoded.error.has_value());
        CHECK(decoded.error->code == ErrorCode::DecodeFailed);
    }

    TEST_CASE("a manifest stored as the stream never makes FFmpeg open the URLs it lists")
    {
        const QByteArray sine = fixture(QStringLiteral("sine.mp3"));
        test::HttpServer server([&](const test::HttpRequest&) {
            return test::HttpReply{.headers = {{"Content-Type", "audio/mpeg"}}, .body = sine};
        });
        const QByteArray media = QByteArray("http://127.0.0.1:") + QByteArray::number(server.port()) + "/sine.mp3";
        const QByteArray manifest =
            R"(<?xml version="1.0" encoding="utf-8"?>
<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" profiles="urn:mpeg:dash:profile:isoff-on-demand:2011" type="static" mediaPresentationDuration="PT2S" minBufferTime="PT1S">
 <Period>
  <AdaptationSet mimeType="audio/mpeg" contentType="audio">
   <Representation id="a" bandwidth="128000" codecs="mp3">
    <BaseURL>)" +
            media + R"(</BaseURL>
   </Representation>
  </AdaptationSet>
 </Period>
</MPD>
)";
        Cache cache;
        const QString url = QStringLiteral("https://cdn.test/manifest.mp3");
        cache.origin.serve(url, {.body = manifest});
        const auto reader = cache.open(
            trackInfo(QStringLiteral("manifest"), cache::StreamProtocol::Progressive, QStringLiteral("audio/mpeg")),
            url);
        const Decoded decoded = decodeAll(reader);
        CHECK(server.requests().empty());
        REQUIRE(decoded.error.has_value());
        CHECK(decoded.error->code == ErrorCode::DecodeFailed);
    }
}

// --- Native backend ------------------------------------------------------------------------------

TEST_SUITE("media.backend")
{
    TEST_CASE("a track plays to its end; the prepared next one follows without a gap")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy advanced(&backend, &IPlaybackBackend::advanced);
        QSignalSpy ended(&backend, &IPlaybackBackend::ended);
        for (const char* name : {"a.mp3", "b.mp3"}) {
            cache.origin.serve(QStringLiteral("https://cdn.test/") + QLatin1StringView(name),
                               {.body = fixture(QStringLiteral("sine.mp3"))});
        }
        const auto source = [](const char* name) {
            return PlaybackSource{.info = trackInfo(QLatin1StringView(name), cache::StreamProtocol::Progressive,
                                                    QStringLiteral("audio/mpeg")),
                                  .urls = Cache::urls(QStringLiteral("https://cdn.test/") + QLatin1StringView(name))};
        };
        backend.load(source("a.mp3"), 0, false);
        CHECK(backend.state() == BackendState::Loading);
        REQUIRE(pump(output, [&] { return backend.state() == BackendState::Playing; }));
        backend.setNext(source("b.mp3"));
        std::int64_t audible = 0;
        REQUIRE(pump(output, [&] { return !ended.isEmpty(); }, &audible));
        CHECK(advanced.size() == 1);
        CHECK(backend.state() == BackendState::Ended);
        CHECK(output.suspended);
        // Two 2-second tracks, minus the fade-in of the first.
        CHECK(audible == doctest::Approx(4.0 * kDevice.sampleRate).epsilon(0.05));
    }

    TEST_CASE("seeking reports the target at once and plays on from there; pausing suspends the device")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        cache.origin.serve(QStringLiteral("https://cdn.test/s.mp3"), {.body = fixture(QStringLiteral("sine.mp3"))});
        backend.load(
            {.info = trackInfo(QStringLiteral("s"), cache::StreamProtocol::Progressive, QStringLiteral("audio/mpeg")),
             .urls = Cache::urls(QStringLiteral("https://cdn.test/s.mp3"))},
            0, false);
        REQUIRE(pump(output, [&] { return backend.state() == BackendState::Playing; }));
        backend.seek(1500);
        CHECK(backend.position() == 1500);
        REQUIRE(pump(output, [&] { return backend.position() > 1600; }));
        backend.pause();
        CHECK(backend.state() == BackendState::Paused);
        REQUIRE(pump(output, [&] { return output.suspended; }));
        const std::int64_t at = backend.position();
        (void)output.pull(4800);
        CHECK(backend.position() == at);
        backend.play();
        CHECK_FALSE(output.suspended);
        CHECK(backend.state() == BackendState::Playing);
    }

    TEST_CASE("seeking back during a crossfade starts the next track over: its blended start is heard again")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy ended(&backend, &IPlaybackBackend::ended);
        for (const char* name : {"a.mp3", "b.mp3"}) {
            cache.origin.serve(QStringLiteral("https://cdn.test/") + QLatin1StringView(name),
                               {.body = fixture(QStringLiteral("sine.mp3"))});
        }
        const auto source = [](const char* name) {
            return PlaybackSource{.info = trackInfo(QLatin1StringView(name), cache::StreamProtocol::Progressive,
                                                    QStringLiteral("audio/mpeg")),
                                  .urls = Cache::urls(QStringLiteral("https://cdn.test/") + QLatin1StringView(name))};
        };
        backend.setCrossfade(1000);
        backend.load(source("a.mp3"), 0, false);
        std::int64_t audible = 0;
        REQUIRE(pump(output, [&] { return backend.state() == BackendState::Playing; }, &audible));
        backend.setNext(source("b.mp3"));
        // Half a second into the blend (it begins one second before a's end), back into a.
        REQUIRE(pump(output, [&] { return backend.position() > 1500; }, &audible));
        backend.seek(500);
        REQUIRE(pump(output, [&] { return !ended.isEmpty(); }, &audible));
        // a up to 1.5 s, then a from 0.5 s with the second blend, then the rest of b from its start: 4 s.
        CHECK(audible == doctest::Approx(4.0 * kDevice.sampleRate).epsilon(0.05));
    }

    TEST_CASE("loading the track the mixer just moved on to keeps it playing and reports no stale advance")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy advanced(&backend, &IPlaybackBackend::advanced);
        for (const char* name : {"a.mp3", "b.mp3"}) {
            cache.origin.serve(QStringLiteral("https://cdn.test/") + QLatin1StringView(name),
                               {.body = fixture(QStringLiteral("sine.mp3"))});
        }
        const auto source = [](const char* name) {
            return PlaybackSource{.info = trackInfo(QLatin1StringView(name), cache::StreamProtocol::Progressive,
                                                    QStringLiteral("audio/mpeg")),
                                  .urls = Cache::urls(QStringLiteral("https://cdn.test/") + QLatin1StringView(name))};
        };
        backend.load(source("a.mp3"), 0, false);
        REQUIRE(pump(output, [&] { return backend.state() == BackendState::Playing; }));
        backend.setNext(source("b.mp3"));
        REQUIRE(pump(output, [&] { return cache.origin.count() == 2; }));
        (void)test::waitUntil([] { return false; }, 300);  // b decodes ahead
        // The device drains a and goes on into b before the backend's tick has seen it (no event loop here).
        const std::int64_t left = 2500 - backend.position();
        for (std::int64_t pulled = 0; pulled < left * kDevice.sampleRate / 1000; pulled += 480) {
            (void)output.pull(480);
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(advanced.isEmpty());
        const int requests = cache.origin.count();
        backend.load(source("b.mp3"), 0, false);  // the caller moved its queue to b itself
        CHECK(advanced.isEmpty());
        CHECK(backend.position() > 0);  // b plays on instead of starting over
        CHECK(backend.state() == BackendState::Playing);
        CHECK(cache.origin.count() == requests);
    }

    TEST_CASE("a track that could not start for want of an output device plays once play is pressed again")
    {
        Cache cache;
        FakeOutput output;
        output.unavailable = true;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy failed(&backend, &IPlaybackBackend::failed);
        cache.origin.serve(QStringLiteral("https://cdn.test/s.mp3"), {.body = fixture(QStringLiteral("sine.mp3"))});
        backend.load(
            {.info = trackInfo(QStringLiteral("s"), cache::StreamProtocol::Progressive, QStringLiteral("audio/mpeg")),
             .urls = Cache::urls(QStringLiteral("https://cdn.test/s.mp3"))},
            0, false);
        REQUIRE(failed.size() == 1);
        CHECK(failed.first().first().value<Error>().code == ErrorCode::AudioOutputFailed);
        CHECK(backend.state() == BackendState::Failed);
        output.unavailable = false;  // the device is back
        backend.play();
        CHECK(pump(output, [&] { return backend.state() == BackendState::Playing; }, nullptr, 5000));
        CHECK(cache.origin.count() > 0);
    }

    TEST_CASE("a device lost with none to replace it, then one with another rate: play decodes again for it")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy ended(&backend, &IPlaybackBackend::ended);
        cache.origin.serve(QStringLiteral("https://cdn.test/s.mp3"), {.body = fixture(QStringLiteral("sine.mp3"))});
        backend.load(
            {.info = trackInfo(QStringLiteral("s"), cache::StreamProtocol::Progressive, QStringLiteral("audio/mpeg")),
             .urls = Cache::urls(QStringLiteral("https://cdn.test/s.mp3"))},
            0, false);
        REQUIRE(pump(output, [&] { return backend.position() > 300; }));
        output.unavailable = true;  // the only device disappears: the restart cannot open another
        output.loseDevice();
        REQUIRE(backend.state() == BackendState::Failed);
        output.unavailable = false;
        output.setFormat({.sampleRate = 44100, .channels = 2});  // the new default runs at 44.1 kHz
        backend.play();
        std::int64_t audible = 0;
        CHECK(pump(output, [&] { return !ended.isEmpty(); }, &audible, 8000));
        CHECK(audible > 44100);
        CHECK(backend.state() == BackendState::Ended);
    }

    TEST_CASE("seeking after a network failure plays on from the target and leaves the failed state")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy ended(&backend, &IPlaybackBackend::ended);
        QSignalSpy failed(&backend, &IPlaybackBackend::failed);
        cache.origin.serve(QStringLiteral("https://cdn.test/s.mp3"), {.body = fixture(QStringLiteral("sine.mp3"))});
        cache.origin.setOffline(true);
        backend.load(
            {.info = trackInfo(QStringLiteral("s"), cache::StreamProtocol::Progressive, QStringLiteral("audio/mpeg")),
             .urls = Cache::urls(QStringLiteral("https://cdn.test/s.mp3"))},
            0, false);
        REQUIRE(pump(output, [&] { return !failed.isEmpty(); }));
        REQUIRE(backend.state() == BackendState::Failed);
        cache.origin.setOffline(false);
        backend.seek(500);  // a click on the waveform
        CHECK(backend.state() != BackendState::Failed);
        CHECK(pump(output, [&] { return !ended.isEmpty(); }, nullptr, 8000));
        CHECK(backend.state() == BackendState::Ended);
    }

    TEST_CASE("a cache entry reset while it plays (the server sent different media) is opened again and plays")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy ended(&backend, &IPlaybackBackend::ended);
        QSignalSpy failed(&backend, &IPlaybackBackend::failed);
        const QString url = QStringLiteral("https://cdn.test/changed.mp3");
        cache.origin.serve(url, {.body = fixture(QStringLiteral("sine.mp3")), .etag = "\"1\""});
        // The first response stops at 8000 bytes until the test lets it go on, and is then cut; the cache asks again
        // a moment later. Holding it keeps the retry from starting before the origin serves other media.
        cache.origin.failAfter(8001);
        cache.origin.pauseAfter(8000);
        backend.load({.info = trackInfo(QStringLiteral("changed"), cache::StreamProtocol::Progressive,
                                        QStringLiteral("audio/mpeg")),
                      .urls = Cache::urls(url)},
                     0, false);
        REQUIRE(test::waitUntil([&] { return cache.origin.count() == 1; }));
        (void)test::waitUntil([] { return false; }, 100);
        REQUIRE(cache.origin.count() == 1);
        // The retry gets other media: the cache resets the entry under the reader the voice decodes from.
        cache.origin.serve(url, {.body = fixture(QStringLiteral("sine.mp3")), .etag = "\"2\""});
        cache.origin.failAfter(std::nullopt);
        cache.origin.pauseAfter(std::nullopt);
        REQUIRE(pump(output, [&] { return !ended.isEmpty() || !failed.isEmpty(); }));
        CHECK_MESSAGE(failed.isEmpty(),
                      (failed.isEmpty() ? std::string() : failed.first().first().value<Error>().describe()));
        CHECK(ended.size() == 1);
    }

    TEST_CASE("replay and a backward seek come from the cache with zero requests; a DRM source never writes")
    {
        Cache cache;
        FakeOutput output;
        NativeBackend backend(*cache.audio, output);
        QSignalSpy ended(&backend, &IPlaybackBackend::ended);
        QSignalSpy failed(&backend, &IPlaybackBackend::failed);
        const QString url = QStringLiteral("https://cdn.test/replay.mp3?signature=1");
        cache.origin.serve(url, {.body = fixture(QStringLiteral("sine.mp3"))});
        const PlaybackSource source{.info = trackInfo(QStringLiteral("replay"), cache::StreamProtocol::Progressive,
                                                      QStringLiteral("audio/mpeg")),
                                    .urls = Cache::urls(url)};

        backend.load(source, 0, false);
        REQUIRE(pump(output, [&] { return !ended.isEmpty(); }));
        const int requests = cache.origin.count();
        CHECK(requests > 0);

        backend.stop();
        ended.clear();
        backend.load(source, 0, false);
        REQUIRE(pump(output, [&] { return backend.position() > 1000; }));
        backend.seek(200);
        REQUIRE(pump(output, [&] { return !ended.isEmpty(); }));
        CHECK(cache.origin.count() == requests);

        cache::TrackInfo protectedInfo =
            trackInfo(QStringLiteral("drm"), cache::StreamProtocol::Hls, QStringLiteral("audio/mp4"));
        protectedInfo.drm = true;
        backend.load({.info = protectedInfo, .urls = Cache::urls(QStringLiteral("https://cdn.test/drm.m3u8"))}, 0,
                     false);
        REQUIRE(test::waitUntil([&] { return !failed.isEmpty(); }));
        CHECK(failed.first().first().value<Error>().code == ErrorCode::NotCacheable);
        CHECK(cache.origin.count() == requests);
        // Entries live in a two-character shard: <audio>/<name[0..2)>/<name>.
        const QByteArray name = protectedInfo.key.name();
        CHECK_FALSE(QFileInfo::exists(cache.layout.audio() + u'/' + QString::fromLatin1(name.first(2)) + u'/' +
                                      QString::fromLatin1(name)));
    }
}

// --- Controller ----------------------------------------------------------------------------------

TEST_SUITE("media.controller")
{
    TEST_CASE("a list plays from the chosen track; without a protected player protected tracks are skipped")
    {
        Player player;
        QSignalSpy problems(player.controller.get(), &PlaybackController::problem);
        player.controller->playTracks({apiTrack(1), apiTrack(2, true), apiTrack(3)}, 0, QStringLiteral("Mix"));
        REQUIRE(player.backend.loads.size() == 1);
        CHECK(player.loadedId(0) == u"1");
        CHECK(player.backend.loads[0].info.context == u"Mix");
        CHECK(player.controller->title() == u"Track 1");
        CHECK(player.controller->playing());

        // Nothing is prepared until the end is near; then the protected item cannot be, and the end skips it.
        CHECK_FALSE(player.backend.next.has_value());
        player.backend.setPosition(190'000);
        CHECK_FALSE(player.backend.next.has_value());
        Q_EMIT player.backend.ended();
        REQUIRE(player.backend.loads.size() == 2);
        CHECK(player.loadedId(1) == u"3");
        REQUIRE(problems.size() == 1);
        CHECK(problems.first().first().toInt() == static_cast<int>(ErrorCode::ProtectedPlayback));
    }

    TEST_CASE("protected tracks play in the protected backend, resolved afresh and never prefetched")
    {
        Player player({}, {}, true);
        player.client.handler = [](const api::ApiRequest& request) -> Result<QByteArray> {
            CHECK(request.cache == net::CacheMode::Bypass);
            CHECK(request.url.query().contains(u"track_authorization=auth-2"));
            return QByteArray(R"({"url":"https://playback.media-streaming.soundcloud.cloud/cenc/x/playlist.m3u8",)"
                              R"("licenseAuthToken":"token-2"})");
        };
        player.controller->playTracks({apiTrack(1), apiTrack(2, true), apiTrack(3)}, 0, {});
        REQUIRE(player.backend.loads.size() == 1);
        CHECK(player.protectedBackend.loads.empty());

        // Near the end the protected item is handed to its backend only to warm up; the native one gets nothing.
        player.backend.setPosition(190'000);
        CHECK_FALSE(player.backend.next.has_value());
        REQUIRE(player.protectedBackend.next.has_value());
        CHECK(player.protectedBackend.next->info.drm);

        Q_EMIT player.backend.ended();
        REQUIRE(player.protectedBackend.loads.size() == 1);
        CHECK(player.backend.state() == BackendState::Idle);  // the other backend was stopped
        const PlaybackSource& source = player.protectedBackend.loads[0];
        CHECK(source.info.drm);
        CHECK_FALSE(source.urls);
        REQUIRE(source.protectedStream);
        std::optional<Result<api::ProtectedStream>> stream;
        QObject context;
        source.protectedStream(&context, [&](Result<api::ProtectedStream> answer) { stream = std::move(answer); });
        REQUIRE(test::waitUntil([&] { return stream.has_value(); }));
        REQUIRE(stream->has_value());
        CHECK((*stream)->licenseToken == u"token-2");

        // Its events speak for the current track; the native backend's no longer do.
        player.protectedBackend.setPosition(5000);
        CHECK(player.controller->position() == 5000);
        player.backend.setPosition(99'000);
        CHECK(player.controller->position() == 5000);
        Q_EMIT player.protectedBackend.ended();
        REQUIRE(player.backend.loads.size() == 2);
        CHECK(player.loadedId(1) == u"3");

        // Turned off: reported and skipped.
        REQUIRE(player.store.setUserValue(settings::keys::ProtectedEnabled, false));
        QSignalSpy problems(player.controller.get(), &PlaybackController::problem);
        player.controller->playTracks({apiTrack(4, true), apiTrack(5)}, 0, {});
        REQUIRE(problems.size() == 1);
        CHECK(problems.first().first().toInt() == static_cast<int>(ErrorCode::ProtectedPlayback));
        CHECK(player.loadedId(2) == u"5");
    }

    TEST_CASE("the queue follows its list: new tracks join (shuffled among the upcoming), lost ones leave")
    {
        Player player;
        models::CollectionModel model(player.client);
        const auto entries = [](api::Id first, api::Id last, std::initializer_list<api::Id> skip = {}) {
            std::vector<api::Entry> out;
            for (api::Id id = first; id <= last; ++id) {
                if (std::ranges::find(skip, id) == skip.end()) {
                    out.push_back({.item = apiTrack(id), .at = {}, .repostedBy = std::nullopt});
                }
            }
            return out;
        };
        const auto queued = [&player] {
            std::vector<api::Id> ids;
            for (const QueueItem& item : player.controller->queue().items()) {
                ids.push_back(item.track.id);
            }
            return ids;
        };
        model.setEntries(entries(1, 3));
        player.controller->playCollection(&model, 0, QStringLiteral("Likes"));
        REQUIRE(queued() == std::vector<api::Id>{1, 2, 3});
        model.applyEntries(entries(1, 5));  // the rest of the list arrived
        REQUIRE(test::waitUntil([&] { return queued().size() == 5; }));
        CHECK(queued() == std::vector<api::Id>{1, 2, 3, 4, 5});
        model.applyEntries(entries(1, 5, {2}));  // unliked meanwhile
        REQUIRE(test::waitUntil([&] { return queued().size() == 4; }));
        CHECK(queued() == std::vector<api::Id>{1, 3, 4, 5});
        model.applyEntries(entries(3, 5));  // the one playing stays
        test::waitUntil([] { return false; }, 100);
        CHECK(queued() == std::vector<api::Id>{1, 3, 4, 5});

        // Shuffled: later tracks land at random places after the current one, each once.
        model.setEntries(entries(1, 3));
        player.controller->shufflePlay(&model, QStringLiteral("Likes"));
        const api::Id current = player.controller->currentTrack()->id;
        model.applyEntries(entries(1, 40));
        REQUIRE(test::waitUntil([&] { return queued().size() == 40; }));
        std::vector<api::Id> ids = queued();
        CHECK(ids[static_cast<std::size_t>(player.controller->queue().current())] == current);
        CHECK(player.controller->queue().current() <= 2);  // nothing new went before it
        std::vector<api::Id> sorted = ids;
        std::ranges::sort(sorted);
        CHECK(std::ranges::adjacent_find(sorted) == sorted.end());
        CHECK_FALSE(std::ranges::is_sorted(ids));  // 37 new tracks in order would be a 1 in 37! chance

        // A queue started elsewhere stops following.
        player.controller->playTracks({apiTrack(99)}, 0, {});
        model.applyEntries(entries(1, 45));
        test::waitUntil([] { return false; }, 100);
        CHECK(queued() == std::vector<api::Id>{99});
    }

    TEST_CASE("a followed list repointed to other contents (a new search, a refresh) stops being followed")
    {
        Player player;
        models::CollectionModel model(player.client);
        const auto entries = [](api::Id first, api::Id last) {
            std::vector<api::Entry> out;
            for (api::Id id = first; id <= last; ++id) {
                out.push_back({.item = apiTrack(id), .at = {}, .repostedBy = std::nullopt});
            }
            return out;
        };
        const auto queued = [&player] {
            std::vector<api::Id> ids;
            for (const QueueItem& item : player.controller->queue().items()) {
                ids.push_back(item.track.id);
            }
            return ids;
        };
        model.setEntries(entries(1, 3));
        player.controller->playCollection(&model, 0, QStringLiteral("Search"));
        REQUIRE(queued() == std::vector<api::Id>{1, 2, 3});
        model.setEntries(entries(10, 12));  // clear + append, as a new search does
        test::waitUntil([] { return false; }, 100);
        CHECK(queued() == std::vector<api::Id>{1, 2, 3});
        model.applyEntries(entries(20, 22));
        test::waitUntil([] { return false; }, 100);
        CHECK(queued() == std::vector<api::Id>{1, 2, 3});

        // A paged list refreshed from page one (History's refresh) is not followed afterwards either.
        player.client.handler = [](const api::ApiRequest& /*request*/) -> Result<QByteArray> {
            return QByteArray(R"({"collection":[{"kind":"track","id":1,"title":"x"}],"next_href":null})");
        };
        models::CollectionModel paged(player.client);
        paged.setEntries(entries(1, 3));
        player.controller->playCollection(&paged, 0, QStringLiteral("History"));
        paged.setSource([](int limit) { return api::endpoints::history(limit); }, 2);  // page one: track 1 only
        REQUIRE(test::waitUntil([&] { return paged.count() == 1; }));
        test::waitUntil([] { return false; }, 100);
        CHECK(queued() == std::vector<api::Id>{1, 2, 3});
    }

    TEST_CASE("saved (stale) tracks are fetched again before they play, and play as saved when that fails")
    {
        api::Track fresh = apiTrack(7);
        fresh.trackAuthorization = QStringLiteral("fresh");
        Player player({}, {{7, fresh}});
        api::Track saved = apiTrack(7);
        saved.trackAuthorization = QStringLiteral("old");
        saved.stale = true;
        api::Track unknown = apiTrack(8);
        unknown.stale = true;
        player.controller->playTracks({saved, unknown}, 0, {});
        REQUIRE(test::waitUntil([&] { return player.backend.loads.size() == 1; }));
        const QueueItem* now = player.controller->queue().currentItem();
        REQUIRE(now != nullptr);
        CHECK_FALSE(now->track.stale);
        CHECK(now->track.trackAuthorization == u"fresh");
        player.controller->next();
        REQUIRE(test::waitUntil([&] { return player.backend.loads.size() == 2; }));
        CHECK(player.loadedId(1) == u"8");
    }

    TEST_CASE("a pause while the current track is still being looked up keeps it paused when it loads")
    {
        Player player({}, {{7, apiTrack(7)}});
        api::Track saved = apiTrack(7);
        saved.stale = true;
        player.controller->playTracks({saved}, 0, {});
        CHECK(player.controller->playing());
        player.controller->pause();  // the lookup answers queued, so this comes first
        CHECK_FALSE(player.controller->playing());
        REQUIRE(test::waitUntil([&] { return player.backend.loads.size() == 1; }));
        CHECK(player.backend.state() == BackendState::Paused);
        CHECK_FALSE(player.controller->playing());
    }

    TEST_CASE("an autoplay answer that arrives after another queue was started is dropped")
    {
        Player player;
        player.client.handler = [](const api::ApiRequest& request) -> Result<QByteArray> {
            if (request.url.path().contains(u"/related")) {
                return QByteArray(R"({"collection":[{"kind":"track","id":60,"title":"x"},)"
                                  R"({"kind":"track","id":61,"title":"y"}],"next_href":null})");
            }
            return fail(ErrorCode::NotFound, "unexpected");
        };
        const auto queued = [&player] {
            std::vector<api::Id> ids;
            for (const QueueItem& item : player.controller->queue().items()) {
                ids.push_back(item.track.id);
            }
            return ids;
        };
        player.controller->playTracks({apiTrack(1)}, 0, {});
        Q_EMIT player.backend.ended();  // the end of the queue: related tracks are asked for
        REQUIRE(player.client.requests.size() == 1);
        player.controller->playTracks({apiTrack(50), apiTrack(51)}, 0, {});
        test::waitUntil([] { return false; }, 100);
        CHECK(player.controller->trackId() == u"50");
        CHECK(queued() == std::vector<api::Id>{50, 51});
        CHECK(player.controller->playing());

        // An empty answer does not mark the new queue as ended either.
        player.client.handler = [](const api::ApiRequest& /*request*/) -> Result<QByteArray> {
            return QByteArray(R"({"collection":[],"next_href":null})");
        };
        player.controller->playTracks({apiTrack(2)}, 0, {});
        Q_EMIT player.backend.ended();
        player.controller->playTracks({apiTrack(70)}, 0, {});
        test::waitUntil([] { return false; }, 100);
        CHECK(player.controller->trackId() == u"70");
        CHECK(player.controller->playing());

        // Answered for the queue it was asked for, it still continues it.
        player.client.handler = [](const api::ApiRequest& /*request*/) -> Result<QByteArray> {
            return QByteArray(R"({"collection":[{"kind":"track","id":80,"title":"x"}],"next_href":null})");
        };
        Q_EMIT player.backend.ended();
        REQUIRE(test::waitUntil([&] { return player.controller->trackId() == u"80"; }));
    }

    TEST_CASE("the backend's gapless advance moves the queue without loading again")
    {
        Player player;
        player.controller->playTracks({apiTrack(1), apiTrack(2)}, 0, {});
        player.backend.setPosition(180'000);
        REQUIRE(player.backend.next.has_value());
        CHECK(player.backend.next->info.key.trackId == u"2");
        QSignalSpy changed(player.controller.get(), &PlaybackController::trackChanged);
        Q_EMIT player.backend.advanced();
        CHECK(player.controller->queue().current() == 1);
        CHECK(player.controller->trackId() == u"2");
        CHECK(player.backend.loads.size() == 1);
        CHECK_FALSE(changed.isEmpty());
    }

    TEST_CASE("previous restarts a track after a few seconds, otherwise goes back")
    {
        Player player;
        player.controller->playTracks({apiTrack(1), apiTrack(2)}, 1, {});
        player.backend.setPosition(10'000);
        player.controller->previous();
        CHECK(player.backend.seeks == std::vector<std::int64_t>{0});
        CHECK(player.controller->trackId() == u"2");
        player.backend.setPosition(1000);
        player.controller->previous();
        CHECK(player.controller->trackId() == u"1");
        CHECK(player.loadedId(player.backend.loads.size() - 1) == u"1");
    }

    TEST_CASE("tracks known only by id are fetched before they play")
    {
        Player player;
        api::Track stub;
        stub.id = 7;
        stub.stub = true;
        player.client.known.emplace(7, apiTrack(7));
        player.controller->playTracks({stub}, 0, {});
        CHECK(player.backend.loads.empty());
        CHECK(player.controller->loading());
        REQUIRE(test::waitUntil([&] { return !player.backend.loads.empty(); }));
        CHECK(player.loadedId(0) == u"7");
        CHECK(player.controller->title() == u"Track 7");
    }

    TEST_CASE("a track known only by id is announced once it is fetched, with its title")
    {
        Player player;
        REQUIRE(player.store.setUserValue(settings::keys::TrackNotifications, true));
        ui::TrackNotifier notifier(*player.controller, player.store, nullptr, [] { return false; });
        std::vector<std::pair<QString, QString>> sent;
        notifier.setSender(
            [&](const QString& title, const QString& artist, const QString&) { sent.emplace_back(title, artist); });
        api::Track stub;
        stub.id = 7;
        stub.stub = true;
        player.client.known.emplace(7, apiTrack(7));
        player.controller->playTracks({stub}, 0, {});
        REQUIRE(test::waitUntil([&] { return !player.backend.loads.empty(); }));
        QCoreApplication::processEvents();
        REQUIRE(sent.size() == 1);
        CHECK(sent.front().first == u"Track 7");
        CHECK(sent.front().second == u"Artist");
    }

    TEST_CASE("a following track the lookup does not return is asked for once, then left to be skipped")
    {
        Player player;
        api::Track stub;
        stub.id = 2;
        stub.stub = true;  // deleted or private: /tracks?ids= leaves it out
        player.controller->playTracks({apiTrack(1), stub}, 0, {});
        REQUIRE(player.backend.loads.size() == 1);
        test::waitUntil([] { return false; }, 100);  // the hydration playTracks starts
        const int before = player.client.lookups;
        player.backend.setPosition(190'000);
        test::waitUntil([] { return false; }, 300);
        CHECK(player.client.lookups - before <= 1);
        CHECK_FALSE(player.backend.next.has_value());
    }

    TEST_CASE("seeking back before the duration is known stops at the start")
    {
        Player player({}, {{7, apiTrack(7)}});
        api::Track stub;
        stub.id = 7;
        stub.stub = true;  // no duration until the lookup answers
        player.controller->playTracks({stub}, 0, {});
        QSignalSpy seeked(player.controller.get(), &PlaybackController::seeked);
        player.controller->seekBy(-5000);
        REQUIRE(seeked.size() == 1);
        CHECK(seeked.first().first().toLongLong() == 0);
        REQUIRE(test::waitUntil([&] { return !player.backend.loads.empty(); }));
        CHECK(player.backend.startPositions[0] == 0);
    }

    TEST_CASE("skipping an unplayable track keeps playback paused when it was paused")
    {
        Player player;
        player.controller->playTracks({apiTrack(1), apiTrack(2, true), apiTrack(3), apiTrack(4), apiTrack(5)}, 0, {});
        player.controller->pause();
        player.controller->next();  // onto the protected track, which cannot play here
        REQUIRE(player.backend.loads.size() == 2);
        CHECK(player.loadedId(1) == u"3");
        CHECK(player.backend.state() == BackendState::Paused);
        CHECK_FALSE(player.controller->playing());

        // A paused load that fails is skipped paused too; once play was pressed, the skip plays on.
        Q_EMIT player.backend.failed(Error{.code = ErrorCode::NotFound, .detail = "gone"});
        REQUIRE(player.backend.loads.size() == 3);
        CHECK(player.loadedId(2) == u"4");
        CHECK(player.backend.state() == BackendState::Paused);
        player.controller->play();
        Q_EMIT player.backend.failed(Error{.code = ErrorCode::NotFound, .detail = "gone"});
        REQUIRE(player.backend.loads.size() == 4);
        CHECK(player.loadedId(3) == u"5");
        CHECK(player.backend.state() == BackendState::Playing);
        CHECK(player.controller->playing());
    }

    TEST_CASE("a following track that is looked up first disarms the one prepared before it")
    {
        Player player({}, {{3, apiTrack(3)}});
        api::Track saved = apiTrack(3);
        saved.stale = true;
        player.controller->playTracks({apiTrack(1), apiTrack(2), saved}, 0, {});
        player.backend.setPosition(190'000);
        REQUIRE(player.backend.next.has_value());
        CHECK(player.backend.next->info.key.trackId == u"2");
        player.controller->moveQueueItem(2, 1);  // the saved track now follows: it is looked up first
        CHECK_FALSE(player.backend.next.has_value());
        REQUIRE(test::waitUntil([&] { return player.backend.next.has_value(); }));
        CHECK(player.backend.next->info.key.trackId == u"3");
    }

    TEST_CASE("stream URLs are resolved through the API when the cache asks, with the track authorization")
    {
        Player player;
        player.client.handler = [](const api::ApiRequest& request) -> Result<QByteArray> {
            if (request.url.path().endsWith(u"/stream/hls")) {
                return QByteArray(R"({"url":"https://cf-hls-media.sndcdn.com/playlist/x.m3u8?sig=1"})");
            }
            return fail(ErrorCode::NotFound, "unexpected");
        };
        player.controller->playTracks({apiTrack(5)}, 0, {});
        REQUIRE(player.backend.loads.size() == 1);
        CHECK(player.client.requests.empty());
        std::optional<Result<QUrl>> url;
        player.backend.loads[0].urls(false, [&](Result<QUrl> r) { url = std::move(r); });
        REQUIRE(test::waitUntil([&] { return url.has_value(); }));
        REQUIRE(*url);
        CHECK((*url)->host() == u"cf-hls-media.sndcdn.com");
        REQUIRE(player.client.requests.size() == 1);
        CHECK(player.client.requests[0].query().contains(QStringLiteral("track_authorization=auth-5")));
    }

    TEST_CASE("volume follows a loudness curve, mute is separate, and both survive a restart")
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("state/session.json"));
        {
            Player player(path);
            player.controller->setVolume(0.5);
            CHECK(player.backend.gain == doctest::Approx(0.125));
            player.controller->setMuted(true);
            CHECK(player.backend.gain == doctest::Approx(0.0));
            player.controller->setRepeat(QStringLiteral("all"));
            player.controller->setShuffle(true);
        }
        Player again(path);
        CHECK(again.controller->volume() == doctest::Approx(0.5));
        CHECK(again.controller->muted());
        CHECK(again.controller->repeat() == u"all");
        CHECK(again.controller->shuffle());

        // Without "remember volume", every session starts at the configured level.
        settings::SettingsStore store(settings::Schema::builtin());
        REQUIRE(store.setUserValue(settings::keys::RememberVolume, false));
        REQUIRE(store.setUserValue(settings::keys::StartupVolume, 40));
        FakeClient client;
        FakeBackend backend;
        PlaybackController controller({.settings = store, .api = client, .native = backend, .statePath = path});
        CHECK(controller.volume() == doctest::Approx(0.4));
    }

    TEST_CASE("a volume that is not a number (an MPRIS client may send one) leaves the volume as it was")
    {
        Player player;
        player.controller->setVolume(0.5);
        player.controller->setVolume(std::numeric_limits<double>::quiet_NaN());
        CHECK(player.controller->volume() == doctest::Approx(0.5));
        CHECK(player.backend.gain == doctest::Approx(0.125));
        player.controller->setVolume(std::numeric_limits<double>::infinity());
        CHECK(player.controller->volume() == doctest::Approx(0.5));
    }

    TEST_CASE("the queue, the track and the position come back paused after a restart")
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("session.json"));
        {
            Player player(path);
            player.controller->playTracks({apiTrack(1), apiTrack(2), apiTrack(3)}, 1, QStringLiteral("Mix"));
            player.backend.setPosition(42'000);
        }
        // The tracks are looked up again (by id) when the next session starts.
        Player restored(path, {{1, apiTrack(1)}, {2, apiTrack(2)}, {3, apiTrack(3)}});
        REQUIRE(test::waitUntil([&] { return restored.controller->hasTrack(); }));
        CHECK(restored.controller->trackId() == u"2");
        CHECK(restored.controller->context() == u"Mix");
        CHECK(restored.controller->queue().size() == 3);
        CHECK(restored.controller->position() == 42'000);
        CHECK_FALSE(restored.controller->playing());
        CHECK(restored.backend.loads.empty());  // nothing plays until asked
        restored.controller->play();
        REQUIRE(restored.backend.loads.size() == 1);
        CHECK(restored.backend.startPositions[0] == 42'000);
    }

    TEST_CASE("a queue that played to its end plays its last track from the start after a restart")
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("session.json"));
        {
            Player player(path);
            REQUIRE(player.store.setUserValue(settings::keys::Autoplay, false));
            player.controller->playTracks({apiTrack(1)}, 0, {});
            Q_EMIT player.backend.ended();
            REQUIRE(player.controller->position() == 200'000);
        }
        Player restored(path, {{1, apiTrack(1)}});
        REQUIRE(test::waitUntil([&] { return restored.controller->hasTrack(); }));
        CHECK(restored.controller->position() == 0);
        restored.controller->play();
        REQUIRE(restored.backend.loads.size() == 1);
        CHECK(restored.backend.startPositions[0] == 0);
    }

    TEST_CASE("a saved queue that could not be looked up (offline) is kept for the next start")
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("session.json"));
        {
            Player player(path);
            player.controller->playTracks({apiTrack(1), apiTrack(2), apiTrack(3)}, 1, QStringLiteral("Mix"));
            player.backend.setPosition(42'000);
        }
        {
            Player offline(path, {{1, apiTrack(1)}, {2, apiTrack(2)}, {3, apiTrack(3)}});
            offline.client.failLookups = true;
            REQUIRE(test::waitUntil([&] { return offline.client.lookups == 1; }));
            test::waitUntil([] { return false; }, 100);  // the failed answer arrives
            CHECK_FALSE(offline.controller->hasTrack());
            offline.controller->setVolume(0.3);  // saves the session
        }
        {
            Player early(path, {{1, apiTrack(1)}, {2, apiTrack(2)}, {3, apiTrack(3)}});  // quit before the answer
        }
        Player restored(path, {{1, apiTrack(1)}, {2, apiTrack(2)}, {3, apiTrack(3)}});
        REQUIRE(test::waitUntil([&] { return restored.controller->hasTrack(); }));
        CHECK(restored.controller->trackId() == u"2");
        CHECK(restored.controller->context() == u"Mix");
        CHECK(restored.controller->queue().size() == 3);
        CHECK(restored.controller->position() == 42'000);
        CHECK(restored.controller->volume() == doctest::Approx(0.3));
    }

    TEST_CASE("the crossfade setting reaches the backend live")
    {
        Player player;
        CHECK(player.backend.crossfade == 0);
        REQUIRE(player.store.setUserValue(settings::keys::Crossfade, 6));
        CHECK(player.backend.crossfade == 6000);
    }
}

// --- MPRIS, session file, waveform ------------------------------------------------------------------

#ifdef NOCTARA_OS_LINUX
TEST_SUITE("media.mpris")
{
    TEST_CASE("metadata uses MPRIS types and a local cover file")
    {
        const QVariantMap map = mprisMetadata({.id = QStringLiteral("123"),
                                               .title = QStringLiteral("Ночь"),
                                               .artist = QStringLiteral("Artist"),
                                               .album = QStringLiteral("Set"),
                                               .durationMs = 2500,
                                               .artFile = QStringLiteral("/run/user/1/noctara/cover.png"),
                                               .url = QStringLiteral("https://soundcloud.com/a/b")});
        CHECK(map.value(QStringLiteral("mpris:trackid")).value<QDBusObjectPath>().path() == u"/org/noctara/track/t123");
        CHECK(map.value(QStringLiteral("mpris:length")).toLongLong() == 2'500'000);
        CHECK(map.value(QStringLiteral("xesam:title")).toString() == u"Ночь");
        CHECK(map.value(QStringLiteral("xesam:artist")).toStringList() == QStringList{QStringLiteral("Artist")});
        CHECK(map.value(QStringLiteral("mpris:artUrl")).toString() == u"file:///run/user/1/noctara/cover.png");
        CHECK(mprisMetadata({}).value(QStringLiteral("mpris:trackid")).value<QDBusObjectPath>().path() ==
              u"/org/mpris/MediaPlayer2/TrackList/NoTrack");
        CHECK(mprisTrackPath(QStringLiteral("a-b.c")).path() == u"/org/noctara/track/ta_b_c");
    }

    TEST_CASE("every Player property that changes with the track is sent when the track changes")
    {
        Player player;
        MprisService service(*player.controller, nullptr);
        auto* adaptor = service.findChild<MprisPlayerAdaptor*>();
        REQUIRE(adaptor != nullptr);
        const auto snapshot = [&] {
            QVariantMap values;
            const QMetaObject* meta = adaptor->metaObject();
            for (int i = meta->propertyOffset(); i < meta->propertyCount(); ++i) {
                values.insert(QString::fromLatin1(meta->property(i).name()), meta->property(i).read(adaptor));
            }
            return values;
        };
        const QVariantMap before = snapshot();
        player.controller->playTracks({apiTrack(1), apiTrack(2)}, 0, {});
        REQUIRE(player.controller->hasTrack());
        const QVariantMap after = snapshot();
        const QVariantMap sent = service.trackProperties();
        // PlaybackStatus goes out with the state change; Position never emits a change.
        for (const QString& name : after.keys()) {
            if (name == u"PlaybackStatus" || name == u"Position" || after.value(name) == before.value(name)) {
                continue;
            }
            CAPTURE(name);
            CHECK(sent.contains(name));
        }
        for (const QString& name : {QStringLiteral("CanPlay"), QStringLiteral("CanPause"), QStringLiteral("CanSeek")}) {
            CAPTURE(name);
            CHECK(sent.value(name) == QVariant(true));
            CHECK(after.value(name) == QVariant(true));
        }
    }

    TEST_CASE("SetPosition seeks within the track and ignores a position past its end")
    {
        Player player;
        MprisService service(*player.controller, nullptr);
        auto* adaptor = service.findChild<MprisPlayerAdaptor*>();
        REQUIRE(adaptor != nullptr);
        player.controller->playTracks({apiTrack(1), apiTrack(2)}, 0, {});
        REQUIRE(player.controller->duration() == 200'000);
        const QDBusObjectPath current = mprisTrackPath(player.controller->trackId());
        adaptor->SetPosition(current, 201'000'000LL);  // as the specification asks: no operation
        CHECK(player.backend.seeks.empty());
        CHECK(player.controller->trackId() == u"1");
        adaptor->SetPosition(current, 200'000'000LL);  // the very end is still within the track
        CHECK(player.backend.seeks == std::vector<std::int64_t>{200'000});
        adaptor->SetPosition(current, 1'500'000LL);
        CHECK(player.backend.seeks == std::vector<std::int64_t>{200'000, 1500});
    }

    TEST_CASE("Seek clamps extreme offsets without overflowing the target")
    {
        Player player;
        MprisService service(*player.controller, nullptr);
        auto* adaptor = service.findChild<MprisPlayerAdaptor*>();
        REQUIRE(adaptor != nullptr);
        player.controller->playTracks({apiTrack(1), apiTrack(2)}, 0, {});
        adaptor->Seek(std::numeric_limits<qlonglong>::max());
        CHECK(player.controller->trackId() == u"2");
        adaptor->Seek(std::numeric_limits<qlonglong>::min());
        CHECK(player.backend.seeks == std::vector<std::int64_t>{0});
    }

    TEST_CASE("a cover asked for twice at once is kept once, so a later eviction never deletes its current file")
    {
        QTemporaryDir dir;
        test::FakeOrigin origin;
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::magenta);
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        const auto url = [](char name) {
            return QStringLiteral("https://img.test/") + QLatin1Char(name) + QStringLiteral(".png");
        };
        for (const char name : {'a', 'b', 'c', 'd'}) {
            origin.serve(url(name), {.body = png, .type = "image/png"});
        }
        cache::ImageCache images(origin, cache::FileOps::posix(), 16 << 20);
        CoverFiles covers(images, dir.filePath(QStringLiteral("covers-1")));
        const auto fetch = [&](char name) {
            std::optional<QString> path;
            covers.request(url(name), [&](const QString& file) { path = file; });
            REQUIRE(test::waitUntil([&] { return path.has_value(); }));
            return *path;
        };
        // MPRIS and the notification both ask for the new track's cover in the same track change.
        int answered = 0;
        covers.request(url('a'), [&](const QString&) { ++answered; });
        covers.request(url('a'), [&](const QString&) { ++answered; });
        REQUIRE(test::waitUntil([&] { return answered == 2; }));
        for (const char name : {'b', 'c', 'd'}) {
            CHECK(QFileInfo::exists(fetch(name)));
        }
        const QString again = fetch('a');
        REQUIRE_FALSE(again.isEmpty());
        CHECK(QFileInfo::exists(again));
    }
}

TEST_SUITE("media.others")
{
    TEST_CASE("another player starting counts once; Noctara's own status and proxies never do")
    {
        OtherPlayers others(QDBusConnection(QStringLiteral("noctara-test-no-bus")));  // not connected
        QSignalSpy started(&others, &OtherPlayers::startedPlaying);
        const auto announce = [&] {
            others.noteOwner(QStringLiteral("org.mpris.MediaPlayer2.firefox.instance_1"), QStringLiteral(":1.40"));
            others.noteOwner(QStringLiteral("org.mpris.MediaPlayer2.playerctld"), QStringLiteral(":1.41"));
        };
        announce();
        others.reportStatus(QStringLiteral(":1.40"), QStringLiteral("Playing"));
        CHECK(started.isEmpty());  // the setting is off

        others.setEnabled(true);
        announce();
        others.reportStatus(QStringLiteral(":1.40"), QStringLiteral("Playing"));
        REQUIRE(started.size() == 1);
        CHECK(started.at(0).at(0).toString() == u"org.mpris.MediaPlayer2.firefox.instance_1");
        // Still playing (a new video, metadata sent again): not a new start.
        others.reportStatus(QStringLiteral(":1.40"), QStringLiteral("Playing"));
        CHECK(started.size() == 1);
        others.reportStatus(QStringLiteral(":1.40"), QStringLiteral("Paused"));
        others.reportStatus(QStringLiteral(":1.40"), QStringLiteral("Playing"));
        CHECK(started.size() == 2);

        // playerctld mirrors whichever player is active, Noctara included.
        others.reportStatus(QStringLiteral(":1.41"), QStringLiteral("Playing"));
        // A connection without an MPRIS name is no player; once it announces one, it counts.
        others.reportStatus(QStringLiteral(":1.50"), QStringLiteral("Playing"));
        CHECK(started.size() == 2);
        others.noteOwner(QStringLiteral("org.mpris.MediaPlayer2.mpv"), QStringLiteral(":1.50"));
        others.reportStatus(QStringLiteral(":1.50"), QStringLiteral("Playing"));
        CHECK(started.size() == 3);
        CHECK(OtherPlayers::isProxy(QStringLiteral("org.mpris.MediaPlayer2.playerctld")));

        others.setEnabled(false);
        others.reportStatus(QStringLiteral(":1.40"), QStringLiteral("Paused"));
        others.reportStatus(QStringLiteral(":1.40"), QStringLiteral("Playing"));
        CHECK(started.size() == 3);
    }
}
#endif

TEST_SUITE("media.session")
{
    TEST_CASE("the player state round-trips; damaged content gives the defaults")
    {
        const SessionState state{.volume = 0.3,
                                 .muted = true,
                                 .shuffle = true,
                                 .repeat = Repeat::One,
                                 .queue = {5, 9, 2},
                                 .current = 1,
                                 .positionMs = 61000,
                                 .context = QStringLiteral("Mix")};
        CHECK(SessionState::fromJson(state.toJson()) == state);
        CHECK(SessionState::fromJson(R"({"version":1,"queue":[3,0,"x",-1,4],"current":9})").queue ==
              std::vector<qint64>{3, -1, 4});
        CHECK(SessionState::fromJson("{nonsense") == SessionState{});
        CHECK(SessionState::fromJson(R"({"version":1,"volume":7})").volume == doctest::Approx(1.0));
    }
}

TEST_SUITE("ui.waveform")
{
    TEST_CASE("bars are the peaks of their share of the samples, never below the floor")
    {
        const QList<float> samples{0.0F, 0.9F, 0.2F, 0.1F, 0.5F, 0.4F};
        CHECK(ui::waveformBars(samples, 3, 0.1F) == std::vector<float>{0.9F, 0.2F, 0.5F});
        CHECK(ui::waveformBars({}, 2, 0.1F) == std::vector<float>{0.1F, 0.1F});
        const std::vector<float> stretched = ui::waveformBars(samples, 12, 0.05F);
        CHECK(stretched.size() == 12);
        CHECK(static_cast<double>(stretched[2]) == doctest::Approx(0.9));
    }

    TEST_CASE("a bar counts as stored when its centre lies in a stored range")
    {
        CHECK(ui::storedBars({0.0, 0.5}, 4) == std::vector<bool>{true, true, false, false});
        CHECK(ui::storedBars({0.3, 0.4, 0.8, 1.0}, 5) == std::vector<bool>{false, true, false, false, true});
    }
}

TEST_SUITE("media.normalization")
{
    namespace {
    // Generates interleaved stereo 1 kHz sine at the given RMS dBFS amplitude.
    std::vector<float> makeTone(int sampleRate, double seconds, double amplitude)
    {
        const auto frames = static_cast<std::size_t>(std::llround(sampleRate * seconds));
        std::vector<float> pcm(frames * 2);
        constexpr double kFreq = 1000.0;
        const double step = 2.0 * std::numbers::pi * kFreq / static_cast<double>(sampleRate);
        for (std::size_t i = 0; i < frames; ++i) {
            const auto sample = static_cast<float>(amplitude * std::sin(static_cast<double>(i) * step));
            pcm[i * 2] = sample;
            pcm[(i * 2) + 1] = sample;
        }
        return pcm;
    }

    double tailRms(const std::vector<float>& pcm, std::size_t tailFrames)
    {
        const std::size_t totalFrames = pcm.size() / 2;
        const std::size_t start = totalFrames > tailFrames ? totalFrames - tailFrames : 0;
        double sum = 0.0;
        std::size_t count = 0;
        for (std::size_t i = start; i < totalFrames; ++i) {
            const double l = static_cast<double>(pcm[i * 2]);
            const double r = static_cast<double>(pcm[(i * 2) + 1]);
            sum += (l * l) + (r * r);
            count += 2;
        }
        return count > 0 ? std::sqrt(sum / static_cast<double>(count)) : 0.0;
    }
    }  // namespace

    TEST_CASE("soft loudness normalization adjusts quiet and loud tracks independently while preserving character")
    {
        constexpr AudioFormat kFmt{.sampleRate = 48000, .channels = 2};

        // Loud track (~ -5 LUFS, amp ~0.6): at default 55% loud reduction it is attenuated gently,
        // still louder than normal (-14 LUFS, amp ~0.2), while 100% pulls it down further and 0% leaves it alone.
        LoudnessNormalizer loudGentle(kFmt);
        loudGentle.setConfig({.enabled = true, .quietStrength = 0.55F, .loudStrength = 0.55F});
        std::vector<float> loudPcm = makeTone(48000, 3.0, 0.6);
        const double loudRawRms = tailRms(loudPcm, 4800);
        loudGentle.process(loudPcm);
        const double loudGentleRms = tailRms(loudPcm, 4800);

        LoudnessNormalizer loudFull(kFmt);
        loudFull.setConfig({.enabled = true, .quietStrength = 0.55F, .loudStrength = 1.0F});
        std::vector<float> loudFullPcm = makeTone(48000, 3.0, 0.6);
        loudFull.process(loudFullPcm);
        const double loudFullRms = tailRms(loudFullPcm, 4800);

        LoudnessNormalizer loudZero(kFmt);
        loudZero.setConfig({.enabled = true, .quietStrength = 1.0F, .loudStrength = 0.0F});
        std::vector<float> loudZeroPcm = makeTone(48000, 3.0, 0.6);
        loudZero.process(loudZeroPcm);
        const double loudZeroRms = tailRms(loudZeroPcm, 4800);

        CHECK(loudZeroRms == doctest::Approx(loudRawRms).epsilon(0.02));
        CHECK(loudGentleRms < loudRawRms * 0.85);
        CHECK(loudGentleRms > loudFullRms * 1.15);

        // Quiet track (~ -25 LUFS, amp ~0.055): boosted gently at 55%, boosted hard at 100%, untouched at 0%.
        LoudnessNormalizer quietGentle(kFmt);
        quietGentle.setConfig({.enabled = true, .quietStrength = 0.55F, .loudStrength = 0.55F});
        std::vector<float> quietPcm = makeTone(48000, 4.0, 0.055);
        const double quietRawRms = tailRms(quietPcm, 4800);
        quietGentle.process(quietPcm);
        const double quietGentleRms = tailRms(quietPcm, 4800);

        LoudnessNormalizer quietFull(kFmt);
        quietFull.setConfig({.enabled = true, .quietStrength = 1.0F, .loudStrength = 0.1F});
        std::vector<float> quietFullPcm = makeTone(48000, 4.0, 0.055);
        quietFull.process(quietFullPcm);
        const double quietFullRms = tailRms(quietFullPcm, 4800);

        LoudnessNormalizer quietZero(kFmt);
        quietZero.setConfig({.enabled = true, .quietStrength = 0.0F, .loudStrength = 1.0F});
        std::vector<float> quietZeroPcm = makeTone(48000, 4.0, 0.055);
        quietZero.process(quietZeroPcm);
        const double quietZeroRms = tailRms(quietZeroPcm, 4800);

        CHECK(quietZeroRms == doctest::Approx(quietRawRms).epsilon(0.02));
        CHECK(quietGentleRms > quietRawRms * 1.25);
        CHECK(quietFullRms > quietGentleRms * 1.15);
    }

    TEST_CASE("peak safety limiter prevents clipping on boosted transients and relative gate avoids pumping")
    {
        constexpr AudioFormat kFmt{.sampleRate = 48000, .channels = 2};
        LoudnessNormalizer norm(kFmt);
        norm.setConfig({.enabled = true, .quietStrength = 1.0F, .loudStrength = 1.0F});

        // Establish a high quiet boost on a very quiet track, then hit it with a sudden 0.65 peak transient.
        std::vector<float> quiet = makeTone(48000, 4.0, 0.04);
        norm.process(quiet);
        REQUIRE(norm.currentGain() > 2.0F);
        std::vector<float> spike(2048, 0.04F);
        spike[100] = 0.65F;
        spike[101] = -0.65F;
        norm.process(spike);
        for (const float s : spike) {
            CHECK(std::abs(s) < 1.0F);
        }

        // Relative gate: after a loud chorus, a 14 dB quieter bridge must not pump gain upward.
        norm.reset();
        std::vector<float> chorus = makeTone(48000, 2.5, 0.5);
        norm.process(chorus);
        const float chorusGain = norm.currentGain();
        REQUIRE(chorusGain < 0.85F);
        std::vector<float> bridge = makeTone(48000, 3.0, 0.08);
        norm.process(bridge);
        CHECK(norm.currentGain() <= chorusGain + 0.08F);
    }

    TEST_CASE("SpectrumAnalyzer separates low and high frequencies and Mixer tap respects enabled flag")
    {
        SpectrumAnalyzer analyzer;
        std::array<float, SpectrumAnalyzer::kFftSize> bass{};
        std::array<float, SpectrumAnalyzer::kFftSize> treble{};
        for (std::size_t i = 0; i < SpectrumAnalyzer::kFftSize; ++i) {
            const double t = static_cast<double>(i) / 48000.0;
            bass[i] = static_cast<float>(0.6 * std::sin(2.0 * std::numbers::pi * 120.0 * t));
            treble[i] = static_cast<float>(0.6 * std::sin(2.0 * std::numbers::pi * 5000.0 * t));
        }

        for (int pass = 0; pass < 6; ++pass) {
            analyzer.analyze(bass, 48000);
        }
        float lowPeak = 0.0F;
        float highPeak = 0.0F;
        for (std::size_t i = 0; i < 8; ++i) {
            lowPeak = std::max(lowPeak, analyzer.bands()[i]);
        }
        for (std::size_t i = 20; i < SpectrumAnalyzer::kBandCount; ++i) {
            highPeak = std::max(highPeak, analyzer.bands()[i]);
        }
        CHECK(lowPeak > 0.35F);
        CHECK(lowPeak > highPeak * 2.0F);

        analyzer.reset();
        for (int pass = 0; pass < 6; ++pass) {
            analyzer.analyze(treble, 48000);
        }
        lowPeak = 0.0F;
        highPeak = 0.0F;
        for (std::size_t i = 0; i < 8; ++i) {
            lowPeak = std::max(lowPeak, analyzer.bands()[i]);
        }
        for (std::size_t i = 20; i < SpectrumAnalyzer::kBandCount; ++i) {
            highPeak = std::max(highPeak, analyzer.bands()[i]);
        }
        CHECK(highPeak > 0.35F);
        CHECK(highPeak > lowPeak * 2.0F);

        bool stillActive = true;
        for (int step = 0; step < 120 && stillActive; ++step) {
            stillActive = analyzer.decay();
        }
        CHECK_FALSE(stillActive);

        // Pure DC offset must be stripped so constant bias never leaks into sub-bass bands.
        analyzer.reset();
        std::array<float, SpectrumAnalyzer::kFftSize> dcOnly{};
        dcOnly.fill(0.5F);
        for (int pass = 0; pass < 4; ++pass) {
            analyzer.analyze(dcOnly, 48000);
        }
        for (const float band : analyzer.bands()) {
            CHECK(band == doctest::Approx(0.0));
        }

        // Sub-bin interpolation distinguishes low-bass frequencies across bands 0..6 instead of repeating bin 1.
        analyzer.reset();
        std::array<float, SpectrumAnalyzer::kFftSize> low120{};
        for (std::size_t i = 0; i < SpectrumAnalyzer::kFftSize; ++i) {
            low120[i] =
                static_cast<float>(0.6 * std::sin(2.0 * std::numbers::pi * 120.0 * static_cast<double>(i) / 48000.0));
        }
        for (int pass = 0; pass < 6; ++pass) {
            analyzer.analyze(low120, 48000);
        }
        CHECK(analyzer.bands()[5] > analyzer.bands()[0]);

        // Mixer audio tap captures pre-volume mono samples only while enabled.
        constexpr AudioFormat kFmt{.sampleRate = 48000, .channels = 2};
        auto ring = std::make_shared<PcmRing>(2, 4096);
        std::vector<float> tone = makeTone(48000, 0.05, 0.5);
        std::stop_source stop;
        REQUIRE(ring->write(tone, stop.get_token()));
        Mixer mixer(kFmt);
        mixer.setGain(0.05F);  // very low volume slider must not flatten the visualizer tap
        mixer.setVoices(ring, nullptr);
        std::vector<float> out(2048, 0.0F);
        std::array<float, 256> tapped{};
        mixer.render(out);
        CHECK(mixer.copyVisualizerSamples(tapped) == 0);

        mixer.setVisualizerEnabled(true);
        mixer.render(out);
        const std::size_t copied = mixer.copyVisualizerSamples(tapped);
        CHECK(copied == tapped.size());
        float maxTap = 0.0F;
        for (const float s : tapped) {
            maxTap = std::max(maxTap, std::abs(s));
        }
        CHECK(maxTap > 0.2F);  // pre-volume signal preserved despite 5% volume gain

        // Latency-aligned read returns the earlier segment matching what is currently heard rather than the newest
        // rendered chunk, and disabling/re-enabling resets the baseline cleanly.
        auto seqRing = std::make_shared<PcmRing>(2, 8192);
        std::vector<float> firstHalf(4096 * 2, 0.25F);
        std::vector<float> secondHalf(4096 * 2, 0.75F);
        REQUIRE(seqRing->write(firstHalf, stop.get_token()));
        Mixer latencyMixer(kFmt);
        latencyMixer.setVisualizerEnabled(true);
        latencyMixer.setVoices(seqRing, nullptr);
        std::vector<float> block(4096 * 2, 0.0F);
        latencyMixer.render(block);
        REQUIRE(seqRing->write(secondHalf, stop.get_token()));
        latencyMixer.render(block);

        std::array<float, 512> delayed{};
        REQUIRE(latencyMixer.copyVisualizerSamples(delayed, /*latencyFrames=*/4800) == delayed.size());
        CHECK(static_cast<double>(delayed[0]) == doctest::Approx(0.25).epsilon(0.05));

        latencyMixer.setVisualizerEnabled(false);
        CHECK(latencyMixer.copyVisualizerSamples(delayed) == 0);
        latencyMixer.setVisualizerEnabled(true);
        CHECK(latencyMixer.copyVisualizerSamples(delayed) == 0);  // old samples before re-enable are ignored
    }

    TEST_CASE("PlaybackController reverts discovery wave on visualizer permission denial and supports retry")
    {
        Player player({}, {{1, apiTrack(1, true)}}, /*withProtected=*/true);
        player.protectedBackend.supportsPermSettings = true;
        REQUIRE(player.store.setUserValue(settings::keys::DiscoveryWaveMode, QStringLiteral("visualizer")));
        player.controller->setVisualizerActive(true);
        CHECK(player.backend.visualizerEnabled);
        CHECK(player.protectedBackend.visualizerEnabled);
        CHECK(player.controller->canOpenVisualizerPermissionSettings());
        CHECK_FALSE(player.controller->visualizerPermissionDenied());

        QSignalSpy deniedSpy(player.controller.get(), &PlaybackController::visualizerPermissionDeniedChanged);
        QSignalSpy revertedSpy(player.controller.get(), &PlaybackController::visualizerPermissionReverted);
        player.protectedBackend.emitVisualizerPermissionDenied();

        CHECK(player.controller->visualizerPermissionDenied());
        CHECK(deniedSpy.size() == 1);
        CHECK(revertedSpy.size() == 1);
        CHECK(player.store.stringValue(settings::keys::DiscoveryWaveMode) == u"ambient");

        player.controller->openVisualizerPermissionSettings();
        CHECK(player.protectedBackend.openPermissionSettingsCalls == 1);

        player.controller->retryVisualizerPermission();
        CHECK(player.protectedBackend.retryPermissionCalls == 1);
        CHECK_FALSE(player.controller->visualizerPermissionDenied());
        CHECK(player.store.stringValue(settings::keys::DiscoveryWaveMode) == u"visualizer");
    }

    TEST_CASE("PlaybackController adapts visualizer cadence for active playback, idle drift and energy saving")
    {
        Player player({}, {{1, apiTrack(1)}});
        player.backend.audioSamplesAvailable = true;

        // While paused/idle, the visualizer ticks at ~30 Hz (33 ms) instead of 60 Hz.
        QSignalSpy levelsSpy(player.controller.get(), &PlaybackController::visualizerLevelsChanged);
        QSignalSpy phaseSpy(player.controller.get(), &PlaybackController::visualizerPhaseChanged);
        player.controller->setVisualizerActive(true);
        CHECK(player.controller->visualizerIntervalMs() == 33);

        // Wait for at least one idle tick: phase advances, while all-zero levels emit nothing (zero QList detach).
        CHECK(phaseSpy.wait(500));
        CHECK(phaseSpy.size() >= 1);
        CHECK(levelsSpy.isEmpty());

        // Starting playback on AC power immediately switches up to ~60 Hz (16 ms).
        player.controller->playTracks({apiTrack(1)}, 0, {});
        CHECK(player.controller->playing());
        CHECK(player.controller->visualizerIntervalMs() == 16);

        // Energy saving throttles live visualization down to ~30 Hz (33 ms) without freezing it.
        player.controller->setVisualizerEnergySaving(true);
        CHECK(player.controller->visualizerIntervalMs() == 33);
        player.controller->setVisualizerEnergySaving(false);
        CHECK(player.controller->visualizerIntervalMs() == 16);

        // Pausing returns to the 30 Hz calm idle cadence.
        player.controller->pause();
        CHECK(player.controller->visualizerIntervalMs() == 33);

        player.controller->setVisualizerActive(false);
    }

    TEST_CASE("PlaybackController exposes canAttachSource and hasLocalSource for the current track")
    {
        api::Track normal = apiTrack(10);
        api::Track snip = apiTrack(11);
        snip.policy = api::Policy::Snip;
        Player player({}, {{10, normal}, {11, snip}});
        CHECK_FALSE(player.controller->canAttachSource());
        CHECK_FALSE(player.controller->hasLocalSource());

        player.controller->playTracks({normal, snip}, 0, {});
        CHECK_FALSE(player.controller->canAttachSource());
        CHECK_FALSE(player.controller->hasLocalSource());

        player.controller->next();
        CHECK(player.controller->canAttachSource());
        CHECK_FALSE(player.controller->hasLocalSource());
    }

    TEST_CASE("attaching or replacing an alternative source hot-swaps active playback and next track without resetting")
    {
        QTemporaryDir dir;
        REQUIRE(dir.isValid());
        api::LocalSourceStore localSources(dir.path());
        REQUIRE(QDir().mkpath(localSources.filesDir()));
        const QString fileA = localSources.filesDir() + QStringLiteral("/11_v1.mp3");
        const QString fileB = localSources.filesDir() + QStringLiteral("/11_v2.mp3");
        const QString fileNext = localSources.filesDir() + QStringLiteral("/12_v1.mp3");
        for (const QString& p : {fileA, fileB, fileNext}) {
            QFile f(p);
            REQUIRE(f.open(QIODevice::WriteOnly));
            REQUIRE(f.write("ID3") == 3);
        }

        api::Track snip = apiTrack(11);
        snip.policy = api::Policy::Snip;
        snip.durationMs = 30'000;
        snip.transcodings[0].snipped = true;
        snip.transcodings[0].durationMs = 30'000;

        api::Track nextTrack = apiTrack(12);
        nextTrack.policy = api::Policy::Snip;
        nextTrack.durationMs = 30'000;
        nextTrack.transcodings[0].snipped = true;
        nextTrack.transcodings[0].durationMs = 30'000;

        settings::SettingsStore store(settings::Schema::builtin());
        FakeClient client;
        client.known = {{11, snip}, {12, nextTrack}};
        FakeBackend backend;
        PlaybackController controller(PlaybackController::Dependencies{
            .settings = store, .api = client, .cache = nullptr, .native = backend, .localSources = &localSources});
        backend.usedBy = &controller;

        // 1. Start playing the 30-second preview; advance to 12 s (which also pre-prepares track 12).
        controller.playTracks({snip, nextTrack}, 0, {});
        REQUIRE(backend.loads.size() == 1);
        CHECK(backend.loads.back().localFile.isEmpty());
        CHECK(controller.duration() == 30'000);
        backend.setPosition(12'000);
        REQUIRE(backend.next.has_value());
        CHECK(backend.next->localFile.isEmpty());

        // 2. Attach a full-length alternative source while track 11 is playing at 12 s: backend hot-swaps to
        //    the local file at 12 s while staying playing, updates duration to 210 s, and clears the stale 30 s next.
        api::LocalSource srcA;
        srcA.trackId = 11;
        srcA.audioFile = QStringLiteral("11_v1.mp3");
        srcA.durationMs = 210'000;
        srcA.title = snip.title;
        srcA.artist = snip.artist();
        REQUIRE(localSources.upsert(srcA).has_value());

        REQUIRE(backend.loads.size() == 2);
        CHECK(backend.loads.back().localFile == fileA);
        CHECK(backend.startPositions.back() == 12'000);
        CHECK(backend.state() == BackendState::Playing);
        CHECK(controller.duration() == 210'000);
        CHECK(controller.hasLocalSource());

        // 3. Metadata-only edit must NOT reload or interrupt active playback.
        REQUIRE(localSources.updateMetadata(11, QStringLiteral("Renamed"), QStringLiteral("Artist"), {}).has_value());
        CHECK(backend.loads.size() == 2);

        // 4. Pause at 45 s and replace the alternative audio: hot-swaps at 45 s while staying paused.
        controller.pause();
        backend.setPosition(45'000);
        api::LocalSource srcB = srcA;
        srcB.audioFile = QStringLiteral("11_v2.mp3");
        srcB.durationMs = 225'000;
        REQUIRE(localSources.upsert(srcB).has_value());

        REQUIRE(backend.loads.size() == 3);
        CHECK(backend.loads.back().localFile == fileB);
        CHECK(backend.startPositions.back() == 45'000);
        CHECK(backend.state() == BackendState::Paused);
        CHECK(controller.duration() == 225'000);

        // 5. Prepare track 12 near end of track 11, then attach an alternative source to track 12:
        //    the pre-prepared next source is updated immediately to the new local file.
        backend.setPosition(210'000);
        REQUIRE(backend.next.has_value());
        CHECK(backend.next->info.key.trackId == u"12");
        CHECK(backend.next->localFile.isEmpty());

        api::LocalSource srcNext;
        srcNext.trackId = 12;
        srcNext.audioFile = QStringLiteral("12_v1.mp3");
        srcNext.durationMs = 195'000;
        REQUIRE(localSources.upsert(srcNext).has_value());
        REQUIRE(backend.next.has_value());
        CHECK(backend.next->localFile == fileNext);
        CHECK(backend.loads.size() == 3);  // current track 11 was not interrupted

        // 6. Removing the alternative source of the active track reloads back to SoundCloud without crashing.
        REQUIRE(localSources.remove(11).has_value());
        CHECK_FALSE(controller.hasLocalSource());
        REQUIRE(test::waitUntil([&] { return backend.loads.size() == 4; }));
        CHECK(backend.loads.back().localFile.isEmpty());
        CHECK(backend.startPositions.back() == 0);  // 210 s > 30 s preview duration -> clamped safely to 0
    }
}
