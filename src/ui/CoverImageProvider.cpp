#include "ui/CoverImageProvider.hpp"

#include "api/LocalSources.hpp"

#include "cache/ImageCache.hpp"

#include <QFileInfo>
#include <QImageReader>
#include <QPainter>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <atomic>

namespace noctara::ui {

namespace {

// Finishes exactly once: with the image, with an error, or when the engine cancels it.
class CoverResponse : public QQuickImageResponse {
public:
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

    std::atomic<bool> m_finished{false};  // deliver()/failed() and cancel() may run on different threads
    QImage m_image;
    QString m_error;
};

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
        const bool allowed =
            m_localSources != nullptr && (m_localSources->ownsCoverFile(localPath) ||
                                          (!m_localSources->tmpDir().isEmpty() &&
                                           QFileInfo(localPath).canonicalFilePath().startsWith(
                                               QFileInfo(m_localSources->tmpDir()).canonicalFilePath() + u'/')));
        if (!allowed) {
            response->failed(QStringLiteral("local cover path not allowed"));
            return response;
        }
        const QPointer<CoverResponse> guard(response);
        QThreadPool::globalInstance()->start([guard, localPath, fraction, maskBox] {
            QImageReader reader(localPath);
            reader.setAutoTransform(true);
            const QImage image = reader.read();
            if (guard) {
                if (!image.isNull()) {
                    guard->deliver(maskedCover(image, fraction, maskBox));
                } else {
                    guard->failed(QStringLiteral("could not decode local cover"));
                }
            }
        });
        return response;
    }
    m_cache.request(url, requestedSize, response, [response, fraction, maskBox](Result<QImage> image) {
        if (image) {
            response->deliver(maskedCover(*image, fraction, maskBox));
        } else {
            response->failed(QString::fromStdString(image.error().describe()));
        }
    });
    return response;
}

}  // namespace noctara::ui
