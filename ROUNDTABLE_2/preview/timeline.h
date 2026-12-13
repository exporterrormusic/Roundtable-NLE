#pragma once
#include <QtWidgets>
#include <functional>

inline QString tc(int f)
{
    return QString("00:%1:%2:%3")
        .arg(f / 1800, 2, 10, QChar('0'))
        .arg(f / 30 % 60, 2, 10, QChar('0'))
        .arg(f % 30, 2, 10, QChar('0'));
}
struct Shot
{
    int start, length, image;
    QString actor, line;
    int scale = 100;
    int x = 960, y = 540, rotation = 0, opacity = 100;
    int lineId = 0;
    bool placeholder = false, manual = false;
    int sourceIn = 0, take = 1;
    bool operator==(const Shot &) const = default;
};
class Timeline final : public QWidget
{
  public:
    const QStringList assets = {"Chime (Close-Up)", "Crown (Close-Up)", "Kilo (Close-Up)",
                                "Crown (Wide)",     "Chime (Default)",  "Kilo (Default)"};
    QList<QPixmap> stills;
    struct Preset
    {
        int image, scale;
    };
    QMap<QString, Preset> defaults = {{"Chime", {4, 100}}, {"Crown", {3, 100}}, {"Kilo", {5, 100}}};
    QList<Shot> shots = {{0, 142, 3, "Crown", "Welcome back to Roundtable Talk."},
                         {150, 104, 0, "Chime", "Your Highness, we’re already live."},
                         {260, 137, 1, "Crown", "Then let the meeting begin."},
                         {421, 111, 2, "Kilo", "Do we have a plan this time?"},
                         {540, 160, 4, "Chime", "Of course. It’s right here."},
                         {710, 108, 3, "Crown", "Excellent. First order of business…"},
                         {835, 125, 5, "Kilo", "I’ll bring up the rankings."}};
    int head = 312, selected = 2;
    int end = 960;
    static constexpr int gutter = 127, ruler = 36;
    bool snap = true;
    std::function<void()> changed;
    explicit Timeline(QWidget *parent = nullptr);
    int linked(int id) const;
    void place(Shot take, bool append);
    void seek(int f);
    void select(int i);
    void edit(const Shot &shot);
    void undo(bool forward = false);
    int current() const;
    int xpos(int frame) const;
    int track() const
    {
        return (height() - ruler - 6) / 6;
    }
    void cancel();

  protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;

  private:
    struct Change
    {
        QList<Shot> before, after;
        int oldIndex, newIndex, oldEnd, newEnd, oldHead, newHead;
    };
    void commit(QList<Shot> next, int index, int duration, int cursor);
    QList<Change> past, future;
    int grabX = 0, preview = -1;
    bool scrubbing = false;
    int frame(int x) const;
    void refresh()
    {
        update();
        if (changed)
            changed();
    }
};
