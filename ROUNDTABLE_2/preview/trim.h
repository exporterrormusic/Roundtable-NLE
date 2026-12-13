#pragma once
#include <QtWidgets>
#include <cmath>

// Fixed source coordinates throughout a drag. The peaks are a visual fixture only.
class TrimRange final : public QWidget
{
    QSpinBox *in, *out, *active = nullptr;
    int frames = 240, offset = 0;
    int pos(int f) const
    {
        return 10 + qRound(f * double(width() - 20) / frames);
    }

  public:
    TrimRange(QSpinBox *a, QSpinBox *b) : in(a), out(b)
    {
        setMinimumHeight(100);
        setMaximumHeight(135);
        setCursor(Qt::SizeHorCursor);
        setToolTip("Drag either edge to trim the simulated take");
    }
    void reframe(int duration)
    {
        if (!active)
            frames = qMax(240, duration + 30);
        update();
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), QColor("#151719"));
        int a = pos(in->value()), b = pos(out->value()), mid = (height() - 15) / 2;
        p.fillRect(a, 0, b - a, height() - 15, QColor("#203f47"));
        for (int x = 10; x < width() - 10; x++)
        {
            double f = (x - 10) * double(frames) / (width() - 20);
            double envelope = .12 + .78 * std::pow(std::abs(std::sin(.069 * f) * std::cos(.19 * f)), .65);
            int v = qMax(1, int(envelope * (mid - 2) * (.29 + .71 * std::abs(std::cos(f * f * .96)))));
            p.setPen(QColor(x >= a && x < b ? "#74caba" : "#4e5d64"));
            p.drawLine(x, mid - v, x, mid + v);
        }
        p.setPen(QColor("#9cabb8"));
        for (int f = 0; f < frames; f += frames > 360 ? 120 : 60)
            p.drawText(pos(f), height() - 2, QString::number(f / 30) + "s");
        for (int x : {a, b})
        {
            p.fillRect(x - 1, 0, 2, height() - 15, QColor("#8fc6ff"));
            p.fillRect(x - 4, 0, 8, 7, QColor("#8fc6ff"));
        }
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton)
            return;
        int x = e->pos().x();
        active = x < (pos(in->value()) + pos(out->value())) / 2 ? in : out;
        offset = x - pos(active->value());
        if (qAbs(offset) > 9)
            offset = 0;
        mouseMoveEvent(e);
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (active && (e->buttons() & Qt::LeftButton))
            active->setValue(qRound((e->pos().x() - 10 - offset) * double(frames) / (width() - 20)));
    }
    void mouseReleaseEvent(QMouseEvent *) override
    {
        active = nullptr;
    }
};
