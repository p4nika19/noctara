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
#include <cmath>
#include <cstdint>
#include <numbers>

namespace noctara::ui {

namespace {

constexpr int kSamplePoints = 72;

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
    const float dx = std::abs(x - (w * 0.5F)) - ((w * 0.5F) - rad);
    const float dy = std::abs(y - (h * 0.5F)) - ((h * 0.5F) - rad);
    const float outside = std::hypot(std::max(dx, 0.0F), std::max(dy, 0.0F));
    const float inside = std::min(std::max(dx, dy), 0.0F);
    const float dist = outside + inside - rad;  // < 0 inside
    return std::clamp(0.5F - dist, 0.0F, 1.0F);
}

void writeVertex(QSGGeometry::ColoredPoint2D& v, float x, float y, const QColor& color, float alphaScale) noexcept
{
    const float a = std::clamp(color.alphaF() * alphaScale, 0.0F, 1.0F);
    // QSGVertexColorMaterial expects premultiplied RGBA bytes.
    v.set(x, y, static_cast<unsigned char>(std::lround(color.redF() * a * 255.0F)),
          static_cast<unsigned char>(std::lround(color.greenF() * a * 255.0F)),
          static_cast<unsigned char>(std::lround(color.blueF() * a * 255.0F)),
          static_cast<unsigned char>(std::lround(a * 255.0F)));
}

class HardwareWaveNode : public QSGNode {
public:
    QSGGeometryNode* fill = nullptr;
    QSGGeometryNode* primaryTopAA = nullptr;
    QSGGeometryNode* primaryCore = nullptr;
    QSGGeometryNode* primaryBotAA = nullptr;
    QSGGeometryNode* secondaryTopAA = nullptr;
    QSGGeometryNode* secondaryCore = nullptr;
    QSGGeometryNode* secondaryBotAA = nullptr;
};

QSGGeometryNode* makeStripNode()
{
    auto* node = new QSGGeometryNode;  // NOLINT(cppcoreguidelines-owning-memory): owned by parent QSGNode
    auto* geom = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);  // NOLINT
    geom->setDrawingMode(QSGGeometry::DrawTriangleStrip);
    node->setGeometry(geom);
    node->setFlag(QSGNode::OwnsGeometry);
    node->setMaterial(new QSGVertexColorMaterial);  // NOLINT
    node->setFlag(QSGNode::OwnsMaterial);
    return node;
}

void populateRibbon(QSGGeometryNode* topAA, QSGGeometryNode* core, QSGGeometryNode* botAA, const std::vector<float>& xs,
                    const std::vector<float>& ys, float strokeWidth, const QColor& color, float w, float h, float r)
{
    const auto n = static_cast<int>(xs.size());
    // Split the 1 px AA fringe equally inside/outside the nominal stroke edge so the 50%-coverage visual thickness
    // matches Canvas/QPainter's exact strokeWidth (2.5 * scale and 1.5 * scale).
    const float aa = 1.0F;
    const float halfWidth = std::max(0.0F, (strokeWidth - aa) * 0.5F);
    auto* topGeom = topAA->geometry();
    auto* coreGeom = core->geometry();
    auto* botGeom = botAA->geometry();
    topGeom->allocate(n * 2);
    coreGeom->allocate(n * 2);
    botGeom->allocate(n * 2);
    auto* tv = topGeom->vertexDataAsColoredPoint2D();
    auto* cv = coreGeom->vertexDataAsColoredPoint2D();
    auto* bv = botGeom->vertexDataAsColoredPoint2D();

    for (int i = 0; i < n; ++i) {
        const auto idx = static_cast<std::size_t>(i);
        const auto prev = static_cast<std::size_t>(std::max(0, i - 1));
        const auto next = static_cast<std::size_t>(std::min(n - 1, i + 1));
        const float tx = xs[next] - xs[prev];
        const float ty = ys[next] - ys[prev];
        const float len = std::max(std::hypot(tx, ty), 1e-4F);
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

        const auto v = static_cast<std::ptrdiff_t>(i) * 2;
        writeVertex(tv[v], oxTop, oyTop, color, 0.0F);
        writeVertex(tv[v + 1], ixTop, iyTop, color, mTop);

        writeVertex(cv[v], ixTop, iyTop, color, mTop);
        writeVertex(cv[v + 1], ixBot, iyBot, color, mBot);

        writeVertex(bv[v], ixBot, iyBot, color, mBot);
        writeVertex(bv[v + 1], oxBot, oyBot, color, 0.0F);
    }

    topAA->markDirty(QSGNode::DirtyGeometry);
    core->markDirty(QSGNode::DirtyGeometry);
    botAA->markDirty(QSGNode::DirtyGeometry);
}

}  // namespace

DiscoveryWaveItem::DiscoveryWaveItem(QQuickItem* parent)
    : QQuickItem(parent)
{
    setFlag(ItemHasContents);
}

