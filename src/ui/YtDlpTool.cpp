#include "ui/YtDlpTool.hpp"

#include "core/FileIo.hpp"
#include "core/Log.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <memory>

namespace noctara::ui {

namespace {

constexpr QLatin1StringView kReleaseBase("https://github.com/yt-dlp/yt-dlp/releases/latest/download/");
constexpr QLatin1StringView kAudioFormatSelector("bestaudio[ext=m4a]/bestaudio[ext=webm]/bestaudio/best");

QString cleanTitleSuffixes(QString text)
{
    static const QRegularExpression kBracketJunk(
        QStringLiteral(
            R"(\s*[\(\[](?:official\s+(?:music\s+)?(?:video|audio|lyric(?:s)?(?:\s+video)?|visualizer|hd|4k)|"
                       R"(?:audio|lyrics?|hd|hq|4k|explicit|remastered(?:\s+\d{4})?))[\)\]]\s*$)"),
        QRegularExpression::CaseInsensitiveOption);
    while (true) {
        const QString next = text.trimmed().remove(kBracketJunk).trimmed();
        if (next == text) {
            break;
        }
        text = next;
    }
    return text.trimmed();
}

QString cleanUploader(QString uploader)
{
    uploader = uploader.trimmed();
    static constexpr QLatin1StringView kTopic(" - Topic");
    if (uploader.endsWith(kTopic, Qt::CaseInsensitive)) {
        uploader.chop(kTopic.size());
    }
    static constexpr QLatin1StringView kVevo("VEVO");
    if (uploader.size() > kVevo.size() + 2 && uploader.endsWith(kVevo)) {
        uploader.chop(kVevo.size());
    }
    return uploader.trimmed();
}

QString extractSha256ForAsset(const QByteArray& sumsBody, const QString& assetName)
{
    const QByteArray wanted = assetName.toUtf8();
    for (const QByteArray& rawLine : sumsBody.split('\n')) {
        const QByteArray line = rawLine.trimmed();
        if (line.size() < 66) {
            continue;
        }
        const QByteArray hex = line.first(64).toLower();
        QByteArray file = line.sliced(64).trimmed();
        if (file.startsWith('*')) {
            file.remove(0, 1);
        }
        if (file == wanted) {
            return QString::fromLatin1(hex);
        }
    }
    return {};
}

bool isWebpUrl(const QUrl& url)
{
    return url.path().endsWith(QStringLiteral(".webp"), Qt::CaseInsensitive);
}

QUrl pickThumbnail(const QJsonObject& obj)
{
    // Prefer a high-resolution square thumbnail (YouTube Music / Topic uploads provide yt3/lh3.googleusercontent.com
    // square art), otherwise fall back to the highest-resolution standard thumbnail (preferring JPEG/PNG over WebP on
    // ties so systems without Qt's WebP plugin still decode it).
    const QJsonArray thumbs = obj.value(QStringLiteral("thumbnails")).toArray();
    QUrl bestSquare;
    int bestSquareWidth = 0;
    bool bestSquareWebp = true;
    QUrl bestAny;
    int bestAnyWidth = 0;
    bool bestAnyWebp = true;
    for (const QJsonValue val : thumbs) {
        const QJsonObject t = val.toObject();
        const QUrl url(t.value(QStringLiteral("url")).toString(), QUrl::StrictMode);
        if (!url.isValid() || (url.scheme() != u"https" && url.scheme() != u"http")) {
            continue;
        }
        const int w = t.value(QStringLiteral("width")).toInt(0);
        const int h = t.value(QStringLiteral("height")).toInt(0);
        const bool webp = isWebpUrl(url);
        if (w > 0 && h > 0 && std::abs(w - h) <= 4 &&
            (!bestSquare.isValid() || w > bestSquareWidth || (w == bestSquareWidth && !webp && bestSquareWebp))) {
            bestSquare = url;
            bestSquareWidth = w;
            bestSquareWebp = webp;
        }
        if (!bestAny.isValid() || w > bestAnyWidth || (w == bestAnyWidth && !webp && bestAnyWebp)) {
            bestAny = url;
            bestAnyWidth = w;
            bestAnyWebp = webp;
        }
    }
    if (bestSquare.isValid()) {
        return bestSquare;
    }
    if (bestAny.isValid() && !bestAnyWebp && bestAnyWidth > 0) {
        return bestAny;
    }
    if (const QUrl direct(obj.value(QStringLiteral("thumbnail")).toString(), QUrl::StrictMode);
        direct.isValid() && (direct.scheme() == u"https" || direct.scheme() == u"http")) {
        return direct;
    }
    return bestAny;
}

int safeRoundBitrate(double abr)
{
    if (!std::isfinite(abr) || abr <= 0.0) {
        return 0;
    }
    return static_cast<int>(std::lround(std::clamp(abr, 0.0, 1'000'000.0)));
}

std::pair<QString, int> pickAudioFormatInfo(const QJsonObject& obj)
{
    // When yt-dlp runs with `-f ... --dump-single-json`, it populates the chosen stream's acodec/abr at top level.
    const QString topCodec = obj.value(QStringLiteral("acodec")).toString();
    const double topAbr = obj.value(QStringLiteral("abr")).toDouble(0.0);
    if (!topCodec.isEmpty() && topCodec != u"none" && std::isfinite(topAbr) && topAbr > 0.0) {
        return {topCodec.section(u'.', 0, 0), safeRoundBitrate(topAbr)};
    }

    QString bestAudioCodec;
    double bestAudioAbr = 0.0;
    QString bestMuxedCodec;
    double bestMuxedAbr = 0.0;
    const QJsonArray formats = obj.value(QStringLiteral("formats")).toArray();
    for (const QJsonValue val : formats) {
        const QJsonObject f = val.toObject();
        const QString acodec = f.value(QStringLiteral("acodec")).toString();
        const QString vcodec = f.value(QStringLiteral("vcodec")).toString();
        if (acodec.isEmpty() || acodec == u"none") {
            continue;
        }
        const bool audioOnly = vcodec.isEmpty() || vcodec == u"none";
        double abr = f.value(QStringLiteral("abr")).toDouble(0.0);
        if (!std::isfinite(abr) || abr <= 0.0) {
            abr = f.value(QStringLiteral("tbr")).toDouble(0.0);
        }
        if (!std::isfinite(abr) || abr < 0.0) {
            abr = 0.0;
        }
        if (audioOnly) {
            if (bestAudioCodec.isEmpty() || abr > bestAudioAbr) {
                bestAudioCodec = acodec.section(u'.', 0, 0);
                bestAudioAbr = abr;
            }
        } else if (bestMuxedCodec.isEmpty() || abr > bestMuxedAbr) {
            bestMuxedCodec = acodec.section(u'.', 0, 0);
            bestMuxedAbr = abr;
        }
    }
    if (!bestAudioCodec.isEmpty()) {
        return {bestAudioCodec, safeRoundBitrate(bestAudioAbr)};
    }
    return {bestMuxedCodec, safeRoundBitrate(bestMuxedAbr)};
}

QString extractYtDlpError(const QByteArray& stderrData)
{
    QString fallback;
    for (const QByteArray& raw : stderrData.split('\n')) {
        const QString line = QString::fromUtf8(raw).trimmed();
        if (line.isEmpty() || line.startsWith(u"NOCTARA_PROG|")) {
            continue;
        }
        if (line.startsWith(u"ERROR:", Qt::CaseInsensitive)) {
            const QString msg = line.sliced(6).trimmed();
            if (!msg.isEmpty()) {
                return msg;
            }
        }
        if (fallback.isEmpty() && !line.startsWith(u"WARNING:", Qt::CaseInsensitive)) {
            fallback = line;
        }
    }
    return fallback;
}

bool isYouTubeSignInError(const QString& fullStderr)
{
    return fullStderr.contains(QStringLiteral("Sign in to confirm"), Qt::CaseInsensitive) ||
           fullStderr.contains(QStringLiteral("--cookies-from-browser"), Qt::CaseInsensitive) ||
           fullStderr.contains(QStringLiteral("Sign in to confirm your age"), Qt::CaseInsensitive);
}

bool isJsRuntimeMissingError(const QString& fullStderr, bool hasJsRuntime)
{
    if (fullStderr.contains(QStringLiteral("No supported JavaScript runtime"), Qt::CaseInsensitive)) {
        return true;
    }
    return !hasJsRuntime &&
           fullStderr.contains(QStringLiteral("Requested format is not available"), Qt::CaseInsensitive);
}

QString findToolInExtraDirs(const QString& executable, const QStringList& extraDirs)
{
    if (const QString found = QStandardPaths::findExecutable(executable); !found.isEmpty()) {
        return found;
    }
    if (!extraDirs.isEmpty()) {
        return QStandardPaths::findExecutable(executable, extraDirs);
    }
    return {};
}

}  // namespace

YtDlpTool::YtDlpTool(net::INetworkTransport& transport, QString dataDir,
                     std::function<net::ProxyConfig()> proxyProvider, QObject* parent)
    : QObject(parent)
    , m_transport(transport)
    , m_toolsDir(dataDir.isEmpty() ? QString() : dataDir + QStringLiteral("/tools"))
    , m_proxyProvider(std::move(proxyProvider))
{
}

YtDlpTool::~YtDlpTool()
{
    cancel();
}

QString YtDlpTool::releaseAssetName()
{
#if defined(Q_OS_WIN)
#if defined(Q_PROCESSOR_ARM_64)
    return QStringLiteral("yt-dlp_arm64.exe");
#else
    return QStringLiteral("yt-dlp.exe");
#endif
#elif defined(Q_OS_MACOS)
    return QStringLiteral("yt-dlp_macos");
#else
#if defined(Q_PROCESSOR_ARM_64)
    return QStringLiteral("yt-dlp_linux_aarch64");
#else
    return QStringLiteral("yt-dlp_linux");
#endif
#endif
}

QString YtDlpTool::managedPath() const
{
    if (m_toolsDir.isEmpty()) {
        return {};
    }
#if defined(Q_OS_WIN)
    return m_toolsDir + QStringLiteral("/yt-dlp.exe");
#else
    return m_toolsDir + QStringLiteral("/yt-dlp");
#endif
}

void YtDlpTool::invalidatePathCache() const noexcept
{
    m_pathCached = false;
    m_managedCached = false;
    m_executableCached.clear();
}

bool YtDlpTool::managedInstalled() const
{
    if (!m_pathCached) {
        (void)executablePath();
    }
    return m_managedCached;
}

QString YtDlpTool::executablePath() const
{
    if (m_pathCached) {
        return m_executableCached;
    }
    m_pathCached = true;
    m_managedCached = false;
    m_executableCached.clear();
    const QString managed = managedPath();
    if (!managed.isEmpty()) {
        const QFileInfo info(managed);
        if (info.isFile() && info.isExecutable()) {
            m_managedCached = true;
            m_executableCached = managed;
            return m_executableCached;
        }
    }
    if (const QString found = QStandardPaths::findExecutable(QStringLiteral("yt-dlp")); !found.isEmpty()) {
        m_executableCached = found;
        return m_executableCached;
    }
#if defined(Q_OS_MACOS)
    for (const QString& candidate :
         {QStringLiteral("/opt/homebrew/bin/yt-dlp"), QStringLiteral("/usr/local/bin/yt-dlp")}) {
        const QFileInfo info(candidate);
        if (info.isFile() && info.isExecutable()) {
            m_executableCached = candidate;
            return m_executableCached;
        }
    }
#endif
    return m_executableCached;
}

Result<QUrl> YtDlpTool::validateYouTubeUrl(const QString& input)
{
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith(u'-')) {
        return fail(ErrorCode::InvalidArgument, "enter a YouTube link");
    }
    QUrl url(trimmed, QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != u"https" && url.scheme() != u"http")) {
        return fail(ErrorCode::InvalidArgument, "link must start with https://");
    }
    const QString host = url.host().toLower();
    const bool okHost = host == u"youtube.com" || host == u"www.youtube.com" || host == u"m.youtube.com" ||
                        host == u"music.youtube.com" || host == u"youtu.be" || host == u"www.youtu.be";
    if (!okHost) {
        return fail(ErrorCode::InvalidArgument, "only YouTube links are supported");
    }
    return url;
}

