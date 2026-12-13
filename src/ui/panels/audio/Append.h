#pragma once
#include "audiosync/ExportPlan.h"
#include "timeline/DialogueClip.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include <set>
#include <limits>
#include <map>
#include <algorithm>

namespace studio2 {
using namespace rt;

struct NewLineLink {
    int anchor;
    std::string key;
};
using NewLineLinks = std::map<int,NewLineLink>;

// Manual placements are deliberately unlinked. An ordinary re-sync must
// never mistake these copies for the original performance.
inline int append(Timeline &timeline, const audiosync::ExportPlan &plan,
                  const audiosync::PlaceGroupVisualsFn &place, bool placeholder=false,
                  const NewLineLinks *newLines=nullptr) {
    if (plan.audio.empty()) return 0;
    int64_t end = 0;
    for(size_t i=0; i<timeline.trackCount(); ++i) {
        auto t=timeline.track(i);
        for(size_t j=0; j<t->clipCount(); ++j)
            end=std::max(end, t->clip(j)->timelineOut());
    }
    // Validate every kept range before modifying the detached edit.
    const auto room = std::numeric_limits<int64_t>::max() - end;
    for (const auto &range: plan.audio) {
        if (range.sourceFile.empty() || range.timelineIn<0 || range.sourceIn<0 ||
            range.duration <= 0 || range.duration > room - range.timelineIn) return 0;
    }
    if(newLines) {
        for(const auto &range:plan.audio)
            if(!newLines->contains(range.line)) return 0;
        for(const auto &group:plan.groups)
            if(!newLines->contains(group.firstLine)) return 0;
    }
    std::map<std::string, Track*> tracks;
    for(const auto &range: plan.audio) {
        auto &track=tracks[range.character];
        if(!track) {
            const auto name=(placeholder || newLines)?(range.character.empty()?std::string("VO"):range.character):
                (range.character.empty()?std::string("Retakes"):"Retakes - "+range.character);
            for (size_t i=0;i<timeline.trackCount();++i) {
                auto t=timeline.track(i);
                if (t->type()==TrackType::Audio && !t->isDivider() && !t->isLocked() && t->name()==name) {
                    track=t;
                    break;
                }
            }
            if(!track) track=timeline.addAudioTrack(name);
        }
        auto clip=std::make_unique<DialogueClip>(range.sourceFile);
        clip->setTimelineIn(end+range.timelineIn);
        clip->setSourceIn(range.sourceIn);
        clip->setSourceDuration(range.sourceDuration);
        clip->setDuration(range.duration);
        clip->setLabel(placeholder?"[Temp voice] Line "+std::to_string(range.line):range.label);
        if(newLines) {
            const auto &link=newLines->at(range.line);
            clip->setSyncLine(link.anchor);
            clip->dialogueKey=link.key;
        } else clip->setSyncLine(placeholder?range.line:-1);
        track->addClip(std::move(clip));
    }
    for(auto group : plan.groups) {
        if(newLines) group.firstLine=newLines->at(group.firstLine).anchor;
        else if(!placeholder) group.firstLine=-1;
        group.timelineStart+=end;
        place(group);
    }
    return static_cast<int>(plan.audio.size());
}

inline std::set<int> linkedLines(const Timeline &timeline) {
    std::set<int> lines;
    for (size_t ti=0;ti<timeline.trackCount();++ti) {
        const auto t=timeline.track(ti);
        for(size_t ci=0;ci<t->clipCount();++ci) {
            int line=t->clip(ci)->syncLine();
            if(line>=0) lines.insert(line);
        }
    }
    return lines;
}
}
