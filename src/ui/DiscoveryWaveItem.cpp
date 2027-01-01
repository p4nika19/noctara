#include "ui/DiscoveryWaveItem.hpp"

#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QQuickWindow>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGImageNode>
#include <QSGRendererInterface>
#include <QSGVertexColorMaterial>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace noctara::ui {

namespace {

constexpr int kSamplePoints = 96;

struct ColorRgba {
    float r = 0.0F;
    float g = 0.0F;
    float b = 0.0F;
    float a = 0.0F;

    static ColorRgba from(const QColor& c) noexcept
    {
        return {.r = c.redF(), .g = c.greenF(), .b = c.blueF(), .a = c.alphaF()};
    }
};

// Samples `levels` smoothly at normalized coordinate t in [0, 1] with cubic-like interpolation.
float sampleSpectrum(const QList<float>& levels, float t) noexcept
{
    if (levels.isEmpty()) {
        return 0.0F;
    }
    const float clamped = std::clamp(t, 0.0F, 1.0F);
    const float pos = clamped * static_cast<float>(levels.size() - 1);
    const auto i0 = static_cast<qsizetype>(std::floor(pos));
    const auto i1 = std::min(levels.size() - 1, i0 + 1);
    const float frac = pos - static_cast<float>(i0);
    const float smooth = frac * frac * (3.0F - (2.0F * frac));
    return (levels[i0] * (1.0F - smooth)) + (levels[i1] * smooth);
}

// Signed-distance alpha mask inside a rounded rectangle so GPU ribbon vertices never bleed past card corners.
float roundedRectMask(float x, float y, float w, float h, float r) noexcept
{
    const float rad = std::clamp(r, 0.0F, std::min(w, h) * 0.5F);
    // ~85% of ribbon vertices lie safely inside the rounded corners; skip sqrt altogether.
    if (x >= rad && x <= (w - rad) && y >= 1.0F && y <= (h - 1.0F)) {
        return 1.0F;
    }
    const float dx = std::abs(x - (w * 0.5F)) - ((w * 0.5F) - rad);
    const float dy = std::abs(y - (h * 0.5F)) - ((h * 0.5F) - rad);
    const float ox = std::max(dx, 0.0F);
    const float oy = std::max(dy, 0.0F);
    const float outside = std::sqrt((ox * ox) + (oy * oy));
    const float inside = std::min(std::max(dx, dy), 0.0F);
    const float dist = outside + inside - rad;  // < 0 inside
    return std::clamp(0.5F - dist, 0.0F, 1.0F);
}

void writeVertex(QSGGeometry::ColoredPoint2D& v, float x, float y, const ColorRgba& color, float alphaScale) noexcept
{
    const float a = std::clamp(color.a * alphaScale, 0.0F, 1.0F);
    const float a255 = a * 255.0F;
    // QSGVertexColorMaterial expects premultiplied RGBA bytes.
    v.set(x, y, static_cast<unsigned char>(std::lround(color.r * a255)),
          static_cast<unsigned char>(std::lround(color.g * a255)),
          static_cast<unsigned char>(std::lround(color.b * a255)), static_cast<unsigned char>(std::lround(a255)));
}

constexpr int kFillVertices = kSamplePoints * 2;
constexpr int kFillIndices = (kSamplePoints - 1) * 6;
constexpr int kRibbonVertices = kSamplePoints * 4;
constexpr int kRibbonIndices = (kSamplePoints - 1) * 18;

void writeStripIndices(std::uint16_t* indices, int& out, int baseVertex, int rowStride, int bands) noexcept
{
    for (int b = 0; b < bands; ++b) {
        for (int i = 0; i < kSamplePoints - 1; ++i) {
            const auto v0 = static_cast<std::uint16_t>(baseVertex + (i * rowStride) + b);
            const auto v1 = static_cast<std::uint16_t>(v0 + 1);
            const auto v2 = static_cast<std::uint16_t>(v0 + rowStride);
            const auto v3 = static_cast<std::uint16_t>(v2 + 1);
            indices[out++] = v0;
            indices[out++] = v1;
            indices[out++] = v2;
            indices[out++] = v1;
            indices[out++] = v3;
            indices[out++] = v2;
        }
    }
}

void writeRibbonVertices(QSGGeometry::ColoredPoint2D* verts, int baseVertex, std::span<const float> xs,
                         std::span<const float> ys, float strokeWidth, const ColorRgba& color, float w, float h,
                         float r) noexcept
{
    const auto n = static_cast<int>(xs.size());
    // Split the 1 px AA fringe equally inside/outside the nominal stroke edge so the 50%-coverage visual thickness
    // matches Canvas/QPainter's exact strokeWidth (2.5 * scale and 1.5 * scale).
    const float aa = 1.0F;
    const float halfWidth = std::max(0.0F, (strokeWidth - aa) * 0.5F);
    for (int i = 0; i < n; ++i) {
        const auto idx = static_cast<std::size_t>(i);
        const auto prev = static_cast<std::size_t>(std::max(0, i - 1));
        const auto next = static_cast<std::size_t>(std::min(n - 1, i + 1));
        const float tx = xs[next] - xs[prev];
        const float ty = ys[next] - ys[prev];
        const float len = std::max(std::sqrt((tx * tx) + (ty * ty)), 1e-4F);
        // Unit normal pointing upward/outward from the centerline.
        const float nx = -ty / len;
        const float ny = tx / len;

        const float x = xs[idx];
        const float y = ys[idx];

        const float oxTop = x + (nx * (halfWidth + aa));
        const float oyTop = y + (ny * (halfWidth + aa));
        const float ixTop = x + (nx * halfWidth);
        const float iyTop = y + (ny * halfWidth);
        const float ixBot = x - (nx * halfWidth);
        const float iyBot = y - (ny * halfWidth);
        const float oxBot = x - (nx * (halfWidth + aa));
        const float oyBot = y - (ny * (halfWidth + aa));

        const float mTop = roundedRectMask(ixTop, iyTop, w, h, r);
        const float mBot = roundedRectMask(ixBot, iyBot, w, h, r);

        const auto v = static_cast<std::ptrdiff_t>(baseVertex) + (static_cast<std::ptrdiff_t>(i) * 4);
        writeVertex(verts[v], oxTop, oyTop, color, 0.0F);
        writeVertex(verts[v + 1], ixTop, iyTop, color, mTop);
        writeVertex(verts[v + 2], ixBot, iyBot, color, mBot);
        writeVertex(verts[v + 3], oxBot, oyBot, color, 0.0F);
    }
}

}  // namespace

