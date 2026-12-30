#include "panels/audio/ShotLookDialog.h"
#include "panels/audio/VideoFrameGrabber.h"
#include "Theme.h"
#include "widgets/ScrubbySpinBox.h"
#include <QStyleOptionSlider>

#include "panels/comfy/ShowFraming.h"
#include <QComboBox>
#include <QListWidget>
#include <QKeyEvent>
#include <QLineEdit>
#include <QSignalBlocker>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QSlider>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

namespace rt {

// The canvas uses finished-picture coordinates. Dragging right moves the
// character right, independently of monitor scaling or letterboxing.
class FramingCanvas final : public QWidget
{
public:
    QImage image;
    QString message;
    QSize source;
    ShotFraming framing;
    FramingEditor::Backdrop backdrop;
    bool graphics{};
    std::function<void(ShotFraming)> edited;
    std::function<void()> gestureStarted;
    bool isDragging() const { return dragging; }

    QRectF picture() const {
        const auto size = QSizeF(16, 9).scaled(this->size(), Qt::KeepAspectRatio);
        return QRectF((width()-size.width())/2, (height()-size.height())/2, size.width(), size.height());
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        const auto box = picture();
        p.fillRect(rect(), QColor(18,18,20));
        if (image.isNull()) {
            p.setPen(Qt::white);
            p.drawText(rect(), Qt::AlignCenter, message);
            return;
        }
        p.drawImage(box, FramingEditor::renderOutput(image, source.width(), source.height(),
                    framing, (box.size()*devicePixelRatioF()).toSize(), backdrop));
        if (graphics) {
            const QRectF guide(box.left()+box.width()*(framing.centerX >= .5 ? .54 : .06),
                               box.top()+box.height()*.12, box.width()*.40, box.height()*.76);
            p.setPen(QPen(QColor(255,255,255,180), 1, Qt::DashLine));
            p.setBrush(QColor(0,0,0,50));
            p.drawRect(guide);
            p.drawText(guide, Qt::AlignCenter, tr("Graphics area"));
        }
    }
    void mousePressEvent(QMouseEvent* e) override {
        if (image.isNull() || e->button()!=Qt::LeftButton || !picture().contains(e->position())) return;
        gestureStarted();
        dragging = true;
        origin = e->position();
        start = framing;
        setCursor(Qt::ClosedHandCursor);
    }
    void mouseMoveEvent(QMouseEvent* e) override {
        if (!dragging) return;
        const auto delta = (e->position()-origin) * (1920.0 / picture().width() / start.scale);
        auto f = start;
        f.centerX -= delta.x()/source.width();
        f.centerY -= delta.y()/source.height();
        edited(f);
    }
    void mouseReleaseEvent(QMouseEvent*) override {
        dragging = false;
        setCursor(Qt::OpenHandCursor);
    }
    void wheelEvent(QWheelEvent* e) override {
        auto f = framing;
        f.scale += e->angleDelta().y()/12000.0;
        edited(f);
        e->accept();
    }
private:
    bool dragging{};
    QPointF origin;
    ShotFraming start;
};

// Keep the horizontal position on release, even if the cursor strays
// vertically outside the groove. Clicks on the groove jump to that zoom.
class FramingSlider final : public QSlider
{
    int grabOffset{};
    QRect part(QStyle::SubControl control) const
    {
        QStyleOptionSlider opt;
        initStyleOption(&opt);
        return style()->subControlRect(QStyle::CC_Slider, &opt, control, this);
    }
    void drag(double x)
    {
        QStyleOptionSlider opt;
        initStyleOption(&opt);
        const auto groove = part(QStyle::SC_SliderGroove);
        const int span = groove.width() - part(QStyle::SC_SliderHandle).width();
        if (span > 0)
            setSliderPosition(QStyle::sliderValueFromPosition(minimum(), maximum(),
                qRound(x) - grabOffset - groove.left(), span, opt.upsideDown));
    }
public:
    FramingSlider() : QSlider(Qt::Horizontal) {}
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() != Qt::LeftButton) return QSlider::mousePressEvent(e);
        const auto handle = part(QStyle::SC_SliderHandle);
        const bool onHandle = handle.contains(e->position().toPoint());
        grabOffset = onHandle ? qRound(e->position().x()) - handle.left() : handle.width()/2;
        setSliderDown(true);
        if (!onHandle) drag(e->position().x());
        e->accept();
    }
    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (!isSliderDown()) return QSlider::mouseMoveEvent(e);
        drag(e->position().x());
        e->accept();
    }
    void mouseReleaseEvent(QMouseEvent* e) override
    {
        if (e->button() != Qt::LeftButton || !isSliderDown()) return QSlider::mouseReleaseEvent(e);
        drag(e->position().x());
        setSliderDown(false);
        e->accept();
    }
};

