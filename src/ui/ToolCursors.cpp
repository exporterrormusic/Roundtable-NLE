#include "ToolCursors.h"

#include <QApplicationStatic>
#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>

namespace rt::ToolCursors {
namespace {

using Cache = QHash<quint64, QCursor>;
Q_APPLICATION_STATIC(Cache, cache)

// A narrow dark keyline keeps the same pointer legible over video and chrome.
void stroke(QPainter& p, const QPainterPath& path, qreal width = 2,
            QColor color = Qt::white)
{
    p.strokePath(path, QPen(Qt::black, width + 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.strokePath(path, QPen(color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
}

void solid(QPainter& p, const QPolygonF& polygon, QColor color = Qt::white)
{
    p.setPen(QPen(Qt::black, 1.35, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(color);
    p.drawPolygon(polygon);
}

void drawTrim(QPainter& p, Kind kind)
{
    const bool roll = kind == Kind::Roll;
    const bool ripple = kind == Kind::RippleIn || kind == Kind::RippleOut;
    const bool transition = kind == Kind::TransitionIn || kind == Kind::TransitionOut;
    const QColor color = transition ? QColor(Qt::white)
                       : ripple ? QColor(255, 216, 45) : QColor(255, 69, 63);

    if (kind == Kind::TrimOut || kind == Kind::RippleOut || kind == Kind::TransitionOut)
        p.scale(-1, 1);

    QPainterPath brackets;
    auto bracket = [&](int x, int direction) {
        brackets.moveTo(x + direction * 5, -10);
        brackets.lineTo(x, -10);
        brackets.lineTo(x, 10);
        brackets.lineTo(x + direction * 5, 10);
    };
    if (roll) {
        bracket(-2, -1);
        bracket(2, 1);
    } else {
        bracket(0, 1);
    }
    stroke(p, brackets, 2.4, color);
    if (roll) {
        // Two opposed pairs communicate that both sides of the seam move.
        for (int i = 0; i < 2; ++i) {
            solid(p, {{-14,0}, {-9,-4}, {-9,4}}, color);
            solid(p, {{-4,0}, {-9,-4}, {-9,4}}, color);
            p.scale(-1, 1);
        }
    } else {
        solid(p, {{-13,0}, {-7,-4.5}, {-7,-1.3}, {7,-1.3}, {7,-4.5},
                  {13,0}, {7,4.5}, {7,1.3}, {-7,1.3}, {-7,4.5}}, color);
    }
}

void drawSlipSlide(QPainter& p, bool slide)
{
    QPainterPath frame;
    if (slide) {
        frame.addRect(QRectF(-4, -7, 8, 14));
    } else {
        frame.moveTo(-11, -8);
        frame.lineTo(-11, 8);
        frame.moveTo(11, -8);
        frame.lineTo(11, 8);
    }
    stroke(p, frame);
    for (int i = 0; i < 2; ++i) {
        if (slide)
            solid(p, {{-14,0}, {-7,-5}, {-7,5}});
        else
            solid(p, {{-8,0}, {-1,-5}, {-1,5}});
        p.scale(-1, 1);
    }
}

void drawLens(QPainter& p, bool out)
{
    QPainterPath lens;
    lens.addEllipse(QPointF(0, 0), 8, 8);
    lens.moveTo(6, 6);
    lens.lineTo(13, 13);
    stroke(p, lens, 2.2);
    QPainterPath sign;
    sign.moveTo(-4, 0);
    sign.lineTo(4, 0);
    if (!out) {
        sign.moveTo(0, -4);
        sign.lineTo(0, 4);
    }
    stroke(p, sign, 1.6);
}

void drawPen(QPainter& p, Kind kind)
{
    solid(p, {{0,0}, {13,4}, {16,10}, {10,16}, {4,13}});
    solid(p, {{9,17}, {17,9}, {20,12}, {12,20}});
    p.setPen(QPen(Qt::black, 1.3));
    p.setBrush(Qt::black);
    p.drawLine(QPointF(0,0), QPointF(7,7));
    p.drawEllipse(QPointF(7,7), 1.25, 1.25);
    QPainterPath mark;
    if (kind == Kind::PenAdd) {
        mark.moveTo(18, 3);
        mark.lineTo(24, 3);
        mark.moveTo(21, 0);
        mark.lineTo(21, 6);
    } else if (kind == Kind::PenClose) {
        mark.addEllipse(QPointF(21, 3), 3.2, 3.2);
    }
    stroke(p, mark, 1.6);
}

void drawShape(QPainter& p, bool ellipse)
{
    QPainterPath path;
    path.moveTo(-6, 0);
    path.lineTo(6, 0);
    path.moveTo(0, -6);
    path.lineTo(0, 6);
    const QRectF badge(5, 5, 12, 10);
    if (ellipse) path.addEllipse(badge);
    else path.addRect(badge);
    stroke(p, path, 1.55);
}

void drawEyedropper(QPainter& p)
{
    solid(p, {{0,0}, {2,-5}, {13,-16}, {16,-13}, {5,-2}});
    solid(p, {{9,-16}, {11,-18}, {13,-16}, {18,-21}, {21,-21}, {22,-20},
              {22,-17}, {17,-12}, {19,-10}, {17,-8}});
    p.setPen(QPen(Qt::black, 1.1));
    p.drawLine(QPointF(2.5, -2.5), QPointF(8, -8));
}

void drawRotation(QPainter& p)
{
    QPainterPath arc;
    arc.arcMoveTo(QRectF(-9,-9,18,18), -30);
    arc.arcTo(QRectF(-9,-9,18,18), -30, -260);
    stroke(p, arc, 2.25);
    solid(p, {{1,-13}, {10,-5}, {0,-4}});
}

void drawRazor(QPainter& p)
{
    // The vertical guide sits on the cut, with the blade off to the right.
    p.setPen(QPen(Qt::black, 3, Qt::SolidLine, Qt::FlatCap));
    p.drawLine(QPointF(0, -10), QPointF(0, 10));
    p.setPen(QPen(Qt::white, 1, Qt::SolidLine, Qt::FlatCap));
    p.drawLine(QPointF(0, -9), QPointF(0, 9));

    p.translate(11, -3);
    p.rotate(-45);
    p.setPen(QPen(Qt::black, 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::white);
    p.drawPolygon(QPolygonF{
        {-9.5, -5.5}, {9.5, -5.5}, {9.5, -2.5}, {8, -2.5}, {8, 2.5},
        {9.5, 2.5}, {9.5, 5.5}, {-9.5, 5.5}, {-9.5, 2.5}, {-8, 2.5},
        {-8, -2.5}, {-9.5, -2.5}
    });
    p.setPen(QPen(Qt::black, 1.6, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(-5.5, 0), QPointF(5.5, 0));
    p.setPen(Qt::NoPen);
    p.setBrush(Qt::black);
    p.drawEllipse(QPointF(0, 0), 2, 2);
}

QCursor render(Kind kind, int size)
{
    QPixmap image(size, size);
    image.setDevicePixelRatio(size / 32.0);
    image.fill(Qt::transparent);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    QPoint hot(16,16);
    switch (kind) {
    case Kind::Razor: hot = {4,16}; break;
    case Kind::Pen: case Kind::PenAdd: case Kind::PenClose: case Kind::Copy:
        hot = {2,2}; break;
    case Kind::Eyedropper: hot = {3,26}; break;
    case Kind::ZoomIn: case Kind::ZoomOut: hot = {12,12}; break;
    case Kind::Ellipse: case Kind::Rectangle: hot = {10,10}; break;
    default: break;
    }
    p.translate(hot.x() + 0.5, hot.y() + 0.5);
    switch (kind) {
    case Kind::Razor: drawRazor(p); break;
    case Kind::TrimIn: case Kind::TrimOut: case Kind::RippleIn: case Kind::RippleOut:
    case Kind::Roll: case Kind::TransitionIn: case Kind::TransitionOut:
        drawTrim(p, kind);
        break;
    case Kind::Slip: case Kind::Slide: drawSlipSlide(p, kind == Kind::Slide); break;
    case Kind::ZoomIn: case Kind::ZoomOut: drawLens(p, kind == Kind::ZoomOut); break;
    case Kind::Pen: case Kind::PenAdd: case Kind::PenClose: drawPen(p, kind); break;
    case Kind::Ellipse: case Kind::Rectangle: drawShape(p, kind == Kind::Ellipse); break;
    case Kind::Eyedropper: drawEyedropper(p); break;
    case Kind::Rotate: drawRotation(p); break;
    case Kind::Copy: {
        solid(p, {{0,0}, {0,18}, {4.5,14}, {8,21}, {11,19.5}, {8,13}, {14,13}});
        QPainterPath plus;
        plus.moveTo(15, 18);
        plus.lineTo(23, 18);
        plus.moveTo(19, 14);
        plus.lineTo(19, 22);
        stroke(p, plus);
        break;
    }
    }
    p.end();
    return QCursor(image, hot.x(), hot.y());
}

} // namespace

QCursor get(Kind kind, qreal devicePixelRatio)
{
    // Cursor changes are requested during mouse moves. Rasterize each shape
    // only once at each display scale and release it with the Qt application.
    const int size = qMax(1, qRound(32 * devicePixelRatio));
    const quint64 key = (quint64(size) << 8) | quint64(kind);
    auto it = cache->constFind(key);
    if (it != cache->cend()) return it.value();
    return cache->insert(key, render(kind, size)).value();
}

} // namespace rt::ToolCursors
