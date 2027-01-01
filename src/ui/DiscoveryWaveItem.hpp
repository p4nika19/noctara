#pragma once

#include <QColor>
#include <QImage>
#include <QList>
#include <QQuickItem>

#include <span>
#include <vector>

namespace noctara::ui {

// Renders the twin wave ribbons behind Home's Daily Drops & Weekly Wave panels, in either calm decorative ambient
// mode or live audio-reactive visualizer mode. Both panels share one continuous coordinate space (`cardIndex`,
// `totalRowWidth`, `rowSpacing`), so the ribbons flow smoothly across the gap between the two cards. Uses GPU
// vertex-colour geometry with rounded-corner masking on hardware backends (zero custom shaders or per-frame texture
// uploads) and antialiased QPainter rendering on the software backend.
class DiscoveryWaveItem : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(bool visualizerMode READ visualizerMode WRITE setVisualizerMode NOTIFY appearanceChanged)
    Q_PROPERTY(QList<float> levels READ levels WRITE setLevels NOTIFY levelsChanged)
    Q_PROPERTY(QColor primaryColor READ primaryColor WRITE setPrimaryColor NOTIFY appearanceChanged)
    Q_PROPERTY(QColor secondaryColor READ secondaryColor WRITE setSecondaryColor NOTIFY appearanceChanged)
    Q_PROPERTY(int cardIndex READ cardIndex WRITE setCardIndex NOTIFY layoutChanged)
    Q_PROPERTY(qreal totalRowWidth READ totalRowWidth WRITE setTotalRowWidth NOTIFY layoutChanged)
    Q_PROPERTY(qreal rowSpacing READ rowSpacing WRITE setRowSpacing NOTIFY layoutChanged)
    Q_PROPERTY(qreal cornerRadius READ cornerRadius WRITE setCornerRadius NOTIFY layoutChanged)
    Q_PROPERTY(qreal uiScale READ uiScale WRITE setUiScale NOTIFY layoutChanged)
    Q_PROPERTY(qreal phase READ phase WRITE setPhase NOTIFY phaseChanged)

public:
    explicit DiscoveryWaveItem(QQuickItem* parent = nullptr);

    [[nodiscard]] bool visualizerMode() const noexcept { return m_visualizerMode; }
    void setVisualizerMode(bool enabled);

    [[nodiscard]] const QList<float>& levels() const noexcept { return m_levels; }
    void setLevels(const QList<float>& levels);

    [[nodiscard]] QColor primaryColor() const { return m_primaryColor; }
    void setPrimaryColor(const QColor& color);

    [[nodiscard]] QColor secondaryColor() const { return m_secondaryColor; }
    void setSecondaryColor(const QColor& color);

    [[nodiscard]] int cardIndex() const noexcept { return m_cardIndex; }
    void setCardIndex(int index);

    [[nodiscard]] qreal totalRowWidth() const noexcept { return m_totalRowWidth; }
    void setTotalRowWidth(qreal width);

    [[nodiscard]] qreal rowSpacing() const noexcept { return m_rowSpacing; }
    void setRowSpacing(qreal spacing);

    [[nodiscard]] qreal cornerRadius() const noexcept { return m_cornerRadius; }
    void setCornerRadius(qreal radius);

    [[nodiscard]] qreal uiScale() const noexcept { return m_uiScale; }
    void setUiScale(qreal scale);

    [[nodiscard]] qreal phase() const noexcept { return m_phase; }
    void setPhase(qreal phase);

    // Evaluates the two wave centerlines at `count` samples across [0, width]; pure helper used by rendering & tests.
    struct WaveCurves {
        std::vector<float> x;
        std::vector<float> y1;
        std::vector<float> y2;
    };
    [[nodiscard]] WaveCurves sampleCurves(int count) const;

Q_SIGNALS:
    void levelsChanged();
    void appearanceChanged();
    void layoutChanged();
    void phaseChanged();

protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData* data) override;
    void geometryChange(const QRectF& now, const QRectF& before) override;
    void itemChange(ItemChange change, const ItemChangeData& value) override;

private:
    void requestUpdate();
    void evaluateCurves(std::span<float> xs, std::span<float> y1s, std::span<float> y2s) const noexcept;
    QSGNode* updateHardware(QSGNode* old);
    QSGNode* updateSoftware(QSGNode* old);

    bool m_visualizerMode = true;
    QList<float> m_levels;
    QColor m_primaryColor;
    QColor m_secondaryColor;
    int m_cardIndex = 0;
    qreal m_totalRowWidth = 0;
    qreal m_rowSpacing = 16;
    qreal m_cornerRadius = 20;
    qreal m_uiScale = 1;
    qreal m_phase = 0;
    bool m_pendingUpdate = false;
    QImage m_softwareBuffer;
};

}  // namespace noctara::ui
