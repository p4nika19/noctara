#include "ui/CoverImageProvider.hpp"

#include "api/LocalSources.hpp"

#include "cache/ImageCache.hpp"
#include "core/Handoff.hpp"

#include <QFileInfo>
#include <QImageReader>
#include <QPainter>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

namespace noctara::ui {

namespace {

// Finishes exactly once: with the image, with an error, or when the engine cancels it.
class CoverResponse : public QQuickImageResponse {
public:
    struct Mailbox {
        std::mutex mutex;
        CoverResponse* target = nullptr;
        std::atomic<bool> cancelled{false};
    };

    CoverResponse() { m_mailbox->target = this; }
    ~CoverResponse() override
    {
        net::RequestHandle handle;
        {
            const std::scoped_lock lock(m_mailbox->mutex);
            m_mailbox->target = nullptr;
            m_mailbox->cancelled.store(true, std::memory_order_relaxed);
            handle = std::move(m_handle);
        }
        handle.cancel();
    }
    CoverResponse(const CoverResponse&) = delete;
    CoverResponse& operator=(const CoverResponse&) = delete;
    CoverResponse(CoverResponse&&) = delete;
    CoverResponse& operator=(CoverResponse&&) = delete;

    [[nodiscard]] std::shared_ptr<Mailbox> mailbox() const { return m_mailbox; }

    void setHandle(net::RequestHandle handle)
    {
        net::RequestHandle toCancel;
        {
            const std::scoped_lock lock(m_mailbox->mutex);
            if (m_mailbox->cancelled.load(std::memory_order_relaxed)) {
                toCancel = std::move(handle);
            } else {
                m_handle = std::move(handle);
            }
        }
        toCancel.cancel();
    }

    void deliver(QImage image)
    {
        if (claim()) {
            m_image = std::move(image);
            Q_EMIT finished();
        }
    }
    void failed(const QString& reason)
    {
        if (claim()) {
            m_error = reason;
            Q_EMIT finished();
        }
    }
    // The engine no longer wants the image (the item went away, or the engine is being destroyed). It deletes a
    // response only after finished(), so a cancelled one must finish now, not when the cache answers: otherwise
    // it leaks and the cache's answer later targets an object whose image-loader thread is gone.
    void cancel() override
    {
        net::RequestHandle handle;
        {
            const std::scoped_lock lock(m_mailbox->mutex);
            m_mailbox->cancelled.store(true, std::memory_order_relaxed);
            handle = std::move(m_handle);
        }
        handle.cancel();
        if (claim()) {
            m_error = QStringLiteral("cancelled");  // never shown: the engine ignores a cancelled response
            Q_EMIT finished();
        }
    }
    [[nodiscard]] QQuickTextureFactory* textureFactory() const override
    {
        return QQuickTextureFactory::textureFactoryForImage(m_image);
    }
    [[nodiscard]] QString errorString() const override { return m_error; }

private:
    bool claim() noexcept { return !m_finished.exchange(true); }

    std::shared_ptr<Mailbox> m_mailbox = std::make_shared<Mailbox>();
    net::RequestHandle m_handle;
    std::atomic<bool> m_finished{false};  // deliver()/failed() and cancel() may run on different threads
    QImage m_image;
    QString m_error;
};

void postDeliver(const std::shared_ptr<CoverResponse::Mailbox>& mailbox, QImage image)
{
    const std::scoped_lock lock(mailbox->mutex);
    if (mailbox->target == nullptr || mailbox->cancelled.load(std::memory_order_relaxed)) {
        return;
    }
    handoff::post(mailbox->target, [mailbox, image = std::move(image)] mutable {
        CoverResponse* target = nullptr;
        {
            const std::scoped_lock inner(mailbox->mutex);
            target = mailbox->target;
        }
        if (target != nullptr) {
            target->deliver(std::move(image));
        }
    });
}

void postFailed(const std::shared_ptr<CoverResponse::Mailbox>& mailbox, QString reason)
{
    const std::scoped_lock lock(mailbox->mutex);
    if (mailbox->target == nullptr || mailbox->cancelled.load(std::memory_order_relaxed)) {
        return;
    }
    handoff::post(mailbox->target, [mailbox, reason = std::move(reason)] mutable {
        CoverResponse* target = nullptr;
        {
            const std::scoped_lock inner(mailbox->mutex);
            target = mailbox->target;
        }
        if (target != nullptr) {
            target->failed(reason);
        }
    });
}

}  // namespace

QImage maskedCover(const QImage& source, double fraction, QSize box)
{
    if (fraction <= 0 || source.isNull()) {
        return source;
    }
    // The item crops the image to its own shape (PreserveAspectCrop): crop first, or the rounded corners of the
    // longer side would be cut off and two corners would stay square.
    QImage image = source;
    if (box.isValid() && !box.isEmpty()) {
        const QSize fitted = box.scaled(source.size(), Qt::KeepAspectRatio);
        if (fitted != source.size()) {
            image = source.copy((source.width() - fitted.width()) / 2, (source.height() - fitted.height()) / 2,
                                fitted.width(), fitted.height());
        }
    }
    QImage result(image.size(), QImage::Format_ARGB32_Premultiplied);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QBrush(image));
    const qreal radius = std::min(fraction, 0.5) * std::min(image.width(), image.height());
    painter.drawRoundedRect(QRectF(result.rect()), radius, radius);
    painter.end();
    return result;
}

