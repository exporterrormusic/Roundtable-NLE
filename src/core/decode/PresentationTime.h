#pragma once
#include <cmath>
namespace studio2 {
// Some MP4 edit lists report an average computed from a duration one
// picture short. Only use the nominal rate if the complete decode index
// agrees with it, including the last packet. Leave other edits alone.
inline void restoreIndexedRate(AVStream *vs, rt::VideoStreamInfo &info) {
    if(info.isVFR || info.containerFormat.find("mp4")==std::string::npos ||
       vs->start_time<=0 || vs->duration<=0 || vs->nb_frames<4 ||
       vs->nb_frames!=avformat_index_get_entries_count(vs) ||
       vs->r_frame_rate.num<=0 || vs->r_frame_rate.den<=0 ||
       vs->time_base.num<=0 || vs->time_base.den<=0) return;
    const double rate=av_q2d(vs->r_frame_rate);
    const double ticks=1.0/(rate*av_q2d(vs->time_base));
    const double offset=vs->start_time/ticks;
    if(ticks<2 || offset<0.95 || offset>16.05 || std::abs(offset-std::round(offset))>=0.05 ||
       std::abs(vs->duration-(vs->nb_frames-1)*ticks)>1.0 ||
       std::abs(vs->duration*av_q2d(vs->time_base)*info.fps-vs->nb_frames)>0.01) return;
    const auto *first=avformat_index_get_entry(vs,0);
    if(!first || first->timestamp==AV_NOPTS_VALUE) return;
    for(int i=1;i<vs->nb_frames;++i) {
        const auto *entry=avformat_index_get_entry(vs,i);
        if(!entry || entry->timestamp==AV_NOPTS_VALUE ||
           std::abs(double(entry->timestamp)-double(first->timestamp)-i*ticks)>1.0) return;
    }
    info.fps=rate;
    info.duration=vs->nb_frames/rate;
}
// Our source indices start at the first picture, regardless of the decode
// lead of an MP4. Preserve native PTS values for FFmpeg and packet inspection.
// Only normalize a small, integral positive offset on constant-rate video.
// Larger edit-list offsets, VFR and non-MP4 timestamp policies stay unchanged.
inline int64_t pictureOrigin(const AVFormatContext *ctx,const rt::VideoStreamInfo &info) {
    if(!ctx || info.videoStreamIndex<0 || static_cast<unsigned>(info.videoStreamIndex)>=ctx->nb_streams ||
       info.isVFR || info.fps<=0.0 || info.containerFormat.find("mp4")==std::string::npos)
        return 0;
    const auto *stream=ctx->streams[info.videoStreamIndex];
    if(!stream || stream->start_time<=0) return 0;
    const double frames=stream->start_time*av_q2d(stream->time_base)*info.fps;
    return frames>=0.95 && frames<=16.05 && std::abs(frames-std::round(frames))<0.05
        ?stream->start_time:0;
}
}
