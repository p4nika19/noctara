#include "Doctest.hpp"
#include "TestUtil.hpp"
#include "cast/CastBackend.hpp"
#include "cast/CastClient.hpp"
#include "cast/CastDiscovery.hpp"
#include "cast/CastMediaServer.hpp"
#include "cast/CastProtocol.hpp"
#include "cast/DlnaClient.hpp"
#include "cast/DlnaDiscovery.hpp"
#include "mock/FakeOrigin.hpp"
#include "mock/MockServers.hpp"

#include "cache/AudioCache.hpp"
#include "cache/FileOps.hpp"
#include "cache/MemoryTier.hpp"
#include "media/PlaybackController.hpp"
#include "settings/Keys.hpp"
#include "settings/Schema.hpp"
#include "settings/SettingsStore.hpp"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <array>
#include <atomic>
#include <limits>
#include <mutex>
#include <openssl/ssl.h>

using namespace noctara;
using namespace noctara::cast;

namespace {

QByteArray encodeDnsName(const QString& domain)
{
    QByteArray out;
    for (const QString& label : domain.split(u'.', Qt::SkipEmptyParts)) {
        const QByteArray utf8 = label.toUtf8();
        out.append(static_cast<char>(utf8.size()));
        out.append(utf8);
    }
    out.append(static_cast<char>(0));
    return out;
}

void appendBe16(QByteArray& out, std::uint16_t v)
{
    out.append(static_cast<char>((v >> 8U) & 0xFFU));
    out.append(static_cast<char>(v & 0xFFU));
}

void appendBe32(QByteArray& out, std::uint32_t v)
{
    out.append(static_cast<char>((v >> 24U) & 0xFFU));
    out.append(static_cast<char>((v >> 16U) & 0xFFU));
    out.append(static_cast<char>((v >> 8U) & 0xFFU));
    out.append(static_cast<char>(v & 0xFFU));
}

QByteArray makeMdnsResponse(const QString& instance, const QString& host, std::uint16_t port, const QHostAddress& ip,
                            const QStringList& txtEntries)
{
    QByteArray pkt;
    // Header: response, 0 questions, 4 answers (PTR, SRV, TXT, A)
    appendBe16(pkt, 0);
    appendBe16(pkt, 0x8400);
    appendBe16(pkt, 0);
    appendBe16(pkt, 4);
    appendBe16(pkt, 0);
    appendBe16(pkt, 0);

    // 1. PTR: _googlecast._tcp.local -> instance
    pkt.append(encodeDnsName(QStringLiteral("_googlecast._tcp.local")));
    appendBe16(pkt, 12);  // PTR
    appendBe16(pkt, 1);
    appendBe32(pkt, 120);
    const QByteArray ptrTarget = encodeDnsName(instance);
    appendBe16(pkt, static_cast<std::uint16_t>(ptrTarget.size()));
    pkt.append(ptrTarget);

    // 2. SRV: instance -> host:port
    pkt.append(encodeDnsName(instance));
    appendBe16(pkt, 33);  // SRV
    appendBe16(pkt, 1);
    appendBe32(pkt, 120);
    QByteArray srvData;
    appendBe16(srvData, 0);
    appendBe16(srvData, 0);
    appendBe16(srvData, port);
    srvData.append(encodeDnsName(host));
    appendBe16(pkt, static_cast<std::uint16_t>(srvData.size()));
    pkt.append(srvData);

    // 3. TXT: instance -> entries
    pkt.append(encodeDnsName(instance));
    appendBe16(pkt, 16);  // TXT
    appendBe16(pkt, 1);
    appendBe32(pkt, 120);
    QByteArray txtData;
    for (const QString& e : txtEntries) {
        const QByteArray raw = e.toUtf8();
        txtData.append(static_cast<char>(raw.size()));
        txtData.append(raw);
    }
    appendBe16(pkt, static_cast<std::uint16_t>(txtData.size()));
    pkt.append(txtData);

    // 4. A: host -> ip
    pkt.append(encodeDnsName(host));
    appendBe16(pkt, 1);  // A
    appendBe16(pkt, 1);
    appendBe32(pkt, 120);
    appendBe16(pkt, 4);
    appendBe32(pkt, ip.toIPv4Address());

    return pkt;
}

QByteArray httpExchange(std::uint16_t port, const QByteArray& request)
{
    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, port);
    if (!test::waitUntil([&] { return client.state() == QAbstractSocket::ConnectedState; })) {
        return {};
    }
    (void)client.write(request);
    QByteArray response;
    QObject::connect(&client, &QIODevice::readyRead, &client, [&] { response.append(client.readAll()); });
    (void)test::waitUntil([&] { return client.state() == QAbstractSocket::UnconnectedState; });
    response.append(client.readAll());
    return response;
}

class StubApiClient final : public api::IApiClient {
public:
    net::RequestHandle send(api::ApiRequest, QObject*, api::Decoder) override { return {}; }
    net::RequestHandle lookupTracks(std::vector<api::Id>, QObject*,
                                    std::function<void(Result<std::vector<api::Track>>)>) override
    {
        return {};
    }
};

class FakePlaybackBackend final : public media::IPlaybackBackend {
public:
    void load(const media::PlaybackSource& source, std::int64_t startMs, bool paused) override
    {
        loadedIds.push_back(source.info.key.trackId);
        lastStartMs = startMs;
        lastPaused = paused;
        lastDrm = source.info.drm;
        m_position = startMs;
        m_state = paused ? media::BackendState::Paused : media::BackendState::Playing;
        Q_EMIT stateChanged();
    }
    void setNext(const std::optional<media::PlaybackSource>&) override {}
    void play() override
    {
        m_state = media::BackendState::Playing;
        Q_EMIT stateChanged();
    }
    void pause() override
    {
        m_state = media::BackendState::Paused;
        Q_EMIT stateChanged();
    }
    void stop() override
    {
        ++stopCount;
        m_state = media::BackendState::Idle;
        Q_EMIT stateChanged();
    }
    void seek(std::int64_t ms) override
    {
        m_position = ms;
        Q_EMIT positionChanged();
    }
    void setGain(double) override {}
    void setCrossfade(std::int64_t) override {}
    [[nodiscard]] media::BackendState state() const override { return m_state; }
    [[nodiscard]] std::int64_t position() const override { return m_position; }
    [[nodiscard]] bool buffering() const override { return false; }
    [[nodiscard]] std::vector<std::pair<double, double>> cachedRanges() const override { return {}; }

    std::vector<QString> loadedIds;
    std::int64_t lastStartMs = 0;
    bool lastPaused = false;
    bool lastDrm = false;
    int stopCount = 0;

private:
    media::BackendState m_state = media::BackendState::Idle;
    std::int64_t m_position = 0;
};

}  // namespace

