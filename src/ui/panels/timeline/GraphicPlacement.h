#pragma once
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/GraphicClip.h"
#include "command/CommandStack.h"
#include "command/CompoundCommand.h"
#include "command/commands/TrackCommands.h"
#include "command/commands/ClipCommands.h"

namespace studio2 {
// A free-standing text layer belongs above the picture and below pinned captions.
// Explicit clicks on a particular track keep using that track's gap and lock rules.
inline size_t graphicsIndex(const rt::Timeline &timeline) {
    size_t index=0;
    while(index<timeline.trackCount() && timeline.track(index)->isCaptionTrack()) ++index;
    return index;
}
inline void insertGraphic(rt::Timeline &timeline,rt::CommandStack *stack,
                          std::unique_ptr<rt::GraphicClip> clip) {
    using namespace rt;
    size_t n=1;
    for(size_t i=0;i<timeline.trackCount();++i) {
        auto row=timeline.track(i);
        if(row->type()==TrackType::Video && !row->isCaptionTrack() && !row->isDivider()) ++n;
    }
    const auto position=graphicsIndex(timeline);
    auto row=std::make_unique<Track>(TrackType::Video,"V"+std::to_string(n));
    if(!stack) {
        row->addClip(std::move(clip));
        timeline.insertTrack(position,std::move(row));
        return;
    }
    auto edit=std::make_unique<CompoundCommand>("Add Text Layer");
    auto add=std::make_unique<AddTrackCommand>(&timeline,std::move(row),position);
    add->execute();
    auto track=add->track();
    edit->addExecuted(std::move(add));
    auto place=std::make_unique<AddClipCommand>(track,std::move(clip));
    place->execute();
    edit->addExecuted(std::move(place));
    stack->pushWithoutExecute(std::move(edit));
}
}
