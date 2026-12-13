#pragma once
#include "decode/VideoDecoder.h"
#include <QCryptographicHash>
#include <QFileInfo>
#include <iostream>
#include <cmath>

namespace studio2 {
inline QByteArray frameDigest(rt::VideoDecoder &decoder, const rt::DecodedFrame &frame) {
    rt::DecodedFrame cpu;
    const auto *picture=&frame;
    if(frame.isHardware) {
        if(!decoder.transferHardwareFrame(frame,cpu)) return {};
        picture=&cpu;
    }
    if(!picture->width || !picture->height || !picture->data[0]) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for(uint32_t y=0;y<picture->height;++y)
        hash.addData(QByteArrayView(reinterpret_cast<const char*>(picture->data[0]+y*picture->linesize[0]),picture->width));
    return hash.result();
}

inline int checkFrames(QString path) {
    const auto file=std::filesystem::path(QFileInfo(path).absoluteFilePath().toStdWString());
    int errors=0;
    for(bool software:{true,false}) {
        rt::VideoDecoder linear,random;
        if(!linear.open(file,software) || !random.open(file,software)) return 3;
        const auto fps=linear.info().fps;
        if(fps<=0) return 4;
        int previous=-1;
        for(int target:{0,1,5,17,21,24,30,47,59,60,61,73,95,96,119}) {
            rt::DecodedFrame expected,actual;
            while(previous<target) {
                if(!linear.decodeNext(expected)) return 5;
                ++previous;
            }
            if(!random.seek(target/fps,rt::SeekMode::Precise) || !random.decodeNext(actual)) return 6;
            auto a=frameDigest(linear,expected);
            bool equal=!a.isEmpty() && a==frameDigest(random,actual);
            if(!equal || std::llround(expected.timestamp*fps)!=target || std::llround(actual.timestamp*fps)!=target) {
                if(errors<5) std::cerr<<"frame "<<target<<" sequential "<<expected.timestamp*fps
                    <<" seek "<<actual.timestamp*fps<<" pixels equal "<<equal<<std::endl;
                ++errors;
            }
        }
    }
    std::cout<<"Frame comparisons 30, errors "<<errors<<std::endl;
    return errors?1:0;
}
}
