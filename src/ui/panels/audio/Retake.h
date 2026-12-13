#pragma once
#include "Append.h"
#include "DialogueLinks.h"
#include <QString>
#include <QFileInfo>
#include <cmath>

namespace studio2 {
// A partial retake operates on the current edit's time coordinates. Unlike
// a full assembly it never re-plans untouched lines from time zero.
struct RetakeReport {
    QString conflict;
    int replaced=0;
    int moved=0;
    int resized=0;
    int64_t delta=0;
    explicit operator bool() const {return conflict.isEmpty() && replaced>0;}
};

inline RetakeReport retake(Timeline &timeline,const audiosync::ExportPlan &plan,bool apply,const rt::Script *script) {
    using Range=audiosync::PlannedAudio;
    struct Item {Track *track; Clip *clip;};
    struct Change {Clip *clip; int64_t start,duration; const Range *audio;};
    struct Cut {int64_t start,end,delta; int line;};
    std::vector<Item> items;
    std::map<int,std::vector<Item>> linked;
    std::map<Clip*,const Range*> replacements;
    std::vector<Cut> cuts;
    std::vector<Change> changes;
    RetakeReport result;
    auto reject=[](QString message){return RetakeReport{message};};
    for(size_t ti=0;ti<timeline.trackCount();++ti) {
        auto t=timeline.track(ti);
        for(size_t ci=0;ci<t->clipCount();++ci) {
            auto c=t->clip(ci);
            items.push_back({t,c});
            if(c->syncLine()>=0 && c->clipType()==ClipType::Audio)
                linked[c->syncLine()].push_back({t,c});
        }
    }
    const DialogueLinks links(timeline,script);
    auto ranges=plan.audio;
    for(auto &range:ranges) {
        const int incoming=range.line;
        auto line=QString("Line %1 — ").arg(incoming);
        range.line=links.target(incoming);
        if(range.line<0) return reject(line+"the dialogue changed or occurs more than once. Check the script and append this take for manual placement.");
        const auto &matches=linked[range.line];
        if(matches.size()!=1) return reject(line+"needs exactly one linked audio clip. Check for missing or split takes.");
        auto [track,base]=matches.front();
        auto *clip=static_cast<AudioClip*>(base);
        const auto path=QString::fromStdString(clip->mediaPath());
        bool matchesVoice=review::voice::matchesLine(path,script,incoming);
        if(!review::voice::timingIdentity(path).isEmpty() && incoming!=range.line && script) {
            matchesVoice=false;
            for(auto entry:script->lines) if(entry.lineNumber==incoming) {
                entry.lineNumber=range.line;
                matchesVoice=review::voice::lineIdentity(entry)==review::voice::timingIdentity(path);
                break;
            }
        }
        if(!matchesVoice)
            return reject(line+"the temporary voice belongs to an earlier script revision. Check the dialogue and place the new take manually.");
        if(track->isLocked()) return reject(line+"the voice track is locked.");
        if(QString::fromStdString(track->name()).compare(QString::fromStdString(range.character.empty()?"VO":range.character),Qt::CaseInsensitive)!=0)
            return reject(line+"the original speaker track does not match this character.");
        if(clip->linkId() || clip->groupId() || clip->speed()!=1.0 ||
           clip->speedRamp().keyframeCount() || clip->effectiveSpeed(0)!=1.0 || clip->audioStreamIndex()!=-1)
            return reject(line+"the take has custom links, speed or stream settings.");
        if(range.duration<=0 || range.sourceIn<0 || range.sourceFile.empty() ||
           !QFileInfo(QString::fromStdString(range.sourceFile)).isFile())
            return reject(line+"the replacement recording or trimmed range is unavailable.");
        if(!replacements.emplace(clip,&range).second)
            return reject(line+"the replacement is split into multiple ranges.");
        const auto delta=range.duration-clip->duration();
        if(delta!=0) cuts.push_back({clip->timelineIn(),clip->timelineOut(),delta,range.line});
    }
    if(replacements.empty()) return reject("Choose at least one linked recording.");
    std::sort(cuts.begin(),cuts.end(),[](const Cut &a,const Cut &b){return a.start<b.start;});
    for(const auto &cut:cuts) {
        if(cut.start<0 || cut.end<=cut.start ||
           (cut.delta>0 && result.delta>std::numeric_limits<int64_t>::max()-cut.delta))
            return reject("A linked range has invalid timing.");
        result.delta+=cut.delta;
    }
    if(!cuts.empty()) {
        const auto first=cuts.front().start;
        for(const auto &m:timeline.markers()) if(m.time>=first)
            return reject("A timeline marker could lose its cue.");
        if((timeline.inPoint()>0 && timeline.inPoint()>=first) ||
           (timeline.outPoint()>0 && timeline.outPoint()>=first))
            return reject("The sequence has a fixed In or Out point in this range.");
        for(size_t ti=0;ti<timeline.trackCount();++ti)
            for(const auto &tr:timeline.track(ti)->transitions())
                if(tr.editPointTick>=first || tr.duration>first-tr.editPointTick)
                    return reject("A transition could move off its edit point.");
    }
    for(auto [track,clip]:items) {
        auto it=replacements.find(clip);
        const Range *audio=it==replacements.end()?nullptr:it->second;
        int64_t shift=0,stretch=0;
        const auto start=clip->timelineIn(),end=clip->timelineOut();
        for(const auto &cut:cuts) {
            if(end<=cut.start) continue;
            const auto trackName=QString::fromStdString(track->name());
            if(track->isLocked()) return reject("A changed duration would affect locked track “"+trackName+"”.");
            if(clip->syncLine()<0 || clip->linkId() || track->isCaptionTrack())
                return reject("A changed duration could move independent media on “"+trackName+"”.");
            if(start>=cut.end) {
                shift+=cut.delta;
                continue;
            }
            if(audio && audio->line==cut.line) continue;
            // Only a complete linked shot covering this performance may stretch.
            // The anchor must still coincide with its original voice clip.
            const auto &anchor=linked[clip->syncLine()];
            if(!clip->isVisual() || start>cut.start || end<cut.end || anchor.size()!=1 ||
               anchor.front().clip->timelineIn()!=start || clip->speed()!=1.0 ||
               clip->speedRamp().keyframeCount())
                return reject(QString("Line %1 crosses another edit or has a split shot.").arg(cut.line));
            stretch+=cut.delta;
        }
        if(!audio && !shift && !stretch) continue;
        if((shift>0 && start>std::numeric_limits<int64_t>::max()-shift) ||
           (stretch>0 && clip->duration()>std::numeric_limits<int64_t>::max()-stretch))
            return reject("No room on the timeline for this change.");
        const auto length=audio?audio->duration:clip->duration()+stretch;
        if(length<=0 || start+shift<0 || start+shift>std::numeric_limits<int64_t>::max()-length)
            return reject("The replacement would create an invalid clip.");
        changes.push_back({clip,start+shift,length,audio});
        if(audio) ++result.replaced;
        if(shift) ++result.moved;
        if(stretch) ++result.resized;
    }
    if(apply) {
        // AudioSync supplies a detached snapshot. No changes until the entire
        // batch passes. The monotone ripple preserves clip order on every track.
        for(auto &change:changes) {
            auto c=change.clip;
            c->setTimelineIn(change.start);
            c->setDuration(change.duration);
            if(auto range=change.audio) {
                auto a=static_cast<AudioClip*>(c);
                if(a->label().starts_with("[Temp voice] Line ") ||
                   a->label()==audiosync::fileNameOf(a->mediaPath())) a->setLabel(range->label);
                a->setMediaPath(range->sourceFile);
                a->setSourceIn(range->sourceIn);
                a->setSourceDuration(range->sourceDuration);
            }
        }
    }
    return result;
}
} // namespace studio2