// The same controls serve the paired video presets and the optional line exception.
class FramingPane final : public QWidget
{
public:
    FramingPane(bool close, bool graphics, bool line)
    {
        const auto& tc = Theme::colors();
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(0,0,0,0);
        root->setSpacing(9);
        auto* header = new QHBoxLayout;
        auto* title = new QLabel(close ? tr("CLOSE-UP") : tr("WIDE"));
        title->setStyleSheet(QString("font-size:16px; font-weight:700; color:%1;").arg(Theme::hex(tc.textPrimary)));
        header->addWidget(title);
        if (graphics && !line) {
            layoutChoice = new QComboBox;
            layoutChoice->setObjectName("wideLayout");
            layoutChoice->addItems({tr("Centered"), tr("With graphics")});
            layoutChoice->setToolTip(tr("Preview either WIDE layout. Both use the same zoom and height."));
            header->addWidget(layoutChoice);
        }
        header->addStretch();
        enlarge = new QPushButton(tr("Enlarge"));
        enlarge->setAutoDefault(false);
        if (line) enlarge->hide();
        header->addWidget(enlarge);
        root->addLayout(header);
        canvas = new FramingCanvas;
        canvas->setObjectName(close ? "closeCanvas" : "wideCanvas");
        canvas->setMinimumSize(336,189);
        canvas->setCursor(Qt::OpenHandCursor);
        canvas->message = tr("Loading recording…");
        canvas->setFocusPolicy(Qt::ClickFocus);
        root->addWidget(canvas,1);

        auto* zoomRow = new QHBoxLayout;
        zoomRow->addWidget(new QLabel(tr("Zoom")));
        auto* minus = new QPushButton(QStringLiteral("−"));
        auto* plus = new QPushButton("+");
        for (auto* b : {minus, plus}) {
            b->setAutoDefault(false);
            b->setFixedWidth(32);
            b->setStyleSheet("padding:0px; font-size:16px;");
            connect(b, &QPushButton::clicked, this, [this,b,plus] {
                changeZoom(canvas->framing.scale + (b == plus ? .01 : -.01));
            });
        }
        zoom = new FramingSlider;
        zoom->setObjectName(close ? "closeSlider" : "wideSlider");
        zoom->setRange(-2000, 1000);
        zoomRow->addWidget(minus);
        zoomRow->addWidget(zoom,1);
        zoomRow->addWidget(plus);
        scale = new QDoubleSpinBox;
        scale->setObjectName(line ? "lookZoom" : close ? "closeZoom" : "wideZoom");
        scale->setDecimals(1);
        scale->setRange(1,1000);
        scale->setSuffix(" %");
        scale->setKeyboardTracking(false);
        zoomRow->addWidget(scale);
        root->addLayout(zoomRow);
        connect(scale,&QDoubleSpinBox::valueChanged,this,[this](double v){ changeZoom(v/100.); });
        connect(zoom,&QSlider::valueChanged,this,[this](int n){ changeZoom(std::pow(10.,n/1000.)); });

        auto* positions = new QHBoxLayout;
        for (bool horizontal : {true,false}) {
            auto* n = new ScrubbySpinBox;
            n->setObjectName(QString(line ? "look" : close ? "close" : "wide") + (horizontal ? "X" : "Y"));
            n->setScrubStep(1.0);
            n->setRange(-100000,100000);
            n->setDecimals(1);
            n->setKeyboardTracking(false);
            n->setPrefix(horizontal ? "X  " : "Y  ");
            n->setSuffix(" px");
            n->setToolTip(horizontal ? tr("X position. Drag left or right, or click to type.")
                                     : tr("Y position. Drag left or right, or click to type."));
            (horizontal ? x : y) = n;
            positions->addWidget(n);
            connect(n,&QDoubleSpinBox::valueChanged,this,[this,horizontal](double value) {
                auto f = canvas->framing;
                if (horizontal) f.centerX = .5 - value/(canvas->source.width()*f.scale);
                else f.centerY = .5 - value/(canvas->source.height()*f.scale);
                canvas->edited(f);
            });
        }
        positions->addStretch();
        reset = new QPushButton(line ? tr("Use video framing") : close ? tr("Reset Close-Up") : tr("Reset Wide"));
        reset->setObjectName(line ? "lookReset" : close ? "resetClose" : "resetWide");
        reset->setAutoDefault(false);
        positions->addWidget(reset);
        root->addLayout(positions);
    }

