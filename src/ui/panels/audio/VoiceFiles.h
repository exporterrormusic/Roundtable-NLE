#pragma once
#include <QtCore>
#include <QtEndian>
#include "ai/ScriptMatcher.h"

namespace review::voice {
inline QString digest(const QByteArray &data) {
    return QString::fromLatin1(QCryptographicHash::hash(data,QCryptographicHash::Sha256).toHex());
}

// Paths inside a portable installation stay stable when its parent moves.
inline QString projectFolder(const QString &home,const QString &project) {
    if(project.isEmpty()) return {};
    auto id=QDir(home).relativeFilePath(QFileInfo(project).absoluteFilePath());
    if(id.startsWith("../")) id=QFileInfo(project).absoluteFilePath();
    return QDir(home).filePath("data/TimingVoices/"+digest(id.toCaseFolded().toUtf8()).left(24));
}
inline QString key(QString script,const rt::ScriptLine &line) {
    QByteArray encoded;
    QDataStream stream(&encoded,QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_5);
    stream<<script<<qint32(line.lineNumber)<<QString::fromStdString(line.segment)
        <<QString::fromStdString(line.character)<<QString::fromStdString(line.dialogue);
    return digest(encoded);
}
inline bool save(const QString &path,const QByteArray &bytes) {
    if(path.isEmpty() || bytes.isEmpty() || !QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QSaveFile out(path);
    return out.open(QIODevice::WriteOnly) && out.write(bytes)==bytes.size() && out.commit();
}
inline QByteArray audio(const QString &file) {
    QFile input(file);
    if(!input.open(QIODevice::ReadOnly) || input.size()<44 || input.size()>64*1024*1024) return {};
    const auto bytes=input.readAll();
    if(!bytes.startsWith("RIFF") || bytes.sliced(8,4)!="WAVE") return {};
    return bytes;
}
// Placed files are immutable. Regenerating or removing a draft must never
// change a timeline clip, including clips retained in the undo history.
// The label is editable and Collect Media relocates the audio. Keep both
// the timing marker and the line's identity on the placed media itself.
inline QString timingIdentity(const QString &path) {
    static const QRegularExpression pattern(
        R"(^rt-timing-([a-f0-9]{24})-[a-f0-9]{32}\.wav$)",QRegularExpression::CaseInsensitiveOption);
    return pattern.match(QFileInfo(path).fileName()).captured(1).toLower();
}
inline QString lineIdentity(const rt::ScriptLine &line) {
    return key({},line).left(24);
}
inline bool matchesLine(const QString &path,const rt::Script *script,int number) {
    const auto identity=timingIdentity(path);
    if(identity.isEmpty()) return true; // Existing projects have no fingerprint.
    if(!script) return false;
    int found=0;
    for(const auto &line:script->lines) if(line.lineNumber==number) {
        if(identity!=lineIdentity(line)) return false;
        ++found;
    }
    return found==1;
}
inline QString pin(const QString &folder,const QString &source,const rt::ScriptLine &line) {
    if(folder.isEmpty()) return {};
    const auto bytes=audio(source);
    if(bytes.isEmpty()) return {};
    const auto path=folder+"/placed/rt-timing-"+lineIdentity(line)+"-"+digest(bytes).left(32)+".wav";
    if(QFileInfo::exists(path)) return audio(path)==bytes?path:QString{};
    return save(path,bytes)?path:QString{};
}
}
