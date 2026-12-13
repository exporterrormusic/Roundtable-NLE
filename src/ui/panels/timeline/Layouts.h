#pragma once

#include <QtWidgets>
#include "DockBytes.h"

// Only transfer the layout serializer's keys. Project paths, devices,
// account settings, page selection and main-window geometry stay local.
namespace studio2::layouts {
using Layout = QMap<QString,QVariant>;
using Library = QMap<QString,Layout>;
inline const QString startup = "WorkspacePresets/USE_AS_DEFAULT";
inline const QString previous = "WorkspacePresets/Before original import";
inline const QString dual = "WorkspaceLayouts/DualMonitors";

inline QString libraryPath() {
    return QCoreApplication::applicationDirPath()+"/assets/OriginalLayouts.ini";
}

inline bool isState(const QByteArray& bytes) {
    if (bytes.size()<10 || bytes.size()>1024*1024 ||
        qFromBigEndian<quint32>(bytes.data())!=255) return false;
    const auto version=qFromBigEndian<quint32>(bytes.data()+4);
    if(version>4) return false;
    QMainWindow probe;
    return probe.restoreState(bytes,int(version));
}

inline Layout read(QSettings &settings,const QString &group) {
    settings.beginGroup(group);
    const auto done=qScopeGuard([&]{settings.endGroup();});
    const auto state=dockBytes(settings.value("dockState").toByteArray());
    if (!isState(state)) return {};
    const auto columns=settings.value("edgeColumns").toStringList();
    const auto closed=settings.value("closedDocks").toStringList();
    if(columns.size()>32 || closed.size()>64) return {};
    Layout out{{"dockState",state},{"closedDocks",closed},{"edgeColumns",columns}};
    QVariantList sizes;
    const auto values=settings.value("edgeSplitterSizes").toList();
    for(const auto &value:values) {
        bool ok=false;
        auto width=value.toInt(&ok);
        if(!ok || width<0 || width>100000) return {};
        sizes.append(width);
    }
    if(sizes.size()==columns.size()+1) out["edgeSplitterSizes"]=sizes;
    for(int i=0;i<columns.size();++i) {
        const auto &column=columns.at(i);
        if (!column.startsWith("left:") && !column.startsWith("right:")) return {};
        const auto key="edgeColumnStates/"+QString::number(i);
        const auto blob=dockBytes(settings.value(key).toByteArray());
        if(!blob.isEmpty()) {
            if(!isState(blob)) return {};
            out[key]=blob;
        }
    }
    settings.beginGroup("floatingDocks");
    for(const auto &dock:settings.childGroups()) {
        const auto key=dock+"/geometry";
        const auto geo=settings.value(key).toByteArray();
        if(!geo.isEmpty() && geo.size()<=4096)
            out["floatingDocks/"+key]=geo;
    }
    settings.endGroup();
    return out;
}

inline bool write(QSettings &settings,const QString &group,const Layout &layout) {
    if(layout.isEmpty() || group.isEmpty()) return false;
    settings.beginGroup(group);
    settings.remove("");
    for(auto it=layout.cbegin();it!=layout.cend();++it)
        settings.setValue(it.key(),it.value());
    settings.endGroup();
    settings.sync();
    return settings.status()==QSettings::NoError;
}

inline Library original() {
    // Deliberately use the original release's native store for this explicit
    // import only. It is read-only here. Never change Qt's default format.
    QSettings source(QSettings::NativeFormat,QSettings::UserScope,"ROUNDTABLE","NLE");
    source.setFallbacksEnabled(false);
    Library result;
    const auto collect=[&](const QString &label,const QString &group) {
        auto layout=read(source,group);
        if(!layout.isEmpty()) result.insert(label,layout);
    };
    source.beginGroup("WorkspacePresets");
    const auto names=source.childGroups();
    source.endGroup();
    for(const auto &name:names)
        collect("Presets/"+name,"WorkspacePresets/"+name);
    collect("Last session","workspace/last_session");
    collect("Dual monitors",dual);
    return result;
}

inline Library library(const QString &path) {
    Library result;
    if(!QFileInfo::exists(path)) return result;
    QSettings source(path,QSettings::IniFormat);
    source.beginGroup("Presets");
    const auto names=source.childGroups();
    source.endGroup();
    QStringList keys={"Last session","Dual monitors"};
    for(auto &name:names) keys<<"Presets/"+name;
    for(const auto &key:keys) {
        auto layout=read(source,key);
        if(!layout.isEmpty()) result.insert(key,layout);
    }
    return result;
}

inline bool snapshot(const Library &source,const QString &path) {
    if(source.isEmpty()) return false;
    QTemporaryDir tmp;
    if(!tmp.isValid()) return false;
    const auto ini=tmp.filePath("layouts.ini");
    {
        QSettings dest(ini,QSettings::IniFormat);
        for(auto it=source.cbegin();it!=source.cend();++it)
            if(!write(dest,it.key(),it.value())) return false;
    }
    const auto saved=library(ini);
    if(saved.keys()!=source.keys()) return false;
    for(auto it=source.cbegin();it!=source.cend();++it) {
        const auto &other=saved.value(it.key());
        for(auto field=it->cbegin();field!=it->cend();++field) {
            const auto value=other.value(field.key());
            if(field.key()=="edgeColumns" || field.key()=="closedDocks") {
                if(value.toStringList()!=field->toStringList()) return false;
            } else if (field.key()=="edgeSplitterSizes") {
                if(value.toList()!=field->toList()) return false;
            } else if(value.toByteArray()!=field->toByteArray()) return false;
        }
    }
    QFile file(ini);
    QSaveFile target(path);
    if(!file.open(QIODevice::ReadOnly) || !target.open(QIODevice::WriteOnly)) return false;
    return target.write(file.readAll())==file.size() && target.commit();
}

inline Layout fromFile(const QString &path) {
    QFile file(path);
    if(!file.open(QIODevice::ReadOnly) || file.size()<12 || file.size()>2*1024*1024) return {};
    const auto data=file.readAll();
    if(qFromBigEndian<quint32>(data.data())!=quint32(data.size()-4)) return {};
    QTemporaryDir tmp;
    if(!tmp.isValid()) return {};
    QFile ini(tmp.filePath("workspace.ini"));
    if(!ini.open(QIODevice::WriteOnly) || ini.write(data.sliced(4))!=data.size()-4) return {};
    ini.close();
    QSettings settings(ini.fileName(),QSettings::IniFormat);
    return read(settings,"workspace/last_session");
}

inline bool seed(QSettings &local,const Library &layouts) {
    if(local.value("Studio/LayoutsInstalled",false).toBool()) return true;
    auto preferred=layouts.value("Presets/USE_AS_DEFAULT");
    if(preferred.isEmpty()) preferred=layouts.value("Last session");
    if(preferred.isEmpty()) return false;
    // Capture the previous local arrangement if one exists. Never replace a
    // default or Dual Monitors layout the user explicitly saved in this app.
    const auto old=read(local,"workspace/last_session");
    if(!old.isEmpty() && !local.contains(previous+"/dockState") &&
       !write(local,previous,old)) return false;
    if(!local.contains(startup+"/dockState") && !write(local,startup,preferred)) return false;
    if(!local.contains(dual+"/dockState") && layouts.contains("Dual monitors") &&
       !write(local,dual,layouts.value("Dual monitors"))) return false;
    local.setValue("Studio/LayoutsInstalled",true);
    local.sync();
    return local.status()==QSettings::NoError;
}
} // namespace studio2::layouts