void DiscoveryWaveItem::setLevels(const QList<float>& levels)
{
    if (levels != m_levels) {
        m_levels = levels;
        update();
        Q_EMIT levelsChanged();
    }
}

void DiscoveryWaveItem::setPrimaryColor(const QColor& color)
{
    if (color != m_primaryColor) {
        m_primaryColor = color;
        update();
        Q_EMIT appearanceChanged();
    }
}

void DiscoveryWaveItem::setSecondaryColor(const QColor& color)
{
    if (color != m_secondaryColor) {
        m_secondaryColor = color;
        update();
        Q_EMIT appearanceChanged();
    }
}

void DiscoveryWaveItem::setCardIndex(int index)
{
    if (index != m_cardIndex) {
        m_cardIndex = index;
        update();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setTotalRowWidth(qreal width)
{
    if (!qFuzzyCompare(width + 1.0, m_totalRowWidth + 1.0)) {
        m_totalRowWidth = width;
        update();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setRowSpacing(qreal spacing)
{
    if (!qFuzzyCompare(spacing + 1.0, m_rowSpacing + 1.0)) {
        m_rowSpacing = spacing;
        update();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setCornerRadius(qreal radius)
{
    if (!qFuzzyCompare(radius + 1.0, m_cornerRadius + 1.0)) {
        m_cornerRadius = radius;
        update();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setUiScale(qreal scale)
{
    if (scale > 0.0 && !qFuzzyCompare(scale, m_uiScale)) {
        m_uiScale = scale;
        update();
        Q_EMIT layoutChanged();
    }
}

void DiscoveryWaveItem::setPhase(qreal phase)
{
    if (!qFuzzyCompare(phase + 1.0, m_phase + 1.0)) {
        m_phase = phase;
        update();
        Q_EMIT phaseChanged();
    }
}

void DiscoveryWaveItem::geometryChange(const QRectF& now, const QRectF& before)
{
    QQuickItem::geometryChange(now, before);
    if (now.size() != before.size()) {
        update();
    }
}

DiscoveryWaveItem::WaveCurves DiscoveryWaveItem::sampleCurves(int count) const
{
    WaveCurves out;
    const auto w = static_cast<float>(width());
    const auto h = static_cast<float>(height());
    if (count < 2 || w <= 0.0F || h <= 0.0F) {
        return out;
    }

    const float totalW =
        m_totalRowWidth > 0.0 ? static_cast<float>(m_totalRowWidth) : ((w * 2.0F) + static_cast<float>(m_rowSpacing));
    const float globalOffset = static_cast<float>(m_cardIndex) * (w + static_cast<float>(m_rowSpacing));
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

    out.x.resize(static_cast<std::size_t>(count));
    out.y1.resize(static_cast<std::size_t>(count));
    out.y2.resize(static_cast<std::size_t>(count));

    constexpr auto kTwoPi = static_cast<float>(2.0 * std::numbers::pi);
    const float activity = std::clamp((bass * 0.5F) + (mid * 0.35F) + (treble * 0.15F), 0.0F, 1.0F);
    // Smooth hermite transition from the ultra-soft calm idle wave (silence/pause) to the live audio visualizer.
    const float blendT = std::clamp((activity - 0.012F) / 0.12F, 0.0F, 1.0F);
    const float blend = blendT * blendT * (3.0F - (2.0F * blendT));
    const float minY = h * 0.12F;
    const float maxY = h * 0.88F;

    for (int i = 0; i < count; ++i) {
        const float frac = static_cast<float>(i) / static_cast<float>(count - 1);
        const float lx = frac * w;
        const float u = std::clamp((globalOffset + lx) / std::max(totalW, 1.0F), 0.0F, 1.0F);

        // Symmetrical mirrored spectrum lookup: bass blooms cleanly across the bridge between Daily Drops and
        // Weekly Wave while mids & highs ripple continuously toward both outer edges.
        const float mirrored = std::abs((2.0F * u) - 1.0F);
        const float band1 = sampleSpectrum(m_levels, mirrored * 0.82F);
        const float band2 = sampleSpectrum(m_levels, 0.18F + ((1.0F - mirrored) * 0.82F));

        // All phase multipliers are strict integers so m_phase wrapping 1.0 -> 0.0 is 100% seamless with zero jump.
        const float p1 = phaseRad;
        const float p2 = phaseRad * 2.0F;

        // Calm idle wave when silent/paused: noticeably gentler and softer than the 36 s ambient wave.
        const float idleY1 = (h * 0.57F) + (h * 0.075F * std::sin((u * kTwoPi * 2.0F) - p1)) +
                             (h * 0.028F * std::cos((u * kTwoPi * 4.0F) + p1));
        const float idleY2 = (h * 0.45F) + (h * 0.055F * std::cos((u * kTwoPi * 3.0F) + p1 + 1.1F)) +
                             (h * 0.022F * std::sin((u * kTwoPi * 5.0F) - p1));

        // Live audio-reactive contour: bass drives broad rhythmic swell while local spectrum lifts each region.
        const float audioWave1 = (std::sin((u * kTwoPi * 2.0F) - p1) * (0.07F + (0.14F * bass))) +
                                 (std::sin((u * kTwoPi * 4.0F) - p2) * (0.03F + (0.06F * mid)));
        const float audioLift1 = -((0.28F * band1) + (0.09F * bass));
        const float audioY1 = h * (0.64F + audioWave1 + audioLift1);

        const float audioWave2 = (std::cos((u * kTwoPi * 3.0F) + p1 + 1.1F) * (0.055F + (0.11F * mid))) +
                                 (std::sin((u * kTwoPi * 5.0F) - p2) * (0.025F + (0.05F * treble)));
        const float audioLift2 = -((0.20F * band2) + (0.06F * mid));
        const float audioY2 = h * (0.50F + audioWave2 + audioLift2);

        const float y1 = std::clamp(idleY1 + ((audioY1 - idleY1) * blend), minY, maxY);
        const float y2 = std::clamp(idleY2 + ((audioY2 - idleY2) * blend), minY, maxY);

        const auto idx = static_cast<std::size_t>(i);
        out.x[idx] = lx;
        out.y1[idx] = y1;
        out.y2[idx] = y2;
    }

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
    auto* root = static_cast<HardwareWaveNode*>(old);
    if (root == nullptr) {
        root = new HardwareWaveNode;  // NOLINT(cppcoreguidelines-owning-memory): returned to scene graph
        root->fill = makeStripNode();
        root->secondaryTopAA = makeStripNode();
        root->secondaryCore = makeStripNode();
        root->secondaryBotAA = makeStripNode();
        root->primaryTopAA = makeStripNode();
        root->primaryCore = makeStripNode();
        root->primaryBotAA = makeStripNode();
        root->appendChildNode(root->fill);
        root->appendChildNode(root->secondaryTopAA);
        root->appendChildNode(root->secondaryCore);
        root->appendChildNode(root->secondaryBotAA);
        root->appendChildNode(root->primaryTopAA);
        root->appendChildNode(root->primaryCore);
        root->appendChildNode(root->primaryBotAA);
    }

    const WaveCurves curves = sampleCurves(kSamplePoints);
    const auto n = static_cast<int>(curves.x.size());
    if (n < 2) {
        return root;
    }

    const auto w = static_cast<float>(width());
    const auto h = static_cast<float>(height());
    const auto r = static_cast<float>(m_cornerRadius);
    const auto scale = static_cast<float>(m_uiScale);

    // Subtle translucent wash beneath the primary ribbon fading down toward transparent.
    auto* fillGeom = root->fill->geometry();
    fillGeom->allocate(n * 2);
    auto* fv = fillGeom->vertexDataAsColoredPoint2D();
    for (int i = 0; i < n; ++i) {
        const auto idx = static_cast<std::size_t>(i);
        const float x = curves.x[idx];
        const float y = curves.y1[idx];
        const float mask = roundedRectMask(x, y, w, h, r);
        const auto v = static_cast<std::ptrdiff_t>(i) * 2;
        writeVertex(fv[v], x, y, m_primaryColor, 0.42F * mask);
        writeVertex(fv[v + 1], x, h, m_primaryColor, 0.0F);
    }
    root->fill->markDirty(QSGNode::DirtyGeometry);

    // Match the ambient wave's exact stroke weights (2.5 / 1.5) and palette opacity.
    populateRibbon(root->secondaryTopAA, root->secondaryCore, root->secondaryBotAA, curves.x, curves.y2, 1.5F * scale,
                   m_secondaryColor, w, h, r);
    populateRibbon(root->primaryTopAA, root->primaryCore, root->primaryBotAA, curves.x, curves.y1, 2.5F * scale,
                   m_primaryColor, w, h, r);

    return root;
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

    QImage image(pixels, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(dpr);
    image.fill(Qt::transparent);

    const WaveCurves curves = sampleCurves(kSamplePoints);
    if (curves.x.size() >= 2) {
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing);
        QPainterPath clip;
        clip.addRoundedRect(QRectF(0, 0, width(), height()), m_cornerRadius, m_cornerRadius);
        painter.setClipPath(clip);

        const auto buildPath = [&](const std::vector<float>& ys) {
            QPainterPath path;
            path.moveTo(static_cast<qreal>(curves.x[0]), static_cast<qreal>(ys[0]));
            for (std::size_t i = 1; i < curves.x.size(); ++i) {
                path.lineTo(static_cast<qreal>(curves.x[i]), static_cast<qreal>(ys[i]));
            }
            return path;
        };

        const QPainterPath p1 = buildPath(curves.y1);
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

        painter.setPen(QPen(m_secondaryColor, 1.5 * m_uiScale, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.drawPath(buildPath(curves.y2));

        painter.setPen(QPen(m_primaryColor, 2.5 * m_uiScale, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.drawPath(p1);
    }

    node->setTexture(window()->createTextureFromImage(image));
    node->setRect(boundingRect());
    return node;
}

}  // namespace noctara::ui