std::pair<QString, QString> YtDlpTool::splitYouTubeTitle(const QString& rawTitle, const QString& uploader)
{
    const QString cleaned = cleanTitleSuffixes(rawTitle);
    for (const QStringView sep : {QStringView(u" - "), QStringView(u" – "), QStringView(u" — ")}) {
        if (const qsizetype pos = cleaned.indexOf(sep); pos > 0 && pos + sep.size() < cleaned.size()) {
            const QString left = cleaned.first(pos).trimmed();
            const QString right = cleaned.sliced(pos + sep.size()).trimmed();
            if (!left.isEmpty() && !right.isEmpty()) {
                return {left, right};
            }
        }
    }
    return {cleanUploader(uploader), cleaned.isEmpty() ? rawTitle.trimmed() : cleaned};
}

bool YtDlpTool::isSupportedCookieBrowser(const QString& browser)
{
    static const QStringList kBrowsers = {
        QStringLiteral("firefox"), QStringLiteral("chrome"), QStringLiteral("chromium"), QStringLiteral("brave"),
        QStringLiteral("vivaldi"), QStringLiteral("edge"),   QStringLiteral("opera"),    QStringLiteral("safari")};
    return kBrowsers.contains(browser.toLower());
}

QStringList YtDlpTool::detectedJsRuntimeSpecs()
{
    QStringList extraDirs;
    const QString home = QDir::homePath();
    if (!home.isEmpty()) {
        extraDirs << home + QStringLiteral("/.deno/bin") << home + QStringLiteral("/.bun/bin");
    }
#if defined(Q_OS_MACOS)
    extraDirs << QStringLiteral("/opt/homebrew/bin") << QStringLiteral("/usr/local/bin");
#elif defined(Q_OS_WIN)
    extraDirs << QStringLiteral("C:/Program Files/nodejs");
#endif

    // Match yt-dlp's supported JS runtime priority order: deno, node, quickjs, bun.
    // yt-dlp enables only deno by default, so passing every detected runtime lets Node.js / QuickJS / Bun work
    // automatically without requiring the user to install Deno.
    struct Candidate {
        QLatin1StringView runtime;
        std::initializer_list<QLatin1StringView> executables;
    };
    static constexpr Candidate kCandidates[] = {
        {QLatin1StringView("deno"), {QLatin1StringView("deno")}},
        {QLatin1StringView("node"), {QLatin1StringView("node")}},
        {QLatin1StringView("quickjs"), {QLatin1StringView("qjs"), QLatin1StringView("quickjs")}},
        {QLatin1StringView("bun"), {QLatin1StringView("bun")}},
    };

    QStringList specs;
    for (const Candidate& cand : kCandidates) {
        for (const QLatin1StringView bin : cand.executables) {
            const QString path = findToolInExtraDirs(QString(bin), extraDirs);
            if (!path.isEmpty()) {
                specs << QString(cand.runtime) + u':' + path;
                break;
            }
        }
    }
    return specs;
}

