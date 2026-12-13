#include "dockChecks.h"
#include "../editor/DockRestore.h"
#include "InitialLayoutCheck.h"
#include "../editor/DockSafety.h"
int main(int argc,char **argv) {
    QApplication app(argc,argv);
    if(!studio2::initial::testInitialLayout()) return 34;
    using studio2::reachableFrame;
    int updates=0;
    {
        studio2::DockRestore restore;
        if(!studio2::DockRestore::busy()) return 30;
        for(int n=0;n<5;++n) studio2::DockRestore::defer(&app,[&]{++updates;});
        {
            studio2::DockRestore nested;
            QObject deleted;
            studio2::DockRestore::defer(&app,[&]{++updates;});
            studio2::DockRestore::defer(&deleted,[&]{updates+=10;});
        }
        app.processEvents();
        if(updates) return 31;
    }
    if(studio2::DockRestore::busy()) return 32;
    app.processEvents();
    if(updates!=1) return 33;
    QRect primary(0,0,1920,1040),secondary(-1600,0,1600,860),left(-940,30,620,520);
    if(reachableFrame(left,{primary,secondary})!=left) return 20;
    if(!primary.contains(reachableFrame(left,{primary}))) return 21;
    if(!primary.contains(reachableFrame({250,-110,3400,1830},{primary}))) return 22;
    if(!primary.contains(reachableFrame({1900,930,360,300},{primary}))) return 23;
    if(reachableFrame(left,{})!=left) return 24;
    QMainWindow window;
    window.setAttribute(Qt::WA_DontShowOnScreen);
    window.resize(900,600);
    new studio2::PanelRecovery(&window);
    auto dock=new QDockWidget("Scopes",&window);
    dock->setAttribute(Qt::WA_DontShowOnScreen);
    dock->setWidget(new QLabel("Scopes"));
    window.addDockWidget(Qt::LeftDockWidgetArea,dock);
    window.show();
    dock->setFloating(true);
    dock->resize(370,270);
    dock->show();
    QList<QRect> displays;
    for(auto screen:QGuiApplication::screens()) displays<<screen->availableGeometry();
    if(displays.empty()) return 25;
    const auto outside=QPoint(-25000,-25000);
    dock->move(outside);
    QTest::qWait(330);
    auto safe=[&] {
        auto frame=dock->frameGeometry();
        return dock->isVisible() && dock->isFloating() && frame.isValid() &&
               frame==reachableFrame(frame,displays);
    };
    if(!safe()) return 26;
    dock->move(outside);
    dock->hide();
    QTest::qWait(310);
    if(dock->isVisible()) return 27;
    dock->show();
    QTest::qWait(350);
    if(!safe()) return 28;
    for(int i=0;i<6;++i) dock->move(outside+QPoint(i*12,0));
    dock->setFloating(false);
    QTest::qWait(320);
    if(dock->isFloating() || !dock->isVisible() || window.dockWidgetArea(dock)!=Qt::LeftDockWidgetArea) return 29;
    window.hide();
    return DockDragTestAccess::run();
}
