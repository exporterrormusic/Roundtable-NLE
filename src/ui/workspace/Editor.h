#pragma once
#include <QString>
#include <QSettings>
#include <QFileInfo>
#include <QDir>
namespace rt { class MainWindow; }
namespace studio2 {
// An explicitly selected server takes priority. Discover only complete local
// portable distributions. Discovery never launches a service.
inline void discoverLocalRuntimes(QSettings &settings, const QString &home)
{
    QDir root(home);
    auto discover=[&](const QString &key,const QString &folder,const QString &batch,const QString &python) {
        const auto launcher=folder+"/"+batch;
        const auto selected=settings.value(key).toString();
        if(!selected.isEmpty() && selected!=launcher) return;
        for(const auto &item:{launcher,folder+"/"+python,folder+"/ComfyUI/main.py"}) {
            if(!QFileInfo(root.filePath(item)).isFile()) {
                if(selected==launcher) settings.remove(key);
                return;
            }
        }
        settings.setValue(key,launcher);
    };
    discover("ComfyUI/launcher","runtimes/ComfyUI_windows_portable","run_nvidia_gpu.bat","python_embeded/python.exe");
    discover("ComfyUI/h3Launcher","runtimes/MiniMaxH3","run_h3.bat","python/Scripts/python.exe");
}
void installOriginalLayouts(QSettings &settings);
bool mount(rt::MainWindow &window, const QString &temporaryDirectory, bool check);
}
