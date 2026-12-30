// Script Sync owns the picture source and finished framing for each line.
#include <QActionGroup>
#include <QMenu>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QListWidget>
#include <QMessageBox>
#include <QFrame>
#include "panels/audio/AudioSync.h"
#include "panels/audio/ShotLookDialog.h"
#include "panels/audio/VideoFrameGrabber.h"
#include "panels/comfy/FramingEditor.h"
#include "panels/comfy/ShowFraming.h"

#include "Theme.h"
#include "command/CommandStack.h"
#include "command/LambdaCommand.h"
#include "widgets/VideoFrameView.h"

#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QImageReader>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <unordered_set>
#include <utility>

namespace rt {

namespace {

/// Decoded size for a take that is cropped into a small 16:9 picture.
constexpr QSize kTakeFrameSize{540, 960};
QString showFileName(const std::string& path)
{
    return QFileInfo(QString::fromStdString(path)).fileName();
}

} // namespace

// What the page shows of the show's settings, read once per refresh.
struct AudioSync::ShowView
{
    std::vector<ShowShot>        shots;
    std::vector<DirectShotType>  types;      ///< index-aligned with shots
    std::vector<std::string>     files;      ///< index-aligned with shots: the video a line is cut from
    std::vector<std::string>     videos;     ///< every video of the script
    std::unordered_map<int, int> rowOfLine;
    ShowPipelineState            state;      ///< with the local defaults filled in
    bool                         active{false};
    QString name(const std::string& path) const {
        const auto file = showFileName(path);
        for (const auto& other : videos)
            if (other != path && showFileName(other).compare(file, Qt::CaseInsensitive) == 0)
                return QString::fromStdString(path);
        return file;
    }
    /// The shot goes onto the timeline as framed here.
    [[nodiscard]] bool framed(size_t row) const
    {
        return active && row < shots.size() && !shots[row].shot.empty() && state.direct.uses(shots[row].key);
    }
    [[nodiscard]] bool ownFraming(size_t row) const
    {
        return framed(row) && state.direct.shots.contains(shots[row].key);
    }
};

std::shared_ptr<AudioSync::ShowView> AudioSync::readShowView() const
{
    auto view = std::make_shared<ShowView>();
    if (session().script && !isShotScript()) return view;
    view->shots = showShots();
    view->state = session().pipeline;
    if (auto filled = showframing::withLocalDefaults(view->state)) view->state = std::move(*filled);
    const auto centered = showframing::centeredWides(view->shots);
    for (size_t i = 0; i < view->shots.size(); ++i) {
        view->rowOfLine[view->shots[i].lineNumber] = static_cast<int>(i);
        view->types.push_back(view->shots[i].shot == "CLOSE-UP" ? DirectShotType::CloseUp :
            view->state.timelineTemplate.empty() || centered.contains(static_cast<int>(i))
                ? DirectShotType::Wide : DirectShotType::WideSide);
    }
    const auto addVideo = [&](const std::string& path) {
        if (VideoFrameGrabber::isVideoFile(path) && std::find(view->videos.begin(), view->videos.end(), path) == view->videos.end())
            view->videos.push_back(path);
    };
    for (const auto& path : session().audioPaths) addVideo(path);
    view->files.resize(view->shots.size());
    for (size_t i = 0; i < view->shots.size(); ++i)
        if (view->shots[i].hasTake) view->files[i] = view->shots[i].take.sourceFile;
    for (const auto& clip : session().clips) addVideo(clip.sourceFile);
    view->active = !view->videos.empty() || usesShowAssembly();
    return view;
}

void AudioSync::refreshShow()
{
    if (m_destroying.load(std::memory_order_acquire)) return;
    const auto before = m_showView;
    m_showView = readShowView();
    const auto now = m_showView;
    loadShowBackground();
    updateLooksBar();
    if (!before) return;

    // The cards stay: a rebuild would throw away the picture a card shows.
    std::unordered_set<int> changed, reframed;
    if (before->shots.size() == now->shots.size()) {
        for (size_t i = 0; i < now->shots.size(); ++i) {
            const auto &was = before->shots[i], &is = now->shots[i];
            if (before->framed(i) != now->framed(i) || before->ownFraming(i) != now->ownFraming(i) ||
                before->types[i] != now->types[i] || before->files[i] != now->files[i])
                reframed.insert(is.lineNumber);
            else if (was.hasTake != is.hasTake || (is.hasTake && was.take.id != is.take.id))
                changed.insert(is.lineNumber);
        }
    }
    if (!reframed.empty() && m_leftScriptList) {
        for (int r=0; r<m_leftScriptList->count(); ++r) {
            auto* item = m_leftScriptList->item(r);
            if (auto* card = m_leftScriptList->itemWidget(item))
                if (auto* marker = card->findChild<QLabel*>("individualFraming"))
                    marker->setVisible(hasOwnFraming(item->data(Qt::UserRole).toInt()));
        }
    }
    for (const auto& [index, view] : m_takePreviewLabels) {
        if (!view || index >= session().clips.size()) continue;
        const int line = session().clips[index].scriptLineNumber;
        if (reframed.contains(line)) requestTakePoster(view, index);
        if (reframed.contains(line) || changed.contains(line)) updatePictureControls(view, index);
    }
    const auto& a = before->state;
    const auto& b = now->state;
    if (now->active && (!(a.direct == b.direct) || a.closeUpBackgroundZoom != b.closeUpBackgroundZoom
                        || a.closeUpBackgroundOffsetX != b.closeUpBackgroundOffsetX
                        || a.closeUpBackgroundOffsetY != b.closeUpBackgroundOffsetY
                        || before->types != now->types))
        refreshTakePosters();
}

void AudioSync::scheduleShowRefresh()
{
    if (std::exchange(m_showRefreshScheduled, true)) return;
    QTimer::singleShot(0, this, [this] {
        m_showRefreshScheduled = false;
        refreshShow();
    });
}

void AudioSync::loadShowBackground()
{
    const std::string path = m_showView->active ? m_showView->state.background : std::string{};
    if (path == m_showBackgroundPath) return;
    m_showBackgroundPath = path;
    m_showBackground = {};
    if (!path.empty() && VideoFrameGrabber::isVideoFile(path)) {
        frameGrabber()->requestStill(this, path, 0.0, QSize(1920, 1080), [this, path](const QImage& image) {
            if (path != m_showBackgroundPath) return;
            m_showBackground = image;
            updateLooksBar();
            refreshTakePosters();
        });
        return;
    }
    if (!path.empty()) {
        QImageReader reader(QString::fromStdString(path));
        reader.setAutoTransform(true);
        m_showBackground = reader.read();
        if (m_showBackground.width() > 1920)
            m_showBackground = m_showBackground.scaled(1920, 1080, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    }
    refreshTakePosters();
}

QSize AudioSync::recordingSize(const std::string& path)
{
    return frameGrabber()->knownSize(path);
}

bool AudioSync::hasOwnFraming(int line) const
{
    if (!m_showView) return false;
    const auto it = m_showView->rowOfLine.find(line);
    return it != m_showView->rowOfLine.end() && m_showView->ownFraming(it->second);
}

// ─── Card pictures ──────────────────────────────────────────────────────────

int AudioSync::framedShotOf(size_t clipIdx) const
{
    if (!m_showView || clipIdx >= session().clips.size()) return -1;
    const auto it = m_showView->rowOfLine.find(session().clips[clipIdx].scriptLineNumber);
    return it != m_showView->rowOfLine.end() && m_showView->framed(static_cast<size_t>(it->second)) ? it->second : -1;
}

QSize AudioSync::takeFrameSize(const VideoFrameView& view, size_t clipIdx) const
{
    return framedShotOf(clipIdx) >= 0 ? kTakeFrameSize : view.requestSize();
}

QImage AudioSync::framedTake(size_t clipIdx, const QImage& image, QSize size)
{
    const int row = framedShotOf(clipIdx);
    if (row < 0 || image.isNull()) return image;
    const ShowView& view = *m_showView;
    const auto& shot = view.shots[static_cast<size_t>(row)];
    const auto type = view.types[static_cast<size_t>(row)];
    const std::string& file = session().clips[clipIdx].sourceFile;
    const QSize src = recordingSize(file);
    if (src.isEmpty()) return image;
    return FramingEditor::renderOutput(
        image, src.width(), src.height(),
        view.state.direct.framingFor(shot.key, file, type, src.width(), src.height()), size,
        showframing::backdropFor(view.state, type == DirectShotType::CloseUp, file, src, m_showBackground));
}

void AudioSync::requestTakePoster(VideoFrameView* view, size_t clipIdx)
{
    if (!view || clipIdx >= session().clips.size()) return;
    const SyncClip& clip = session().clips[clipIdx];
    frameGrabber()->requestStill(
        view, clip.sourceFile, clip.start + 0.35 * std::max(0.0, clip.end - clip.start),
        takeFrameSize(*view, clipIdx),
        [this, clipIdx, guard = QPointer<VideoFrameView>(view)](const QImage& image) {
            if (guard) guard->setPoster(framedTake(clipIdx, image, guard->requestSize()));
        });
}

void AudioSync::refreshTakePosters()
{
    for (const auto& [clipIdx, view] : m_takePreviewLabels)
        if (view) requestTakePoster(view, clipIdx);
}

// ─── Editing ────────────────────────────────────────────────────────────────

void AudioSync::editShow(const std::string& description, std::function<void(ShowPipelineState&)> apply,
                         std::function<void(ShowPipelineState&)> undo)
{
    auto change = [guard = QPointer<AudioSync>(this), owner = std::weak_ptr(m_sessions), key = m_sessions->activeKey,
                   identity = session().identity](const std::function<void(ShowPipelineState&)>& fn) {
        const auto store = owner.lock();
        if (!guard || !store || store != guard->m_sessions || guard->m_destroying.load(std::memory_order_acquire)) return;
        // An import made before loading a script moves from scratch to its
        // first script with its identity and path tokens intact.
        auto it = store->sessions.find(key);
        if (key.empty() && store->scratch.identity != identity)
            it = std::find_if(store->sessions.begin(), store->sessions.end(),
                              [identity](const auto& entry) { return entry.second.identity == identity; });
        if (it != store->sessions.end() && it->second.identity == identity)
            fn(store->writablePipeline(it->first));
        else if (key.empty() && store->scratch.identity == identity)
            fn(store->writablePipeline(key));
        else return;
        if (guard->session().identity == identity) guard->refreshShow();
    };
    change(apply);
    if (m_commandStack)
        m_commandStack->pushWithoutExecute(std::make_unique<AudioSessionCommand>(
            description, [change, apply]() { change(apply); }, [change, undo]() { change(undo); }));
}

void AudioSync::chooseShowFile(bool background, bool clear, bool settings)
{
    if (!m_showView) return;
    const auto identity = session().identity;
    const QString current = QString::fromStdString(background ? m_showView->state.background
                                                              : m_showView->state.timelineTemplate);
    const QString path = settings ? current : clear ? QString{} : QFileDialog::getOpenFileName(
        this, background ? QStringLiteral("Background") : QStringLiteral("Timeline layout"), current,
        background ? QStringLiteral("Video or image (*.mp4 *.mov *.mkv *.webm *.png *.jpg *.jpeg);;All files (*)")
                   : QStringLiteral("Timeline template (*.json);;All files (*)"));
    if (session().identity != identity || (!settings && !clear && (path.isEmpty() || QFileInfo(path) == QFileInfo(current)))) return;

    const auto before = session().pipeline;
    ShowPipelineState after = m_showView->state;
    if (settings) {
        QDialog dialog(this);
        dialog.setWindowTitle(background ? tr("Close-up background") : tr("Segment gap"));
        auto* form = new QFormLayout(&dialog);
        const auto number = [&](const QString& name, double val, double low, double high, const QString& unit) {
            auto* box = new QDoubleSpinBox;
            box->setRange(low, high);
            box->setSuffix(unit);
            box->setValue(val);
            form->addRow(name, box);
            return box;
        };
        auto* zoom = background ? number(tr("Zoom"), after.closeUpBackgroundZoom * 100, 0, 800, "%") : nullptr;
        if (zoom) zoom->setSpecialValueText(tr("Auto"));
        auto* x = background ? number(tr("Position X"), after.closeUpBackgroundOffsetX+960, -10000, 10000, " px") : nullptr;
        auto* y = background ? number(tr("Position Y"), after.closeUpBackgroundOffsetY+540, -10000, 10000, " px") : nullptr;
        auto* gap = background ? nullptr : number(tr("Between segments"), after.segmentGapSec, 0, 60, tr(" s"));
        if (background) {
            x->setObjectName("backgroundPositionX");
            y->setObjectName("backgroundPositionY");
        }
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        form->addRow(buttons);
        if (dialog.exec() != QDialog::Accepted || session().identity != identity) return;
        if (background) {
            after.closeUpBackgroundZoom = zoom->value()/100.;
            after.closeUpBackgroundOffsetX = x->value()-960.;
            after.closeUpBackgroundOffsetY = y->value()-540.;
        } else {
            after.segmentGapSec = gap->value();
        }
    } else if (background) {
        after.background = path.toStdString();
        after.noBackground = clear;
    } else {
        after.timelineTemplate = path.toStdString();
        after.noTemplate = clear;
    }

    // Only patch the fields owned by this command, leaving other show settings alone.
    if (background) {
        const auto patch = [](const ShowPipelineState& saved) {
            return [file=saved.background,none=saved.noBackground,zoom=saved.closeUpBackgroundZoom,
                    x=saved.closeUpBackgroundOffsetX,y=saved.closeUpBackgroundOffsetY,
                    revision=saved.backgroundFramingRevision](ShowPipelineState& state) {
                state.background = file;
                state.noBackground = none;
                state.closeUpBackgroundZoom = zoom;
                state.closeUpBackgroundOffsetX = x;
                state.closeUpBackgroundOffsetY = y;
                state.backgroundFramingRevision = revision;
            };
        };
        editShow("Change background",patch(after),patch(before));
    } else if (settings) {
        editShow("Change segment gap",
                 [gap=after.segmentGapSec](ShowPipelineState& state){ state.segmentGapSec = gap; },
                 [gap=before.segmentGapSec](ShowPipelineState& state){ state.segmentGapSec = gap; });
    } else {
        const auto patch = [](const ShowPipelineState& saved) {
            return [file=saved.timelineTemplate,none=saved.noTemplate](ShowPipelineState& state) {
                state.timelineTemplate = file;
                state.noTemplate = none;
            };
        };
        editShow("Change timeline layout",patch(after),patch(before));
    }
}

bool AudioSync::usesShowAssembly() const
{
    if (!isShotScript()) return false;
    if (std::any_of(session().clips.begin(),session().clips.end(),[](const auto& clip) {
        return clip.matchState == 2 && clip.scriptLineNumber > 0 && VideoFrameGrabber::isVideoFile(clip.sourceFile);
    })) return true;
    const auto& state = session().pipeline;
    if (state.shots.empty()) return false;
    for (const auto& shot : showShots()) {
        if (!shot.hasTake || state.direct.uses(shot.key)) continue;
        const auto it = state.shots.find(shot.key);
        if (it != state.shots.end() && it->second.activeRender()) return true;
    }
    return false;
}

QWidget* AudioSync::createLooksBar()
{
    m_looksBar = new QWidget;
    m_looksBar->setObjectName("episodeSettings");
    const auto& colors = Theme::colors();
    m_looksBar->setStyleSheet(QString(
        "QWidget#episodeSettings {background:%1;} QWidget#episodeSettings QLabel {color:%2;}"
        "QWidget#episodeSettings QPushButton {padding:4px 23px 4px 8px; background:%3; color:%4; border:1px solid %5; border-radius:4px;}"
        "QWidget#episodeSettings QPushButton:hover {border-color:%6;}")
        .arg(Theme::hex(colors.surface2),Theme::hex(colors.textSecondary),Theme::hex(colors.surface3),
             Theme::hex(colors.textPrimary),Theme::hex(colors.controlBorder),Theme::hex(colors.accent)));
    auto* row = new QHBoxLayout(m_looksBar);
    row->setContentsMargins(12,6,12,6);
    m_videoFraming = new QPushButton(tr("Video framing…"));
    m_videoFraming->setObjectName("videoFraming");
    m_videoFraming->setCursor(Qt::PointingHandCursor);
    m_videoFraming->hide();
    m_videoFraming->setStyleSheet(QString(
        "QPushButton#videoFraming {background:%1; color:%2; padding:6px 10px; font-weight:600; border:none; border-radius:4px;}"
        "QPushButton#videoFraming:hover {background:%3;}"
        "QPushButton#videoFraming:disabled {background:%4; color:%5;}")
        .arg(Theme::hex(colors.primaryBtnBg),Theme::hex(colors.textBright),Theme::hex(colors.primaryBtnHover),
             Theme::hex(colors.surface3),Theme::hex(colors.textSecondary)));
    connect(m_audioFileList,&QListWidget::itemSelectionChanged,this,&AudioSync::updateFramingTarget);
    connect(m_videoFraming,&QPushButton::clicked,this,[this] {
        if (auto file = framingTarget(); !file.empty()) editVideoFraming(file);
    });
    row->addWidget(m_videoFraming);
    for (bool background : {true,false}) {
        row->addWidget(new QLabel(background ? tr("Background") : tr("Timeline layout")));
        auto* b = new QPushButton;
        b->setObjectName(background ? "showBackground" : "timelineLayout");
        (background ? m_looksBackground : m_looksTemplate) = b;
        auto* menu = new QMenu(b);
        menu->addAction(tr("Choose file…"), this, [this,background] { chooseShowFile(background); });
        menu->addAction(tr("None"), this, [this,background] { chooseShowFile(background,true); });
        menu->addSeparator();
        auto* settings = menu->addAction(background ? tr("Close-up background…") : tr("Segment gap…"),
                                         this, [this, background] { chooseShowFile(background, false, true); });
        connect(menu, &QMenu::aboutToShow, this, [this, background, settings] {
            settings->setEnabled(m_showView && (background ? !m_showView->state.background.empty()
                                                           : m_showView->state.timelineTemplate.empty()));
        });
        b->setMenu(menu);
        row->addWidget(b);
        row->addSpacing(14);
    }
    row->addStretch();
    m_looksBar->hide();
    return m_looksBar;
}

std::string AudioSync::framingTarget() const
{
    if (!m_showView || m_showView->videos.empty()) return {};
    const auto& videos = m_showView->videos;
    // A saved take can exist without a corresponding import list.
    if (!m_audioFileList->count()) return videos.front();
    const auto selected = m_audioFileList->selectedItems();
    if (selected.size() != 1) return {};
    const auto path = selected.front()->data(Qt::UserRole).toString().toStdString();
    return std::find(videos.begin(),videos.end(),path) != videos.end() ? path : std::string{};
}

void AudioSync::updateFramingTarget()
{
    if (m_destroying.load(std::memory_order_acquire) || !m_videoFraming) return;
    const auto file = framingTarget();
    m_videoFraming->setEnabled(!file.empty());
    if (file.empty()) {
        m_videoFraming->setText(tr("Select one video to frame"));
        m_videoFraming->setToolTip(tr("Select a single video in Recordings to set WIDE and CLOSE-UP."));
        return;
    }
    auto name = m_videoFraming->fontMetrics().elidedText(m_showView->name(file),Qt::ElideMiddle,160);
    m_videoFraming->setText(tr("Frame %1…").arg(name.replace("&","&&")));
    m_videoFraming->setToolTip(tr("Set WIDE and CLOSE-UP for %1").arg(QString::fromStdString(file)));
}

void AudioSync::updateLooksBar()
{
    if (!m_looksBar || !m_showView) return;
    m_looksBar->setVisible(m_showView->active);
    if (m_videoFraming->isHidden() && m_audioFileList->count() == 1 &&
        m_audioFileList->selectedItems().isEmpty() && !m_showView->videos.empty() &&
        m_audioFileList->item(0)->data(Qt::UserRole).toString().toStdString() == m_showView->videos.front())
        m_audioFileList->setCurrentRow(0);
    m_videoFraming->setVisible(!m_showView->videos.empty());
    updateFramingTarget();
    const auto set = [](QPushButton* button, const std::string& file) {
        button->setText(file.empty() ? tr("None") : button->fontMetrics().elidedText(
            showFileName(file),Qt::ElideMiddle,245).replace("&","&&"));
        button->setToolTip(QString::fromStdString(file));
    };
    set(m_looksBackground,m_showView->state.background);
    set(m_looksTemplate,m_showView->state.timelineTemplate);
}

void AudioSync::changePictureSource(int line, bool recording, bool all)
{
    if (!m_showView || !m_showView->rowOfLine.contains(line)) return;
    const auto& shot = m_showView->shots[m_showView->rowOfLine.at(line)];
    const auto& before = session().pipeline.direct;
    auto after = before;
    if (all) after.setAll(recording);
    else after.set(shot.key,recording);
    if (before == after) return;
    const auto patch = [](const DirectRecordingState& saved) {
        return [enabled=saved.enabled,exceptions=saved.exceptions](ShowPipelineState& state) {
            state.direct.enabled = enabled;
            state.direct.exceptions = exceptions;
        };
    };
    editShow("Change picture source",patch(after),patch(before));
}

void AudioSync::addPictureControls(QVBoxLayout* layout, QWidget* parent, VideoFrameView* preview, size_t index)
{
    connect(preview,&VideoFrameView::clicked,this,[this,index]{ openTakePlayer(index); });
    if (index >= session().clips.size()) return;
    auto* label = new QLabel(parent);
    label->setObjectName("framingOrigin");
    label->setFixedWidth(preview->width());
    label->setTextFormat(Qt::PlainText);
    layout->addWidget(label);

    auto* options = new QPushButton(tr("Take options"),parent);
    options->setObjectName("pictureSource");
    auto* menu = new QMenu(options);
    auto* trim = menu->addAction(tr("Play and trim take…"));
    connect(trim,&QAction::triggered,preview,&VideoFrameView::clicked);
    menu->addSection(tr("Picture source"))->setObjectName("pictureSourceSection");
    auto* bulk = new QMenu(tr("All lines in this script"),menu);
    auto* source = new QActionGroup(menu);   // one of the two is always checked
    for (bool recording : {true,false}) {
        const int line = session().clips[index].scriptLineNumber;
        auto* one = menu->addAction(recording ? tr("Use recording") : tr("Use ComfyUI render"),this,
            [this,line,recording] { changePictureSource(line,recording,false); });
        one->setObjectName(recording ? "useRecording" : "useRender");
        one->setCheckable(true);
        source->addAction(one);
        bulk->addAction(recording ? tr("Use recordings") : tr("Use ComfyUI renders"),this,
            [this,line,recording] { changePictureSource(line,recording,true); });
    }
    menu->addMenu(bulk);
    options->setMenu(menu);
    layout->addWidget(options,0,Qt::AlignLeft);
    connect(preview,&QWidget::customContextMenuRequested,menu,[preview,menu](const QPoint& p) {
        menu->popup(preview->mapToGlobal(p));
    });
    fillPictureControls(label,options,preview,index);
}

void AudioSync::updatePictureControls(VideoFrameView* preview, size_t index)
{
    const auto* card = preview->parentWidget();
    auto* label = card ? card->findChild<QLabel*>("framingOrigin") : nullptr;
    auto* options = card ? card->findChild<QPushButton*>("pictureSource") : nullptr;
    if (label && options) fillPictureControls(label,options,preview,index);
}

void AudioSync::fillPictureControls(QLabel* label, QPushButton* options, VideoFrameView* preview, size_t index)
{
    const auto& clip = session().clips[index];
    const bool inShow = m_showView && m_showView->rowOfLine.contains(clip.scriptLineNumber);
    const int row = inShow ? m_showView->rowOfLine.at(clip.scriptLineNumber) : 0;
    const ShowShot* shot = inShow ? &m_showView->shots[row] : nullptr;
    const bool selected = shot && shot->hasTake && clip.matchState == 2 && shot->take.id == clip.id &&
                          shot->take.sourceFile == clip.sourceFile;
    const bool editable = selected && m_showView->framed(row);
    const bool own = editable && m_showView->ownFraming(row);

    label->setVisible(inShow);
    options->setVisible(selected);
    preview->setContextMenuPolicy(selected ? Qt::CustomContextMenu : Qt::DefaultContextMenu);
    preview->setToolTip(selected ? tr("Click to play and trim. Right-click for take options.")
                                 : tr("Hover and move left/right to scrub this take.\n"
                                      "Click to open the take player (big view + in/out points)."));
    if (!inShow) return;

    const auto& tc = Theme::colors();
    label->setStyleSheet(QString("QLabel {color:%1; font-size:12px; font-weight:600; border:none; background:transparent;}")
        .arg(Theme::hex(own ? tc.accentHover : tc.textSecondary)));
    label->setToolTip(QString::fromStdString(clip.sourceFile));
    if (own) label->setText(tr("Custom framing · This line only"));
    else if (!selected) label->setText(tr("Preview only · Confirm this take"));
    else if (shot->shot.empty()) label->setText(tr("Choose WIDE or CLOSE-UP"));
    else if (!editable) label->setText(tr("ComfyUI · Source take"));
    else {
        const auto file = m_showView->name(clip.sourceFile);
        label->setText(label->fontMetrics().elidedText(file,Qt::ElideMiddle,preview->width()));
        if (m_showView->types[row] == DirectShotType::WideSide)
            label->setToolTip(tr("WIDE · With graphics") + "\n" + label->toolTip());
    }

    auto* menu = options->menu();
    auto* frameLine = menu->findChild<QAction*>("frameThisLine");
    if (editable && !frameLine) {
        frameLine = new QAction(tr("Frame this line only…"),menu);
        frameLine->setObjectName("frameThisLine");
        connect(frameLine,&QAction::triggered,this,[this,index] { editVideoFraming({},index); });
        menu->insertAction(menu->findChild<QAction*>("pictureSourceSection"),frameLine);
    } else if (!editable && frameLine) {
        menu->removeAction(frameLine);
        frameLine->setObjectName({});
        frameLine->deleteLater();   // it may be what brought us here
    }
    menu->findChild<QAction*>(m_showView->state.direct.uses(shot->key) ? "useRecording" : "useRender")->setChecked(true);
}

void AudioSync::editVideoFraming(std::string file, std::optional<size_t> lineIndex)
{
    if (m_destroying.load(std::memory_order_acquire) || !m_showView || m_showView->videos.empty()) return;
    const auto view = m_showView;
    const auto identity = session().identity;
    std::vector<ShotLookDialog::Video> videos;
    std::optional<ShotLookDialog::Line> line;
    int initial = 0;
    if (lineIndex) {
        const int row = framedShotOf(*lineIndex);
        if (row < 0) return;
        const auto& shot = view->shots[row];
        const auto& take = session().clips[*lineIndex];
        if (!shot.hasTake || take.matchState != 2 || shot.take.id != take.id ||
            shot.take.sourceFile != take.sourceFile) return;
        videos.push_back({take.sourceFile,view->name(take.sourceFile)});
        line = ShotLookDialog::Line{shot.key,tr("Line %1 only").arg(shot.lineNumber),
            QString::fromStdString(shot.dialogue),view->types[row],take.start,take.end};
    } else {
        if (std::find(view->videos.begin(),view->videos.end(),file) == view->videos.end()) return;
        for (const auto& path : view->videos) {
            if (path == file) initial = static_cast<int>(videos.size());
            videos.push_back({path,view->name(path)});
        }
    }
    stopPlayback();
    stopFilePlayback();
    ShotLookDialog dialog(std::move(videos),initial,line,view->state,m_showBackground,frameGrabber(),this);
    const auto selectFile = [this,identity](const std::string& path) {
        if (session().identity != identity) return;
        const auto full = QString::fromStdString(path);
        for (int i = 0; i < m_audioFileList->count(); ++i) {
            auto* item = m_audioFileList->item(i);
            if (item->data(Qt::UserRole).toString() != full) continue;
            m_audioFileList->setCurrentItem(item,QItemSelectionModel::ClearAndSelect);
            m_audioFileList->scrollToItem(item);
            return;
        }
    };
    if (!line) {
        selectFile(file);
        dialog.recordingSelected = selectFile;
    }
    if (dialog.exec() != QDialog::Accepted || session().identity != identity) {
        if (!line) selectFile(file);
        return;
    }
    const auto& before = view->state.direct;
    const auto& after = dialog.resultFraming();
    if (before == after) return;
    if (line) {
        const auto patch = [key=line->key](const DirectRecordingState& saved) {
            const auto it = saved.shots.find(key);
            const auto value = it == saved.shots.end() ? std::nullopt : std::optional(it->second);
            const int height = saved.shotHeights.contains(key) ? saved.shotHeights.at(key) : 0;
            return [key,value,height](ShowPipelineState& state) {
                if (value) state.direct.shots[key] = *value;
                else state.direct.shots.erase(key);
                if (height) state.direct.shotHeights[key] = height;
                else state.direct.shotHeights.erase(key);
            };
        };
        editShow("Frame this line only",patch(after),patch(before));
        return;
    }

    // Only touch changed files. Undo follows a relink and cannot clear a
    // ComfyUI selection or an individual line adjustment.
    using Changes = std::vector<std::pair<std::shared_ptr<std::string>,std::optional<RecordingLooks>>>;
    Changes oldValues, newValues;
    for (const auto& path : view->videos) {
        const auto value = [&](const DirectRecordingState& saved) -> std::optional<RecordingLooks> {
            const auto it = saved.recordings.find(path);
            return it == saved.recordings.end() ? std::nullopt : std::optional(it->second);
        };
        auto old = value(before), next = value(after);
        if (old == next) continue;
        auto& token = editSession().framingPaths[path];
        if (!token) token = std::make_shared<std::string>(path);
        oldValues.emplace_back(token,old);
        newValues.emplace_back(token,next);
    }
    const auto patch = [](Changes values) {
        return [values=std::move(values)](ShowPipelineState& state) {
            for (const auto& [path,looks] : values) {
                if (looks) state.direct.recordings[*path] = *looks;
                else state.direct.recordings.erase(*path);
            }
        };
    };
    editShow("Video framing",patch(std::move(newValues)),patch(std::move(oldValues)));
}

} // namespace rt
