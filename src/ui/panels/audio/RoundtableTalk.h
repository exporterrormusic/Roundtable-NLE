#pragma once

#include "audiosync/ExportPlan.h"
#include "timeline/Clip.h"
#include <QString>
#include <memory>
#include <vector>

class QWidget;

namespace rt {
class Track;

namespace talk {

enum class Forecast { Marian, OnlyOne, Maria, None };

struct Options {
    QString assets;
    Forecast forecast{Forecast::Marian};
    bool enabled{true};
    bool bars{true};
    bool credits{true};
};

bool eligible(const std::string& show, const Script* script);
bool chooseLayout(QWidget* parent, Options& options, const QString& project,
                  const Script& script, const audiosync::ExportPlan& plan);
bool generated(const Clip& clip);
bool productionTrack(const Track& track);

/// Plan the inserts before touching the timeline. The ordinary sync still
/// owns dialogue, character groups, retakes and undo.
struct Layout {
    int chimeLine{-1};
    struct Cue {
        std::string track;
        std::unique_ptr<Clip> clip;
        int64_t fadeIn{}, fadeOut{};
    };
    std::vector<Cue> cues;

    QString prepare(const Timeline& timeline, const Script& script,
                    audiosync::ExportPlan& plan, const Options* options);
    void apply(Timeline& timeline) const;
};

} // namespace talk
} // namespace rt