    void changeZoom(double value)
    {
        auto framing = canvas->framing;
        framing.scale = value;
        canvas->edited(framing);
    }

    void display(QSize size, const QImage& image, const ShotFraming& framing,
                 const FramingEditor::Backdrop& backdrop, bool graphics, bool hasOverride)
    {
        const QSignalBlocker a(scale), b(zoom), c(x), d(y);
        canvas->image = image;
        canvas->source = size;
        canvas->framing = framing;
        canvas->backdrop = backdrop;
        canvas->graphics = graphics;
        canvas->update();
        setEnabled(!image.isNull());
        if (image.isNull()) return;
        scale->setValue(framing.scale*100.);
        zoom->setValue(qRound(1000*std::log10(framing.scale)));
        x->setValue((.5-framing.centerX)*size.width()*framing.scale);
        y->setValue((.5-framing.centerY)*size.height()*framing.scale);
        reset->setEnabled(hasOverride);
    }

    FramingCanvas* canvas{};
    QComboBox* layoutChoice{};
    QPushButton *enlarge{}, *reset{};
    QSlider* zoom{};
    QDoubleSpinBox *scale{};
    ScrubbySpinBox *x{}, *y{};
};

ShotLookDialog::ShotLookDialog(std::vector<Video> videos, int initial, std::optional<Line> line,
                               const ShowPipelineState& state, const QImage& background,
                               VideoFrameGrabber* frames, QWidget* parent)
    : QDialog(parent), m_videos(std::move(videos)), m_line(std::move(line)), m_state(state),
      m_background(background), m_frames(frames)
{
    setWindowTitle(m_line ? tr("Frame this line only") : tr("Video framing"));
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(20,18,20,16);
    root->setSpacing(14);
    auto* heading = new QHBoxLayout;
    auto* label = new QLabel(m_line ? m_line->title : tr("Editing selected video"));
    label->setStyleSheet("font-size:15px; font-weight:600;");
    heading->addWidget(label);
    if (m_videos.size() > 1) {
        auto* picker = m_picker = new QComboBox;
        picker->setObjectName("framingRecording");
        picker->setMinimumContentsLength(20);
        picker->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        for (const auto& v : m_videos) {
            picker->addItem(v.name);
            picker->setItemData(picker->count()-1, QString::fromStdString(v.path), Qt::ToolTipRole);
        }
        picker->setCurrentIndex(initial);
        heading->addWidget(picker,1);
        connect(picker, &QComboBox::currentIndexChanged, this, [this](int i){ selectRecording(i); });
        m_copy = new QPushButton(tr("Copy framing to other videos…"));
        m_copy->setAutoDefault(false);
        m_copy->setObjectName("copyVideoFraming");
        heading->addWidget(m_copy);
        connect(m_copy, &QPushButton::clicked, this, [this]{ copyToVideos(); });
    } else {
        auto* fileName = new QLabel(m_videos.front().name);
        fileName->setObjectName("framingFileName");
        fileName->setStyleSheet(QString("font-size:15px; font-weight:600; color:%1;").arg(Theme::hex(Theme::colors().accentHover)));
        fileName->setTextFormat(Qt::PlainText);
        fileName->setToolTip(QString::fromStdString(m_videos.front().path));
        fileName->setWordWrap(true);
        fileName->setTextInteractionFlags(Qt::TextSelectableByMouse);
        heading->addWidget(fileName,1);
    }
    root->addLayout(heading);
    m_status = new QLabel;
    m_status->setTextFormat(Qt::PlainText);
    m_status->setWordWrap(true);
    root->addWidget(m_status);
    auto* panes = new QHBoxLayout;
    panes->setSpacing(20);
    m_first = new FramingPane(m_line && m_line->type == DirectShotType::CloseUp,
                              !state.timelineTemplate.empty(), m_line.has_value());
    if (!m_line) m_close = new FramingPane(true,false,false);
    for (auto* pane : {m_first,m_close}) {
        if (!pane) continue;
        panes->addWidget(pane,1);
        pane->canvas->gestureStarted = [this]{ m_gestureRecorded = false; };
        connect(pane->zoom, &QSlider::sliderPressed, this, pane->canvas->gestureStarted);
        pane->canvas->edited = [this,pane](const ShotFraming& f){ edit(pane,f); };
        connect(pane->reset,&QPushButton::clicked,this,[this,pane]{ reset(pane); });
        if (pane->layoutChoice)
            connect(pane->layoutChoice,&QComboBox::currentIndexChanged,this,[this]{ refresh(); });
        if (m_close) {
            auto* other = pane == m_first ? m_close : m_first;
            connect(pane->enlarge,&QPushButton::clicked,this,[pane,other] {
                const bool expand = !other->isHidden();
                other->setVisible(!expand);
                pane->enlarge->setText(expand ? tr("Show both") : tr("Enlarge"));
            });
        }
    }
    root->addLayout(panes,1);
    auto* seek = new QHBoxLayout;
    seek->addWidget(new QLabel(tr("Preview frame")));
    m_scrub = new QSlider(Qt::Horizontal);
    m_scrub->setObjectName("previewTime");
    m_scrub->setRange(0,100000);
    seek->addWidget(m_scrub,1);
    m_time = new QLabel;
    seek->addWidget(m_time);
    root->addLayout(seek);
    connect(m_scrub,&QSlider::valueChanged,this,[this](int v){
        showFrameAt(m_start+(m_end-m_start)*v/m_scrub->maximum());
    });
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    m_done = buttons->addButton(m_line ? tr("Apply to this line") : tr("Done"), QDialogButtonBox::AcceptRole);
    m_done->setObjectName("applyFraming");
    m_done->setProperty("buttonRole","primary");
    m_done->setDefault(true);
    connect(buttons,&QDialogButtonBox::accepted,this,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,this,&QDialog::reject);
    auto* footer = new QHBoxLayout;
    m_undoButton = new QPushButton(tr("Undo"));
    m_redoButton = new QPushButton(tr("Redo"));
    m_undoButton->setObjectName("framingUndo");
    m_redoButton->setObjectName("framingRedo");
    m_undoButton->setToolTip(tr("Undo framing change (Ctrl+Z)"));
    m_redoButton->setToolTip(tr("Redo framing change (Ctrl+Y or Ctrl+Shift+Z)"));
    for (auto* b : {m_undoButton, m_redoButton}) {
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, [this,b]{ moveHistory(b == m_redoButton); });
        footer->addWidget(b);
    }
    updateHistoryButtons();
    footer->addStretch();
    footer->addWidget(buttons);
    root->addLayout(footer);
    // Handle shortcuts on spin boxes and their internal editors as well as
    // on the canvas. The separate copy dialog keeps its own keyboard handling.
    installEventFilter(this);
    for (auto* child : findChildren<QWidget*>())
        if (child->window() == this) child->installEventFilter(this);
    if (m_background.isNull() && VideoFrameGrabber::isVideoFile(state.background))
        m_frames->requestStill(this,state.background,0.,{1920,1080},[this](const QImage& bg) {
            m_background = bg;
            refresh();
        });
    selectRecording(initial);
    const QSize room = screen()->availableGeometry().size() - QSize(64,80);
    resize(std::min(m_line ? 980 : 1320,room.width()),std::min(m_line ? 850 : 720,room.height()));
}