QStringList YtDlpTool::buildJsRuntimeArgs()
{
    QStringList args;
    for (const QString& spec : detectedJsRuntimeSpecs()) {
        args << QStringLiteral("--js-runtimes") << spec;
    }
    return args;
}

void YtDlpTool::setCookies(const QString& browser, const QString& file)
{
    m_cookiesBrowser = browser.trimmed().toLower();
    m_cookiesFile = file.trimmed();
}

QStringList YtDlpTool::buildCookieArgs() const
{
    if (m_cookiesBrowser == u"file") {
        if (!m_cookiesFile.isEmpty() && QFileInfo::exists(m_cookiesFile)) {
            return {QStringLiteral("--cookies"), m_cookiesFile};
        }
        return {};
    }
    if (isSupportedCookieBrowser(m_cookiesBrowser)) {
        return {QStringLiteral("--cookies-from-browser"), m_cookiesBrowser};
    }
    return {};
}

Result<YtDlpTool::ProxyArgs> YtDlpTool::buildProxyArgs(const QString& tempDir) const
{
    ProxyArgs out;
    if (!m_proxyProvider) {
        return out;
    }
    const net::ProxyConfig proxy = m_proxyProvider();
    if (proxy.mode == net::ProxyMode::None) {
        out.args << QStringLiteral("--proxy") << QString();
        return out;
    }
    if (proxy.mode != net::ProxyMode::Manual || !proxy.manual.valid()) {
        return out;
    }
    if (!proxy.manual.hasCredentials()) {
        out.args << QStringLiteral("--proxy") << proxy.manual.curlUrl();
        return out;
    }
    // Credentials go into a 0600 config file instead of command-line arguments so they stay out of process listings.
    QUrl authUrl(proxy.manual.curlUrl());
    authUrl.setUserName(proxy.manual.username);
    authUrl.setPassword(proxy.manual.password);
    const QString dir = tempDir.isEmpty() ? m_toolsDir : tempDir;
    if (dir.isEmpty() || !ensureDirectory(dir)) {
        return fail(ErrorCode::IoError, "could not create directory for yt-dlp proxy config");
    }
    const QString cfgPath =
        dir + QStringLiteral("/ytdlp-proxy-") + QUuid::createUuid().toString(QUuid::Id128) + QStringLiteral(".conf");
    QByteArray encoded = authUrl.toEncoded();
    encoded.replace('\'', "%27");
    const QByteArray content = QByteArray("--proxy '") + encoded + "'\n";
    if (!writeFileAtomic(cfgPath, content, 0600, Durability::Atomic)) {
        return fail(ErrorCode::IoError, "could not write yt-dlp proxy config");
    }
    out.args << QStringLiteral("--config-location") << cfgPath;
    out.tempConfigFile = cfgPath;
    return out;
}