TEST_SUITE("cast.protocol")
{
    TEST_CASE("CastMessage protobuf round-trip and split-frame extraction")
    {
        CastMessage original = makeLoad(
            QStringLiteral("sender-1"), QStringLiteral("web-42"),
            CastMediaLoad{
                .contentId = QStringLiteral("track-99"),
                .contentUrl = QStringLiteral("https://playback.media-streaming.soundcloud.cloud/p.m3u8"),
                .contentType = QStringLiteral("application/x-mpegurl"),
                .title = QStringLiteral("Let It Happen"),
                .artist = QStringLiteral("Tame Impala"),
                .coverUrl = QStringLiteral("https://i1.sndcdn.com/artworks-1-t500x500.jpg"),
                .durationMs = 467000,
                .startMs = 12500,
                .autoplay = true,
                .hlsFmp4 = true,
                .drm =
                    CastDrmConfig{
                        .licenseUrl = QStringLiteral(
                            "https://license.media-streaming.soundcloud.cloud/playback/widevine?license_token=abc")}},
            7);

        const QByteArray frame = frameCastMessage(original);
        QByteArray partial = frame.left(10);
        Result<std::vector<CastMessage>> step1 = extractFrames(partial);
        REQUIRE(step1.has_value());
        CHECK(step1->empty());

        partial.append(frame.mid(10));
        Result<std::vector<CastMessage>> step2 = extractFrames(partial);
        REQUIRE(step2.has_value());
        REQUIRE(step2->size() == 1);
        CHECK(partial.isEmpty());

        const CastMessage& decoded = step2->front();
        CHECK(decoded.sourceId == u"sender-1");
        CHECK(decoded.destinationId == u"web-42");
        CHECK(decoded.ns == QLatin1StringView(kNsMedia));
        CHECK(decoded.payloadType == PayloadType::String);

        const std::optional<QJsonObject> json = parseJsonPayload(decoded);
        REQUIRE(json.has_value());
        CHECK(json->value(QStringLiteral("type")).toString() == u"LOAD");
        CHECK(json->value(QStringLiteral("requestId")).toInt() == 7);
        CHECK(json->value(QStringLiteral("currentTime")).toDouble() == doctest::Approx(12.5));

        const QJsonObject media = json->value(QStringLiteral("media")).toObject();
        CHECK(media.value(QStringLiteral("contentType")).toString() == u"application/x-mpegurl");
        CHECK(media.value(QStringLiteral("hlsSegmentFormat")).toString() == u"fmp4");
        CHECK(media.value(QStringLiteral("hlsVideoSegmentFormat")).toString() == u"fmp4");
        const QJsonObject exo =
            media.value(QStringLiteral("customData")).toObject().value(QStringLiteral("exoPlayerConfig")).toObject();
        CHECK(exo.value(QStringLiteral("protectionSystem")).toString() == u"widevine");
        CHECK(exo.value(QStringLiteral("withCredentials")).toBool(true) == false);
        CHECK(exo.value(QStringLiteral("licenseUrl")).toString().contains(u"license_token=abc"));
        CHECK(exo.value(QStringLiteral("headers")).toObject().value(QStringLiteral("Content-Type")).toString() ==
              u"application/octet-stream");
    }

    TEST_CASE("malformed frames and truncated protobuf payloads are rejected")
    {
        QByteArray badLen(4, '\0');
        badLen[0] = static_cast<char>(0x7F);
        CHECK_FALSE(extractFrames(badLen).has_value());

        const QByteArray truncated = QByteArrayLiteral("\x12\x20"
                                                       "abc");
        CHECK_FALSE(decodeCastMessage(truncated).has_value());
    }

    TEST_CASE("parses RECEIVER_STATUS and MEDIA_STATUS payloads and redacts secrets")
    {
        const QJsonObject receiverJson{
            {QStringLiteral("type"), QStringLiteral("RECEIVER_STATUS")},
            {QStringLiteral("status"),
             QJsonObject{{QStringLiteral("volume"),
                          QJsonObject{{QStringLiteral("level"), 0.65}, {QStringLiteral("muted"), false}}},
                         {QStringLiteral("applications"),
                          QJsonArray{QJsonObject{
                              {QStringLiteral("appId"), QStringLiteral("A12D4273")},
                              {QStringLiteral("sessionId"), QStringLiteral("sess-1")},
                              {QStringLiteral("transportId"), QStringLiteral("web-9")},
                              {QStringLiteral("namespaces"),
                               QJsonArray{QJsonObject{{QStringLiteral("name"), QString::fromLatin1(kNsMedia)}}}}}}}}}};
        const std::optional<ReceiverStatus> rs = parseReceiverStatus(receiverJson);
        REQUIRE(rs.has_value());
        CHECK(rs->hasVolume);
        CHECK(rs->volume == doctest::Approx(0.65));
        CHECK_FALSE(rs->muted);
        REQUIRE(rs->app.has_value());
        CHECK(rs->app->appId == u"A12D4273");
        CHECK(rs->app->transportId == u"web-9");
        CHECK(rs->app->supportsMedia);

        const QJsonObject mediaJson{
            {QStringLiteral("type"), QStringLiteral("MEDIA_STATUS")},
            {QStringLiteral("status"),
             QJsonArray{QJsonObject{{QStringLiteral("mediaSessionId"), 12},
                                    {QStringLiteral("playerState"), QStringLiteral("PLAYING")},
                                    {QStringLiteral("currentTime"), 42.25},
                                    {QStringLiteral("media"), QJsonObject{{QStringLiteral("duration"), 180.5}}}}}}};
        const std::optional<MediaStatus> ms = parseMediaStatus(mediaJson);
        REQUIRE(ms.has_value());
        CHECK(ms->mediaSessionId == 12);
        CHECK(ms->playerState == MediaPlayerState::Playing);
        CHECK(ms->currentTimeMs == 42250);
        CHECK(ms->hasDuration);
        CHECK(ms->durationMs == 180500);

        CHECK(redactForLog(QStringLiteral("https://license.test/widevine?license_token=secret123")) ==
              u"https://license.test/widevine?<redacted>");

        // Out-of-range / negative / non-finite mediaSessionId must not trigger double->int64 UB.
        for (const double badSession : {1e30, -5.0, std::numeric_limits<double>::infinity()}) {
            const QJsonObject badJson{
                {QStringLiteral("type"), QStringLiteral("MEDIA_STATUS")},
                {QStringLiteral("status"),
                 QJsonArray{QJsonObject{{QStringLiteral("mediaSessionId"), badSession},
                                        {QStringLiteral("playerState"), QStringLiteral("IDLE")}}}}};
            const std::optional<MediaStatus> parsed = parseMediaStatus(badJson);
            REQUIRE(parsed.has_value());
            CHECK(parsed->mediaSessionId == 0);
        }
    }
}

TEST_SUITE("cast.discovery")
{
    TEST_CASE("parses mDNS packets, classifies TV / speaker / group, and accepts manual IPs")
    {
        CHECK(buildGoogleCastMdnsQuery(false).size() > 20);
        CHECK(buildGoogleCastMdnsQuery(true).size() == buildGoogleCastMdnsQuery(false).size());

        CHECK(classifyCastDevice(0x0001U, QStringLiteral("BRAVIA 4K")) == CastDeviceKind::Tv);
        CHECK(classifyCastDevice(0x0004U, QStringLiteral("Google Nest Mini")) == CastDeviceKind::Speaker);
        CHECK(classifyCastDevice(0x0024U, QStringLiteral("Google Cast Group")) == CastDeviceKind::Group);

        CastDiscovery discovery;
        QSignalSpy spy(&discovery, &CastDiscovery::devicesChanged);
        const QByteArray pkt =
            makeMdnsResponse(QStringLiteral("LivingRoom-TV._googlecast._tcp.local"), QStringLiteral("tv-host.local"),
                             8009, QHostAddress(QStringLiteral("192.168.1.42")),
                             {QStringLiteral("id=uuid-tv-1"), QStringLiteral("fn=Living Room TV"),
                              QStringLiteral("md=Android TV"), QStringLiteral("ca=4101")});

        discovery.ingestPacket(pkt, QHostAddress(QStringLiteral("192.168.1.42")));
        CHECK(spy.count() == 1);
        const std::vector<CastDevice> found = discovery.devices();
        REQUIRE(found.size() == 1);
        CHECK(found.front().id == u"uuid-tv-1");
        CHECK(found.front().name == u"Living Room TV");
        CHECK(found.front().model == u"Android TV");
        CHECK(found.front().address == QHostAddress(QStringLiteral("192.168.1.42")));
        CHECK(found.front().port == 8009);
        CHECK(found.front().kind == CastDeviceKind::Tv);

        const QString manualId = discovery.addManualDevice(QHostAddress(QStringLiteral("10.0.0.5")), 8009,
                                                           QStringLiteral("Bedroom Speaker"));
        CHECK(discovery.deviceCount() == 2);
        CHECK(discovery.devices().size() == 2);
        const std::optional<CastDevice> manual = discovery.findDevice(manualId);
        REQUIRE(manual.has_value());
        CHECK(manual->manual);
        CHECK(manual->name == u"Bedroom Speaker");
    }
}

