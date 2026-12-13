#pragma once
#include "timeline/DialogueClip.h"
#include "Append.h"
#include "VoiceFiles.h"

namespace studio2 {
// A retake changes the reading, never the order or labels of the edit.
// Keep its original syncLine as the shot group anchor until full re-sync.
inline std::string dialogueIdentity(rt::ScriptLine line) {
    line.lineNumber=0;
    return review::voice::key({},line).toStdString();
}
struct DialogueLinks {
    std::map<int,std::string> byNumber;
    std::map<std::string,int> occurrences;
    std::map<std::string,std::vector<int>> existing;
    std::set<int> tagged;
    explicit DialogueLinks(const Timeline &timeline,const rt::Script *script) {
        if(script) for(const auto &line:script->lines) {
            const auto key=dialogueIdentity(line);
            ++occurrences[key];
            if(!byNumber.emplace(line.lineNumber,key).second) byNumber[line.lineNumber].clear();
        }
        for(size_t ti=0;ti<timeline.trackCount();++ti) {
            auto track=timeline.track(ti);
            for(size_t ci=0;ci<track->clipCount();++ci) {
                auto take=dynamic_cast<const DialogueClip*>(track->clip(ci));
                if(!take || take->syncLine()<0 || take->dialogueKey.empty()) continue;
                existing[take->dialogueKey].push_back(take->syncLine());
                tagged.insert(take->syncLine());
            }
        }
    }
    int target(int line) const {
        const auto key=byNumber.find(line);
        if(key!=byNumber.end() && !key->second.empty()) {
            auto it=existing.find(key->second);
            if(it!=existing.end()) {
                if(occurrences.at(key->second)!=1 || it->second.size()!=1) return -1;
                return it->second.front();
            }
        }
        // Older projects have no recorded identity. Keep the legacy speaker
        // and number checks, but never fall back over a different tagged line.
        return tagged.contains(line)?-1:line;
    }
};
// Existing cuts keep their anchors. A script insertion can use a number
// already held by a different line that has moved later in the script.
inline NewLineLinks newLineLinks(const Timeline &timeline, const rt::Script *script,
                                 const std::vector<const SyncClip*> &confirmed) {
    if(!script || confirmed.empty()) return {};
    const DialogueLinks links(timeline,script);
    const auto used=linkedLines(timeline);
    std::set<int> moved;
    int highest=used.empty()?0:*used.rbegin();
    for(const auto &[number,key]:links.byNumber) {
        highest=std::max(highest,number);
        const auto target=links.target(number);
        if(target>=0 && target!=number) moved.insert(target);
    }
    NewLineLinks result;
    for(const auto *take:confirmed) {
        const auto line=take->scriptLineNumber;
        const auto entry=links.byNumber.find(line);
        if(line<0 || entry==links.byNumber.end() || entry->second.empty()) continue;
        const auto &key=entry->second;
        if(links.occurrences.at(key)!=1 || links.existing.contains(key)) continue;
        if(used.contains(line) && !moved.contains(line)) continue;
        // Split takes cannot subsequently be replaced as a single linked take.
        if(audiosync::effectiveRanges(*take).size()!=1) continue;
        int anchor=line;
        if(used.contains(line)) {
            if(highest==std::numeric_limits<int>::max()) continue;
            anchor=++highest;
        }
        result.emplace(line,NewLineLink{anchor,key});
    }
    return result;
}

inline void markDialogue(Timeline &timeline,const rt::Script *script,const audiosync::ExportPlan &plan) {
    if(!script) return;
    std::set<int> changed;
    for(const auto &range:plan.audio) changed.insert(range.line);
    const DialogueLinks links(timeline,script);
    for(size_t ti=0;ti<timeline.trackCount();++ti) {
        auto track=timeline.track(ti);
        for(size_t ci=0;ci<track->clipCount();++ci) {
            auto take=dynamic_cast<DialogueClip*>(track->clip(ci));
            if(!take || !changed.contains(take->syncLine())) continue;
            const auto it=links.byNumber.find(take->syncLine());
            take->dialogueKey=it==links.byNumber.end()?std::string{}:it->second;
        }
    }
}
}
