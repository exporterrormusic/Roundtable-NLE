#pragma once
#include "WorkingCopy.h"
#include "panels/audio/AudioSync.h"
#include "project/ProjectSerializer.h"
#include "project/Project.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/AudioClip.h"
#include "timeline/VideoClip.h"
#include "timeline/ImageClip.h"
#include "timeline/PngPuppetClip.h"
#include "timeline/TierListClip.h"
#include <QtWidgets>
#include <atomic>
#include <future>

namespace studio2 {
struct CollectProgress {
    std::atomic_bool cancel{false};
    std::atomic<qint64> written{0};
};
struct Collection {
    struct Part {QString source,relative; qint64 bytes;};
    QString root,source,name,relative,error;
    QStringList missing;
    QByteArray fingerprint;
    QVector<Part> parts;
    qint64 bytes=0;
    QHash<QString,QString> aliases;
    std::shared_ptr<rt::Project> project;

    // Use a directory per unique source. This keeps actor filenames usable
    // by matching even when different folders contain identically named takes.
    QString map(QString file) {
        if(file.isEmpty() || file.contains("://")) return file;
        const auto raw=QDir::fromNativeSeparators(file);
        // Synthetic bin entries have a display path but no corresponding file.
        if(raw.split('/').contains("<adjustments>")) return file;
        if(aliases.contains(raw)) return aliases.value(raw);
        QString absolute=QDir(root).absoluteFilePath(raw);
        if(QDir::isRelativePath(raw) && !QFileInfo(absolute).isFile())
            absolute=QFileInfo(source).absoluteDir().absoluteFilePath(raw);
        // Shot presets may store just the library key (sometimes with no
        // extension). Match MediaPool's search order for these keys only.
        // Never silently relink a missing explicit path to a namesake.
        if(!QFileInfo(absolute).isFile() && !raw.contains('/') && !raw.contains(':')) {
            QStringList candidates{raw};
            if(QFileInfo(raw).suffix().isEmpty())
                for(auto ext:{".png",".jpg",".jpeg",".webp",".bmp",".tga"})
                    candidates<<raw+ext;
            for(auto &candidate:candidates) {
                for(auto dir:{"assets/backgrounds/","assets/videos/","assets/"}) {
                    auto local=QDir(root).filePath(dir+candidate);
                    if(QFileInfo(local).isFile()) { absolute=local; break; }
                }
                if(QFileInfo(absolute).isFile()) break;
            }
        }
        QFileInfo info(absolute);
        auto canonical=info.canonicalFilePath();
        if(!info.isFile() || canonical.isEmpty()) {
            if(!missing.contains(file)) missing<<file;
            return file;
        }
        if(!aliases.contains(canonical)) {
            auto sub=QString("Media/%1/").arg(parts.size()+1,4,10,QChar('0'));
            // Preserve detection of older temporary reads with a user-edited label.
            if(QDir::fromNativeSeparators(canonical).contains("/TimingVoices/",Qt::CaseInsensitive))
                sub+="TimingVoices/";
            sub+=info.fileName();
            parts.append(Part{canonical,sub,info.size()});
            aliases.insert(canonical,relative+"/"+sub);
            bytes+=info.size();
        }
        const auto local=aliases.value(canonical);
        aliases.insert(raw,local);
        return local;
    }
    std::string media(const std::string &value) {
        return map(QString::fromStdString(value)).toStdString();
    }
    void path(std::filesystem::path &file) {
        file=std::filesystem::path(map(QString::fromStdWString(file.wstring())).toStdWString());
    }
    void session(rt::ScriptSession &s) {
        s.audioPath=media(s.audioPath);
        for(auto &v:s.audioPaths) v=media(v);
        for(auto &clip:s.clips) clip.sourceFile=media(clip.sourceFile);
        for(auto &[line,v]:s.lineAudioFile) v=media(v);
        auto &pipe=s.pipeline;
        decltype(pipe.recordings) recordings;
        for(auto &[key,framing]:pipe.recordings)
            recordings.emplace(media(key),framing);
        pipe.recordings=std::move(recordings);
        decltype(pipe.direct.recordings) direct;
        for(const auto &[key,framing]:pipe.direct.recordings)
            direct.emplace(media(key),framing);
        pipe.direct.recordings=std::move(direct);
        for(auto &[key,shot]:pipe.shots) {
            shot.exportedFile=media(shot.exportedFile);
            shot.reviewedRender=media(shot.reviewedRender);
            for(auto &render:shot.renders) render.file=media(render.file);
        }
        pipe.wideReferenceImage=media(pipe.wideReferenceImage);
        pipe.closeUpReferenceImage=media(pipe.closeUpReferenceImage);
        pipe.workflowFile=media(pipe.workflowFile);
        pipe.background=media(pipe.background);
        pipe.timelineTemplate=media(pipe.timelineTemplate);
        if(!pipe.outputDir.empty()) pipe.outputDir=(relative+"/Renders").toStdString();
    }
    bool prepare(const QString &app,const QString &saved,CollectProgress &state) {
        root=app;
        source=saved;
        fingerprint=hashFile(source);
        project=rt::ProjectSerializer().load(source.toStdWString());
        if(fingerprint.isEmpty() || !project) { error="Cannot read the saved project."; return false; }
        const auto base=QFileInfo(source).completeBaseName()+" - Collected";
        name=base;
        for(int n=2;QFileInfo::exists(QDir(app).filePath("projects/"+name));++n)
            name=base+" "+QString::number(n);
        relative="projects/"+name;
        for(size_t seq=0;seq<project->sequenceCount();++seq) {
            auto *tl=project->sequence(seq);
            for(size_t t=0;t<tl->trackCount();++t) {
                auto track=tl->track(t);
                for(size_t i=0;i<track->clipCount();++i) {
                    if(state.cancel) return false;
                    auto *c=track->clip(i);
                    if(auto v=dynamic_cast<rt::VideoClip*>(c)) {
                        v->setMediaPath(media(v->mediaPath()));
                        v->setVideoMutePath(media(v->videoMutePath()));
                        v->setVideoTalkPath(media(v->videoTalkPath()));
                    } else if(auto a=dynamic_cast<rt::AudioClip*>(c)) a->setMediaPath(media(a->mediaPath()));
                    else if(auto image=dynamic_cast<rt::ImageClip*>(c)) image->setMediaPath(media(image->mediaPath()));
                    else if(auto puppet=dynamic_cast<rt::PngPuppetClip*>(c))
                        for(int f=0;f<rt::PngPuppetClip::FaceCount;++f) puppet->setFacePath(f,media(puppet->facePath(f)));
                    else if(auto board=dynamic_cast<rt::TierListClip*>(c))
                        for(auto &entry:board->entries()) entry.imagePath=media(entry.imagePath);
                }
            }
        }
        auto items=project->binItems();
        auto files=project->binFiles();
        auto markers=project->sourceMarkers();
        for(auto &item:items) path(item.path);
        for(auto &file:files) path(file);
        for(auto &group:markers) path(group.path);
        project->setBinItems(std::move(items));
        project->setBinFiles(std::move(files));
        project->setSourceMarkers(std::move(markers));
        auto folders=project->binFolders();
        for(auto &folder:folders)
            for(auto &key:folder.childKeys) {
                auto from=QDir::fromNativeSeparators(QString::fromStdString(key));
                if(aliases.contains(from)) key=aliases.value(from).toStdString();
            }
        project->setBinFolders(std::move(folders));
        if(!project->audioSyncBlob().empty()) {
            auto data=rt::AudioSync::decodeBlob(project->audioSyncBlob());
            if(!data) { error="The script sessions could not be read."; return false; }
            session(data->scratch);
            for(auto &[key,s]:data->sessions) session(s);
            rt::AudioSessionStore store;
            store.install(std::move(*data));
            auto blob=store.serializeToBlob();
            if(blob.empty() || !rt::AudioSync::validateBlob(blob)) {
                error="The collected script sessions could not be validated."; return false;
            }
            project->setAudioSyncBlob(std::move(blob));
        }
        project->setName(name.toStdString());
        return !state.cancel;
    }
    QString publish(CollectProgress &state) {
        QDir base(root);
        const auto parent=base.filePath("projects");
        const auto target=base.filePath(relative);
        if(!base.mkpath("projects") || QFileInfo::exists(target)) {error="Choose an unused project folder.";return {};}
        auto room=QStorageInfo(parent).bytesAvailable();
        if(room>=0 && room<bytes+QFileInfo(source).size()*2) {error="Insufficient free space.";return {};}
        QTemporaryDir stage(parent+"/.collect-XXXXXX");
        if(!stage.isValid()) {error="Cannot create a staging folder.";return {};}
        QByteArray buffer(2*1024*1024,Qt::Uninitialized);
        QJsonArray verified;
        for(const auto &part:parts) {
            if(state.cancel) return {};
            QFile in(part.source),out(stage.filePath(part.relative));
            error="Cannot collect "+part.source;
            if(!QDir().mkpath(QFileInfo(out).absolutePath()) || !in.open(QIODevice::ReadOnly) ||
               !out.open(QIODevice::WriteOnly|QIODevice::NewOnly)) return {};
            QCryptographicHash hash(QCryptographicHash::Sha256);
            auto modified=QFileInfo(in).lastModified();
            while(!in.atEnd()) {
                if(state.cancel) return {};
                auto count=in.read(buffer.data(),buffer.size());
                if(count<=0 || out.write(buffer.constData(),count)!=count) return {};
                hash.addData(QByteArrayView(buffer.constData(),count));
                state.written+=count;
            }
            if(!out.flush() || out.size()!=part.bytes || QFileInfo(in).lastModified()!=modified) return {};
            out.close();
            if(hashFile(out.fileName())!=hash.result()) return {};
            verified.append(QJsonObject{{"file",part.relative},{"sha256",QString::fromLatin1(hash.result().toHex())}});
        }
        if(state.cancel) return {};
        error="The saved project changed during collection. Save and collect it again.";
        if(hashFile(source)!=fingerprint) return {};
        error="The new copy could not be finalized.";
        auto file=name+".rtp";
        auto dest=stage.filePath(file).toStdWString();
        rt::ProjectSerializer serializer;
        if(!serializer.saveNew(*project,dest)) return {};
        auto check=serializer.load(dest);
        if(!check || serializer.serialize(*check)!=serializer.serialize(*project)) return {};
        QSaveFile manifest(stage.filePath("Collected media.json"));
        auto json=QJsonDocument(QJsonObject{{"files",verified},{"unresolved",QJsonArray::fromStringList(missing)}}).toJson();
        if(!manifest.open(QIODevice::WriteOnly) || manifest.write(json)!=json.size() || !manifest.commit() ||
           state.cancel || !QDir().rename(stage.path(),target)) return {};
        stage.setAutoRemove(false);
        error.clear();
        return target+"/"+file;
    }
};
}
