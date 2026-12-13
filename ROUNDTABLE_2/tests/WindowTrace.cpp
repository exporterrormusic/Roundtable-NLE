// Windows diagnostics for the UI test executable only. Never linked into the editor.
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <cstdio>
#include <cstdlib>
namespace {
LONG CALLBACK windowTrace(PEXCEPTION_POINTERS ex) {
    if(ex->ExceptionRecord->ExceptionCode!=EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    static bool seen=false;
    if(seen) return EXCEPTION_CONTINUE_SEARCH;
    seen=true;
    void* frames[64]{};
    const auto count=CaptureStackBackTrace(0,64,frames,nullptr);
    HANDLE h=GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES|SYMOPT_UNDNAME|SYMOPT_DEFERRED_LOADS);
    SymInitialize(h,nullptr,TRUE);
    for(int i=0;i<count;i++) {
        auto addr=(DWORD64)frames[i];
        alignas(SYMBOL_INFO) unsigned char data[sizeof(SYMBOL_INFO)+2048]{};
        auto symbol=reinterpret_cast<SYMBOL_INFO*>(data);
        symbol->SizeOfStruct=sizeof(SYMBOL_INFO);
        symbol->MaxNameLen=2048;
        DWORD64 offset=0;
        IMAGEHLP_LINE64 line{sizeof(IMAGEHLP_LINE64)};
        DWORD delta=0;
        auto label=SymFromAddr(h,addr,&offset,symbol)?symbol->Name:"?";
        SymGetLineFromAddr64(h,addr,&delta,&line);
        std::fprintf(stderr,"TRACE %02d %s %s:%u\n",i,label,line.FileName?line.FileName:"",line.LineNumber);
    }
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
struct Trace {
    Trace(){ if(GetEnvironmentVariableW(L"RT_TRACE_UI_TEST",nullptr,0)) AddVectoredExceptionHandler(1,windowTrace); }
} trace;
}



// Qt nested loops can block a synthetic test indefinitely without producing
// a crash dump. Report the active control and any modal surface for diagnosis.
#include <QApplication>
#include <QWidget>
#include <QDialog>
#include <QTimer>
static void traceUiState() {
    // The ordinary editor's diagnostic advisory is intentionally modal. In a
    // synthetic test only, acknowledge it without saving the Don't Show preference.
    auto *ack=new QTimer(QCoreApplication::instance());
    QObject::connect(ack,&QTimer::timeout,[] {
        auto dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if(dialog && dialog->windowTitle()==QStringLiteral("Compatibility advisory"))
            dialog->accept();
    });
    ack->start(100);
    if(!qEnvironmentVariableIsSet("RT_TRACE_UI_TEST")) return;
    auto *watch=new QTimer(QCoreApplication::instance());
    QObject::connect(watch,&QTimer::timeout,[] {
        QWidget *active=QApplication::activeModalWidget();
        if(!active) active=QApplication::activePopupWidget();
        auto *focus=QApplication::focusWidget();
        std::fprintf(stderr,"UI state: dialog=%s title=%s focus=%s name=%s\n",
                     active?active->metaObject()->className():"-",
                     active?qPrintable(active->windowTitle()):"-",
                     focus?focus->metaObject()->className():"-",
                     focus?qPrintable(focus->objectName()):"-");
        std::fflush(stderr);
    });
    watch->start(2000);
}
Q_COREAPP_STARTUP_FUNCTION(traceUiState)



// Match production startup. Apply the theme before constructing the first window.
#include <gtest/gtest.h>
#include "Theme.h"
#include <memory>
namespace {
class StudioWindowEnvironment final : public testing::Environment {
    int argc_ = 1;
    char name_[24] = "roundtable-window-test";
    char* argv_[2] = {name_, nullptr};
    std::unique_ptr<QApplication> app_;
public:
    void SetUp() override {
        if (!QCoreApplication::instance())
            app_ = std::make_unique<QApplication>(argc_, argv_);
        rt::Theme::apply();
    }
    void TearDown() override {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        app_.reset();
    }
};
[[maybe_unused]] auto* studioWindowEnvironment =
    testing::AddGlobalTestEnvironment(new StudioWindowEnvironment);
}