void ShotLookDialog::selectRecording(int index)
{
    m_index = index;
    if (!m_line) {
        setWindowTitle(tr("Video framing · %1").arg(m_videos[index].name));
        if (m_picker) m_picker->setToolTip(QString::fromStdString(selectedFile()));
        if (recordingSelected) recordingSelected(selectedFile());
    }
    m_size = QSize{};
    m_image = QImage{};
    m_time->clear();
    m_start = m_line ? m_line->start : 0.;
    m_end = m_line ? std::max(m_start,m_line->end-.001) : 0.;
    for (auto* pane : {m_first,m_close})
        if (pane) pane->canvas->message = tr("Loading recording…");
    m_status->setText(m_line ? m_line->dialogue :
        tr("Drag to move. Scroll to zoom. Each preview sets the framing for this video only."));
    refresh();
    showFrameAt(m_line ? m_start + .35*(m_end-m_start) : 0.);
}

void ShotLookDialog::showFrameAt(double seconds)
{
    const int request = ++m_request;
    m_frames->requestLive(this,selectedFile(),seconds,{1080,1920},[this,request,seconds](const QImage& image) {
        if (request != m_request) return;
        m_size = m_frames->knownSize(selectedFile());
        if (image.isNull() || m_size.isEmpty()) {
            for (auto* pane : {m_first,m_close})
                if (pane) pane->canvas->message = tr("Cannot read this frame. Check the recording or re-link it.");
            m_image = QImage{};
        } else {
            m_image = image;
            if (!m_line) {
                const double fps = m_frames->knownFps(selectedFile());
                m_end = std::max(0.,m_frames->knownDuration(selectedFile())-1./(fps > 0 ? fps : 30.));
            }
        }
        const QSignalBlocker block(m_scrub);
        m_scrub->setValue(m_end > m_start ? qRound((seconds-m_start)*m_scrub->maximum()/(m_end-m_start)) : 0);
        m_time->setText(QString::number(seconds,'f',2)+" s");
        refresh();
    },VideoFrameGrabber::Framing);
}

