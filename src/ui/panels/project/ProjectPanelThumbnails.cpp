// Managed thumbnails have a dedicated suffix. A neighboring Name.png or
// Name.jpg may be source media even when it was used as a legacy thumbnail.
#include "panels/project/ProjectPanel.h"
#include "LibraryFiles.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QMessageBox>
#include <QSaveFile>

#include <limits>
#include <spdlog/spdlog.h>

namespace rt {
namespace {

QString sidecar(const QString& projectPath)
{
    return projectPath + QStringLiteral(".thumbnail.png");
}

bool writeThumbnail(const QString& path, QImage image)
{
    if (path.isEmpty() || image.isNull()) return false;
    if (image.width() > 480)
        image = image.scaledToWidth(480, Qt::SmoothTransformation);
    image.setText("RoundtableThumbnail", "1");

    QByteArray bytes;
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")) return false;
    const auto check = QImage::fromData(bytes, "PNG");
    if (check.isNull() || check.size() != image.size() || check.text("RoundtableThumbnail") != "1")
        return false;

    // Never let QSaveFile follow a symlink or replace an unrelated image
    // that happens to use our sidecar name.
    if (library::isLinked(path) ||
        (QFileInfo::exists(path) && !ProjectPanel::isProjectThumbnail(path))) return false;
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

} // namespace

bool ProjectPanel::isProjectThumbnail(const QString& imagePath)
{
    return imagePath.endsWith(".rtp.thumbnail.png", Qt::CaseInsensitive) &&
           !library::isLinked(imagePath) && QFileInfo(imagePath).isFile() &&
           QImage(imagePath, "PNG").text("RoundtableThumbnail") == "1";
}

QImage ProjectPanel::readThumbnail(const QString& filePath)
{
    if (filePath.isEmpty()) return {};
    const auto path = sidecar(filePath);
    if (!library::isLinked(path)) {
        QImage tagged(path, "PNG");
        if (tagged.text("RoundtableThumbnail") == "1") return tagged;
    }
    const QFileInfo file(filePath);
    const auto base = file.absolutePath() + "/" + file.completeBaseName();
    QImage image;
    if (!image.load(base + ".png")) image.load(base + ".jpg");
    return image;
}

QString ProjectPanel::thumbnailPathForProject(const QString& name, const QString& filePath) const
{
    const auto project = filePath.isEmpty() ? projectFilePath(name) : filePath;
    const QFileInfo file(project);
    if (project.isEmpty() || file.suffix().compare("rtp", Qt::CaseInsensitive) != 0 ||
        !file.isFile() || library::isLinked(project)) return {};
    return sidecar(file.absoluteFilePath());
}

void ProjectPanel::removeThumbnailForProject(const QString& projectName, const QString& filePath)
{
    const auto path = thumbnailPathForProject(projectName, filePath);
    if (!isProjectThumbnail(path)) return;
    const auto answer = QMessageBox::question(this, tr("Remove Thumbnail"),
        tr("Move this thumbnail to the Recycle Bin?\n\n%1").arg(QDir::toNativeSeparators(path)),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (answer != QMessageBox::Yes) return;
    if (!isProjectThumbnail(path) || !QFile::moveToTrash(path)) {
        QMessageBox::warning(this, tr("Remove Thumbnail"),
            tr("Could not move the thumbnail to the Recycle Bin.\n\n%1")
                .arg(QDir::toNativeSeparators(path)));
        return;
    }
    rebuildTable();
    if (m_sidePanelMode == SidePanelMode::Open) populateOpenList();
}

void ProjectPanel::setThumbnailForProject(const QString& projectName, const QString& filePath)
{
    const auto path = thumbnailPathForProject(projectName, filePath);
    if (path.isEmpty()) return;
    const auto source = QFileDialog::getOpenFileName(
        this, tr("Select Thumbnail Image"), QString(), tr("Images (*.png *.jpg *.jpeg *.bmp *.webp)"));
    if (source.isEmpty() || library::sameFile(source, path)) return;
    if (thumbnailPathForProject(projectName, filePath) != path || !writeThumbnail(path, QImage(source))) {
        QMessageBox::warning(this, tr("Set Thumbnail"),
            tr("Could not save this thumbnail. Check the selected image and destination.\n\n%1")
                .arg(QDir::toNativeSeparators(path)));
        return;
    }
    rebuildTable();
    if (m_sidePanelMode == SidePanelMode::Open) populateOpenList();
}

void ProjectPanel::setThumbnailFromPixels(const QString& projectName, const uint8_t* bgra,
                                           uint32_t width, uint32_t height, const QString& filePath)
{
    constexpr auto maxDimension = static_cast<uint32_t>(std::numeric_limits<int>::max());
    if (!bgra || !width || !height || width > maxDimension / 4 || height > maxDimension) return;
    const QImage image(bgra, static_cast<int>(width), static_cast<int>(height),
                       static_cast<int>(width * 4), QImage::Format_ARGB32);
    setThumbnailFromImage(projectName, image, filePath);
}

void ProjectPanel::setThumbnailFromImage(const QString& projectName, const QImage& image,
                                         const QString& filePath)
{
    const auto project = filePath.isEmpty() ? projectFilePath(projectName) : filePath;
    if (image.isNull() || !library::isManagedProject(m_projectsDir, project)) return;
    const auto path = thumbnailPathForProject(projectName, project);
    if (!writeThumbnail(path, image)) {
        spdlog::warn("ProjectPanel: Could not save thumbnail to '{}'", path.toStdString());
        return;
    }
    rebuildTable();
    if (m_sidePanelMode == SidePanelMode::Open) populateOpenList();
}

} // namespace rt
