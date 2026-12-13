#pragma once
#include <QByteArray>
#include <QtEndian>

namespace studio2::layouts {
// Older workspace exports stored the QSettings @ByteArray(...) itself
// as UTF-16LE inside another byte array. Normal Qt binary states pass through.
inline QByteArray dockBytes(const QByteArray &raw) {
    if (raw.size()<44 || raw.size()>2*1024*1024+24 || raw.size()%2 ||
        raw.at(0)!='@' || raw.at(1)!=0) return raw;
    QByteArray single(raw.size()/2, Qt::Uninitialized);
    for (qsizetype i=0; i<single.size(); ++i) {
        if (raw.at(i*2+1)!=0) return raw;
        single[i]=raw.at(i*2);
    }
    if (!single.startsWith("@ByteArray(") || !single.endsWith(')')) return raw;
    auto body=single.sliced(11,single.size()-12);
    if (qFromBigEndian<quint32>(body.constData())!=255 ||
        qFromBigEndian<quint32>(body.constData()+4)>4) return raw;
    return body;
}
}
