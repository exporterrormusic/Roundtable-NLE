#include "panels/audio/RoundtableTalk.h"

#include "AppPaths.h"
#include "PathUtils.h"
#include "ai/ScriptMatcher.h"
#include "timeline/AudioClip.h"
#include "timeline/Timeline.h"
#include "timeline/VideoClip.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>

#include <algorithm>
#include <map>
#include <set>

namespace rt::talk {
namespace {
constexpr auto tag = "rtt/";
constexpr auto movieTrack = "RTT Opening";
constexpr auto overlayTrack = "RTT Transitions";
constexpr auto musicTrack = "RTT Music";
constexpr auto soundTrack = "RTT Theme";
constexpr auto folderKey = "AudioSync/roundtableAssets";
constexpr int64_t fade = kTicksPerSecond / 2;
constexpr float bed = 0.06309573f; // -24 dB

QString key(const std::string& text)
{
    return QString::fromStdString(text).simplified().toUpper();
}

QString section(const std::string& name)
{
    const auto s = key(name);
    if (s == "GACHA FORECAST") return "FORECAST";
    if (s == "INTRO" || s == "NEWS" || s == "INTERVIEW" || s == "FORECAST" || s == "OUTRO")
        return s;
    return {};
}

QString nearbyAssets(const QString& file)
{
    if (file.isEmpty()) return {};
    QDir dir = QFileInfo(file).absoluteDir();
    do {
        if (dir.exists("UNIVERSAL ASSETS")) return dir.absoluteFilePath("UNIVERSAL ASSETS");
    } while (dir.cdUp());
    return {};
}

QString findAssets(const QString& project, const audiosync::ExportPlan& plan)
{
    auto folder = nearbyAssets(project);
    if (!folder.isEmpty()) return folder;
    std::set<std::string> checked;
    for (const auto& a : plan.audio) {
        if (!checked.insert(a.sourceFile).second) continue;
        folder = nearbyAssets(QString::fromStdString(a.sourceFile));
        if (!folder.isEmpty()) return folder;
    }
    return QSettings().value(folderKey).toString();
}

// Source ranges [in, out) in 48 kHz ticks. Each jump from an out point
// back to an in point is an edit in a finished episode. Keep the source
// ticks intact: the trims are not necessarily whole video frames.
struct Trim {
    int64_t in, out;
};
struct Music {
    const char* file;
    int64_t length;
    std::vector<Trim> lead, loop;