void ShotLookDialog::refresh()
{
    auto& direct = m_state.direct;
    const auto updatePane = [&](FramingPane* pane, DirectShotType type) {
        const bool close = type == DirectShotType::CloseUp;
        const bool graphics = type == DirectShotType::WideSide;
        const int w = m_size.width(), h = m_size.height();
        const auto f = direct.framingFor(m_line ? m_line->key : std::string{},selectedFile(),type,w,h);
        const auto background = showframing::backdropFor(m_state,close,selectedFile(),m_size,m_background);
        const bool custom = m_line ? direct.shots.contains(m_line->key) :
            direct.recordingHasOwn(selectedFile(),close ? type : DirectShotType::WideSide);
        pane->display(m_size,m_image,f,background,graphics,custom);
    };
    const bool side = m_first->layoutChoice && m_first->layoutChoice->currentIndex() == 1;
    updatePane(m_first,m_line ? m_line->type : side ? DirectShotType::WideSide : DirectShotType::Wide);
    if (m_close) updatePane(m_close,DirectShotType::CloseUp);
    if (m_copy) m_copy->setEnabled(!m_image.isNull());
    m_scrub->setEnabled(m_end > m_start);
    m_done->setEnabled(!m_line || !m_image.isNull());
}

void ShotLookDialog::edit(FramingPane* pane, const ShotFraming& value)
{
    if (m_image.isNull() || m_size.isEmpty()) return;
    auto& direct = m_state.direct;
    auto f = value;
    f.scale = std::clamp(f.scale,.01,10.);
    if (f == pane->canvas->framing) return;
    const bool gesture = pane->canvas->isDragging() || pane->zoom->isSliderDown() ||
                         pane->x->isScrubbing() || pane->y->isScrubbing();
    if (!gesture || !m_gestureRecorded) remember(pane);
    m_gestureRecorded = gesture;
    const int w = m_size.width(), h = m_size.height();
    if (m_line) {
        direct.shots[m_line->key] = f;
        direct.shotHeights[m_line->key] = h;
    } else {
        const auto type = pane == m_close ? DirectShotType::CloseUp :
            pane->canvas->graphics ? DirectShotType::WideSide : DirectShotType::Wide;
        const auto prior = direct.recordingFraming(selectedFile(),w,h);
        direct.setRecordingFraming(selectedFile(),type,f,w,h,LookScope::ThisRecording);
        if (type == DirectShotType::Wide && pane->layoutChoice) {
            // Centered and graphics layouts share zoom and height, but moving
            // the centered character should not move the other layout sideways.
            const auto oldX = (.5-prior.wide.centerX)*w*prior.wide.scale + prior.sideOffsetX;
            direct.recordings[selectedFile()].sideOffsetX = oldX - (.5-f.centerX)*w*f.scale;
        }
    }
    refresh();
}