void YtDlpTool::installManaged(bool direct)
{
    if (m_installing || m_toolsDir.isEmpty()) {
        return;
    }
    if (const auto created = ensureDirectory(m_toolsDir, 0700); !created) {
        Q_EMIT installFinished(false, tr("Could not create the tools folder."), false);
        return;
    }
    m_installing = true;
    const bool proxyActive = !direct && m_proxyProvider && m_proxyProvider().mode != net::ProxyMode::None;

    net::Request req;
    req.url = QUrl(QString(kReleaseBase) + QStringLiteral("SHA2-256SUMS"));
    req.cache = net::CacheMode::Bypass;
    req.bypassProxy = direct;
    net::Callbacks cb;
    cb.onFinished = [this, direct, proxyActive](Result<net::Response> resp) {
        if (!m_installing) {
            return;
        }
        if (!resp || !resp->successful()) {
            const QString msg = resp ? tr("GitHub returned HTTP %1.").arg(resp->status)
                                     : tr("Could not reach GitHub to download yt-dlp.");
            finishInstall(false, msg, proxyActive);
            return;
        }
        const QString asset = releaseAssetName();
        const QString expected = extractSha256ForAsset(resp->body, asset);
        if (expected.isEmpty()) {
            finishInstall(false, tr("Could not find a checksum for %1 in the yt-dlp release.").arg(asset), false);
            return;
        }
        downloadBinaryWithHash(expected, direct);
    };
    m_installRequest = m_transport.send(std::move(req), this, std::move(cb));
}