DiscoveryWaveItem::DiscoveryWaveItem(QQuickItem* parent)
    : QQuickItem(parent)
{
    setFlag(ItemHasContents);
}

void DiscoveryWaveItem::requestUpdate()
{
    if (isVisible()) {
        m_pendingUpdate = false;
        update();
    } else {
        m_pendingUpdate = true;
    }
}

void DiscoveryWaveItem::itemChange(ItemChange change, const ItemChangeData& value)
{
    QQuickItem::itemChange(change, value);
    if (change == ItemVisibleHasChanged && value.boolValue && m_pendingUpdate) {
        m_pendingUpdate = false;
        update();
    }
}

void DiscoveryWaveItem::setVisualizerMode(bool enabled)
{
    if (enabled != m_visualizerMode) {
        m_visualizerMode = enabled;
        requestUpdate();
        Q_EMIT appearanceChanged();
    }
}

void DiscoveryWaveItem::setLevels(const QList<float>& levels)
{
    if (levels != m_levels) {
        m_levels = levels;
        requestUpdate();
        Q_EMIT levelsChanged();
    }
}

void DiscoveryWaveItem::setPrimaryColor(const QColor& color)
{
    if (color != m_primaryColor) {
        m_primaryColor = color;
        requestUpdate();
        Q_EMIT appearanceChanged();
    }
}