void ShotLookDialog::reset(FramingPane* pane)
{
    remember(pane);
    auto& direct = m_state.direct;
    if (m_line) {
        direct.shots.erase(m_line->key);
        direct.shotHeights.erase(m_line->key);
    } else {
        direct.clearRecordingFraming(selectedFile(),pane == m_close ? DirectShotType::CloseUp : DirectShotType::WideSide);
    }
    refresh();
}

void ShotLookDialog::copyToVideos()
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Copy framing"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* prompt = new QLabel(tr("Replace WIDE and CLOSE-UP on the selected videos with the framing from %1?").arg(m_videos[m_index].name));
    prompt->setTextFormat(Qt::PlainText);
    prompt->setWordWrap(true);
    layout->addWidget(prompt);
    auto* list = new QListWidget;
    list->setObjectName("copyDestinations");
    for (const auto& video : m_videos) {
        if (video.path == selectedFile()) continue;
        auto* item = new QListWidgetItem(video.name,list);
        item->setToolTip(QString::fromStdString(video.path));
        item->setData(Qt::UserRole,QString::fromStdString(video.path));
        item->setCheckState(Qt::Unchecked);
    }
    layout->addWidget(list);
    layout->addWidget(new QLabel(tr("Individual line adjustments stay in place.")));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    auto* copy = buttons->addButton(tr("Copy framing"), QDialogButtonBox::AcceptRole);
    copy->setObjectName("copySelected");
    copy->setEnabled(false);
    connect(list,&QListWidget::itemChanged,&dialog,[list,copy]{
        int count = 0;
        for (int i=0; i<list->count(); ++i)
            if (list->item(i)->checkState() == Qt::Checked) ++count;
        copy->setEnabled(count > 0);
        copy->setText(count == 1 ? tr("Copy to 1 video") : tr("Copy to %1 videos").arg(count));
    });
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    layout->addWidget(buttons);
    dialog.resize(480,340);
    if (dialog.exec() != QDialog::Accepted) return;
    if (m_image.isNull() || m_size.isEmpty()) return;
    auto& direct = m_state.direct;
    const auto src = direct.recordingFraming(selectedFile(),m_size.width(),m_size.height());
    const RecordingLooks replacement{src.wide,src.closeUp,src.sideOffsetX,m_size.height()};
    bool changed = false;
    for (int i=0; i<list->count(); ++i) {
        auto* item = list->item(i);
        if (item->checkState() != Qt::Checked) continue;
        const auto path = item->data(Qt::UserRole).toString().toStdString();
        const auto found = direct.recordings.find(path);
        if (found != direct.recordings.end() && found->second == replacement) continue;
        if (!changed) remember(nullptr);
        changed = true;
        direct.recordings[path] = replacement;
    }
    if (!changed) return;
    m_status->setText(tr("Framing copied. Choose a recording to preview it, or press Done to save."));
}

