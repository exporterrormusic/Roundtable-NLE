#include "timeline.h"
#include <cmath>

Timeline::Timeline(QWidget *parent) : QWidget(parent)
{
    for (int i = 0; i < shots.size(); ++i)
        shots[i].lineId = i + 1 + (i >= 4);
    setMinimumSize(420, 180);
    setMouseTracking(true);
    setFocusPolicy(Qt::ClickFocus);
    for (const auto &name : assets)
        stills << QPixmap(QCoreApplication::applicationDirPath() + "/" + name + ".png");
}
int Timeline::xpos(int f) const
{
    return gutter + qRound(f * double(width() - gutter) / end);
}
int Timeline::frame(int x) const
{
    return qRound((x - gutter) * double(end) / (width() - gutter));
}
int Timeline::current() const
{
    for (int i = 0; i < shots.size(); i++)
        if (head >= shots[i].start && head < shots[i].start + shots[i].length)
            return i;
    return -1;
}
void Timeline::seek(int f)
{
    head = qBound(0, f, end - 1);
    refresh();
}
void Timeline::select(int i)
{
    cancel();
    selected = i;
    seek(shots[i].start);
}
void Timeline::edit(const Shot &s)
{
    if (s == shots[selected])
        return;
    auto next = shots;
    next[selected] = s;
    commit(next, selected, end, head);
}
int Timeline::linked(int id) const
{
    for (int i = 0; i < shots.size(); i++)
        if (!shots[i].manual && shots[i].lineId == id)
            return i;
    return -1;
}
void Timeline::commit(QList<Shot> next, int index, int duration, int cursor)
{
    if (next == shots)
        return;
    past.append(Change{shots, next, selected, index, end, duration, head, cursor});
    future.clear();
    shots = next;
    selected = index;
    end = duration;
    seek(cursor);
}
// Sample only. Each linked line owns a visual and a dialogue region.
// Appended variants are independent and never become the next sync target.
void Timeline::place(Shot take, bool append)
{
    if (take.length < 1 || take.lineId <= 0)
        return;
    cancel();
    int i = linked(take.lineId);
    if (i < 0 && defaults.contains(take.actor))
    {
        auto preset = defaults.value(take.actor);
        take.image = preset.image;
        take.scale = preset.scale;
    }
    auto next = shots;
    if (append)
    {
        if (take.placeholder)
            return;
        take.manual = true;
        take.start = end;
        next.append(take);
        commit(next, next.size() - 1, end + take.length, take.start);
        return;
    }
    int delta = take.length;
    if (i >= 0)
    {
        if (take.placeholder)
            return;
        auto &old = next[i];
        delta -= old.length;
        old.length = take.length;
        old.placeholder = false;
        old.sourceIn = take.sourceIn;
        old.take = take.take;
    }
    else
    {
        i = 0;
        while (i < next.size() && !next[i].manual && next[i].lineId < take.lineId)
            ++i;
        take.start = i < next.size() ? next[i].start : end;
        next.insert(i, take);
    }
    for (int j = i + 1; j < next.size(); ++j)
        next[j].start += delta;
    commit(next, i, end + delta, next[i].start);
}
void Timeline::undo(bool forward)
{
    cancel();
    auto &from = forward ? future : past;
    if (from.empty())
        return;
    auto cmd = from.takeLast();
    (forward ? past : future).append(cmd);
    selected = forward ? cmd.newIndex : cmd.oldIndex;
    shots = forward ? cmd.after : cmd.before;
    end = forward ? cmd.newEnd : cmd.oldEnd;
    seek(forward ? cmd.newHead : cmd.oldHead);
}
void Timeline::cancel()
{
    preview = -1;
    scrubbing = false;
    unsetCursor();
    update();
}
void Timeline::mousePressEvent(QMouseEvent *e)
{
    if (e->button() != Qt::LeftButton)
        return;
    int x = e->pos().x(), y = e->pos().y();
    if (x < gutter)
        return;
    if (y >= ruler + track() && y < ruler + 2 * track())
    {
        for (int i = 0; i < shots.size(); ++i)
        {
            const auto &s = shots[i];
            if (x >= xpos(s.start) && x < xpos(s.start + s.length))
            {
                selected = i;
                grabX = x;
                preview = s.start;
                setCursor(Qt::ClosedHandCursor);
                if (current() != i)
                    seek(s.start);
                else
                    refresh();
                return;
            }
        }
    }
    scrubbing = true;
    seek(frame(x));
}
void Timeline::mouseMoveEvent(QMouseEvent *e)
{
    int x = e->pos().x();
    if (scrubbing)
    {
        seek(frame(x));
        return;
    }
    if (preview < 0)
    {
        setCursor(x >= gutter && e->pos().y() < ruler ? Qt::SizeHorCursor : Qt::ArrowCursor);
        return;
    }
    auto s = shots[selected];
    const int lo = selected ? shots[selected - 1].start + shots[selected - 1].length : 0;
    const int hi = (selected + 1 < shots.size() ? shots[selected + 1].start : end) - s.length;
    int target = qBound(lo, s.start + frame(x) - frame(grabX), hi);
    if (snap && !(e->modifiers() & Qt::ShiftModifier) && qAbs(x - grabX) > 3)
    {
        const int requested = target;
        int best = 7;
        for (int edge : {lo, hi, head, head - s.length})
        {
            int distance = qAbs(xpos(requested) - xpos(edge));
            if (edge >= lo && edge <= hi && distance < best)
            {
                target = edge;
                best = distance;
            }
        }
    }
    preview = target;
    update();
}
void Timeline::mouseReleaseEvent(QMouseEvent *e)
{
    if (e->button() != Qt::LeftButton)
        return;
    if (preview >= 0)
    {
        auto shot = shots[selected];
        shot.start = preview;
        cancel();
        edit(shot);
    }
    else
        cancel();
}
void Timeline::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), QColor("#212224"));
    const int h = track(), w = width();
    const QStringList labels = {"Graphics", "Shots", "Studio", "Dialogue", "Music", "Room tone"};
    p.setPen(QColor("#97a0ab"));
    for (int i = 0; i < end; i += 15)
    {
        int x = xpos(i);
        p.drawLine(x, 30 - (i % 60 == 0 ? 7 : 1), x, 32);
        if (i % (xpos(60) - gutter < 62 ? (xpos(120) - gutter < 62 ? 240 : 120) : 60) == 0 &&
            qAbs(x + 26 - xpos(head)) > 32)
            p.drawText(x + 3, 14, tc(i).mid(3));
    }
    p.fillRect(gutter, 33, w - gutter, 2, QColor("#80bc68"));
    for (int i = 0; i < 6; i++)
    {
        int y = ruler + h * i;
        p.fillRect(0, y, gutter - 2, h - 1, QColor("#292a2c"));
        p.fillRect(0, y - 1, w, i == 3 ? 2 : 1, QColor("#111214"));
        QRect tag(26, y + (h - 19) / 2, 25, 19);
        p.fillRect(tag, i == 1 || i == 3 ? QColor("#347cc4") : QColor("#3b3e42"));
        p.setPen(Qt::white);
        p.drawText(tag, Qt::AlignCenter, (i < 3 ? "V" : "A") + QString::number(i < 3 ? 3 - i : i - 2));
        p.setPen(QColor("#c4c8ce"));
        p.drawText(QRect(56, y, 70, h), Qt::AlignVCenter, labels[i]);
        int m = y + h / 2;
        p.drawRoundedRect(9, m - 1, 8, 7, 1, 1);
        p.drawArc(10, m - 6, 6, 9, 0, 180 * 16);
    }
    auto block = [&](int row, int start, int length, QString title, QColor col, bool selected = false) {
        QRect r(xpos(start), ruler + row * h + 2, xpos(start + length) - xpos(start) - 1, h - 4);
        p.save();
        p.setClipRect(r);
        p.fillRect(r, col);
        p.setPen(QColor("#101b27"));
        if (row >= 3)
        {
            const int top = r.top() + (h >= 33 ? 15 : 2);
            const int mid = (top + r.bottom()) / 2;
            for (int x = r.left(); x <= r.right(); x++)
            {
                double env = row == 3 ? std::pow(std::abs(std::sin(x * .07)), .6) : row == 4 ? .68 : .26;
                int v = qMax(1, int((r.bottom() - mid) * env * (.22 + .78 * std::abs(std::sin(x * x * .0341)))));
                p.setPen(QColor("#194e51"));
                p.drawLine(x, mid - v, x, mid + v);
            }
            p.setPen(QColor("#0d2d31"));
        }
        else
            p.fillRect(r.left(), r.top(), r.width(), 3, col.lighter(118));
        if (row < 3 || h >= 33)
            p.drawText(r.adjusted(6, 1, -3, 0), Qt::AlignTop,
                       p.fontMetrics().elidedText(title, Qt::ElideRight, r.width() - 10));
        if (selected)
        {
            p.setPen(QPen(Qt::white, 2));
            p.drawRect(r.adjusted(1, 1, -1, -1));
        }
        p.restore();
    };
    // Graphics are pinned to their original lines, beds span the assembled portion.
    auto graphic = [&](int id, int offset, int size, QString text, QColor color) {
        const auto &anchor = shots[linked(id)];
        int inset = qMin(offset, anchor.length - 1);
        block(0, anchor.start + inset, qMin(size, anchor.length - inset), text, color);
    };
    graphic(1, 18, 110, "Opening title", "#bb8ccc");
    graphic(3, 13, 117, "Lower third", "#d596c7");
    graphic(6, 15, 140, "Topic card", "#bb8ccc");
    graphic(8, 23, 102, "Ranking", "#d596c7");
    int body = end;
    for (int i = 0; i < shots.size(); i++)
    {
        auto s = shots[i];
        if (s.manual)
            body = qMin(body, s.start);
        const auto color = s.placeholder        ? "#cfaf73"
                           : s.actor == "Crown" ? "#639de3"
                           : s.actor == "Kilo"  ? "#a09ae6"
                                                : "#5bc1d8";
        QString title = s.placeholder ? "Pending • " + s.actor : (s.manual ? "Copy • " : "") + assets[s.image];
        block(1, (i == selected && preview >= 0) ? preview : s.start, s.length, title, color, i == selected);
        if (!s.placeholder)
            block(3, s.start, s.length, s.actor + "  •  T" + QString::number(s.take), "#60bd92");
    }
    const int split = shots[linked(4)].start + shots[linked(4)].length - 1;
    block(2, 0, body, "Roundtable   /   Studio wide", "#698cbb");
    block(4, 0, split, "Opening theme.wav", "#4fb6ac");
    block(4, split, body - split, "Discussion bed.wav", "#4fb6ac");
    block(5, 0, body, "Studio ambience.wav", "#65ae92");
    int x = xpos(head);
    p.setPen(QColor("#55aeff"));
    p.drawLine(x, 0, x, ruler + 6 * h);
    p.setBrush(p.pen().color());
    p.drawPolygon(QPolygon{{x - 6, 0}, {x + 6, 0}, {x + 6, 9}, {x, 15}, {x - 6, 9}});
    if (preview >= 0)
    {
        p.setPen(Qt::white);
        p.drawLine(xpos(preview), ruler, xpos(preview), ruler + h * 3);
    }
}
