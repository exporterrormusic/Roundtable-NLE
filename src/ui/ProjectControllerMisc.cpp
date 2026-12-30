/*
 * MainWindowProjectMisc.cpp — SRT import/export and thumbnail capture
 * extracted from MainWindowProject.cpp.
 *
 * Contains: onImportSrt(), onExportSrt(), captureProjectThumbnail().
 */

#include "ProjectController.h"
#include "MainWindow.h"

#include "panels/project/ProjectPanel.h"
#include "panels/timeline/TimelineWorkspace.h"
#include "panels/timeline/TimelinePanel.h"

#include "cache/FrameCache.h"
#include "playback/PlaybackController.h"
#include "playback/EngineContracts.h"
#include "timeline/Timeline.h"

#include "project/Project.h"
#include "Settings.h"
#include "SrtIO.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QMessageBox>
#include <QMetaObject>
#include <QStatusBar>

#include <spdlog/spdlog.h>

#include <filesystem>

namespace rt {

// ═════════════════════════════════════════════════════════════════════════════
// SRT subtitle import / export
// ═════════════════════════════════════════════════════════════════════════════

void ProjectController::onImportSrt()
{
    auto settings = rt::appSettings();
    QString lastDir = settings.value("Import/lastDir", QString()).toString();
    if (lastDir.isEmpty())
        lastDir = QDir::homePath();

    QString path = QFileDialog::getOpenFileName(
        m_mw, "Import SRT Subtitles", lastDir,
        "SRT Files (*.srt);;All Files (*)");
    if (path.isEmpty()) return;

    QString dir = QFileInfo(path).absolutePath();
    settings.setValue("Import/lastDir", dir);
    settings.sync();

    auto entries = parseSrt(std::filesystem::path(path.toStdWString()));
    if (entries.empty()) {
        QMessageBox::information(m_mw, "Import SRT", "No subtitle entries found.");
        return;
    }

    int count = importSrt(*m_mw->timeline(), entries);
    m_mw->statusBar()->showMessage(
        QString("Imported %1 subtitle(s)").arg(count), 3000);
    if (m_mw->timelineWorkspace() && m_mw->timelineWorkspace()->timelinePanel())
        m_mw->timelineWorkspace()->timelinePanel()->rebuildTracks();
}

void ProjectController::onExportSrt()
{
    QString path = QFileDialog::getSaveFileName(
        m_mw, "Export SRT Subtitles", QString(),
        "SRT Files (*.srt)");
    if (path.isEmpty()) return;

    int count = exportSrt(*m_mw->timeline(), std::filesystem::path(path.toStdWString()));
    if (count > 0)
        m_mw->statusBar()->showMessage(
            QString("Exported %1 subtitle(s)").arg(count), 3000);
    else
        QMessageBox::information(m_mw, "Export SRT",
            "No text/graphic clips found to export.");
}

void ProjectController::onExportChapters()
{
    QString path = QFileDialog::getSaveFileName(
        m_mw, "Export YouTube Chapters", QString(),
        "Text Files (*.txt)");
    if (path.isEmpty()) return;

    int count = exportYouTubeChapters(*m_mw->timeline(),
                                      std::filesystem::path(path.toStdWString()));
    if (count > 0)
        m_mw->statusBar()->showMessage(
            QString("Exported %1 chapter(s)").arg(count), 3000);
    else
        QMessageBox::information(m_mw, "Export Chapters",
            "No timeline markers to export.\n"
            "Press M on the timeline to add chapter markers.");
}

// ═════════════════════════════════════════════════════════════════════════════
// Auto-capture project thumbnail from current playhead frame
// ═════════════════════════════════════════════════════════════════════════════

void ProjectController::captureProjectThumbnail()
{
    const auto* project = m_mw->currentProject();
    auto* panel = m_mw->projectPanel();
    auto* workspace = m_mw->timelineWorkspace();
    if (!project || !project->timeline() || !panel || !workspace || !m_mw->playbackController()) return;

    // For both library and external projects, write only the tagged
    // .rtp.thumbnail.png. Same-name PNGs and JPEGs may be source media.
    if (project->filePath().empty()) return;
    const QString file = QFileInfo(project->filePath()).absoluteFilePath();
    const QString image = panel->thumbnailPathForProject(QString::fromStdString(project->name()), file);
    if (image.isEmpty()) return;

    // Always composite a 16:9 (project-aspect) frame at the current playhead.
    // Previously a Strategy-1 fallback grabbed the program-monitor viewport widget,
    // which captured letterbox bars when the monitor dock was in portrait orientation.
    // The composited path below renders at exactly the project resolution, so the
    // thumbnail aspect always matches the project (e.g. 1920x1080 -> 480x270).
    uint32_t projW = project->settings().resolution().width;
    uint32_t projH = project->settings().resolution().height;
    if (projW == 0 || projH == 0) { projW = 1920; projH = 1080; }

    double aspect = static_cast<double>(projW) / static_cast<double>(projH);
    uint32_t thumbW = 480;
    uint32_t thumbH = static_cast<uint32_t>(thumbW / aspect);
    thumbW &= ~1u;
    thumbH &= ~1u;

    // Force CPU readback — GPU display mode skips pixel readback entirely,
    // leaving CachedFrame::pixels empty and ensurePixels() failing.
    RenderRequest request;
    request.type = RenderRequestType::Thumbnail;
    // A thumbnail gets one draw. Decode uncached sources on the still
    // worker instead of returning a placeholder that only a monitor retries.
    request.forceFullResolution = true;
    request.quality = RenderQuality::Full;
    request.exactness = RenderExactness::ExactRequired;
    request.timelineTick = m_mw->playbackController()->currentTick();
    // This sequence, also when another one is open by the time it is drawn.
    request.targetSequenceIndex = project->activeSequenceIndex();
    request.targetSequenceId = project->timeline()->id();
    request.outputWidth = thumbW;
    request.outputHeight = thumbH;
    request.scrubMode = true;
    request.stillFrame = true;
    request.preferGpuOutput = false;
    request.caller = "ProjectController::captureProjectThumbnail";

    // On the drawing thread: the window doesn't wait for the picture or the file.
    workspace->drawStill(request, [mw = m_mw, workspace, file, image](const std::shared_ptr<CachedFrame>& frame) {
        if (!frame || !frame->ensurePixels() || frame->pixels.empty() || frame->width == 0 || frame->height == 0) {
            spdlog::warn("captureProjectThumbnail: the frame could not be drawn");
            return;
        }
        const uint32_t stride = frame->stride > 0 ? frame->stride : frame->width * 4;
        if (!ProjectPanel::writeThumbnail(image, QImage(frame->pixels.data(), static_cast<int>(frame->width),
                static_cast<int>(frame->height), static_cast<int>(stride), QImage::Format_ARGB32))) {
            spdlog::warn("captureProjectThumbnail: could not write '{}'", image.toStdString());
            return;
        }
        QMetaObject::invokeMethod(workspace, [mw, file] {
            if (auto* projects = mw->projectPanel()) projects->refreshThumbnail(file);
        }, Qt::QueuedConnection);
    });
}

// ═════════════════════════════════════════════════════════════════════════════

} // namespace rt