    Trim part(size_t index) const {
        return index < lead.size() ? lead[index] : loop[(index - lead.size()) % loop.size()];
    }
};
// June's uninterrupted intro, then the news and interview cuts from September.
const Music intro{"INTRO", 3899518, {{33600, 3595200}}, {{904548, 3595200}}};
const Music news{"GACHA FORECAST", 4957438, {{28028, 4618428}}, {{711553, 4209153}}};
const Music interview{"INTERVIEW", 3776638, {{14400, 3665600}}, {{0, 3665600}}};
// September and October both start the first long repeat one frame longer.
// The following five-cut phrase then cycles without that extra frame.
constexpr Trim shortForecast{2258434, 2752834};
constexpr Trim longForecast{2181674, 2752874};
const Music forecast{"MARIAN FORECAST V2", 7607038,
    {{573144, 797144}, shortForecast, {2181674, 2754474}, longForecast, longForecast, longForecast},
    {shortForecast, longForecast, longForecast, longForecast, longForecast}};
const Music outro{"CROWN OUTRO SONG", 7286398,
    {{341445, 1168645}, {400645, 1178245}}, {{400645, 1199045}}};

QString media(const Clip& clip)
{
    if (auto* v = dynamic_cast<const VideoClip*>(&clip)) return QString::fromStdString(v->mediaPath());
    if (auto* a = dynamic_cast<const AudioClip*>(&clip)) return QString::fromStdString(a->mediaPath());
    return {};
}

} // namespace

bool eligible(const std::string& show, const Script* script)
{
    return key(show) == "ROUNDTABLE TALK" && script && !script->isShotScript()
        && std::any_of(script->lines.begin(), script->lines.end(),
                       [](const auto& line) { return !section(line.segment).isEmpty(); });
}

bool generated(const Clip& clip)
{
    return clip.layerId().starts_with(tag) && clip.syncLine() < 0;
}

bool productionTrack(const Track& track)
{
    for (size_t i = 0; i < track.clipCount(); ++i)
        if (generated(*track.clip(i))) return true;
    return false;
}

bool chooseLayout(QWidget* parent, Options& options, const QString& project,
                  const Script& script, const audiosync::ExportPlan& plan)
{
    options.assets = findAssets(project, plan);
    QDialog dialog(parent);
    dialog.setWindowTitle("ROUNDTABLE TALK");
    auto* form = new QFormLayout(&dialog);
    auto* mode = new QComboBox;
    mode->addItems({"Build episode", "Dialogue and shots only"});
    form->addRow("Timeline layout", mode);
    auto* movie = new QComboBox;
    movie->addItems({"Marian", "Only One", "Dr. Maria", "No forecast video"});
    form->addRow("Forecast transition", movie);
    auto* bars = new QCheckBox("BAR CROP overlay");
    auto* credits = new QCheckBox("Credits and full-volume outro after OUTRO");
    bars->setChecked(true);
    credits->setChecked(true);
    form->addRow("Extras", bars);
    form->addRow("", credits);
    auto* folder = new QPushButton;
    auto refresh = [&] {
        folder->setText(options.assets.isEmpty() ? "Choose UNIVERSAL ASSETS…" : options.assets);
    };
    refresh();
    QObject::connect(folder, &QPushButton::clicked, &dialog, [&] {
        auto path = QFileDialog::getExistingDirectory(&dialog, "Choose UNIVERSAL ASSETS", options.assets);
        if (!path.isEmpty()) options.assets = path;
        refresh();
    });
    form->addRow("Shared media", folder);
    QObject::connect(mode, &QComboBox::currentIndexChanged, &dialog, [=](int index) {
        movie->setEnabled(index == 0);
        bars->setEnabled(index == 0);
        credits->setEnabled(index == 0);
        folder->setEnabled(index == 0);
    });
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    // Catch missing files before the sequence picker creates a new sequence.
    while (dialog.exec() == QDialog::Accepted) {
        options.enabled = mode->currentIndex() == 0;
        if (!options.enabled) return true;
        options.forecast = static_cast<Forecast>(movie->currentIndex());
        options.bars = bars->isChecked();
        options.credits = credits->isChecked();
        auto preview = plan;
        const auto error = Layout{}.prepare(Timeline{}, script, preview, &options);
        if (error.isEmpty()) {
            QSettings().setValue(folderKey, options.assets);
            return true;
        }
        QMessageBox::warning(parent, "ROUNDTABLE TALK", error);
    }
    return false;
}

QString Layout::prepare(const Timeline& timeline, const Script& script,
                        audiosync::ExportPlan& plan, const Options* options)
{
    if (plan.audio.empty() || script.lines.empty()) return {};
    Options settings = options ? *options : Options{};
    std::set<std::string> existing;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        auto* track = timeline.track(i);
        for (size_t j = 0; j < track->clipCount(); ++j) {
            const auto& c = *track->clip(j);
            if (!generated(c)) continue;
            if (track->isLocked())
                return QString("Unlock %1 to update the episode.").arg(QString::fromStdString(track->name()));
            if (!existing.insert(c.layerId()).second)
                return "An automatic episode clip has been split or duplicated. Sync into a new sequence to keep this cut.";
            if (c.layerId() == "rtt/forecast/only") settings.forecast = Forecast::OnlyOne;
            if (c.layerId() == "rtt/forecast/maria") settings.forecast = Forecast::Maria;
            if (settings.assets.isEmpty()) settings.assets = nearbyAssets(media(c));
        }
    }
    // A hand-edited or legacy sequence has no recipe. Leave its timing policy alone.
    if (existing.empty() && (!settings.enabled || timeline.duration() != 0)) return {};
    if (!existing.empty()) settings.bars = existing.contains("rtt/bars");
    if (existing.contains("rtt/outro/bed/0")) settings.credits = existing.contains("rtt/credits");
    if (existing.contains("rtt/forecast/bed/0") && !existing.contains("rtt/forecast/marian")
        && !existing.contains("rtt/forecast/only") && !existing.contains("rtt/forecast/maria"))
        settings.forecast = Forecast::None;
    if (settings.assets.isEmpty()) settings.assets = findAssets({}, plan);
    if (settings.assets.isEmpty()) return "Choose the show's UNIVERSAL ASSETS folder to build the episode.";
    const QDir root(settings.assets);

