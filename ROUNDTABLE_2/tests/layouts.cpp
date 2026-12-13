#include "../editor/Layouts.h"
#include <iostream>
using namespace studio2::layouts;
#define REQUIRE(x) if(!(x)){std::cerr<<"Failed at "<<__LINE__<<": "<<#x<<'\n';return 1;}
int main(int argc,char **argv) {
    QApplication app(argc,argv);
    if(app.arguments().contains("--import-original")) {
        const auto source=original();
        for(auto it=source.cbegin();it!=source.cend();++it) {
            auto values=it->value("edgeSplitterSizes").toList();
            std::cout<<it.key().toStdString()<<" "<<it->value("dockState").toByteArray().size()
                     <<" bytes, "<<it->value("edgeColumns").toStringList().size()<<" columns, widths";
            for(const auto &n:values) std::cout<<" "<<n.toInt();
            std::cout<<"\n";
        }
        REQUIRE(snapshot(source,libraryPath()))
        REQUIRE(library(libraryPath()).keys()==source.keys())
        return 0;
    }
    const auto bundled=fromFile(app.applicationDirPath()+"/assets/default_layout.bin");
    REQUIRE(!bundled.isEmpty())
    REQUIRE(bundled.value("edgeColumns").toStringList().size()==2)
    REQUIRE(bundled.value("edgeSplitterSizes").toList().size()==3)
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid())
    QMainWindow host;
    QDockWidget dock("Bin");
    dock.setObjectName("Project Bin");
    host.addDockWidget(Qt::LeftDockWidgetArea,&dock);
    auto bytes=host.saveState(4);
    QSettings originalStore(tmp.filePath("original.ini"),QSettings::IniFormat);
    originalStore.setValue("test/dockState",bytes);
    originalStore.setValue("test/edgeColumns",QStringList{"left:Project Bin|Effects"});
    originalStore.setValue("test/edgeColumnStates/0",bytes);
    originalStore.setValue("test/edgeSplitterSizes",QVariantList{432,1800});
    originalStore.setValue("test/floatingDocks/Scopes/geometry",dock.saveGeometry());
    originalStore.setValue("test/closedDocks",QStringList{"Scopes"});
    originalStore.setValue("test/geometry",host.saveGeometry());
    originalStore.setValue("test/activePage",3);
    auto sample=read(originalStore,"test");
    REQUIRE(!sample.isEmpty() && !sample.contains("geometry") && !sample.contains("activePage"))
    QByteArray wrapped;
    for (auto b:QByteArray("@ByteArray(")+bytes+')') {
        wrapped.append(b);
        wrapped.append(char(0));
    }
    REQUIRE(dockBytes(bytes)==bytes && dockBytes(wrapped)==bytes)
    originalStore.setValue("test/dockState",wrapped);
    originalStore.setValue("test/edgeColumnStates/0",wrapped);
    REQUIRE(read(originalStore,"test")==sample)
    auto invalid=wrapped;
    invalid[27]=1;
    REQUIRE(dockBytes(invalid)==invalid)
    originalStore.setValue("test/dockState",invalid);
    REQUIRE(read(originalStore,"test").isEmpty())
    originalStore.setValue("test/dockState",bytes);
    originalStore.setValue("test/edgeColumnStates/0",bytes);
    Library source{{"Presets/USE_AS_DEFAULT",sample},{"Dual monitors",sample}};
    const auto path=tmp.filePath("test.ini");
    REQUIRE(snapshot(source,path))
    REQUIRE(!snapshot({},path))
    auto restored=library(path);
    REQUIRE(restored.keys()==source.keys())
    QSettings local(tmp.filePath("local.ini"),QSettings::IniFormat);
    auto previousLayout=sample;
    previousLayout["closedDocks"]=QStringList{"History"};
    REQUIRE(write(local,"workspace/last_session",previousLayout))
    REQUIRE(seed(local,restored))
    REQUIRE(read(local,previous)==previousLayout)
    REQUIRE(read(local,startup).value("dockState")==bytes)
    REQUIRE(read(local,dual).value("edgeColumnStates/0")==bytes)
    REQUIRE(write(local,startup,previousLayout))
    REQUIRE(seed(local,restored) && read(local,startup)==previousLayout)
    local.remove("Studio/LayoutsInstalled");
    REQUIRE(seed(local,restored) && read(local,startup)==previousLayout)
    originalStore.setValue("test/dockState",bytes.left(10));
    REQUIRE(read(originalStore,"test").isEmpty())
    REQUIRE(fromFile(path).isEmpty())
    REQUIRE(write(local,"workspace/last_session",sample))
    QFile packed(tmp.filePath("layout.bin")),ini(local.fileName());
    REQUIRE(ini.open(QIODevice::ReadOnly) && packed.open(QIODevice::WriteOnly))
    QDataStream stream(&packed);
    stream.setVersion(QDataStream::Qt_6_5);
    stream<<ini.readAll();
    packed.close();
    REQUIRE(fromFile(packed.fileName()).value("dockState")==bytes)
    std::cout<<"Dock layout transfer and backup passed.\n";
    return 0;
}
