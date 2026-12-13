#pragma once
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/AudioClip.h"
#include "VoiceFiles.h"
#include <QtWidgets>
#include <cmath>

namespace studio2 {
inline QStringList timingReads(const rt::Timeline &timeline,double start,double end) {
    QStringList labels;
    const auto from=std::llround(start*48000);
    const auto to=end>0?std::llround(end*48000):timeline.duration();
    bool solo=false;
    for(size_t i=0;i<timeline.trackCount();++i) {
        auto t=timeline.track(i);
        if(t->type()==rt::TrackType::Audio && t->isSoloed() && !t->isDivider()) solo=true;
    }
    for(size_t i=0;i<timeline.trackCount();++i) {
        auto t=timeline.track(i);
        if(t->type()!=rt::TrackType::Audio || t->isMuted() || t->isDivider() || (solo&&!t->isSoloed())) continue;
        for(size_t n=0;n<t->clipCount();++n) {
            auto c=dynamic_cast<const rt::AudioClip*>(t->clip(n));
            if(!c || !c->isEnabled() || c->timelineOut()<=from || c->timelineIn()>=to) continue;
            auto path=QDir::fromNativeSeparators(QString::fromStdString(c->mediaPath()));
            if(c->label().starts_with("[Temp voice]") ||
               path.contains("TimingVoices/",Qt::CaseInsensitive) ||
               !review::voice::timingIdentity(path).isEmpty()) {
                labels.append(QString::fromStdString(c->label())+
                    QString("  (%1 s)").arg(c->timelineIn()/48000.0,0,'f',2));
            }
        }
    }
    return labels;
}
template<typename Config>
bool confirmTimingReads(QWidget *parent,const rt::Timeline &timeline,const Config &config) {
    if(!config.includeAudio && !config.audioOnly) return true;
    auto reads=timingReads(timeline,config.audioConfig.startTime,config.audioConfig.endTime);
    if(reads.empty()) return true;
    QMessageBox prompt(QMessageBox::Warning,"Temporary voices in export",
        QString("The selected range includes %1 temporary voice clip(s).").arg(reads.size()),
        QMessageBox::Cancel,parent);
    prompt.setInformativeText("Review the lines in Details or continue with the timing audio.");
    prompt.setDetailedText(reads.join("\n"));
    auto proceed=prompt.addButton("Include temporary voices",QMessageBox::AcceptRole);
    prompt.setDefaultButton(QMessageBox::Cancel);
    prompt.exec();
    return prompt.clickedButton()==proceed;
}
}