    auto video = [&](const std::string& role, const char* track, const QString& file,
                     int64_t start, int64_t duration, int64_t length, int64_t in, int64_t out) {
        auto clip = std::make_unique<VideoClip>(root.absoluteFilePath(file).toStdString());
        clip->setLabel(QFileInfo(file).completeBaseName().toStdString());
        clip->setLayerId(tag + role);
        clip->setSourceResolution(1920, 1080);
        clip->setSourceFps(length ? 60000.0 / 1001 : 25);
        clip->setSourceDuration(length);
        clip->setTimelineIn(start);
        clip->setDuration(duration);
        cues.push_back({track, std::move(clip), in, out});
    };
    auto audio = [&](const std::string& role, const char* track, const QString& file,
                     int64_t start, int64_t duration, int64_t source, int64_t length,
                     float level, int64_t in, int64_t out) {
        auto clip = std::make_unique<AudioClip>(root.absoluteFilePath(file).toStdString());
        clip->setLabel(QFileInfo(file).completeBaseName().toStdString());
        clip->setLayerId(tag + role);
        clip->setTimelineIn(start);
        clip->setDuration(duration);
        clip->setSourceIn(source);
        clip->setSourceDuration(length);
        clip->volume().setDefaultValue(level);
        clip->setFadeInDuration(std::min(duration / 2, in));
        clip->setFadeOutDuration(std::min(duration / 2, out));
        cues.push_back({track, std::move(clip)});
    };

    // Walk actual kept ranges, including cuts within one take. Unknown
    // headings (e.g. a trailer within NEWS) continue the current section.
    std::map<int, QString> byLine;
    QString current;
    for (const auto& line : script.lines) {
        auto name = section(line.segment);
        if (!name.isEmpty()) current = name;
        byLine[line.lineNumber] = current;
    }
    struct Span { QString name; int64_t start, end; };
    std::vector<Span> spans;
    int64_t cursor = 0;
    plan.groups.clear();
    const int first = script.lines.front().lineNumber;
    const bool opening = plan.audio.front().line == first && key(plan.audio.front().character) == "CHIME"
        && std::any_of(plan.audio.begin(), plan.audio.end(), [&](const auto& a) {
            return a.line != first && byLine[a.line] == "INTRO";
        });
    if (opening) chimeLine = first;
    for (auto& range : plan.audio) {
        const auto name = range.line == chimeLine ? QString("CHIME") : byLine[range.line];
        const bool boundary = spans.empty() || spans.back().name != name;
        if (boundary) {
            if (name == "INTRO" && opening && spans.size() == 1) {
                // Start the movie under Chime. A longer read can extend
                // the duck, but keep the last second clear for the flash.
                const auto start = std::max<int64_t>(0, cursor - secondsToTicks(42));
                const auto cut = start + 2064000;
                const QString file = "VIDEO/CROWN AND CREW OPENING.mp4";
                video("opening", movieTrack, file, start, cut - start, 2098176, 0, 0);
                audio("duck", soundTrack, file, start, cursor - start, 0, 2098176, 0.12589254f, 0, 0);
                audio("theme", soundTrack, file, cursor, start + 2097600 - cursor,
                      cursor - start, 2098176, 1, 0, fade);
                const auto white = AppPaths::assets() / "presets/timeline-white.png";
                video("flash", overlayTrack, QString::fromStdString(pathToUtf8(white)),
                      cut - 30400, 46400, 0, 26582, 11483);
                cursor = cut;
            }
            if (name == "FORECAST" && settings.forecast != Forecast::None) {
                if (settings.forecast == Forecast::Marian) {
                    video("forecast/marian", overlayTrack, "VIDEO/MARIAN FORECAST INTRO_H264.mp4",
                          cursor, 507200, 561361, 0, fade);
                    audio("forecast/lead", musicTrack, "AUDIO/MUSIC/MARIAN FORECAST V2.wav",
                          cursor, 483200, 88612, forecast.length, 0.70794578f, 0, 0);
                    cursor += 483200;
                } else {
                    const bool maria = settings.forecast == Forecast::Maria;
                    const QString file = maria ? "VIDEO/dr maria forecast.mp4" : "VIDEO/ONLYONE FORECAST INTRO_H264.mp4";
                    const int64_t duration = maria ? 468876 : 484800;
                    video(maria ? "forecast/maria" : "forecast/only", overlayTrack, file,
                          cursor, duration, 771971, 0, fade);
                    audio("forecast/lead", soundTrack, file, cursor, duration, 0, 771971,
                          maria ? 1.5848932f : 1.f, 0, fade);
                    cursor += duration - fade;
                }
            }
            spans.push_back({name, cursor, cursor});
        }
        range.timelineIn = cursor;
        if (boundary || plan.groups.back().character != range.character)
            plan.groups.push_back({range.character, range.line, cursor, 0});
        plan.groups.back().totalDuration += range.duration;
        cursor += range.duration;
        spans.back().end = cursor;
    }

