#pragma once

#include <QCursor>

namespace rt::ToolCursors {

enum class Kind {
    Razor, TrimIn, TrimOut, RippleIn, RippleOut, Roll, Slip, Slide,
    TransitionIn, TransitionOut, Copy, ZoomIn, ZoomOut, Pen, PenAdd,
    PenClose, Ellipse, Rectangle, Eyedropper, Rotate
};

// GUI thread only. Hotspots are logical pixels, including on scaled displays.
[[nodiscard]] QCursor get(Kind kind, qreal devicePixelRatio);

} // namespace rt::ToolCursors