bool ShotLookDialog::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::MouseButtonPress &&
        (qobject_cast<ScrubbySpinBox*>(watched) || qobject_cast<ScrubbySpinBox*>(watched->parent())))
        m_gestureRecorded = false;
    if (event->type() != QEvent::ShortcutOverride && event->type() != QEvent::KeyPress)
        return QDialog::eventFilter(watched,event);

    const auto* key = static_cast<QKeyEvent*>(event);
    auto* number = qobject_cast<QDoubleSpinBox*>(watched);
    if (!number && qobject_cast<QLineEdit*>(watched))
        number = qobject_cast<QDoubleSpinBox*>(watched->parent());
    if (number && (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)) {
        // Commit the field without activating the dialog's default button.
        event->accept();
        if (event->type() == QEvent::KeyPress) {
            number->interpretText();
            number->selectAll();
        }
        return true;
    }
    const bool undo = key->key() == Qt::Key_Z && key->modifiers() == Qt::ControlModifier;
    const bool redo = (key->key() == Qt::Key_Y && key->modifiers() == Qt::ControlModifier) ||
                      (key->key() == Qt::Key_Z && key->modifiers() == (Qt::ControlModifier | Qt::ShiftModifier));
    if (!undo && !redo) return QDialog::eventFilter(watched,event);

    // A partially typed number belongs to the text editor until committed.
    auto* editor = qobject_cast<QLineEdit*>(watched);
    if (auto* spin = qobject_cast<QDoubleSpinBox*>(watched))
        editor = spin->findChild<QLineEdit*>();
    if (editor && editor->isModified() && (undo ? editor->isUndoAvailable() : editor->isRedoAvailable()))
        return false;

    event->accept();
    if (event->type() == QEvent::KeyPress) moveHistory(redo);
    return true;
}

void ShotLookDialog::updateHistoryButtons()
{
    m_undoButton->setEnabled(!m_undo.empty());
    m_redoButton->setEnabled(!m_redo.empty());
}

void ShotLookDialog::remember(FramingPane* pane)
{
    const auto& direct = m_state.direct;
    if (!m_line && pane)
        m_status->setText(tr("Drag to move. Scroll to zoom. Each preview sets the framing for this video only."));
    if (m_undo.size() >= 100) m_undo.pop_front();
    auto& step = m_undo.emplace_back();
    step.index = m_index;
    step.copy = !pane;
    step.close = pane && pane == m_close;
    step.side = m_first->canvas->graphics;
    if (m_line) {
        const auto& key = m_line->key;
        if (direct.shots.contains(key)) step.line = direct.shots.at(key);
        if (direct.shotHeights.contains(key)) step.height = direct.shotHeights.at(key);
    } else {
        step.recordings = direct.recordings;
    }
    m_redo.clear();
    updateHistoryButtons();
}

void ShotLookDialog::moveHistory(bool redo)
{
    auto& from = redo ? m_redo : m_undo;
    auto& to = redo ? m_undo : m_redo;
    if (from.empty()) return;

    auto& step = to.emplace_back(std::move(from.back()));
    from.pop_back();
    auto& direct = m_state.direct;
    if (m_line) {
        const auto& key = m_line->key;
        auto current = direct.shots.extract(key);
        auto height = direct.shotHeights.extract(key);
        if (step.line) direct.shots[key] = *step.line;
        if (step.height) direct.shotHeights[key] = step.height;
        step.line = current.empty() ? std::nullopt : std::optional(current.mapped());
        step.height = height.empty() ? 0 : height.mapped();
    } else {
        direct.recordings.swap(step.recordings);
        // Show the recording and layout that actually changed, even when the
        // user has switched previews since making that adjustment.
        if (!step.copy) {
            if (m_picker) m_picker->setCurrentIndex(step.index);
            if (m_first->layoutChoice && !step.close)
                m_first->layoutChoice->setCurrentIndex(step.side ? 1 : 0);
            if ((step.close ? m_close : m_first)->isHidden()) {
                m_first->show();
                m_close->show();
                m_close->enlarge->setText(tr("Enlarge"));
                m_first->enlarge->setText(tr("Enlarge"));
            }
        }
        m_status->setText(step.copy ? (redo ? tr("Framing copy restored.") : tr("Framing copy undone."))
                                    : tr("Drag to move. Scroll to zoom. Each preview sets the framing for this video only."));
    }
    m_gestureRecorded = false;
    updateHistoryButtons();
    refresh();
}

} // namespace rt