    std::set<QString> seen;
    for (const auto& span : spans) {
        if (span.name.isEmpty() || span.name == "CHIME") continue;
        if (!seen.insert(span.name).second)
            return QString("The script returns to %1. Use one heading per section or sync dialogue and shots only.").arg(span.name);
        const Music& m = span.name == "INTRO" ? intro : span.name == "NEWS" ? news :
                         span.name == "INTERVIEW" ? interview : span.name == "FORECAST" ? forecast : outro;
        const auto role = span.name.toLower().toStdString() + "/bed/";
        const auto file = QString("AUDIO/MUSIC/%1.wav").arg(m.file);
        const bool marian = span.name == "FORECAST" && settings.forecast == Forecast::Marian;
        size_t index = 0;
        for (auto at = span.start; at < span.end; ++index) {
            const auto trim = m.part(index);
            const auto duration = std::min(span.end - at, trim.out - trim.in);
            audio(role + std::to_string(index), musicTrack, file, at, duration,
                  trim.in, m.length, bed,
                  index || marian ? 0 : fade, at + duration == span.end ? fade : 0);
            at += duration;
        }
    }
    if (settings.credits && spans.back().name == "OUTRO") {
        video("credits", overlayTrack, "GFX/CREDITS.png", cursor, 1291200, 0, fade, 0);
        audio("credits/music", soundTrack, "AUDIO/MUSIC/CROWN OUTRO SONG.wav",
              cursor, 1291200, 1884284, outro.length, 1, fade, fade);
        cursor += 1291200;
    }
    if (settings.bars) video("bars", "RTT Bars", "GFX/BAR CROP.png", 0, cursor, 0, 0, 0);

    std::set<QString> checked;
    QStringList missing;
    for (const auto& cue : cues) {
        const auto path = media(*cue.clip);
        if (!existing.contains(cue.clip->layerId()) && checked.insert(path).second && !QFileInfo(path).isFile())
            missing << path;
    }
    if (!missing.isEmpty())
        return "Missing ROUNDTABLE TALK media. Check UNIVERSAL ASSETS or sync dialogue and shots only.\n\n"
               + missing.join('\n');
    return {};
}