void YtDlpTool::downloadBinaryWithHash(const QString& expectedSha256, bool direct)
{
    const bool proxyActive = !direct && m_proxyProvider && m_proxyProvider().mode != net::ProxyMode::None;
    const QString asset = releaseAssetName();
    m_installPartPath = managedPath() + QStringLiteral(".part");
    QFile::remove(m_installPartPath);
    m_installFile = std::make_unique<QFile>(m_installPartPath);
    if (!m_installFile->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        finishInstall(false, tr("Could not write the yt-dlp file."), false);
        return;
    }

    const auto hasher = std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
    const auto received = std::make_shared<qint64>(0);
    const auto total = std::make_shared<qint64>(-1);
    const auto writeFailed = std::make_shared<bool>(false);

    net::Request req;
    req.url = QUrl(QString(kReleaseBase) + asset);
    req.cache = net::CacheMode::Bypass;
    req.bypassProxy = direct;
    net::Callbacks cb;
    cb.onResponse = [this, total](const net::Response& head) {
        if (!m_installing) {
            return;
        }
        const QByteArray cl = head.header("content-length");
        bool ok = false;
        const qint64 len = cl.toLongLong(&ok);
        if (ok && len > 0) {
            *total = len;
            Q_EMIT installProgress(0, *total);
        }
    };
    cb.onData = [this, hasher, received, total, writeFailed](const QByteArray& chunk) {
        if (!m_installing || !m_installFile || *writeFailed) {
            return;
        }
        if (m_installFile->write(chunk.data(), chunk.size()) != chunk.size()) {
            *writeFailed = true;
            return;
        }
        hasher->addData(chunk);
        *received += chunk.size();
        Q_EMIT installProgress(*received, *total);
    };
    cb.onFinished = [this, expectedSha256, hasher, writeFailed, proxyActive](Result<net::Response> resp) {
        if (!m_installing) {
            return;
        }
        if (m_installFile) {
            m_installFile->flush();
            m_installFile->close();
            m_installFile.reset();
        }
        if (*writeFailed) {
            finishInstall(false, tr("Could not write the yt-dlp binary to disk."), false);
            return;
        }
        if (!resp || !resp->successful()) {
            const QString msg = resp ? tr("Download failed (HTTP %1).").arg(resp->status)
                                     : tr("Download failed while fetching yt-dlp.");
            finishInstall(false, msg, proxyActive);
            return;
        }
        const QString actual = QString::fromLatin1(hasher->result().toHex()).toLower();
        if (actual != expectedSha256) {
            finishInstall(false, tr("Downloaded yt-dlp checksum did not match."), false);
            return;
        }
        QFile::setPermissions(m_installPartPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                                     QFileDevice::ExeOwner | QFileDevice::ReadGroup |
                                                     QFileDevice::ExeGroup);
        const QString target = managedPath();
        if (!replaceFileAtomic(m_installPartPath, target)) {
            finishInstall(false, tr("Could not move yt-dlp into place."), false);
            return;
        }
        m_installPartPath.clear();
        finishInstall(true, {}, false);
    };
    m_installRequest = m_transport.send(std::move(req), this, std::move(cb));
}

void YtDlpTool::finishInstall(bool ok, const QString& errorMessage, bool suggestDirect)
{
    m_installing = false;
    m_installRequest.cancel();
    if (m_installFile) {
        m_installFile->close();
        m_installFile.reset();
    }
    if (!m_installPartPath.isEmpty()) {
        QFile::remove(m_installPartPath);
        m_installPartPath.clear();
    }
    if (ok) {
        invalidatePathCache();
        Q_EMIT availabilityChanged();
    }
    Q_EMIT installFinished(ok, errorMessage, suggestDirect);
}

