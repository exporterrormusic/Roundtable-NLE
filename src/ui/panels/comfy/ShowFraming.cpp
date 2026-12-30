/*
 * ShowFraming.cpp — see header.
 */
#include "panels/comfy/ShowFraming.h"

#include "PathUtils.h"
#include "Settings.h"
#include "decode/VideoDecoder.h"
#include "panels/audio/ShowSession.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QVariantList>

#include <algorithm>
#include <cmath>

namespace rt::showframing {

namespace {

constexpr const char* kLastUsedLooksKey = "Show/lastUsedLooks";

/// dev_defaults/comfy/ folder above the running roundtable.exe, or empty.
QString devDefaultsDir()
{
#ifdef ROUNDTABLE_PORTABLE_EDITOR
    const QString root=QCoreApplication::applicationDirPath()+"/assets/comfy";
    if(QFileInfo::exists(root+"/comfy_defaults.json")) return root;
#else
    // Test executables share the app's output folder; keep them hermetic.
    if (QFileInfo(QCoreApplication::applicationFilePath()).completeBaseName().compare(
            QStringLiteral("roundtable"), Qt::CaseInsensitive) != 0)
        return {};
    QDir dir(QCoreApplication::applicationDirPath());
    for (int i = 0; i < 6; ++i) {
        const QString candidate = dir.absoluteFilePath(QStringLiteral("dev_defaults/comfy"));
        if (QFileInfo::exists(candidate + QStringLiteral("/comfy_defaults.json"))) return candidate;
        if (!dir.cdUp()) break;
    }
#endif
    return {};
}

QJsonObject localDefaults(const QString& dir)
{
    if (dir.isEmpty()) return {};
    QFile f(dir + QStringLiteral("/comfy_defaults.json"));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

std::string defaultPath(const QString& dir, const QJsonObject& json, const char* key)
{
    const QString v = json.value(QLatin1String(key)).toString();
    if (v.isEmpty()) return {};
#ifdef ROUNDTABLE_PORTABLE_EDITOR
    const auto abs=QDir::isAbsolutePath(v)?v:QDir(dir).absoluteFilePath(v);
    if(QFileInfo::exists(abs) && !QDir::isAbsolutePath(v))
        return QDir(QCoreApplication::applicationDirPath()).relativeFilePath(abs).toStdString();
#else
    const QString abs = QDir::isAbsolutePath(v) ? v : QDir(dir).absoluteFilePath(v);
#endif
    return QFileInfo::exists(abs) ? QDir::toNativeSeparators(abs).toStdString() : std::string{};
}

} // namespace

std::string localDefaultPath(const char* key)
{
    const QString dir = devDefaultsDir();
    return defaultPath(dir, localDefaults(dir), key);
}

std::optional<ShowPipelineState> withLocalDefaults(const ShowPipelineState& from)
{
    const QString dir = devDefaultsDir();
    const QJsonObject json = localDefaults(dir);
    if (json.isEmpty()) return std::nullopt;
    auto pathOf = [&](const char* key) { return defaultPath(dir, json, key); };
    // Preview local presets without editing a project merely by opening it.
    auto state = from;
    auto fill = [](std::string& field, const std::string& value) {
        if (field.empty() && !value.empty()) field = value;
    };
    fill(state.workflowFile, pathOf("workflow"));
    fill(state.wideReferenceImage, pathOf("wideReference"));
    fill(state.closeUpReferenceImage, pathOf("closeUpReference"));
    if (!state.noTemplate) fill(state.timelineTemplate, pathOf("timelineTemplate"));
    fill(state.defaultExpression, json.value(QLatin1String("defaultExpression")).toString().trimmed().toStdString());
    // A revised local preset updates this background once per show. Persist
    // its revision so subsequent manual adjustments survive refresh/reload.
    const std::string background = pathOf("background");
    const int revision = std::max(0, json.value(QLatin1String("backgroundFramingRevision")).toInt(0));
    const bool newerFraming = static_cast<uint32_t>(revision) > state.backgroundFramingRevision
        && QFileInfo(QString::fromStdString(state.background)) == QFileInfo(QString::fromStdString(background));
    if (!state.noBackground && !background.empty() && (state.background.empty() || newerFraming)) {
        state.background = background;
        state.closeUpBackgroundZoom = json.value(QLatin1String("closeUpBackgroundZoom")).toDouble(0.0);
        state.closeUpBackgroundOffsetX = json.value(QLatin1String("closeUpBackgroundPositionX")).toDouble(960.0) - 960.0;
        state.closeUpBackgroundOffsetY = json.value(QLatin1String("closeUpBackgroundPositionY")).toDouble(540.0) - 540.0;
        state.backgroundFramingRevision = static_cast<uint32_t>(revision);
    }
    return state;
}

std::set<int> centeredWides(const std::vector<ShowShot>& shots)
{
    int firstWide = -1, lastIntroWide = -1, lastShot = -1;
    for (int i = 0; i < static_cast<int>(shots.size()); ++i) {
        const ShowShot& shot = shots[static_cast<size_t>(i)];
        if (!shot.shot.empty()) lastShot = i;
        if (shot.shot != "WIDE") continue;
        if (firstWide < 0) firstWide = i;
        if (QString::fromStdString(shot.segment).compare("INTRO", Qt::CaseInsensitive) == 0) lastIntroWide = i;
    }
    return {firstWide, lastIntroWide, lastShot};
}

bool isCentredWide(const std::vector<ShowShot>& shots, int index)
{
    return index >= 0 && centeredWides(shots).contains(index);
}

DirectShotType directTypeOf(const std::vector<ShowShot>& shots, int index, const ShowPipelineState& state)
{
    if (shots[static_cast<size_t>(index)].shot == "CLOSE-UP") return DirectShotType::CloseUp;
    // Room beside the character is the template's layout; without one every WIDE is centred.
    return state.timelineTemplate.empty() || isCentredWide(shots, index) ? DirectShotType::Wide
                                                                         : DirectShotType::WideSide;
}

QSize probeVideoSize(const std::string& path)
{
    VideoDecoder probe;
    QSize size;
    if (probe.open(utf8ToPath(path), /*forceSoftware=*/true))
        size = QSize(static_cast<int>(probe.info().width),
                     probe.info().contentHeight(static_cast<int>(probe.info().height)));
    return size.isEmpty() ? QSize(3840, 2160) : size;
}

FramingEditor::Backdrop backdropFor(const ShowPipelineState& state, bool closeUp, const std::string& recording,
                                    QSize recordingSize, const QImage& background)
{
    FramingEditor::Backdrop backdrop;
    backdrop.image = background;
    if (!closeUp) return backdrop;
    backdrop.zoom = state.closeUpBackgroundZoom;
    if (backdrop.zoom <= 0.0) {
        const DirectFraming looks =
            state.direct.recordingFraming(recording, recordingSize.width(), recordingSize.height());
        backdrop.zoom = looks.closeUp.scale / looks.wide.scale;
    }
    backdrop.offsetX = state.closeUpBackgroundOffsetX;
    backdrop.offsetY = state.closeUpBackgroundOffsetY;
    return backdrop;
}

void loadLastUsedLooks()
{
    const QVariantList v = appSettings().value(kLastUsedLooksKey).toList();
    bool ok = v.size() == 7;
    double n[7]{};
    for (int i = 0; ok && i < 7; ++i) {
        n[i] = v[i].toDouble(&ok);
        ok = ok && std::isfinite(n[i]);
    }
    ok = ok && n[0] > 0.0 && n[3] > 0.0;
    DirectFraming::setLastUsed(ok ? std::optional(DirectFraming{{n[0], n[1], n[2]}, {n[3], n[4], n[5]}, n[6]})
                                  : std::nullopt);
}

void saveLastUsedLooks(const std::optional<DirectFraming>& looks)
{
    DirectFraming::setLastUsed(looks);
    if (!looks) {
        appSettings().remove(kLastUsedLooksKey);
        return;
    }
    appSettings().setValue(kLastUsedLooksKey, QVariantList{
        looks->wide.scale, looks->wide.centerX, looks->wide.centerY,
        looks->closeUp.scale, looks->closeUp.centerX, looks->closeUp.centerY, looks->sideOffsetX});
}

} // namespace rt::showframing