void Layout::apply(Timeline& timeline) const
{
    if (cues.empty()) return;
    std::map<std::string, Track*> tracks;
    std::map<std::string, std::pair<Track*, Clip*>> old;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        auto* track = timeline.track(i);
        for (size_t j = 0; j < track->clipCount(); ++j) {
            auto* c = track->clip(j);
            if (!generated(*c)) continue;
            tracks[track->name()] = track;
            old[c->layerId()] = {track, c};
        }
    }
    auto dissolve = [](Track& t, Clip& c, int64_t in, int64_t out) {
        if (in) t.addTransition({TransitionType::CrossDissolve, in, 0, 0, c.id(), c.timelineIn()});
        if (out) t.addTransition({TransitionType::CrossDissolve, out, 0, c.id(), 0, c.timelineOut()});
    };
    Clip* duck = nullptr;
    Clip* theme = nullptr;
    Track* themeTrack = nullptr;
    Clip* forecastLead = nullptr;
    Track* forecastTrack = nullptr;
    for (const auto& cue : cues) {
        const auto& key = cue.clip->layerId();
        auto*& track = tracks[cue.track];
        Clip* clip = nullptr;
        if (auto it = old.find(key); it != old.end()) {
            // Keep relinks, gain, effects and clip identity on re-export.
            track = it->second.first;
            clip = it->second.second;
            // A former last loop can become a middle loop and vice versa.
            // Only move the standard fades. Keep hand-set durations.
            if (auto* audio = dynamic_cast<AudioClip*>(clip); audio && cue.clip->isAudio()) {
                const auto& next = static_cast<const AudioClip&>(*cue.clip);
                const auto previousFade = std::min(fade, clip->duration() / 2);
                if (audio->fadeInDuration() == previousFade)
                    audio->setFadeInDuration(next.fadeInDuration());
                if (!audio->fadeOutDuration() || audio->fadeOutDuration() == previousFade)
                    audio->setFadeOutDuration(next.fadeOutDuration());
            }
            clip->setDuration(cue.clip->duration());
            if (key == "rtt/theme" || key.find("/bed/") != std::string::npos)
                clip->setSourceIn(cue.clip->sourceIn());
            track->moveClip(track->findClipIndexById(clip->id()), cue.clip->timelineIn());
            old.erase(it);
        } else {
            if (!track) {
                if (cue.clip->isAudio()) track = timeline.addAudioTrack(cue.track);
                else if (cue.track == movieTrack) track = timeline.addVideoTrack(cue.track);
                else track = timeline.insertTrack(timeline.captionTrack() ? 1 : 0,
                    std::make_unique<Track>(TrackType::Video, cue.track));
            }
            clip = track->addClip(cue.clip->clone());
            dissolve(*track, *clip, cue.fadeIn, cue.fadeOut);
        }
        if (key == "rtt/duck") duck = clip;
        if (key == "rtt/theme") { theme = clip; themeTrack = track; }
        if (key == "rtt/forecast/lead" && cue.track == musicTrack) {
            forecastLead = clip;
            forecastTrack = track;
        }
        if (key == "rtt/forecast/bed/0" && forecastLead) {
            // Earlier assemblies placed the lead on the theme track.
            // Both halves must share a track for the volume crossfade.
            if (forecastTrack != track)
                track->addClip(forecastTrack->removeClipById(forecastLead->id()));
            track->addTransition({TransitionType::CrossDissolve, std::min(fade, clip->duration()),
                                  0, forecastLead->id(), clip->id(), clip->timelineIn()});
        }
    }
    for (const auto& [role, ref] : old) ref.first->removeClipById(ref.second->id());
    if (duck && theme && themeTrack)
        themeTrack->addTransition({TransitionType::CrossDissolve, std::min(fade, duck->duration()),
                                   0, duck->id(), theme->id(), theme->timelineIn()});
    if (chimeLine < 0) return;
    for (size_t i = 0; i < timeline.trackCount(); ++i) {
        auto* t = timeline.track(i);
        if (t->type() != TrackType::Video) continue;
        for (size_t j = 0; j < t->clipCount(); ++j) {
            auto* c = t->clip(j);
            if (c->syncLine() == chimeLine) dissolve(*t, *c, 0, std::min(fade, c->duration()));
        }
    }
}

} // namespace rt::talk