void YtDlpTool::probe(const QUrl& url, const std::function<void(Result<YouTubeMetadata>)>& done,
                      const QString& thumbnailDir)
{
    cleanupProcess();
    const QString exe = executablePath();
    if (exe.isEmpty()) {
        done(fail(ErrorCode::NotFound, "yt-dlp is not installed"));
        return;
    }
    const Result<ProxyArgs> proxy = buildProxyArgs(m_toolsDir);
    if (!proxy) {
        done(std::unexpected(proxy.error()));
        return;
    }
    m_proxyTempFile = proxy->tempConfigFile;
    const QStringList jsArgs = buildJsRuntimeArgs();
    const bool hasJsRuntime = !jsArgs.isEmpty();

    QString thumbDir;
    QString thumbStem;
    if (!thumbnailDir.isEmpty() && ensureDirectory(thumbnailDir, 0700)) {
        thumbDir = thumbnailDir;
        thumbStem = QStringLiteral("yt-thumb-") + QUuid::createUuid().toString(QUuid::Id128).first(12);
        m_probeThumbDir = thumbDir;
        m_probeThumbStem = thumbStem;
    }

    QStringList args{QStringLiteral("--ignore-config")};
    args << proxy->args;
    args << jsArgs;
    args << buildCookieArgs();
    args << QStringLiteral("-f") << QString(kAudioFormatSelector) << QStringLiteral("--dump-single-json")
         << QStringLiteral("--no-playlist") << QStringLiteral("--skip-download");
    if (!thumbStem.isEmpty()) {
        // `--dump-single-json` implies simulate; `--no-simulate --skip-download --write-thumbnail` writes the
        // thumbnail through yt-dlp's own working proxy/cookie stack while keeping pure JSON on stdout.
        args << QStringLiteral("--no-simulate") << QStringLiteral("--write-thumbnail") << QStringLiteral("-o")
             << (thumbDir + u'/' + thumbStem + QStringLiteral(".%(ext)s"));
        if (!QImageReader::supportedImageFormats().contains("webp") &&
            !QStandardPaths::findExecutable(QStringLiteral("ffmpeg")).isEmpty()) {
            args << QStringLiteral("--convert-thumbnails") << QStringLiteral("jpg");
        }
    }
    args << QStringLiteral("--") << url.toString(QUrl::FullyEncoded);

    auto* proc = new QProcess(this);  // NOLINT(cppcoreguidelines-owning-memory)
    m_process = proc;
    m_stdoutBuf.clear();
    m_stderrBuf.clear();
    connect(proc, &QProcess::readyReadStandardOutput, this,
            [this, proc] { m_stdoutBuf += proc->readAllStandardOutput(); });
    connect(proc, &QProcess::readyReadStandardError, this,
            [this, proc] { m_stderrBuf += proc->readAllStandardError(); });
    connect(proc, &QProcess::errorOccurred, this, [this, proc, done](QProcess::ProcessError) {
        if (m_process != proc) {
            return;
        }
        cleanupProcess();
        done(fail(ErrorCode::IoError, "could not start yt-dlp"));
    });
    connect(proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, proc, url, hasJsRuntime, thumbDir, thumbStem, done](int exitCode, QProcess::ExitStatus status) {
                if (m_process != proc) {
                    return;
                }
                const QByteArray out = m_stdoutBuf + proc->readAllStandardOutput();
                const QByteArray err = m_stderrBuf + proc->readAllStandardError();
                QString downloadedThumb;
                if (status == QProcess::NormalExit && exitCode == 0 && !thumbStem.isEmpty()) {
                    const QDir dir(thumbDir);
                    for (const QString& file : dir.entryList({thumbStem + QStringLiteral(".*")}, QDir::Files)) {
                        if (!file.endsWith(u".part") && !file.endsWith(u".ytdl")) {
                            downloadedThumb = dir.filePath(file);
                            break;
                        }
                    }
                    if (!downloadedThumb.isEmpty()) {
                        // Ownership transfers to the caller; do not delete it in cleanupProcess().
                        m_probeThumbDir.clear();
                        m_probeThumbStem.clear();
                    }
                }
                cleanupProcess();
                if (status != QProcess::NormalExit || exitCode != 0) {
                    const QString fullErr = QString::fromUtf8(err);
                    const QString detail = extractYtDlpError(err);
                    if (isYouTubeSignInError(fullErr)) {
                        done(fail(ErrorCode::SignInRequired,
                                  detail.isEmpty() ? std::string("YouTube requires sign-in") : detail.toStdString()));
                        return;
                    }
                    if (isJsRuntimeMissingError(fullErr, hasJsRuntime)) {
                        done(fail(ErrorCode::Unsupported, "js-runtime-missing"));
                        return;
                    }
                    done(fail(ErrorCode::ConnectionFailed, detail.isEmpty()
                                                               ? std::string("yt-dlp failed to inspect the link")
                                                               : detail.toStdString()));
                    return;
                }
                QJsonParseError jerr{};
                const QJsonDocument doc = QJsonDocument::fromJson(out, &jerr);
                if (jerr.error != QJsonParseError::NoError || !doc.isObject()) {
                    if (!downloadedThumb.isEmpty()) {
                        QFile::remove(downloadedThumb);
                    }
                    done(fail(ErrorCode::ParseError, "unexpected response from yt-dlp"));
                    return;
                }
                const QJsonObject obj = doc.object();
                YouTubeMetadata meta;
                meta.url = url;
                meta.rawTitle = obj.value(QStringLiteral("title")).toString().trimmed();
                const QString trackField = obj.value(QStringLiteral("track")).toString().trimmed();
                const QString artistField = obj.value(QStringLiteral("artist")).toString().trimmed();
                const QString uploader = obj.value(QStringLiteral("uploader")).toString().trimmed();
                const QString channel = obj.value(QStringLiteral("channel")).toString().trimmed();
                if (!trackField.isEmpty() && !artistField.isEmpty()) {
                    meta.title = trackField;
                    meta.artist = artistField;
                } else {
                    const auto [parsedArtist, parsedTitle] =
                        splitYouTubeTitle(meta.rawTitle, !uploader.isEmpty() ? uploader : channel);
                    meta.artist = !artistField.isEmpty() ? artistField : parsedArtist;
                    meta.title = !trackField.isEmpty() ? trackField : parsedTitle;
                }
                meta.album = obj.value(QStringLiteral("album")).toString().trimmed();
                const double durSec = obj.value(QStringLiteral("duration")).toDouble(0.0);
                if (durSec > 0.0 && std::isfinite(durSec)) {
                    const double clampedMs = std::min(durSec * 1000.0, 1e15);
                    meta.durationMs = static_cast<std::int64_t>(std::llround(clampedMs));
                }
                meta.thumbnailUrl = pickThumbnail(obj);
                meta.thumbnailFile = std::move(downloadedThumb);
                const auto [codec, abr] = pickAudioFormatInfo(obj);
                meta.codec = codec;
                meta.bitrateKbps = abr;
                done(std::move(meta));
            });
    proc->start(exe, args);
}

