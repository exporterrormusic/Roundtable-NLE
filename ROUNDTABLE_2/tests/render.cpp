#include "panels/comfy/ComfyRunner.h"
#include <QtCore>
#include <QtGui>
#include <cmath>
#include <iostream>

static void report(const QString &line) { std::cout<<line.toStdString()<<std::endl; }

// A locally generated calibration figure and tone avoid sending episode footage
// or private character assets through an experimental runtime.
static bool fixture(const QDir &dir,const QString &ffmpeg) {
    for(int i=-1;i<17;i++) {
        QImage img(1280,704,QImage::Format_RGB32);
        img.fill(i<0?QColor("#00ff00"):QColor("#708293"));
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing);
        const double t=i<0?0:i*3.14159265/16.0;
        p.translate(640+45*std::sin(t),318);
        p.setPen(QPen(QColor("#142132"),9));
        p.setBrush(QColor(i<0?"#dc6243":"#284953"));
        p.drawRoundedRect(-158,10,316,421,82,88);
        p.setBrush(QColor("#e4b183"));
        p.drawEllipse(QPoint(0,-91),125,145);
        p.setBrush(QColor("#182632"));
        for(int x:{-47,47}) p.drawEllipse(QPoint(x,-105),14,19);
        p.drawEllipse(QPoint(0,-37),28,5+int(14*std::abs(std::sin(3*t))));
        for(int side:{-1,1}) {
            p.save();
            p.translate(side*144,81);
            p.rotate(-side*(20+(side==1?90:25)*std::sin(t)));
            p.setBrush(QColor("#edbc99"));
            p.drawRoundedRect(-32,-21,64,265,30,30);
            p.restore();
        }
        p.end();
        if(!img.save(dir.filePath(i<0?"reference.png":QString("frame%1.png").arg(i,2,10,QChar('0'))))) return false;
    }
    return QProcess::execute(ffmpeg,{"-nostdin","-loglevel","error","-framerate","16","-i",dir.filePath("frame%02d.png"),
        "-f","lavfi","-i","sine=frequency=440:duration=1.0625:sample_rate=48000",
        "-pix_fmt","yuv420p","-c:v","h264_nvenc","-c:a","aac",dir.filePath("motion.mp4")})==0;
}

int main(int argc,char **argv) {
    QCoreApplication app(argc,argv);
    auto args=app.arguments();
    if(args.size()!=4) return 1;
    QDir home(args.at(1)),dir(args.at(2));
    int port=args.at(3).toInt();
    if(port<1024 || port>65535 || !dir.exists() || dir.exists("motion.mp4")) return 2;
    QFile workflow(home.filePath("assets/comfy/SCAIL 2 FINAL V10.json"));
    if(!workflow.open(QIODevice::ReadOnly)) return 3;
    auto ui=QJsonDocument::fromJson(workflow.readAll()).object();
    auto api=rt::comfy::convertWorkflow(ui);
    if(!api.ok()) {report(api.error);return 4;}
    if(!fixture(dir,home.filePath("ffmpeg.exe"))) return 5;
    rt::ComfyRunner::Config config;
    config.prompt=api.prompt;
    config.targets=api.targets;
    config.uiWorkflow=ui;
    config.url=QString("http://127.0.0.1:%1").arg(port);
    config.wideReference=dir.filePath("reference.png");
    config.closeUpReference=config.wideReference;
    config.rendersDir=dir.absolutePath();
    config.filenamePrefix="local_test";
    config.jobTimeoutSec=600;
    config.pollIntervalMs=750;
    config.stagedBatch=true;
    rt::RenderJob job;
    job.key="fixture";
    job.order=1;
    job.label="Calibration";
    job.expression="simple cheerful expression";
    job.drivingVideo=dir.filePath("motion.mp4");
    job.seed=153;
    job.frames=17;
    job.fps=16;
    rt::ComfyRunner runner;
    QObject::connect(&runner,&rt::ComfyRunner::log,&app,&report);
    QObject::connect(&runner,&rt::ComfyRunner::jobRendered,&app,[](int,QString path){
        report("OUTPUT="+path);
    });
    QObject::connect(&runner,&rt::ComfyRunner::finished,&app,[&](int done,int failed,bool stopped){
        bool valid=done==1 && !failed && !stopped && runner.jobs().size()==1 &&
                   QFileInfo(runner.jobs()[0].outputFile).size()>0;
        app.exit(valid?0:6);
    });
    QTimer::singleShot(0,&app,[&]{ runner.start(config,{job}); });
    QTimer::singleShot(900000,&app,[&]{runner.stop();app.exit(7);});
    return app.exec();
}