void DiscoveryWaveItem::setSecondaryColor(const QColor& color)
{
    if (color != m_secondaryColor) {
        m_secondaryColor = color;
        requestUpdate();
        Q_EMIT appearanceChanged();
    }
}

void DiscoveryWaveItem::setCardIndex(int index)
{
    if (index != m_cardIndex) {
        m_cardIndex = index;
        requestUpdate();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setTotalRowWidth(qreal width)
{
    if (!qFuzzyCompare(width + 1.0, m_totalRowWidth + 1.0)) {
        m_totalRowWidth = width;
        requestUpdate();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setRowSpacing(qreal spacing)
{
    if (!qFuzzyCompare(spacing + 1.0, m_rowSpacing + 1.0)) {
        m_rowSpacing = spacing;
        requestUpdate();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setCornerRadius(qreal radius)
{
    if (!qFuzzyCompare(radius + 1.0, m_cornerRadius + 1.0)) {
        m_cornerRadius = radius;
        requestUpdate();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setUiScale(qreal scale)
{
    if (scale > 0.0 && !qFuzzyCompare(scale, m_uiScale)) {
        m_uiScale = scale;
        requestUpdate();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setPhase(qreal phase)
{
    if (!qFuzzyCompare(phase + 1.0, m_phase + 1.0)) {
        m_phase = phase;
        requestUpdate();
        Q_EMIT phaseChanged();
    }
}

void DiscoveryWaveItem::geometryChange(const QRectF& now, const QRectF& before)
{
    QQuickItem::geometryChange(now, before);
    if (now.size() != before.size()) {
        requestUpdate();
    }
}

void DiscoveryWaveItem::evaluateCurves(std::span<float> xs, std::span<float> y1s, std::span<float> y2s) const noexcept
{
    const auto count = static_cast<int>(xs.size());
    const auto w = static_cast<float>(width());
    const auto h = static_cast<float>(height());
    if (count < 2 || w <= 0.0F || h <= 0.0F) {
        return;
    }

    const float totalW =
        m_totalRowWidth > 0.0 ? static_cast<float>(m_totalRowWidth) : ((w * 2.0F) + static_cast<float>(m_rowSpacing));
    const float invTotalW = 1.0F / std::max(totalW, 1.0F);
    const float globalOffset = static_cast<float>(m_cardIndex) * (w + static_cast<float>(m_rowSpacing));
    const float invSegments = 1.0F / static_cast<float>(count - 1);
    constexpr auto kTwoPi = static_cast<float>(2.0 * std::numbers::pi);

    if (!m_visualizerMode) {
        // Classic decorative ambient wave: exact twin harmonic ribbons scrolling continuously across both cards.
        const auto phaseOffset = static_cast<float>(m_phase);
        for (int i = 0; i < count; ++i) {
            const float lx = static_cast<float>(i) * invSegments * w;
            const float t = ((globalOffset + lx) * invTotalW) + phaseOffset;
            const float a = t * kTwoPi;
            const auto idx = static_cast<std::size_t>(i);
            xs[idx] = lx;
            y1s[idx] = (h * 0.55F) + (h * 0.22F * std::sin(a * 2.0F)) + (h * 0.10F * std::cos(a * 4.0F));
            y2s[idx] = (h * 0.42F) + (h * 0.18F * std::cos((a * 3.0F) + 1.2F)) + (h * 0.07F * std::sin(a * 5.0F));
        }
        return;
    }

    const auto phaseRad = static_cast<float>(m_phase * 2.0 * std::numbers::pi);

    // Overall bass/mid energy drives the broad carrier swell across both cards so both stay lively together.
    float bass = 0.0F;
    float mid = 0.0F;
    float treble = 0.0F;
    if (!m_levels.isEmpty()) {
        const qsizetype n = m_levels.size();
        const qsizetype bassEnd = std::max<qsizetype>(1, n / 4);
        const qsizetype midEnd = std::max<qsizetype>(bassEnd + 1, (n * 5) / 8);
        for (qsizetype i = 0; i < bassEnd; ++i) {
            bass += m_levels[i];
        }
        bass /= static_cast<float>(bassEnd);
        for (qsizetype i = bassEnd; i < midEnd; ++i) {
            mid += m_levels[i];
        }
        mid /= static_cast<float>(std::max<qsizetype>(1, midEnd - bassEnd));
        for (qsizetype i = midEnd; i < n; ++i) {
            treble += m_levels[i];
        }
        treble /= static_cast<float>(std::max<qsizetype>(1, n - midEnd));
    }

    const float activity = std::clamp((bass * 0.5F) + (mid * 0.35F) + (treble * 0.15F), 0.0F, 1.0F);
    // Smooth hermite transition from the ultra-soft calm idle wave (silence/pause) to the live audio visualizer.
    const float blendT = std::clamp((activity - 0.012F) / 0.12F, 0.0F, 1.0F);
    const float blend = blendT * blendT * (3.0F - (2.0F * blendT));
    const float minY = h * 0.12F;
    const float maxY = h * 0.88F;

    // All phase multipliers are strict integers so m_phase wrapping 1.0 -> 0.0 is 100% seamless with zero jump.
    const float p1 = phaseRad;
    const float p2 = phaseRad * 2.0F;

    for (int i = 0; i < count; ++i) {
        const float lx = static_cast<float>(i) * invSegments * w;
        const float u = std::clamp((globalOffset + lx) * invTotalW, 0.0F, 1.0F);
        const float uTwoPi = u * kTwoPi;

        float y1 = 0.0F;
        float y2 = 0.0F;
        if (blend <= 0.0F) {
            // Pure calm idle wave when silent/paused: skip spectrum lookups and audio trig completely.
            y1 = (h * 0.57F) + (h * 0.075F * std::sin((uTwoPi * 2.0F) - p1)) +
                 (h * 0.028F * std::cos((uTwoPi * 4.0F) + p1));
            y2 = (h * 0.45F) + (h * 0.055F * std::cos((uTwoPi * 3.0F) + p1 + 1.1F)) +
                 (h * 0.022F * std::sin((uTwoPi * 5.0F) - p1));
        } else {
            // Symmetrical mirrored spectrum lookup: bass blooms cleanly across the bridge between Daily Drops and
            // Weekly Wave while mids & highs ripple continuously toward both outer edges.
            const float mirrored = std::abs((2.0F * u) - 1.0F);
            const float band1 = sampleSpectrum(m_levels, mirrored * 0.82F);
            const float band2 = sampleSpectrum(m_levels, 0.18F + ((1.0F - mirrored) * 0.82F));

            const float audioWave1 = (std::sin((uTwoPi * 2.0F) - p1) * (0.07F + (0.14F * bass))) +
                                     (std::sin((uTwoPi * 4.0F) - p2) * (0.03F + (0.06F * mid)));
            const float audioLift1 = -((0.28F * band1) + (0.09F * bass));
            const float audioY1 = h * (0.64F + audioWave1 + audioLift1);

            const float audioWave2 = (std::cos((uTwoPi * 3.0F) + p1 + 1.1F) * (0.055F + (0.11F * mid))) +
                                     (std::sin((uTwoPi * 5.0F) - p2) * (0.025F + (0.05F * treble)));
            const float audioLift2 = -((0.20F * band2) + (0.06F * mid));
            const float audioY2 = h * (0.50F + audioWave2 + audioLift2);

            if (blend >= 1.0F) {
                y1 = audioY1;
                y2 = audioY2;
            } else {
                const float idleY1 = (h * 0.57F) + (h * 0.075F * std::sin((uTwoPi * 2.0F) - p1)) +
                                     (h * 0.028F * std::cos((uTwoPi * 4.0F) + p1));
                const float idleY2 = (h * 0.45F) + (h * 0.055F * std::cos((uTwoPi * 3.0F) + p1 + 1.1F)) +
                                     (h * 0.022F * std::sin((uTwoPi * 5.0F) - p1));
                y1 = idleY1 + ((audioY1 - idleY1) * blend);
                y2 = idleY2 + ((audioY2 - idleY2) * blend);
            }
        }

        const auto idx = static_cast<std::size_t>(i);
        xs[idx] = lx;
        y1s[idx] = std::clamp(y1, minY, maxY);
        y2s[idx] = std::clamp(y2, minY, maxY);
    }
}

DiscoveryWaveItem::WaveCurves DiscoveryWaveItem::sampleCurves(int count) const
{
    WaveCurves out;
    if (count < 2 || width() <= 0.0 || height() <= 0.0) {
        return out;
    }
    out.x.resize(static_cast<std::size_t>(count));
    out.y1.resize(static_cast<std::size_t>(count));
    out.y2.resize(static_cast<std::size_t>(count));
    evaluateCurves(out.x, out.y1, out.y2);
    return out;
}

QSGNode* DiscoveryWaveItem::updatePaintNode(QSGNode* old, UpdatePaintNodeData* /*data*/)
{
    if (width() <= 0.0 || height() <= 0.0) {
        delete old;  // NOLINT(cppcoreguidelines-owning-memory): item owns returned node
        return nullptr;
    }
    const bool software = window()->rendererInterface()->graphicsApi() == QSGRendererInterface::Software;
    return software ? updateSoftware(old) : updateHardware(old);
}

QSGNode* DiscoveryWaveItem::updateHardware(QSGNode* old)
{
    auto* node = static_cast<QSGGeometryNode*>(old);
    if (node == nullptr) {
        node = new QSGGeometryNode;  // NOLINT(cppcoreguidelines-owning-memory): returned to scene graph
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): owned by node via OwnsGeometry
        auto* geom =
            new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0, 0, QSGGeometry::UnsignedShortType);
        geom->setDrawingMode(QSGGeometry::DrawTriangles);
        node->setGeometry(geom);
        node->setFlag(QSGNode::OwnsGeometry);
        node->setMaterial(new QSGVertexColorMaterial);  // NOLINT
        node->setFlag(QSGNode::OwnsMaterial);
    }

    std::array<float, kSamplePoints> xs{};
    std::array<float, kSamplePoints> y1s{};
    std::array<float, kSamplePoints> y2s{};
    evaluateCurves(xs, y1s, y2s);

    const auto w = static_cast<float>(width());
    const auto h = static_cast<float>(height());
    const auto r = static_cast<float>(m_cornerRadius);
    const auto scale = static_cast<float>(m_uiScale);
    const ColorRgba primaryRgba = ColorRgba::from(m_primaryColor);
    const ColorRgba secondaryRgba = ColorRgba::from(m_secondaryColor);

    const int fillVerts = m_visualizerMode ? kFillVertices : 0;
    const int fillIndices = m_visualizerMode ? kFillIndices : 0;
    const int totalVertices = fillVerts + (kRibbonVertices * 2);
    const int totalIndices = fillIndices + (kRibbonIndices * 2);
    const int secondaryBase = fillVerts;
    const int primaryBase = fillVerts + kRibbonVertices;

    QSGGeometry* geom = node->geometry();
    if (geom->vertexCount() != totalVertices || geom->indexCount() != totalIndices) {
        geom->allocate(totalVertices, totalIndices);
        auto* indices = geom->indexDataAsUShort();
        int idxOut = 0;
        if (m_visualizerMode) {
            writeStripIndices(indices, idxOut, 0, 2, 1);
        }
        writeStripIndices(indices, idxOut, secondaryBase, 4, 3);
        writeStripIndices(indices, idxOut, primaryBase, 4, 3);
    }

    auto* verts = geom->vertexDataAsColoredPoint2D();
    // Subtle translucent wash beneath the primary ribbon in visualizer mode only; ambient mode keeps pure ribbons.
    if (m_visualizerMode) {
        for (int i = 0; i < kSamplePoints; ++i) {
            const auto idx = static_cast<std::size_t>(i);
            const float x = xs[idx];
            const float y = y1s[idx];
            const float mask = roundedRectMask(x, y, w, h, r);
            const auto v = static_cast<std::ptrdiff_t>(i) * 2;
            writeVertex(verts[v], x, y, primaryRgba, 0.42F * mask);
            writeVertex(verts[v + 1], x, h, primaryRgba, 0.0F);
        }
    }

    // Exact twin stroke weights (2.5 / 1.5) and palette opacity across both modes, batched into 1 draw call.
    writeRibbonVertices(verts, secondaryBase, xs, y2s, 1.5F * scale, secondaryRgba, w, h, r);
    writeRibbonVertices(verts, primaryBase, xs, y1s, 2.5F * scale, primaryRgba, w, h, r);
    node->markDirty(QSGNode::DirtyGeometry);
    return node;
}

QSGNode* DiscoveryWaveItem::updateSoftware(QSGNode* old)
{
    auto* node = static_cast<QSGImageNode*>(old);
    if (node == nullptr) {
        node = window()->createImageNode();
        node->setOwnsTexture(true);
    }
    const qreal dpr = window()->effectiveDevicePixelRatio();
    const QSize pixels = (size() * dpr).toSize();
    if (pixels.isEmpty()) {
        delete node;  // NOLINT(cppcoreguidelines-owning-memory): item owns returned node
        return nullptr;
    }

    if (m_softwareBuffer.size() != pixels || m_softwareBuffer.format() != QImage::Format_ARGB32_Premultiplied) {
        m_softwareBuffer = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
    }
    m_softwareBuffer.setDevicePixelRatio(dpr);
    m_softwareBuffer.fill(Qt::transparent);

    std::array<float, kSamplePoints> xs{};
    std::array<float, kSamplePoints> y1s{};
    std::array<float, kSamplePoints> y2s{};
    evaluateCurves(xs, y1s, y2s);

    QPainter painter(&m_softwareBuffer);
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath clip;
    clip.addRoundedRect(QRectF(0, 0, width(), height()), m_cornerRadius, m_cornerRadius);
    painter.setClipPath(clip);

    const auto buildPath = [&](std::span<const float> ys) {
        QPainterPath path;
        path.moveTo(static_cast<qreal>(xs[0]), static_cast<qreal>(ys[0]));
        for (std::size_t i = 1; i < xs.size(); ++i) {
            path.lineTo(static_cast<qreal>(xs[i]), static_cast<qreal>(ys[i]));
        }
        return path;
    };

    const QPainterPath p1 = buildPath(y1s);
    if (m_visualizerMode) {
        QPainterPath fillPath = p1;
        fillPath.lineTo(width(), height());
        fillPath.lineTo(0, height());
        fillPath.closeSubpath();

        QLinearGradient grad(0, height() * 0.25, 0, height());
        QColor fillTop = m_primaryColor;
        fillTop.setAlphaF(std::min(1.0F, fillTop.alphaF() * 0.42F));
        grad.setColorAt(0.0, fillTop);
        grad.setColorAt(1.0, Qt::transparent);
        painter.fillPath(fillPath, grad);
    }

    painter.setPen(QPen(m_secondaryColor, 1.5 * m_uiScale, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPath(buildPath(y2s));

    painter.setPen(QPen(m_primaryColor, 2.5 * m_uiScale, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPath(p1);
    painter.end();

    node->setTexture(window()->createTextureFromImage(m_softwareBuffer));
    node->setRect(boundingRect());
    return node;
}

}  // namespace noctara::ui