void YtDlpTool::downloadAudio(const QUrl& url, const QString& tempDir, const QString& stem,
                              const std::function<void(Result<QString>)>& done)
{
    cleanupProcess();
    const QString exe = executablePath();
    if (exe.isEmpty()) {
        done(fail(ErrorCode::NotFound, "yt-dlp is not installed"));
        return;
    }
    if (auto created = ensureDirectory(tempDir, 0700); !created) {
        done(std::unexpected(created.error()));
        return;
    }
    const Result<ProxyArgs> proxy = buildProxyArgs(tempDir);
    if (!proxy) {
        done(std::unexpected(proxy.error()));
        return;
    }
    m_proxyTempFile = proxy->tempConfigFile;
    const QStringList jsArgs = buildJsRuntimeArgs();
    const bool hasJsRuntime = !jsArgs.isEmpty();

    const QString outputTemplate = tempDir + u'/' + stem + QStringLiteral(".%(ext)s");
    QStringList args{QStringLiteral("--ignore-config")};
    args << proxy->args;
    args << jsArgs;
    args << buildCookieArgs();
    args << QStringLiteral("-f") << QString(kAudioFormatSelector) << QStringLiteral("--no-playlist")
         << QStringLiteral("--no-part") << QStringLiteral("--newline") << QStringLiteral("--progress")
         << QStringLiteral("--progress-template")
         << QStringLiteral("download:NOCTARA_PROG|%(progress.downloaded_bytes)s|%(progress.total_bytes)s|%(progress."
                           "total_bytes_estimate)s")
         << QStringLiteral("-o") << outputTemplate << QStringLiteral("--") << url.toString(QUrl::FullyEncoded);

    auto* proc = new QProcess(this);  // NOLINT(cppcoreguidelines-owning-memory)
    m_process = proc;
    m_stdoutBuf.clear();
    m_stderrBuf.clear();
    m_stdoutProgressBuf.clear();
    m_stderrProgressBuf.clear();

    constexpr qsizetype kMaxStderrBytes = 64LL * 1024LL;
    const auto appendStderrLine = [this](const QByteArray& line) {
        if (line.isEmpty() || line.startsWith("NOCTARA_PROG|")) {
            return;
        }
        m_stderrBuf.append(line);
        m_stderrBuf.append('\n');
        if (m_stderrBuf.size() > kMaxStderrBytes) {
            m_stderrBuf.remove(0, m_stderrBuf.size() - kMaxStderrBytes);
        }
    };
    const auto parseProgress = [this, appendStderrLine](QByteArray& buffer, const QByteArray& chunk, bool captureErr) {
        buffer += chunk;
        while (true) {
            const qsizetype nl = buffer.indexOf('\n');
            if (nl < 0) {
                break;
            }
            const QByteArray line = buffer.first(nl).trimmed();
            buffer.remove(0, nl + 1);
            if (!line.startsWith("NOCTARA_PROG|")) {
                if (captureErr) {
                    appendStderrLine(line);
                }
                continue;
            }
            const QList<QByteArray> parts = line.split('|');
            if (parts.size() < 4) {
                continue;
            }
            bool okRecv = false;
            const qint64 recv = parts[1].toLongLong(&okRecv);
            bool okTot = false;
            qint64 tot = parts[2].toLongLong(&okTot);
            if (!okTot || tot <= 0) {
                tot = parts[3].toLongLong(&okTot);
            }
            if (okRecv && recv >= 0) {
                const double frac = (okTot && tot > 0)
                                        ? std::clamp(static_cast<double>(recv) / static_cast<double>(tot), 0.0, 1.0)
                                        : 0.0;
                Q_EMIT downloadProgress(frac, recv, okTot ? tot : -1);
            }
        }
    };

    connect(proc, &QProcess::readyReadStandardOutput, this,
            [this, proc, parseProgress] { parseProgress(m_stdoutProgressBuf, proc->readAllStandardOutput(), false); });
    connect(proc, &QProcess::readyReadStandardError, this,
            [this, proc, parseProgress] { parseProgress(m_stderrProgressBuf, proc->readAllStandardError(), true); });
    connect(proc, &QProcess::errorOccurred, this, [this, proc, done](QProcess::ProcessError) {
        if (m_process != proc) {
            return;
        }
        cleanupProcess();
        done(fail(ErrorCode::IoError, "could not start yt-dlp"));
    });
    connect(
        proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
        [this, proc, tempDir, stem, hasJsRuntime, done, appendStderrLine](int exitCode, QProcess::ExitStatus status) {
            if (m_process != proc) {
                return;
            }
            const QByteArray trailing = m_stderrProgressBuf + proc->readAllStandardError();
            for (const QByteArray& line : trailing.split('\n')) {
                appendStderrLine(line.trimmed());
            }
            const QByteArray err = m_stderrBuf;
            cleanupProcess();
            if (status != QProcess::NormalExit || exitCode != 0) {
                const QString fullErr = QString::fromUtf8(err);
                const QString detail = extractYtDlpError(err);
                if (isYouTubeSignInError(fullErr)) {
                    done(fail(ErrorCode::SignInRequired,
                              detail.isEmpty() ? std::string("YouTube requires sign-in") : detail.toStdString()));
                    return;
                }
                if (isJsRuntimeMissingError(fullErr, hasJsRuntime)) {
                    done(fail(ErrorCode::Unsupported, "js-runtime-missing"));
                    return;
                }
                done(fail(ErrorCode::ConnectionFailed,
                          detail.isEmpty() ? std::string("yt-dlp download failed") : detail.toStdString()));
                return;
            }
            const QDir dir(tempDir);
            const QStringList matches = dir.entryList({stem + QStringLiteral(".*")}, QDir::Files);
            QString picked;
            for (const QString& file : matches) {
                if (!file.endsWith(u".part") && !file.endsWith(u".ytdl")) {
                    picked = dir.filePath(file);
                    break;
                }
            }
            if (picked.isEmpty()) {
                done(fail(ErrorCode::NotFound, "downloaded audio file not found"));
                return;
            }
            done(picked);
        });
    proc->start(exe, args);
}

void YtDlpTool::cancel()
{
    if (m_installing) {
        finishInstall(false, tr("Cancelled."), false);
    }
    cleanupProcess();
}

void YtDlpTool::cleanupProcess()
{
    if (m_process != nullptr) {
        QProcess* proc = std::exchange(m_process, nullptr);
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
            proc->waitForFinished(1000);
        }
        proc->deleteLater();
    }
    if (!m_proxyTempFile.isEmpty()) {
        QFile::remove(m_proxyTempFile);
        m_proxyTempFile.clear();
    }
    if (!m_probeThumbDir.isEmpty() && !m_probeThumbStem.isEmpty()) {
        const QDir dir(m_probeThumbDir);
        for (const QString& file : dir.entryList({m_probeThumbStem + QStringLiteral(".*")}, QDir::Files)) {
            QFile::remove(dir.filePath(file));
        }
        m_probeThumbDir.clear();
        m_probeThumbStem.clear();
    }
    m_stdoutBuf.clear();
    m_stderrBuf.clear();
    m_stdoutProgressBuf.clear();
    m_stderrProgressBuf.clear();
}

}  // namespace noctara::ui
