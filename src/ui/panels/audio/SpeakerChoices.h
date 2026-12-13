#pragma once
#include "audiosync/Speakers.h"
#include "panels/audio/AudioSessionStore.h"
#include <QCryptographicHash>
#include <QSettings>
#include <QString>

// Preferences for matching a recording, separate from the actual matches in an RTP.
// Scope to this exact script and media path. Reloading a revised script starts fresh.
namespace studio2 {
class SpeakerChoices {
    QSettings settings{QSettings::IniFormat,QSettings::UserScope,"ROUNDTABLE","Speakers"};
    static QString digest(const QByteArray &data) {
        return QString::fromLatin1(QCryptographicHash::hash(data,QCryptographicHash::Sha256).toHex());
    }
public:
    explicit SpeakerChoices(const rt::ScriptSession& session) {
        settings.beginGroup(digest(QByteArray::fromStdString(session.sourceUrl)+'\0'+
                                   QByteArray::fromStdString(session.rawContent)));
    }
    QString get(const QString &file) const {
        return settings.value(digest(file.toUtf8())).toString();
    }
    void set(const QString &file,const QString &speaker) {
        const auto key=digest(file.toUtf8());
        if(speaker.isEmpty()) settings.remove(key);
        else settings.setValue(key,speaker);
    }
    static rt::audiosync::Speakers assignments(const rt::ScriptSession &session) {
        rt::audiosync::Speakers selected;
        if(!session.script || session.script->isShotScript()) return selected;
        SpeakerChoices choices(session);
        const auto &names=session.script->characters;
        for(const auto &path:session.audioPaths) {
            auto name=choices.get(QString::fromStdString(path)).toStdString();
            if(!name.empty() && std::find(names.begin(),names.end(),name)!=names.end())
                selected.emplace(path,std::move(name));
        }
        return selected;
    }
};
}
