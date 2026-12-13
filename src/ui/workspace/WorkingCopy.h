#pragma once
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QCryptographicHash>

namespace studio2 {
inline QByteArray hashFile(const QString &path) {
    QFile f(path);
    QCryptographicHash h(QCryptographicHash::Sha256);
    if(!f.open(QIODevice::ReadOnly) || !h.addData(&f)) return {};
    return h.result();
}

// Reserve a brand-new folder. Even two simultaneous imports cannot overwrite
// one another. A working copy contains only the project, never linked media.
inline QString makeWorkingCopy(const QString &source, QDir projects, QString &error) {
    error.clear();
    QFileInfo info(source);
    if (!info.isFile() || info.suffix().compare("rtp",Qt::CaseInsensitive) ||
        info.size()==0 || !projects.mkpath(".")) {
        error="Choose an existing Roundtable project and a writable projects folder.";
        return {};
    }
    const auto digest=hashFile(source);
    if(digest.isEmpty()) {
        error="Could not read the project.";
        return {};
    }
    for (int n=1;n<10000;++n) {
        auto name=info.completeBaseName()+" - Copy";
        if(n>1) name+=" "+QString::number(n);
        if (!projects.mkdir(name)) {
            if (projects.exists(name)) continue;
            error="Could not create a working folder under "+projects.absolutePath();
            return {};
        }
        QDir dir(projects.filePath(name));
        const auto target=dir.absoluteFilePath(name+".rtp");
        QFile file(source);
        if(!file.copy(target)) {
            error=file.errorString();
            projects.rmdir(name); // Only removes the empty folder reserved above.
            return {};
        }
        if(hashFile(target)!=digest || hashFile(source)!=digest) {
            error="The file changed during copying. The copy could not be verified and was left unopened.";
            return {};
        }
        return target;
    }
    error="Could not find a unique name for the copy.";
    return {};
}
}
