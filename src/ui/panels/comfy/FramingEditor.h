/*
 * FramingEditor — shows a source frame with the 16:9 output box on top.
 * Drag inside the box to move it, drag a corner or use the wheel to zoom.
 * Values are ShotFraming (Premiere-style scale + centre in the source).
 *
 * With a backdrop set (recordings used directly) the show's background is
 * painted inside the box behind the transparent recording, and the view fits
 * the box too: on a 9:16 recording it is wider than the picture.
 */

#pragma once

#include "ai/ShotPipeline.h"

#include <QImage>
#include <QWidget>

#include <optional>

class QPainter;

namespace rt {

class FramingEditor : public QWidget
{
    Q_OBJECT
public:
    explicit FramingEditor(QWidget* parent = nullptr);

    /// `frame` may be a downscaled preview; srcW/srcH are the recording's
    /// native size (the framing is defined against those).
    void setSource(const QImage& frame, int srcW, int srcH);
    void setFraming(const ShotFraming& framing);
    [[nodiscard]] const ShotFraming& framing() const noexcept { return m_framing; }

    /// What sits behind the recording on the timeline, placed as ASSEMBLE
    /// places it: filling the frame, then zoomed and moved (1920x1080 px).
    struct Backdrop
    {
        QImage image;
        double zoom{1.0};
        double offsetX{0.0};
        double offsetY{0.0};
    };
    void setBackdrop(const std::optional<Backdrop>& backdrop);
    [[nodiscard]] const std::optional<Backdrop>& backdrop() const noexcept { return m_backdrop; }

    /// The output frame as it will be exported (green outside the source),
    /// or as it will look on the timeline when there is a backdrop.
    [[nodiscard]] static QImage renderOutput(const QImage& frame, int srcW, int srcH,
                                             const ShotFraming& framing, QSize outSize,
                                             const std::optional<Backdrop>& backdrop = std::nullopt);

signals:
    /// Live while dragging.
    void framingChanged(const rt::ShotFraming& framing);
    /// Once when a drag / wheel gesture ends.
    void framingCommitted(const rt::ShotFraming& framing);

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;

private:
    [[nodiscard]] QRectF imageRect() const;   ///< where the source is drawn
    [[nodiscard]] QRectF outputRect() const;  ///< output box, widget coords
    void emitChanged(bool committed);
    static void paintBackdrop(QPainter& p, const QRectF& out, const Backdrop& backdrop);
    /// Fit the recording and the box together (backdrop mode). Not while
    /// dragging: the picture must not move under the mouse.
    void fitView();

    QImage      m_frame;
    int         m_srcW{3840};
    int         m_srcH{2160};
    ShotFraming m_framing;
    std::optional<Backdrop> m_backdrop;
    QRectF      m_view;   ///< visible area in source pixels (backdrop mode)

    enum class Drag { None, Move, Corner } m_drag{Drag::None};
    QPointF     m_dragStart;
    ShotFraming m_dragStartFraming;
};

} // namespace rt