CoverImageProvider::CoverImageProvider(cache::ImageCache& cache, const api::LocalSourceStore* localSources)
    : m_cache(cache)
    , m_localSources(localSources)
{
}

QQuickImageResponse* CoverImageProvider::requestImageResponse(const QString& id, const QSize& requestedSize)
{
    auto* response = new CoverResponse;  // NOLINT(cppcoreguidelines-owning-memory): owned by the QML engine
    QStringView encoded = id;
    double fraction = 0;
    QSize maskBox = requestedSize;
    if (encoded.startsWith(u"mask/")) {
        encoded = encoded.sliced(5);
        const qsizetype slash = encoded.indexOf(u'/');
        fraction = slash > 0 ? encoded.first(slash).toDouble() : 0;
        encoded = encoded.sliced(slash + 1);
        // Optional "<width>x<height>/" segment for non-square masked items (banners).
        if (const qsizetype nextSlash = encoded.indexOf(u'/'); nextSlash > 0) {
            const QStringView candidate = encoded.first(nextSlash);
            const qsizetype xPos = candidate.indexOf(u'x');
            if (xPos > 0 && xPos + 1 < candidate.size()) {
                bool okW = false;
                bool okH = false;
                const int w = candidate.first(xPos).toInt(&okW);
                const int h = candidate.sliced(xPos + 1).toInt(&okH);
                if (okW && okH && w > 0 && h > 0) {
                    maskBox = QSize(w, h);
                    encoded = encoded.sliced(nextSlash + 1);
                }
            }
        }
    }
    const QUrl url(QUrl::fromPercentEncoding(encoded.toUtf8()));
    if (url.isLocalFile()) {
        const QString localPath = url.toLocalFile();
        bool allowed = false;
        if (m_localSources != nullptr) {
            if (m_localSources->ownsCoverFile(localPath)) {
                allowed = true;
            } else if (!m_localSources->tmpDir().isEmpty()) {
                const QString tmpBase = QFileInfo(m_localSources->tmpDir()).canonicalFilePath();
                const QString target = QFileInfo(localPath).canonicalFilePath();
                allowed = !tmpBase.isEmpty() && !target.isEmpty() && target.startsWith(tmpBase + u'/');
            }
        }
        if (!allowed) {
            response->failed(QStringLiteral("local cover path not allowed"));
            return response;
        }
        const auto mailbox = response->mailbox();
        QThreadPool::globalInstance()->start([mailbox, localPath, requestedSize, fraction, maskBox] {
            if (mailbox->cancelled.load(std::memory_order_relaxed)) {
                return;
            }
            QImageReader reader(localPath);
            reader.setAutoTransform(true);
            const QSize native = reader.size();
            if (requestedSize.isValid() && !requestedSize.isEmpty() && native.isValid() && !native.isEmpty()) {
                const QSize scaled = native.scaled(requestedSize, Qt::KeepAspectRatioByExpanding);
                if (scaled.width() < native.width() && scaled.height() < native.height()) {
                    reader.setScaledSize(scaled);
                }
            }
            const QImage image = reader.read();
            if (mailbox->cancelled.load(std::memory_order_relaxed)) {
                return;
            }
            if (!image.isNull()) {
                postDeliver(mailbox, maskedCover(image, fraction, maskBox));
            } else {
                postFailed(mailbox, QStringLiteral("could not decode local cover"));
            }
        });
        return response;
    }
    const auto mailbox = response->mailbox();
    response->setHandle(
        m_cache.request(url, requestedSize, response, [response, mailbox, fraction, maskBox](Result<QImage> image) {
            if (!image) {
                response->failed(QString::fromStdString(image.error().describe()));
                return;
            }
            if (fraction <= 0.0) {
                response->deliver(std::move(*image));
                return;
            }
            QThreadPool::globalInstance()->start([mailbox, source = std::move(*image), fraction, maskBox] {
                if (mailbox->cancelled.load(std::memory_order_relaxed)) {
                    return;
                }
                postDeliver(mailbox, maskedCover(source, fraction, maskBox));
            });
        }));
    return response;
}

}  // namespace noctara::ui
