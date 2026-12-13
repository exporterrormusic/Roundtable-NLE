#include "AudioMixdown.h"
#include "MainWindow.h"
#include "QtHelpers.h"
#include "Settings.h"
#include "Theme.h"
#include "WorkspaceTheme.h"
#include "ai/Transcriber.h"
#include "cache/FrameCache.h"
#include "command/CommandStack.h"
#include "dockChecks.h"
#include "panels/audio/AudioSync.h"
#include "panels/characters/CharacterShotPanel.h"
#include "panels/characters/ShotComposer.h"
#include "panels/effects/EffectControlsPanel.h"
#include "panels/monitors/ProgramMonitor.h"
#include "panels/monitors/SourceMonitor.h"
#include "panels/project/ProjectBin.h"
#include "panels/properties/PropertiesPanel.h"
#include "panels/timeline/TimelinePanel.h"
#include "playback/PlaybackController.h"
#include "spine/ModelManager.h"
#include "spine/ShotPreset.h"
#include "timeline/AudioClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/VideoClip.h"
#include "viewport/Viewport.h"
#include "workspace.h"
#include <QTest>
#include <QtWidgets>
#include <cmath>

using namespace rt;
namespace
{
void logStep(QString msg)
{
    QFile f(QCoreApplication::applicationDirPath() + "/review.log");
    if (f.open(QIODevice::Append))
        f.write(msg.toUtf8() + "\n");
}
std::shared_ptr<CachedFrame> still(QString name)
{
    auto image = QImage("assets/presets/shots/thumbnails/ROUNDTABLE TALK_" + name + ".png")
                     .convertToFormat(QImage::Format_ARGB32);
    if (image.isNull())
        return {};
    auto f = std::make_shared<CachedFrame>();
    f->width = image.width();
    f->height = image.height();
    f->stride = image.bytesPerLine();
    f->pixels.assign(image.constBits(), image.constBits() + image.sizeInBytes());
    return f;
}
void polish(MainWindow &mw)
{
    review::studio(mw);
    for (auto b : mw.audioSync()->findChildren<QPushButton *>())
    {
        if (!b->text().contains("Auto-Sync"))
            continue;
        auto host = b->parentWidget();
        if (!host || !host->layout())
            continue;
        host->layout()->setSpacing(5);
        host->layout()->setContentsMargins(5, 0, 5, 0);
        for (auto x : host->findChildren<QPushButton *>(QString(), Qt::FindDirectChildrenOnly))
        {
            const QStringList actions = {"Auto-Sync",  "Confirm All", "Unconfirm All", "Clear Matches",
                                         "Close Gaps", "Re-export",   "Export"};
            for (auto name : actions)
                if (x->text().contains(name))
                {
                    x->setText(name == "Export" ? "Sync to Timeline" : name == "Re-export" ? "Re-sync" : name);
                    break;
                }
            x->setStyleSheet(x->styleSheet().replace("6px 16px", "5px 7px").replace("13px", "12px"));
        }
        break;
    }
}
bool activate(QWidget *area, QString text)
{
    for (auto b : area->findChildren<QPushButton *>())
    {
        if (b->toolTip().contains(text, Qt::CaseInsensitive))
        {
            b->click();
            return true;
        }
    }
    return false;
}
} // namespace
int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    if (app.arguments().contains("--dock-test"))
        return DockDragTestAccess::run();
    const auto home = app.applicationDirPath();
    const bool test = app.arguments().contains("--test");
    app.setApplicationName("Roundtable UI Review");
    app.setOrganizationName("RoundtableReview");
    if (!QDir::setCurrent(home) || QDir(findProjectRoot()) != QDir(home))
        return 10;
    QTemporaryDir state(home + "/session-XXXXXX");
    if (!state.isValid())
        return 11;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    for (auto scope : {QSettings::UserScope, QSettings::SystemScope})
        QSettings::setPath(QSettings::IniFormat, scope, state.path());
    appSettings().setValue("ProjectsDirectory", state.path());
    logStep("Review start");
    (void)WorkspaceTheme::colors(true);
    Theme::apply();
    ModelManager models;
    models.scan(QDir(home).filePath("assets").toStdString());
    Timeline sequence;
    sequence.setName("Opening");
    sequence.settings().setFrameRate(30);
    auto *graphics = sequence.addVideoTrack("V3");
    auto *shots = sequence.addVideoTrack("V2");
    auto *bg = sequence.addVideoTrack("V1");
    auto *speech = sequence.addAudioTrack("A1");
    auto *music = sequence.addAudioTrack("A2");
    for (auto tr : {graphics, shots, bg, speech, music})
        tr->setHeight(49);
    auto picture = [](Track *tr, int start, int len, const char *title) {
        auto c = std::make_unique<VideoClip>();
        c->setLabel(title);
        c->setTimelineIn(48000LL * start);
        c->setDuration(48000LL * len);
        return tr->addClip(std::move(c));
    };
    picture(graphics, 1, 3, "Episode title")->setColor(0xffcf88c5);
    picture(graphics, 11, 5, "Lower third")->setColor(0xffcf88c5);
    picture(graphics, 23, 6, "Ranking")->setColor(0xffcf88c5);
    picture(bg, 0, 32, "Studio");
    QStringList cast = {"Crown", "Chime", "Crown", "Kilo", "Chime", "Crown", "Kilo", "Crown"};
    QStringList lines = {"Welcome back to Roundtable Talk.",     "Your Highness, we are already live.",
                         "Then let the meeting begin.",          "Do we have a plan this time?",
                         "Give me a moment to check the notes.", "First order of business.",
                         "I will bring up the rankings.",        "Let us begin."};
    Clip *selected = nullptr;
    QString script;
    for (int i = 0; i < cast.size(); ++i)
    {
        auto c = picture(shots, i * 4, 4, cast[i].toStdString().c_str());
        c->setShotName(ShotPresetManager::makeKey("ROUNDTABLE TALK", (cast[i] + " (Close-Up)").toStdString()));
        c->setGroupId(100 + i);
        if (i == 2)
            selected = c;
        script += cast[i].toUpper() + ": " + lines[i] + "\n";
    }
    std::vector<std::filesystem::path> recordings;
    for (auto file : {"Session.wav", "Retakes.wav"})
    {
        const auto path = state.filePath(file);
        MixdownResult samples;
        samples.sampleRate = 48000;
        samples.channels = 1;
        samples.totalFrames = 32 * 48000;
        samples.duration = 32;
        samples.samples.resize(samples.totalFrames);
        for (int i = 0; i < samples.totalFrames; i++)
            samples.samples[i] = .26f * std::sin(i * .03) * std::sin(i * .00041) * std::sin(i * .00016);
        recordings.emplace_back(path.toStdWString());
        if (!AudioMixdown::writeWav(samples, recordings.back()))
            return 12;
    }
    for (int i = 0; i < 8; i++)
    {
        auto c = std::make_unique<AudioClip>(recordings[0].string());
        c->setLabel(cast[i].toStdString());
        c->setTimelineIn(i * 4 * 48000LL);
        c->setDuration(168000);
        c->setSourceIn(i * 4 * 48000LL);
        speech->addClip(std::move(c));
    }
    sequence.setPlayheadPosition(480000);
    PlaybackController playback;
    playback.setTimeline(&sequence);
    playback.setFrameRate(30);
    CommandStack commands;
    MainWindow mw;
    if (test)
        mw.setAttribute(Qt::WA_DontShowOnScreen);
    mw.setCommandStack(&commands);
    mw.setPlaybackController(&playback);
    mw.setTimeline(&sequence);
    mw.setModelManager(&models);
    logStep("Build panels");
    mw.buildPanels();
    mw.buildMenuBar();
    polish(mw);
    mw.resize(1600, 900);
    mw.setCurrentPage(Page::Timeline);
    if (test)
        mw.show();
    else
        mw.showMaximized();
    QTest::qWait(100);
    for (auto action : mw.menuBar()->actions())
        if (action->menu() && action->text().contains("Window"))
            action->menu()->aboutToShow();
    for (auto a : mw.findChildren<QAction *>())
        if (a->text().contains("Dual Monitors") && !a->isChecked())
        {
            a->trigger();
            break;
        }
    QTest::qWait(150);
    if (!mw.dualMonitorWorkspaceActive())
    {
        logStep("Missing dual layout");
        return 13;
    }
    logStep("Load sample");
    auto audio = mw.audioSync();
    audio->setCurrentShow("ROUNDTABLE TALK");
    if (!audio->loadScript(script.toStdString(), "memory://Opening"))
        return 14;
    for (const auto &file : recordings)
        audio->importAudio(file.string());
    for (int i = 0; i < 120 && audio->audioSamplesPending(); ++i)
        QTest::qWait(25);
    std::vector<TranscriptionResult> transcripts(2);
    for (auto &result : transcripts)
    {
        result.language = "en";
        result.status = TranscriptionStatus::Success;
        result.duration = 32;
    }
    std::vector<SyncClip> takes;
    for (int i = 0; i < 8; i++)
    {
        if (i == 4)
            continue;
        SyncClip c;
        c.id = i + 1;
        int file = i == 2 ? 1 : 0;
        c.sourceFile = recordings[file].string();
        c.character = cast[i].toUpper().toStdString();
        c.start = 4 * i;
        c.end = c.start + 3.5;
        c.scriptLineNumber = i + 1;
        c.transcript = lines[i].toStdString();
        c.confidence = .96f;
        c.matchState = i == 2 ? 1 : 2;
        TranscriptionSegment segment;
        segment.id = i;
        segment.start = c.start;
        segment.end = c.end;
        segment.text = c.transcript;
        transcripts[file].segments.push_back(segment);
        takes.push_back(c);
    }
    audio->setTranscriptionsForTesting(std::move(transcripts));
    audio->setClipsForTesting(takes);
    audio->finishCardBuild();
    mw.projectBin()->addFilesToNamedBin(recordings, "Raw Audio");
    auto tree = mw.projectBin()->findChild<QTreeWidget *>();
    if (tree)
        tree->expandAll();
    if (test &&
        (!tree || tree->findItems("Raw Audio", Qt::MatchExactly).size() != 1 ||
         tree->findItems("Raw Audio", Qt::MatchExactly).first()->childCount() != 2 || tree->topLevelItemCount() != 1))
    {
        logStep("Unexpected project bin");
        return 19;
    }
    mw.timelinePanel()->setFrameRate(30);
    mw.timelinePanel()->layoutEngine().setPixelsPerSecond(27);
    mw.timelinePanel()->notifyZoomChanged();
    mw.timelinePanel()->setPlayheadPosition(sequence.playheadPosition());
    mw.effectControlsPanel()->setClip(selected, shots);
    mw.propertiesPanel()->setClip(selected, shots);
    auto source = still("Chime (Close-Up)");
    auto program = still("Crown (Close-Up)");
    if (!source || !program)
        return 15;
    mw.sourceMonitor()->loadSequence(1, "Source preview", 4 * 48000, 30, source->width, source->height,
                                     [source](auto...) { return source; });
    mw.sourceMonitor()->scrubToFrame(15);
    auto composer = mw.shotComposer();
    auto preset = composer->presetManager().load("ROUNDTABLE TALK", "Crown (Close-Up)");
    if (preset)
    {
        composer->setCurrentShot(*preset);
        auto list = composer->shotList();
        for (int i = 0; i < list->count(); ++i)
            if (list->item(i)->data(Qt::UserRole).toString() == QString::fromStdString(selected->shotName()))
            {
                list->setCurrentRow(i);
                break;
            }
    }
    mw.setWindowTitle("ROUNDTABLE   /   Native layout review   /   Sample sequence");
    mw.statusBar()->showMessage("Layout review    •    Sample session    •    No production project loaded");
    QTest::qWait(150);
    mw.programMonitor()->viewport()->displayFrame(program);
    auto properties = mw.dockForPanel("Properties");
    if (!properties)
        return 20;
    properties->raise();
    auto nav = mw.findChild<QWidget *>("CompactNavRail");
    if (test && (!preset || audio->audioPaths().size() != 2 || !audio->hasAudioSamples(recordings[0].string()) ||
                 !nav || !nav->isVisible()))
    {
        logStep("Sample incomplete");
        return 21;
    }
    auto composerButton = review::separateComposer(mw, nav);
    {
        auto directory = state.path();
        auto panel = mw.projectPanel();
        // Display only review metadata and copies of local thumbnails.
        QVector<ProjectInfo> projects;
        QStringList names = {"Roundtable Talk — Opening", "Table read", "Character tests"};
        QStringList thumbs = {"Crown (Close-Up)", "Chime (Close-Up)", "Kilo (Close-Up)"};

        for (int i = 0; i < names.size(); ++i)
        {
            ProjectInfo info;
            info.name = names[i];
            info.filePath = directory + "/" + info.name + ".rtp";
            info.lastModified = QDateTime::currentDateTime().addDays(-i);
            info.fileSize = 1820000 + 473000 * i;
            QFile::copy("assets/presets/shots/thumbnails/ROUNDTABLE TALK_" + thumbs[i] + ".png",
                        directory + "/" + info.name + ".png");
            projects.append(info);
        }
        panel->setProjects(projects);
    }
    new review::ProjectStyle(mw);
    auto draft = review::scriptTools(mw, state.path());
    logStep("Ready");
    mw.setCurrentPage(Page::Audio);
    if (!test)
        return app.exec();
    QTest::qWait(160);
    if (draft->isVisible() || audio->scriptListWidget()->count() != 8)
        return 29;
    mw.setCurrentPage(Page::Timeline);
    properties->raise();
    bool foundShot = false;
    for (auto combo : mw.propertiesPanel()->findChildren<QComboBox *>())
        if (combo->currentData().toString() == QString::fromStdString(selected->shotName()))
            foundShot = true;
    if (!foundShot)
    {
        logStep("Shot choice missing");
        return 23;
    }
    auto capture = [&](QString name) {
        QTest::qWait(460);
        logStep(name);
        if (!mw.grab().save(home + "/" + name + ".png"))
            std::exit(16);
    };
    capture("Properties");
    mw.dockForPanel("Effect Controls")->raise();
    capture("Timeline");
    auto group = nav->findChild<QButtonGroup *>();
    group->button(int(Page::Projects))->click();
    capture("Projects");
    auto projects = mw.projectPanel()->findChild<QTableWidget *>("ProjectTable");
    if (!projects || projects->rowCount() != 3)
        return 35;
    projects->selectRow(0);
    capture("ProjectSelection");
    projects->clearSelection();
    auto newBtn = mw.projectPanel()->findChild<QPushButton *>("NewProject");
    newBtn->click();
    capture("NewProject");
    newBtn->click();
    composerButton->click();
    if (!composerButton->isChecked() || group->button(int(Page::Characters))->isChecked())
        return 17;
    capture("Compose");
    for (auto panel : {composer->showFilterColumn(), composer->charFilterColumn(), composer->shotsColumn()})
    {
        logStep(QString("Compose column %1 x %2 visible %3")
                    .arg(panel->width())
                    .arg(panel->height())
                    .arg(panel->isVisible()));
        if (!panel->isVisible() || panel->width() < 125 || panel->height() < 100)
            return 28;
    }
    group->button(int(Page::Characters))->click();
    capture("Characters");
    if (composerButton->isChecked() || composer->isVisible())
        return 32;
    group->button(int(Page::Audio))->click();
    auto list = audio->scriptListWidget();
    capture("Sync");
    if (list->findChildren<QPushButton *>("TempVoice").size() != 1)
        return 36;
    auto row = list->itemWidget(list->item(4));
    auto temp = row ? row->findChild<QPushButton *>("TempVoice") : nullptr;
    if (!temp || !temp->isVisible() ||
        temp->mapTo(list->viewport(), temp->rect().topRight()).x() >= list->viewport()->width())
        return 24;
    temp->click();
    QTest::qWait(300);
    if (!draft->isVisible() || !list->isVisible())
        return 33;
    draft->generate->click();
    for (int t = 0; t < 200 && draft->busy(); ++t)
        QTest::qWait(50);
    capture("Placeholder");
    if (!draft->hasRead() || audio->clipCount() != 7 || audio->audioPaths().size() != 2 ||
        tree->topLevelItemCount() != 1)
        return 25;
    for (auto b : draft->findChildren<QPushButton *>())
        if (b->text() == "Open Voice Generator")
            b->click();
    capture("Voice");
    auto voice = audio->findChild<VoiceGenerationPanel *>();
    if (!voice || !voice->isVisible() || voice->linkedScriptLine() != 5 || voice->currentText() != lines[4])
        return 26;
    temp->click();
    if (!draft->hasRead())
        return 27;
    mw.setCurrentPage(Page::Timeline);
    mw.setCurrentPage(Page::Audio);
    if (!draft->isVisible() || !draft->hasRead())
        return 30;
    for (auto b : draft->findChildren<QPushButton *>())
        if (b->text() == "Remove")
            b->click();
    if (draft->hasRead() || temp->text() != "Temp voice…")
        return 31;
    activate(audio, "Character filter");
    capture("Filter");
    auto sessions = audio->findChild<QListWidget *>("ScriptSessions");
    auto files = audio->findChild<QListWidget *>("SharedRecordings");
    auto pinned = [&] {
        return sessions && sessions->isVisible() && sessions->count() == 1 && files && files->isVisible() &&
               files->count() == 2 && audio->transcribeButton()->isVisible() && list->isVisible();
    };
    logStep(QString("Pinned %1 sessions %2 files %3 row %4")
                .arg(pinned())
                .arg(sessions ? sessions->count() : -1)
                .arg(files ? files->count() : -1)
                .arg(list->currentRow()));
    if (!pinned() || list->currentRow() != 4)
        return 34;
    activate(audio, "Character filter");
    files->setCurrentRow(1);
    capture("Sources");
    if (!pinned() || files->findChildren<QLabel *>("SourceState").size() != 2)
        return 37;
    mw.setCurrentPage(Page::Timeline);
    mw.setCurrentPage(Page::Audio);
    if (!pinned() || files->currentRow() != 1 || list->currentRow() != 4)
        return 38;
    mw.setCurrentPage(Page::ComfyUI);
    capture("Generation");
    mw.setCurrentPage(Page::Timeline);
    logStep("Finished");
    return 0;
}