TEST_SUITE("cast.media_server")
{
    TEST_CASE("serves local files with Range/206, CORS and token revocation")
    {
        CHECK(CastMediaServer::castNativeMimeType(QStringLiteral("song.mp3")) == u"audio/mpeg");
        CHECK(CastMediaServer::castNativeMimeType(QStringLiteral("song.m4a")) == u"audio/mp4");
        CHECK(CastMediaServer::castNativeMimeType(QStringLiteral("song.flac")) == u"audio/flac");
        CHECK(CastMediaServer::castNativeMimeType(QStringLiteral("song.wma")).isEmpty());

        const QByteArray wavHdr = CastMediaServer::buildWavHeader(48000, 2);
        REQUIRE(wavHdr.size() == 44);
        CHECK(wavHdr.left(4) == "RIFF");
        CHECK(wavHdr.mid(8, 4) == "WAVE");
        CHECK(wavHdr.mid(36, 4) == "data");

        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("sample.mp3"));
        const QByteArray body = QByteArrayLiteral("0123456789ABCDEF");
        {
            QFile f(path);
            REQUIRE(f.open(QIODevice::WriteOnly));
            REQUIRE(f.write(body) == body.size());
        }

        CastMediaServer server;
        Result<std::uint16_t> port = server.start(0);
        REQUIRE(port.has_value());
        REQUIRE(*port > 0);

        Result<PublishedMedia> pub = server.publishLocalFile(path, QHostAddress::LocalHost);
        REQUIRE(pub.has_value());
        CHECK(pub->contentType == u"audio/mpeg");
        CHECK(pub->rangeSeekable);

        // Full GET
        const QByteArray fullResp = httpExchange(
            *port, "GET " + pub->url.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(fullResp.startsWith("HTTP/1.1 200 OK"));
        CHECK(fullResp.contains("Access-Control-Allow-Origin: *"));
        CHECK(fullResp.endsWith(body));

        // Partial Range GET
        const QByteArray rangeResp =
            httpExchange(*port, "GET " + pub->url.path().toUtf8() +
                                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=4-9\r\nConnection: close\r\n\r\n");
        CHECK(rangeResp.startsWith("HTTP/1.1 206 Partial Content"));
        CHECK(rangeResp.contains("Content-Range: bytes 4-9/16"));
        CHECK(rangeResp.endsWith("456789"));

        // Unknown token -> 404
        const QByteArray notFound =
            httpExchange(*port, "GET /audio/unknown-token HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(notFound.startsWith("HTTP/1.1 404"));

        // After clearMedia(), the old token is revoked -> 404
        server.clearMedia();
        const QByteArray revoked = httpExchange(*port, "GET " + pub->url.path().toUtf8() +
                                                           " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(revoked.startsWith("HTTP/1.1 404"));
    }

    TEST_CASE("rewrites encrypted HLS playlists and relays DRM playlist, segments, license POST and remote cover")
    {
        // Pure playlist rewriter checks: EXT-X-MAP, Widevine data: key preserved, FairPlay skd: key preserved,
        // relative/absolute segments, master sub-playlists, and error propagation.
        const QByteArray sampleMaster =
            QByteArrayLiteral("#EXTM3U\n"
                              "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"eng\",URI=\"audio/eng.m3u8\"\n"
                              "#EXT-X-STREAM-INF:BANDWIDTH=128000\n"
                              "variant.m3u8\n");
        std::vector<std::pair<QUrl, bool>> mapped;
        const Result<QByteArray> rewrittenMaster = CastMediaServer::rewriteHlsPlaylist(
            sampleMaster, QUrl(QStringLiteral("https://playback.media-streaming.soundcloud.cloud/root/master.m3u8")),
            [&](const QUrl& u, bool isSub) -> Result<QUrl> {
                mapped.emplace_back(u, isSub);
                return QUrl(QStringLiteral("http://127.0.0.1:8080/drm/tok/p/%1.m3u8").arg(mapped.size() - 1));
            });
        REQUIRE(rewrittenMaster.has_value());
        REQUIRE(mapped.size() == 2);
        CHECK(mapped[0].first ==
              QUrl(QStringLiteral("https://playback.media-streaming.soundcloud.cloud/root/audio/eng.m3u8")));
        CHECK(mapped[0].second == true);
        CHECK(mapped[1].first ==
              QUrl(QStringLiteral("https://playback.media-streaming.soundcloud.cloud/root/variant.m3u8")));
        CHECK(mapped[1].second == true);
        CHECK(rewrittenMaster->contains("URI=\"http://127.0.0.1:8080/drm/tok/p/0.m3u8\""));
        CHECK(rewrittenMaster->contains("\nhttp://127.0.0.1:8080/drm/tok/p/1.m3u8\n"));

        test::FakeOrigin origin;
        const QString playlistUrl =
            QStringLiteral("https://playback.media-streaming.soundcloud.cloud/t1/playlist.m3u8");
        const QString initUrl = QStringLiteral("https://playback.media-streaming.soundcloud.cloud/t1/init.mp4");
        const QString segUrl = QStringLiteral("https://cf-hls-media.sndcdn.com/t1/seg1.mp4?sig=abc");
        const QString licenseUrl = QStringLiteral(
            "https://license.media-streaming.soundcloud.cloud/playback/widevine?license_token=secretTok");
        const QString coverUrl = QStringLiteral("https://i1.sndcdn.com/artworks-123.jpg");

        const QByteArray rawPlaylist = QByteArrayLiteral(
            "#EXTM3U\n"
            "#EXT-X-VERSION:6\n"
            "#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"16@0\"\n"
            "#EXT-X-KEY:METHOD=SAMPLE-AES-CTR,URI=\"data:text/plain;base64,AAAAPnBzc2g=\","
            "KEYFORMAT=\"urn:uuid:edef8ba9-79d6-4ace-a3c8-27dcd51d21ed\"\n"
            "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://fairplay-key\",KEYFORMAT=\"com.apple.streamingkeydelivery\"\n"
            "#EXTINF:4.0,\n"
            "https://cf-hls-media.sndcdn.com/t1/seg1.mp4?sig=abc\n"
            "#EXT-X-ENDLIST\n");
        const QByteArray initBytes = QByteArrayLiteral("INIT-SEGMENT-DATA");
        const QByteArray segBytes = QByteArrayLiteral("0123456789ABCDEF");
        const QByteArray licenseReply = QByteArrayLiteral("\x08\x01\x12\x04LIC!");
        const QByteArray coverBytes = QByteArrayLiteral("\xFF\xD8\xFF\xE0JPEGDATA");

        const auto makeRes = [](const QByteArray& body, const QByteArray& type) {
            test::FakeOrigin::Resource r;
            r.body = body;
            r.type = type;
            return r;
        };
        origin.serve(playlistUrl, makeRes(rawPlaylist, "application/vnd.apple.mpegurl"));
        origin.serve(initUrl, makeRes(initBytes, "audio/mp4"));
        origin.serve(segUrl, makeRes(segBytes, "audio/mp4"));
        origin.serve(licenseUrl, makeRes(licenseReply, "application/octet-stream"));
        origin.serve(coverUrl, makeRes(coverBytes, "image/jpeg"));

        CastMediaServer server(&origin);
        const Result<std::uint16_t> port = server.start(0);
        REQUIRE(port.has_value());

        const Result<PublishedDrmMedia> pub =
            server.publishDrmRelay(QUrl(playlistUrl), QUrl(licenseUrl), QHostAddress::LocalHost);
        REQUIRE(pub.has_value());
        CHECK(pub->playlistUrl.path().startsWith(u"/drm/"));
        CHECK(pub->playlistUrl.path().endsWith(u"/playlist.m3u8"));
        CHECK(pub->licenseUrl.path().endsWith(u"/license"));
        CHECK_FALSE(pub->licenseUrl.toString().contains(u"secretTok"));

        const QUrl proxiedCover = server.publishRemoteCover(QUrl(coverUrl), QHostAddress::LocalHost);
        REQUIRE(proxiedCover.isValid());
        CHECK(proxiedCover.path().startsWith(u"/cover/"));

        // 1. CORS OPTIONS preflight for Widevine license POST.
        const QByteArray optsResp = httpExchange(
            *port, "OPTIONS " + pub->licenseUrl.path().toUtf8() +
                       " HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: https://www.gstatic.com\r\n"
                       "Access-Control-Request-Method: POST\r\nAccess-Control-Request-Headers: content-type\r\n"
                       "Connection: close\r\n\r\n");
        CHECK(optsResp.startsWith("HTTP/1.1 204 No Content"));
        CHECK(optsResp.contains("Access-Control-Allow-Origin: *"));
        CHECK(optsResp.contains("Access-Control-Allow-Methods: GET, POST, HEAD, OPTIONS"));
        CHECK(optsResp.contains("Access-Control-Allow-Headers: content-type"));
        CHECK(optsResp.contains("Access-Control-Allow-Private-Network: true"));

        // 2. Playlist fetch rewrites EXT-X-MAP + segment URLs while preserving data: and skd: keys.
        const QByteArray plResp = httpExchange(*port, "GET " + pub->playlistUrl.path().toUtf8() +
                                                          " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(plResp.startsWith("HTTP/1.1 200 OK"));
        CHECK(plResp.contains("Access-Control-Allow-Private-Network: true"));
        const qsizetype plSep = plResp.indexOf("\r\n\r\n");
        REQUIRE(plSep > 0);
        const QByteArray plBody = plResp.mid(plSep + 4);
        CHECK(plBody.contains("URI=\"data:text/plain;base64,AAAAPnBzc2g=\""));
        CHECK(plBody.contains("URI=\"skd://fairplay-key\""));
        CHECK(plBody.contains("BYTERANGE=\"16@0\""));
        CHECK_FALSE(plBody.contains("cf-hls-media.sndcdn.com"));
        const QString segPrefix = QStringLiteral("http://127.0.0.1:%1").arg(*port) +
                                  pub->playlistUrl.path().left(pub->playlistUrl.path().lastIndexOf(u'/')) +
                                  QStringLiteral("/s/");
        CHECK(plBody.contains((segPrefix + QStringLiteral("0")).toUtf8()));
        CHECK(plBody.contains((segPrefix + QStringLiteral("1")).toUtf8()));

        // 3. Init segment (GET) + encrypted media segment (Range/206).
        const QString basePath = pub->playlistUrl.path().left(pub->playlistUrl.path().lastIndexOf(u'/'));
        const QByteArray initResp =
            httpExchange(*port, "GET " + (basePath + QStringLiteral("/s/0")).toUtf8() +
                                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(initResp.startsWith("HTTP/1.1 200 OK"));
        CHECK(initResp.endsWith(initBytes));

        const QByteArray segResp =
            httpExchange(*port, "GET " + (basePath + QStringLiteral("/s/1")).toUtf8() +
                                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=2-7\r\nConnection: close\r\n\r\n");
        CHECK(segResp.startsWith("HTTP/1.1 206 Partial Content"));
        CHECK(segResp.contains("Content-Range: bytes 2-7/16"));
        CHECK(segResp.endsWith("234567"));

        // 4. Widevine binary POST (service cert + license challenge) forwarded transparently via INetworkTransport.
        const QByteArray challenge = QByteArrayLiteral("\x08\x04CHALLENGE-BYTES");
        const QByteArray licResp = httpExchange(
            *port, "POST " + pub->licenseUrl.path().toUtf8() +
                       " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                       QByteArray::number(challenge.size()) + "\r\nConnection: close\r\n\r\n" + challenge);
        CHECK(licResp.startsWith("HTTP/1.1 200 OK"));
        CHECK(licResp.contains("Content-Type: application/octet-stream"));
        CHECK(licResp.endsWith(licenseReply));

        const std::vector<net::Request> seenReqs = origin.requests();
        const auto postIt =
            std::ranges::find_if(seenReqs, [](const net::Request& r) { return r.method == net::Method::Post; });
        REQUIRE(postIt != seenReqs.end());
        CHECK(postIt->url == QUrl(licenseUrl));
        CHECK(postIt->body == challenge);
        CHECK(postIt->cache == net::CacheMode::Bypass);

        // 5. Remote cover proxied cleanly.
        const QByteArray coverResp = httpExchange(
            *port, "GET " + proxiedCover.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(coverResp.startsWith("HTTP/1.1 200 OK"));
        CHECK(coverResp.contains("Content-Type: image/jpeg"));
        CHECK(coverResp.endsWith(coverBytes));

        // 6. Disallowed upstream host in a tampered playlist is rejected (SSRF protection).
        const QString evilPlUrl =
            QStringLiteral("https://playback.media-streaming.soundcloud.cloud/evil/playlist.m3u8");
        origin.serve(evilPlUrl, makeRes(QByteArrayLiteral(
                                            "#EXTM3U\n#EXTINF:4.0,\nhttps://evil.example/steal.mp4\n#EXT-X-ENDLIST\n"),
                                        "application/vnd.apple.mpegurl"));
        const Result<PublishedDrmMedia> evilPub =
            server.publishDrmRelay(QUrl(evilPlUrl), QUrl(licenseUrl), QHostAddress::LocalHost);
        REQUIRE(evilPub.has_value());
        const QByteArray evilResp =
            httpExchange(*port, "GET " + evilPub->playlistUrl.path().toUtf8() +
                                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(evilResp.startsWith("HTTP/1.1 502"));

        // 7. After clearMedia(), DRM and cover tokens are revoked -> 404.
        server.clearMedia();
        const QByteArray revokedPl =
            httpExchange(*port, "GET " + evilPub->playlistUrl.path().toUtf8() +
                                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(revokedPl.startsWith("HTTP/1.1 404"));
        const QByteArray revokedCov = httpExchange(
            *port, "GET " + proxiedCover.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(revokedCov.startsWith("HTTP/1.1 404"));
    }

    TEST_CASE("streams progressive tracks from AudioCache through the LAN bridge")
    {
        test::FakeOrigin origin;
        const QByteArray audioBytes(120000, 'A');
        test::FakeOrigin::Resource res;
        res.body = audioBytes;
        res.type = "audio/mpeg";
        const QString url = QStringLiteral("https://cdn.test/track.mp3");
        origin.serve(url, res);

        cache::MemoryTier memory(4 << 20);
        cache::AudioCache audioCache(origin, memory, cache::FileOps::posix());
        cache::TrackInfo info;
        info.key = {.trackId = QStringLiteral("77"), .preset = QStringLiteral("mp3_1_0")};
        info.protocol = cache::StreamProtocol::Progressive;
        info.mimeType = QStringLiteral("audio/mpeg");

        cache::AudioReaderPtr reader;
        audioCache.open(
            info, [url](bool, const cache::UrlCallback& done) { done(QUrl(url)); }, &audioCache,
            [&](Result<cache::AudioReaderPtr> r) {
                if (r) {
                    reader = *r;
                }
            });
        REQUIRE(test::waitUntil([&] { return reader != nullptr; }));

        CastMediaServer server;
        Result<std::uint16_t> port = server.start(0);
        REQUIRE(port.has_value());
        Result<PublishedMedia> pub = server.publishCacheReader(reader, QHostAddress::LocalHost);
        REQUIRE(pub.has_value());

        const QByteArray resp =
            httpExchange(*port, "GET " + pub->url.path().toUtf8() +
                                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-1023\r\nConnection: close\r\n\r\n");
        CHECK(resp.startsWith("HTTP/1.1 206 Partial Content"));
        CHECK(resp.contains("Content-Range: bytes 0-1023/120000"));
        const qsizetype sep = resp.indexOf("\r\n\r\n");
        REQUIRE(sep > 0);
        CHECK(resp.mid(sep + 4).size() == 1024);
    }

    TEST_CASE("cancelling active streams rapidly does not self-join worker threads")
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("large.mp3"));
        const QByteArray body(4 * 1024 * 1024, 'Z');
        {
            QFile f(path);
            REQUIRE(f.open(QIODevice::WriteOnly));
            REQUIRE(f.write(body) == body.size());
        }

        CastMediaServer server;
        Result<std::uint16_t> port = server.start(0);
        REQUIRE(port.has_value());

        for (int i = 0; i < 8; ++i) {
            Result<PublishedMedia> pub = server.publishLocalFile(path, QHostAddress::LocalHost);
            REQUIRE(pub.has_value());
            QTcpSocket client;
            client.connectToHost(QHostAddress::LocalHost, *port);
            REQUIRE(test::waitUntil([&] { return client.state() == QAbstractSocket::ConnectedState; }));
            (void)client.write("GET " + pub->url.path().toUtf8() +
                               " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
            (void)client.flush();
            REQUIRE(test::waitUntil([&] { return client.bytesAvailable() > 0; }));
            // Interrupt mid-stream (the exact race that previously dropped ActiveStream's last shared_ptr on the
            // worker thread and threw std::system_error EDEADLK).
            server.clearMedia();
            client.abort();
        }
    }

    TEST_CASE("WAV transcode returns 502 on unopenable media and 200 with chunked WAV on valid audio")
    {
        QTemporaryDir dir;
        const QString brokenPath = dir.filePath(QStringLiteral("corrupt.wma"));
        {
            QFile f(brokenPath);
            REQUIRE(f.open(QIODevice::WriteOnly));
            REQUIRE(f.write("not valid audio") > 0);
        }
        // Use a non-native extension so CastMediaServer chooses the on-the-fly WAV transcode path, while FFmpeg
        // still probes the real MP3 content inside the file.
        const QString validPath = dir.filePath(QStringLiteral("sine.wma"));
        REQUIRE(QFile::copy(QStringLiteral(NOCTARA_SOURCE_DIR "/tests/fixtures/audio/sine.mp3"), validPath));

        CastMediaServer server;
        Result<std::uint16_t> port = server.start(0);
        REQUIRE(port.has_value());

        Result<PublishedMedia> brokenPub = server.publishLocalFile(brokenPath, QHostAddress::LocalHost);
        REQUIRE(brokenPub.has_value());
        CHECK(brokenPub->contentType == u"audio/wav");
        CHECK_FALSE(brokenPub->rangeSeekable);

        const QByteArray failResp =
            httpExchange(*port, "GET " + brokenPub->url.path().toUtf8() +
                                    " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(failResp.startsWith("HTTP/1.1 502 Bad Gateway"));

        Result<PublishedMedia> okPub = server.publishLocalFile(validPath, QHostAddress::LocalHost);
        REQUIRE(okPub.has_value());
        CHECK(okPub->contentType == u"audio/wav");

        const QByteArray okResp = httpExchange(*port, "GET " + okPub->url.path().toUtf8() +
                                                          " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        CHECK(okResp.startsWith("HTTP/1.1 200 OK"));
        CHECK(okResp.contains("Transfer-Encoding: chunked"));
        CHECK(okResp.contains("RIFF"));
        CHECK(okResp.contains("WAVE"));
        CHECK(okResp.endsWith("0\r\n\r\n"));
    }
}

TEST_SUITE("cast.client")
{
    TEST_CASE("connects over TLS, launches CC1AD845 and A12D4273, plays media, and reports DRM failure")
    {
        test::TestCertificate cert;
        std::mutex stateMutex;
        QStringList launchedApps;
        QString lastLicenseUrl;
        const bool failDrmLoad = true;

        // Use OpenSSL directly on test::TcpServer so the mock Cast TLS receiver works identically on Linux,
        // macOS (SecureTransport) and Windows (Schannel), where QSslServer rejects raw PEM private keys.
        const test::TcpServer server([&](test::SocketHandle fd) {
            SSL* ssl = SSL_new(static_cast<SSL_CTX*>(cert.context()));
            if (ssl == nullptr) {
                return;
            }
            const auto freeSsl = [&] {
                SSL_shutdown(ssl);
                SSL_free(ssl);
            };
            SSL_set_fd(ssl, static_cast<int>(fd));
            if (SSL_accept(ssl) != 1) {
                SSL_free(ssl);
                return;
            }
            const auto writeAll = [ssl](const QByteArray& bytes) {
                qsizetype sent = 0;
                while (sent < bytes.size()) {
                    const int n = SSL_write(ssl, bytes.constData() + sent, static_cast<int>(bytes.size() - sent));
                    if (n <= 0) {
                        return false;
                    }
                    sent += n;
                }
                return true;
            };
            QByteArray srvBuf;
            std::array<char, 4096> chunk{};
            while (true) {
                const int got = SSL_read(ssl, chunk.data(), static_cast<int>(chunk.size()));
                if (got <= 0) {
                    break;
                }
                srvBuf.append(chunk.data(), got);
                Result<std::vector<CastMessage>> msgs = extractFrames(srvBuf);
                if (!msgs) {
                    continue;
                }
                for (const CastMessage& msg : *msgs) {
                    const std::optional<QJsonObject> json = parseJsonPayload(msg);
                    if (!json) {
                        continue;
                    }
                    const QString type = json->value(QStringLiteral("type")).toString();
                    const int reqId = json->value(QStringLiteral("requestId")).toInt();
                    if (msg.ns == QLatin1StringView(kNsHeartbeat) && type == u"PING") {
                        (void)writeAll(frameCastMessage(makePong(msg.destinationId, msg.sourceId)));
                    } else if (msg.ns == QLatin1StringView(kNsReceiver) && type == u"LAUNCH") {
                        const QString appId = json->value(QStringLiteral("appId")).toString();
                        {
                            const std::scoped_lock lock(stateMutex);
                            launchedApps.append(appId);
                        }
                        const QJsonObject status{
                            {QStringLiteral("type"), QStringLiteral("RECEIVER_STATUS")},
                            {QStringLiteral("requestId"), reqId},
                            {QStringLiteral("status"),
                             QJsonObject{{QStringLiteral("volume"), QJsonObject{{QStringLiteral("level"), 0.8},
                                                                                {QStringLiteral("muted"), false}}},
                                         {QStringLiteral("applications"),
                                          QJsonArray{QJsonObject{
                                              {QStringLiteral("appId"), appId},
                                              {QStringLiteral("sessionId"), QString(QStringLiteral("sess-") + appId)},
                                              {QStringLiteral("transportId"), QString(QStringLiteral("web-") + appId)},
                                              {QStringLiteral("namespaces"),
                                               QJsonArray{QJsonObject{
                                                   {QStringLiteral("name"), QString::fromLatin1(kNsMedia)}}}}}}}}}};
                        (void)writeAll(
                            frameCastMessage(makeJsonMessage(QString::fromLatin1(kDefaultReceiverId), msg.sourceId,
                                                             QString::fromLatin1(kNsReceiver), status)));
                    } else if (msg.ns == QLatin1StringView(kNsMedia) && type == u"LOAD") {
                        const QJsonObject media = json->value(QStringLiteral("media")).toObject();
                        const QJsonObject exo = media.value(QStringLiteral("customData"))
                                                    .toObject()
                                                    .value(QStringLiteral("exoPlayerConfig"))
                                                    .toObject();
                        if (!exo.isEmpty()) {
                            {
                                const std::scoped_lock lock(stateMutex);
                                lastLicenseUrl = exo.value(QStringLiteral("licenseUrl")).toString();
                            }
                            if (failDrmLoad) {
                                const QJsonObject failed{{QStringLiteral("type"), QStringLiteral("LOAD_FAILED")},
                                                         {QStringLiteral("requestId"), reqId},
                                                         {QStringLiteral("reason"), QStringLiteral("DRM_ERROR")}};
                                (void)writeAll(frameCastMessage(makeJsonMessage(
                                    msg.destinationId, msg.sourceId, QString::fromLatin1(kNsMedia), failed)));
                                continue;
                            }
                        }
                        const QJsonObject playing{
                            {QStringLiteral("type"), QStringLiteral("MEDIA_STATUS")},
                            {QStringLiteral("requestId"), reqId},
                            {QStringLiteral("status"),
                             QJsonArray{QJsonObject{{QStringLiteral("mediaSessionId"), 1},
                                                    {QStringLiteral("playerState"), QStringLiteral("PLAYING")},
                                                    {QStringLiteral("currentTime"), 1.0}}}}};
                        (void)writeAll(frameCastMessage(
                            makeJsonMessage(msg.destinationId, msg.sourceId, QString::fromLatin1(kNsMedia), playing)));
                    }
                }
            }
            freeSsl();
        });
        REQUIRE(server.port() != 0);

        CastClient client;
        CastDevice dev;
        dev.id = QStringLiteral("mock-tv");
        dev.name = QStringLiteral("Mock TV");
        dev.address = QHostAddress::LocalHost;
        dev.port = server.port();
        client.connectToDevice(dev);
        REQUIRE(test::waitUntil([&] { return client.connected(); }));

        // 1. Regular track launches CC1AD845 and reaches Playing.
        CastMediaLoad regular;
        regular.contentId = QStringLiteral("1");
        regular.contentUrl = QStringLiteral("http://127.0.0.1:9999/audio/tok");
        regular.contentType = QStringLiteral("audio/mpeg");
        regular.title = QStringLiteral("Track One");
        client.loadMedia(regular, QString::fromLatin1(kDefaultReceiverAppId));
        REQUIRE(test::waitUntil([&] { return client.mediaState() == MediaPlayerState::Playing; }));
        {
            const std::scoped_lock lock(stateMutex);
            CHECK(launchedApps.contains(QString::fromLatin1(kDefaultReceiverAppId)));
        }
        CHECK(client.deviceVolume() == doctest::Approx(0.8));

        // 2. DRM track switches to A12D4273 with exoPlayerConfig; simulated LOAD_FAILED reports drm=true.
        QSignalSpy failSpy(&client, &CastClient::loadFailed);
        CastMediaLoad drmLoad;
        drmLoad.contentId = QStringLiteral("2");
        drmLoad.contentUrl = QStringLiteral("https://playback.media-streaming.soundcloud.cloud/x.m3u8");
        drmLoad.contentType = QStringLiteral("application/x-mpegurl");
        drmLoad.hlsFmp4 = true;
        drmLoad.drm = CastDrmConfig{.licenseUrl = QStringLiteral("https://license.test/wv?license_token=tok123")};
        client.loadMedia(drmLoad, QString::fromLatin1(kDrmReceiverAppId));
        REQUIRE(test::waitUntil([&] { return failSpy.count() == 1; }));
        {
            const std::scoped_lock lock(stateMutex);
            CHECK(launchedApps.contains(QString::fromLatin1(kDrmReceiverAppId)));
            CHECK(lastLicenseUrl == u"https://license.test/wv?license_token=tok123");
        }
        CHECK(failSpy.at(0).at(1).toBool() == true);

        client.disconnectFromDevice(false);
        CHECK_FALSE(client.connected());
    }

    TEST_CASE("CastBackend relays DRM over LAN in bridge mode, retries direct HTTPS once, then falls back locally")
    {
        test::TestCertificate cert;
        std::mutex stateMutex;
        QStringList seenContentUrls;
        QStringList seenLicenseUrls;
        QStringList seenCoverUrls;

        const test::TcpServer server([&](test::SocketHandle fd) {
            SSL* ssl = SSL_new(static_cast<SSL_CTX*>(cert.context()));
            if (ssl == nullptr) {
                return;
            }
            const auto freeSsl = [&] {
                SSL_shutdown(ssl);
                SSL_free(ssl);
            };
            SSL_set_fd(ssl, static_cast<int>(fd));
            if (SSL_accept(ssl) != 1) {
                SSL_free(ssl);
                return;
            }
            const auto writeAll = [&](const QByteArray& bytes) {
                qsizetype off = 0;
                while (off < bytes.size()) {
                    const int n = SSL_write(ssl, bytes.constData() + off, static_cast<int>(bytes.size() - off));
                    if (n <= 0) {
                        return false;
                    }
                    off += n;
                }
                return true;
            };

            QByteArray readBuf;
            std::array<char, 4096> tmp{};
            while (true) {
                const int n = SSL_read(ssl, tmp.data(), static_cast<int>(tmp.size()));
                if (n <= 0) {
                    break;
                }
                readBuf.append(tmp.data(), n);
                const Result<std::vector<CastMessage>> frames = extractFrames(readBuf);
                if (!frames) {
                    break;
                }
                for (const CastMessage& msg : *frames) {
                    const std::optional<QJsonObject> json = parseJsonPayload(msg);
                    if (!json) {
                        continue;
                    }
                    const QString type = json->value(QStringLiteral("type")).toString();
                    const int reqId = json->value(QStringLiteral("requestId")).toInt();
                    if (msg.ns == QLatin1StringView(kNsHeartbeat) && type == u"PING") {
                        (void)writeAll(frameCastMessage(makePong(msg.destinationId, msg.sourceId)));
                    } else if (msg.ns == QLatin1StringView(kNsReceiver) && type == u"LAUNCH") {
                        const QString appId = json->value(QStringLiteral("appId")).toString();
                        const QJsonObject status{
                            {QStringLiteral("type"), QStringLiteral("RECEIVER_STATUS")},
                            {QStringLiteral("requestId"), reqId},
                            {QStringLiteral("status"),
                             QJsonObject{{QStringLiteral("applications"),
                                          QJsonArray{QJsonObject{
                                              {QStringLiteral("appId"), appId},
                                              {QStringLiteral("sessionId"), QStringLiteral("sess-drm")},
                                              {QStringLiteral("transportId"), QStringLiteral("tr-drm")}}}}}}};
                        (void)writeAll(
                            frameCastMessage(makeJsonMessage(QString::fromLatin1(kDefaultReceiverId), msg.sourceId,
                                                             QString::fromLatin1(kNsReceiver), status)));
                    } else if (msg.ns == QLatin1StringView(kNsMedia) && type == u"LOAD") {
                        const QJsonObject media = json->value(QStringLiteral("media")).toObject();
                        const QJsonObject exo = media.value(QStringLiteral("customData"))
                                                    .toObject()
                                                    .value(QStringLiteral("exoPlayerConfig"))
                                                    .toObject();
                        const QJsonArray imgs = media.value(QStringLiteral("metadata"))
                                                    .toObject()
                                                    .value(QStringLiteral("images"))
                                                    .toArray();
                        {
                            const std::scoped_lock lock(stateMutex);
                            seenContentUrls.append(media.value(QStringLiteral("contentUrl")).toString());
                            seenLicenseUrls.append(exo.value(QStringLiteral("licenseUrl")).toString());
                            if (!imgs.isEmpty()) {
                                seenCoverUrls.append(imgs.first().toObject().value(QStringLiteral("url")).toString());
                            }
                        }
                        const QJsonObject failed{{QStringLiteral("type"), QStringLiteral("LOAD_FAILED")},
                                                 {QStringLiteral("requestId"), reqId},
                                                 {QStringLiteral("reason"), QStringLiteral("DRM_ERROR")}};
                        (void)writeAll(frameCastMessage(
                            makeJsonMessage(msg.destinationId, msg.sourceId, QString::fromLatin1(kNsMedia), failed)));
                    }
                }
            }
            freeSsl();
        });
        REQUIRE(server.port() != 0);

        settings::SettingsStore store(settings::Schema::builtin());
        test::FakeOrigin origin;
        cache::MemoryTier memory(1 << 20);
        cache::AudioCache audioCache(origin, memory, cache::FileOps::posix());
        CastClient client;
        DlnaClient dlnaClient;
        CastMediaServer mediaServer(&origin);
        CastBackend backend(store, audioCache, client, dlnaClient, mediaServer);

        CastDevice dev;
        dev.id = QStringLiteral("mock-drm-tv");
        dev.name = QStringLiteral("Mock DRM TV");
        dev.address = QHostAddress::LocalHost;
        dev.port = server.port();
        client.connectToDevice(dev);
        REQUIRE(test::waitUntil([&] { return client.connected(); }));

        QSignalSpy fallbackSpy(&backend, &CastBackend::drmFallbackRequested);

        media::PlaybackSource src;
        src.info.key = {.trackId = QStringLiteral("42"), .preset = QStringLiteral("ctr-encrypted-hls/aac_160k")};
        src.info.title = QStringLiteral("Protected Track");
        src.info.artist = QStringLiteral("Artist");
        src.info.artworkUrl = QUrl(QStringLiteral("https://i1.sndcdn.com/art.jpg"));
        src.info.drm = true;
        src.info.durationMs = 180000;
        src.protectedStream = [](QObject*, std::function<void(Result<api::ProtectedStream>)> done) {
            done(api::ProtectedStream{
                .url = QUrl(QStringLiteral("https://playback.media-streaming.soundcloud.cloud/42/playlist.m3u8")),
                .licenseToken = QStringLiteral("tokXYZ")});
        };

        // Default delivery is "bridge": attempt 1 uses local LAN DRM relay + proxied cover; on LOAD_FAILED,
        // attempt 2 retries direct HTTPS URLs; on second LOAD_FAILED, emits drmFallbackRequested.
        backend.load(src, 0, false);
        REQUIRE(test::waitUntil([&] { return fallbackSpy.count() == 1; }));
        {
            const std::scoped_lock lock(stateMutex);
            REQUIRE(seenContentUrls.size() == 2);
            REQUIRE(seenLicenseUrls.size() == 2);
            REQUIRE(seenCoverUrls.size() == 2);
            CHECK(seenContentUrls[0].startsWith(u"http://127.0.0.1:"));
            CHECK(seenContentUrls[0].endsWith(u"/playlist.m3u8"));
            CHECK(seenLicenseUrls[0].startsWith(u"http://127.0.0.1:"));
            CHECK(seenLicenseUrls[0].endsWith(u"/license"));
            CHECK(seenCoverUrls[0].startsWith(u"http://127.0.0.1:"));

            CHECK(seenContentUrls[1] == u"https://playback.media-streaming.soundcloud.cloud/42/playlist.m3u8");
            CHECK(seenLicenseUrls[1].startsWith(
                u"https://license.media-streaming.soundcloud.cloud/playback/widevine?license_token=tokXYZ"));
            CHECK(seenCoverUrls[1] == u"https://i1.sndcdn.com/art.jpg");
        }

        // In "direct" mode: attempt 1 tries direct HTTPS; on LOAD_FAILED, attempt 2 retries local LAN DRM relay.
        {
            const std::scoped_lock lock(stateMutex);
            seenContentUrls.clear();
            seenLicenseUrls.clear();
            seenCoverUrls.clear();
        }
        fallbackSpy.clear();
        REQUIRE(store.setUserValue(settings::keys::CastDelivery, QStringLiteral("direct")));
        backend.load(src, 0, false);
        REQUIRE(test::waitUntil([&] { return fallbackSpy.count() == 1; }));
        {
            const std::scoped_lock lock(stateMutex);
            REQUIRE(seenContentUrls.size() == 2);
            CHECK(seenContentUrls[0] == u"https://playback.media-streaming.soundcloud.cloud/42/playlist.m3u8");
            CHECK(seenContentUrls[1].startsWith(u"http://127.0.0.1:"));
            CHECK(seenLicenseUrls[1].startsWith(u"http://127.0.0.1:"));
        }

        backend.stop();
        client.disconnectFromDevice(false);
    }

    TEST_CASE("immediate remote close during TLS handshake emits disconnected without crashing")
    {
        const test::TcpServer closingServer([](test::SocketHandle) {});
        REQUIRE(closingServer.port() != 0);

        CastClient client;
        QSignalSpy disconnectedSpy(&client, &CastClient::disconnected);
        CastDevice dev;
        dev.id = QStringLiteral("closing-tv");
        dev.name = QStringLiteral("Closing TV");
        dev.address = QHostAddress::LocalHost;
        dev.port = closingServer.port();
        client.connectToDevice(dev);
        REQUIRE(test::waitUntil([&] { return disconnectedSpy.count() >= 1; }));
        CHECK_FALSE(client.connected());
    }
}

TEST_SUITE("cast.controller")
{
    TEST_CASE("PlaybackController hands off to Cast and handles DRM cast / fallback / local / skip modes")
    {
        settings::SettingsStore store(settings::Schema::builtin());
        StubApiClient apiClient;
        FakePlaybackBackend native;
        FakePlaybackBackend drm;
        FakePlaybackBackend cast;

        media::PlaybackController controller({.settings = store,
                                              .api = apiClient,
                                              .cache = nullptr,
                                              .native = native,
                                              .protectedBackend = &drm,
                                              .castBackend = &cast,
                                              .metered = [] { return false; },
                                              .statePath = {}});

        api::Track regularTrack;
        regularTrack.id = 10;
        regularTrack.title = QStringLiteral("Regular");
        regularTrack.streamable = true;
        regularTrack.durationMs = 120000;
        regularTrack.transcodings.push_back({.url = QStringLiteral("https://api-v2.soundcloud.com/media/10/stream"),
                                             .protocolName = QStringLiteral("progressive"),
                                             .protocol = cache::StreamProtocol::Progressive,
                                             .preset = QStringLiteral("mp3_1_0"),
                                             .mimeType = QStringLiteral("audio/mpeg"),
                                             .quality = QStringLiteral("sq"),
                                             .durationMs = 120000});

        api::Track drmTrack;
        drmTrack.id = 20;
        drmTrack.title = QStringLiteral("Protected");
        drmTrack.streamable = true;
        drmTrack.durationMs = 200000;
        drmTrack.transcodings.push_back({.url = QStringLiteral("https://api-v2.soundcloud.com/media/20/stream"),
                                         .protocolName = QStringLiteral("ctr-encrypted-hls"),
                                         .protocol = cache::StreamProtocol::Hls,
                                         .preset = QStringLiteral("aac_160k"),
                                         .mimeType = QStringLiteral("audio/mp4"),
                                         .quality = QStringLiteral("sq"),
                                         .durationMs = 200000,
                                         .encrypted = true});

        // Start playing regular track locally, seek to 15s, then activate Cast -> hands off at 15s.
        controller.playTracks({regularTrack, drmTrack}, 0, {});
        REQUIRE(native.loadedIds.size() == 1);
        controller.seek(15000);
        controller.setCastActive(true);
        REQUIRE(cast.loadedIds.size() == 1);
        CHECK(cast.loadedIds.back() == u"10");
        CHECK(cast.lastStartMs == 15000);
        CHECK_FALSE(cast.lastPaused);

        // Next track is DRM; default cast.drm_behavior == "cast" routes it natively to Cast backend.
        controller.next();
        REQUIRE(cast.loadedIds.size() == 2);
        CHECK(cast.loadedIds.back() == u"20");
        CHECK(cast.lastDrm);

        // If Cast device refuses DRM, fallbackCastDrmToLocal() seamlessly plays that track on local DRM backend.
        controller.fallbackCastDrmToLocal();
        REQUIRE(drm.loadedIds.size() == 1);
        CHECK(drm.loadedIds.back() == u"20");

        // Returning to regular track goes back to Cast automatically.
        controller.previous();
        REQUIRE(cast.loadedIds.size() == 3);
        CHECK(cast.loadedIds.back() == u"10");

        // cast.drm_behavior == "local" routes DRM tracks straight to local DRM backend.
        REQUIRE(store.setUserValue(settings::keys::CastDrmBehavior, QStringLiteral("local")));
        controller.next();
        REQUIRE(drm.loadedIds.size() == 2);
        CHECK(drm.loadedIds.back() == u"20");

        // cast.drm_behavior == "skip" skips DRM tracks with CastDrmSkipped.
        REQUIRE(store.setUserValue(settings::keys::CastDrmBehavior, QStringLiteral("skip")));
        QSignalSpy problemSpy(&controller, &media::PlaybackController::problem);
        controller.playTracks({drmTrack, regularTrack}, 0, {});
        REQUIRE(problemSpy.count() >= 1);
        CHECK(problemSpy.at(0).at(0).toInt() == static_cast<int>(ErrorCode::CastDrmSkipped));
        CHECK(controller.trackId() == u"10");
        CHECK(cast.loadedIds.back() == u"10");

        // Disconnect Cast -> hands back seamlessly to native backend.
        controller.setCastActive(false);
        CHECK(native.loadedIds.back() == u"10");
    }
}

TEST_SUITE("cast.dlna")
{
    TEST_CASE("parses SSDP announcements and LG webOS MediaRenderer XML descriptions")
    {
        const QByteArray ssdp =
            QByteArrayLiteral("HTTP/1.1 200 OK\r\n"
                              "LOCATION: http://192.168.1.94:1310/\r\n"
                              "ST: urn:schemas-upnp-org:service:AVTransport:1\r\n"
                              "USN: uuid:lg-tv-123::urn:schemas-upnp-org:service:AVTransport:1\r\n"
                              "SERVER: Linux/i686 UPnP/1,0 DLNADOC/1.50 LGE WebOS TV/Version 0.9\r\n\r\n");
        const std::optional<SsdpAnnouncement> ann = parseSsdpResponse(ssdp);
        REQUIRE(ann.has_value());
        CHECK(ann->location == QUrl(QStringLiteral("http://192.168.1.94:1310/")));
        CHECK(ann->st == u"urn:schemas-upnp-org:service:AVTransport:1");

        const QByteArray lgXml = QByteArrayLiteral(
            "<?xml version=\"1.0\"?>"
            "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
            "<device>"
            "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
            "<friendlyName>[LG] webOS TV KEY0F1C012F</friendlyName>"
            "<modelName>LG TV</modelName>"
            "<UDN>uuid:e96f3bc2-138d-5aa4-b60a-1f0fee1b52e3</UDN>"
            "<serviceList>"
            "<service>"
            "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
            "<controlURL>/AVTransport/e96f3bc2-138d-5aa4-b60a-1f0fee1b52e3/control.xml</controlURL>"
            "</service>"
            "<service>"
            "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
            "<controlURL>/RenderingControl/e96f3bc2-138d-5aa4-b60a-1f0fee1b52e3/control.xml</controlURL>"
            "</service>"
            "</serviceList>"
            "</device></root>");
        const std::optional<CastDevice> dev =
            parseDlnaDeviceDescription(lgXml, QUrl(QStringLiteral("http://192.168.1.94:1310/")));
        REQUIRE(dev.has_value());
        CHECK(dev->id == u"dlna:uuid:e96f3bc2-138d-5aa4-b60a-1f0fee1b52e3");
        CHECK(dev->name == u"[LG] webOS TV KEY0F1C012F");
        CHECK(dev->model == u"LG TV");
        CHECK(dev->protocol == CastProtocolKind::Dlna);
        CHECK(dev->protocolString() == u"dlna");
        CHECK(dev->kind == CastDeviceKind::Tv);
        CHECK(dev->avTransportUrl ==
              QUrl(QStringLiteral("http://192.168.1.94:1310/AVTransport/e96f3bc2-138d-5aa4-b60a-1f0fee1b52e3/"
                                  "control.xml")));
        CHECK(dev->renderingControlUrl == QUrl(QStringLiteral("http://192.168.1.94:1310/RenderingControl/"
                                                              "e96f3bc2-138d-5aa4-b60a-1f0fee1b52e3/control.xml")));
    }

    TEST_CASE("formats/parses UPnP time, DIDL-Lite metadata and SOAP responses")
    {
        CHECK(formatUpnpTime(0) == u"0:00:00");
        CHECK(formatUpnpTime(3723000) == u"1:02:03");
        CHECK(parseUpnpTime(QStringLiteral("0:04:15")) == 255000);
        CHECK(parseUpnpTime(QStringLiteral("NOT_IMPLEMENTED")) == 0);
        CHECK(parseUpnpTime(QStringLiteral("999999999999:00:00")) == 0);
        CHECK(parseUpnpTime(QStringLiteral("0:00:1e300")) == 0);
        CHECK(parseUpnpTime(QStringLiteral("0:00:nan")) == 0);

        DlnaDiscovery dlnaDiscovery;
        CHECK(dlnaDiscovery.deviceCount() == 0);

        CastMediaLoad media;
        media.contentUrl = QStringLiteral("http://192.168.1.97:8888/audio/tok?a=1&b=2");
        media.contentType = QStringLiteral("audio/mpeg");
        media.title = QStringLiteral("Let It Happen & More");
        media.artist = QStringLiteral("Tame <Impala>");
        media.coverUrl = QStringLiteral("https://i1.sndcdn.com/cover.jpg");
        media.durationMs = 467000;

        const QString didl = buildDidlLiteMetadata(media, true);
        CHECK(didl.contains(u"Let It Happen &amp; More"));
        CHECK(didl.contains(u"Tame &lt;Impala&gt;"));
        CHECK(didl.contains(u"DLNA.ORG_OP=01"));
        CHECK(didl.contains(u"duration=\"0:07:47\""));
        CHECK(didl.contains(u"<upnp:albumArtURI>https://i1.sndcdn.com/cover.jpg</upnp:albumArtURI>"));

        const QByteArray transportXml =
            QByteArrayLiteral("<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
                              "<u:GetTransportInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
                              "<CurrentTransportState>PLAYING</CurrentTransportState>"
                              "</u:GetTransportInfoResponse></s:Body></s:Envelope>");
        CHECK(parseDlnaTransportState(transportXml) == MediaPlayerState::Playing);

        const QByteArray posXml =
            QByteArrayLiteral("<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
                              "<u:GetPositionInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
                              "<TrackDuration>0:03:20</TrackDuration><RelTime>0:00:45</RelTime>"
                              "</u:GetPositionInfoResponse></s:Body></s:Envelope>");
        const std::optional<DlnaPositionInfo> pos = parseDlnaPositionInfo(posXml);
        REQUIRE(pos.has_value());
        CHECK(pos->relTimeMs == 45000);
        CHECK(pos->hasDuration);
        CHECK(pos->durationMs == 200000);

        const QByteArray volXml =
            QByteArrayLiteral("<r><CurrentVolume>64</CurrentVolume><CurrentMute>1</CurrentMute></r>");
        CHECK(parseDlnaVolume(volXml).value_or(-1.0) == doctest::Approx(0.64));
        CHECK(parseDlnaMute(volXml).value_or(false) == true);
    }

    TEST_CASE("DlnaClient connects, retries SetAVTransportURI after Stop, plays, pauses and sets volume")
    {
        QTcpServer mockTv;
        REQUIRE(mockTv.listen(QHostAddress::LocalHost, 0));

        QStringList seenActions;
        bool rejectFirstSetUri = true;
        QString lastSetUri;

        QObject::connect(&mockTv, &QTcpServer::newConnection, &mockTv, [&] {
            while (mockTv.hasPendingConnections()) {
                QTcpSocket* sock = mockTv.nextPendingConnection();
                const auto buf = std::make_shared<QByteArray>();
                QObject::connect(sock, &QAbstractSocket::disconnected, sock, &QObject::deleteLater);
                QObject::connect(sock, &QIODevice::readyRead, sock, [&, sock, buf] {
                    buf->append(sock->readAll());
                    const qsizetype hdrEnd = buf->indexOf("\r\n\r\n");
                    if (hdrEnd < 0) {
                        return;
                    }
                    const QByteArray header = buf->left(hdrEnd);
                    qsizetype contentLen = 0;
                    QByteArray soapAction;
                    for (const QByteArray& line : header.split('\n')) {
                        const QByteArray trimmed = line.trimmed();
                        const QByteArray lower = trimmed.toLower();
                        if (lower.startsWith("content-length:")) {
                            contentLen = trimmed.mid(15).trimmed().toLongLong();
                        } else if (lower.startsWith("soapaction:")) {
                            soapAction = trimmed.mid(11).trimmed();
                        }
                    }
                    if (buf->size() < hdrEnd + 4 + contentLen) {
                        return;
                    }
                    const QByteArray body = buf->mid(hdrEnd + 4, contentLen);
                    QByteArray respBody;
                    int status = 200;

                    if (soapAction.contains("#GetTransportInfo")) {
                        seenActions.append(QStringLiteral("GetTransportInfo"));
                        respBody = QByteArrayLiteral("<CurrentTransportState>STOPPED</CurrentTransportState>");
                    } else if (soapAction.contains("#GetVolume")) {
                        seenActions.append(QStringLiteral("GetVolume"));
                        respBody = QByteArrayLiteral("<CurrentVolume>55</CurrentVolume>");
                    } else if (soapAction.contains("#GetMute")) {
                        seenActions.append(QStringLiteral("GetMute"));
                        respBody = QByteArrayLiteral("<CurrentMute>0</CurrentMute>");
                    } else if (soapAction.contains("#SetAVTransportURI")) {
                        seenActions.append(QStringLiteral("SetAVTransportURI"));
                        if (rejectFirstSetUri) {
                            rejectFirstSetUri = false;
                            status = 500;
                            respBody = QByteArrayLiteral("<errorCode>701</errorCode>");
                        } else {
                            const QString bodyStr = QString::fromUtf8(body);
                            const qsizetype s = bodyStr.indexOf(u"<CurrentURI>");
                            const qsizetype e = bodyStr.indexOf(u"</CurrentURI>");
                            if (s >= 0 && e > s) {
                                lastSetUri = bodyStr.mid(s + 12, e - (s + 12));
                            }
                            respBody = QByteArrayLiteral("<SetAVTransportURIResponse/>");
                        }
                    } else if (soapAction.contains("#Stop")) {
                        seenActions.append(QStringLiteral("Stop"));
                        respBody = QByteArrayLiteral("<StopResponse/>");
                    } else if (soapAction.contains("#Play")) {
                        seenActions.append(QStringLiteral("Play"));
                        respBody = QByteArrayLiteral("<PlayResponse/>");
                    } else if (soapAction.contains("#Pause")) {
                        seenActions.append(QStringLiteral("Pause"));
                        respBody = QByteArrayLiteral("<PauseResponse/>");
                    } else if (soapAction.contains("#SetVolume")) {
                        seenActions.append(QStringLiteral("SetVolume"));
                        respBody = QByteArrayLiteral("<SetVolumeResponse/>");
                    }

                    const QByteArray http = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) +
                                            (status == 200 ? QByteArrayLiteral(" OK\r\n")
                                                           : QByteArrayLiteral(" Internal Server Error\r\n")) +
                                            QByteArrayLiteral("Content-Type: text/xml\r\nContent-Length: ") +
                                            QByteArray::number(respBody.size()) +
                                            QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + respBody;
                    (void)sock->write(http);
                    sock->disconnectFromHost();
                });
            }
        });

        DlnaClient client;
        CastDevice dev;
        dev.id = QStringLiteral("dlna:mock-lg");
        dev.name = QStringLiteral("Mock LG webOS");
        dev.model = QStringLiteral("LG TV");
        dev.address = QHostAddress::LocalHost;
        dev.port = mockTv.serverPort();
        dev.protocol = CastProtocolKind::Dlna;
        dev.avTransportUrl =
            QUrl(QStringLiteral("http://127.0.0.1:%1/AVTransport/control.xml").arg(mockTv.serverPort()));
        dev.renderingControlUrl =
            QUrl(QStringLiteral("http://127.0.0.1:%1/RenderingControl/control.xml").arg(mockTv.serverPort()));

        client.connectToDevice(dev);
        REQUIRE(test::waitUntil([&] { return client.connected(); }));
        REQUIRE(test::waitUntil([&] { return qFuzzyCompare(client.deviceVolume(), 0.55); }));
        CHECK(seenActions.contains(QStringLiteral("GetVolume")));

        CastMediaLoad load;
        load.contentUrl = QStringLiteral("http://127.0.0.1:9999/audio/dlna-tok");
        load.contentType = QStringLiteral("audio/mpeg");
        load.title = QStringLiteral("Song");
        load.autoplay = true;
        client.loadMedia(load, true);
        REQUIRE(test::waitUntil([&] { return client.mediaState() == MediaPlayerState::Playing; }));
        CHECK(seenActions.contains(QStringLiteral("Stop")));
        CHECK(seenActions.contains(QStringLiteral("Play")));
        CHECK(lastSetUri == u"http://127.0.0.1:9999/audio/dlna-tok");

        client.pause();
        REQUIRE(test::waitUntil([&] { return client.mediaState() == MediaPlayerState::Paused; }));

        client.setVolume(0.75);
        REQUIRE(test::waitUntil([&] { return seenActions.contains(QStringLiteral("SetVolume")); }));

        client.disconnectFromDevice(false);
        CHECK_FALSE(client.connected());
    }
}
