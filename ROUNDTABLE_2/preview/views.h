#pragma once
#include "timeline.h"

inline QLabel *label(const QString &text, QString id = {})
{
    auto l = new QLabel(text);
    l->setObjectName(id);
    return l;
}
inline QPushButton *button(QString text, QString id = {})
{
    auto b = new QPushButton(text);
    b->setObjectName(id);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}
inline QHBoxLayout *row(int margin = 0, int gap = 4)
{
    auto l = new QHBoxLayout;
    l->setContentsMargins(margin, 0, margin, 0);
    l->setSpacing(gap);
    return l;
}
inline QVBoxLayout *column(QWidget *parent, int margin = 0, int gap = 4)
{
    auto l = new QVBoxLayout(parent);
    l->setContentsMargins(margin, margin, margin, margin);
    l->setSpacing(gap);
    return l;
}
inline QTabWidget *panel(QWidget *child, QString name)
{
    auto p = new QTabWidget;
    p->setDocumentMode(false);
    p->tabBar()->setDrawBase(false);
    p->addTab(child, name);
    return p;
}
class Screen final : public QWidget
{
  public:
    QPixmap still;
    int zoom = 100, xPos = 960, yPos = 540, rotation = 0, opacity = 100;
    Screen()
    {
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        setMinimumSize(160, 90);
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), QColor("#141517"));
        QSize size = QSize(16, 9).scaled(this->size(), Qt::KeepAspectRatio);
        QRect frame(QPoint(), size);
        frame.moveCenter(rect().center());
        p.setClipRect(frame);
        p.fillRect(frame, Qt::black);
        if (still.isNull())
        {
            p.setPen(Qt::gray);
            p.drawText(frame, Qt::AlignCenter, "Preview unavailable");
            return;
        }
        QRect target(QPoint(), size * zoom / 100);
        target.moveCenter(frame.center());
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.translate(frame.center() +
                    QPointF((xPos - 960) * frame.width() / 1920., (yPos - 540) * frame.height() / 1080.));
        p.rotate(rotation);
        p.translate(-frame.center());
        p.setOpacity(opacity / 100.);
        p.drawPixmap(target, still);
    }
};
class Meter final : public QWidget
{
  public:
    int frame = 0;
    Meter()
    {
        setFixedWidth(72);
        setToolTip("Illustrative levels • no audio");
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        int h = height() - 42;
        p.setPen(QColor("#adafb3"));
        p.drawText(11, 16, "Audio");
        for (int i = 0; i <= 6; i++)
            p.drawText(5, 29 + (h * i) / 6, QString::number(i * -6));
        for (int c = 0; c < 2; c++)
        {
            const int x = 30 + c * 18;
            p.drawText(x + 2, height() - 5, c ? "R" : "L");
            for (int y = 0; y < h; y += 4)
            {
                double level = double(y) / h;
                QColor color(level < .08 ? "#ed6956" : level < .25 ? "#f4bf4f" : "#50bf78");
                if (level < .21 + .08 * std::sin(.17 * frame + c))
                    color = QColor("#36383c");
                p.fillRect(x, 25 + y, 14, 3, color);
            }
        }
    }
};
