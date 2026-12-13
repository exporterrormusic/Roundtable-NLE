#pragma once
#include "panels/audio/VoiceGenerationPanel.h"
#include <QtEndian>
#include "panels/audio/VoiceFiles.h"
#include <QtWidgets>
bool temporaryRead(const QString &, const QString &, int);
bool auditionRead(const QString &);

namespace review
{
using namespace rt;
static QString str(const std::string &v)
{
    return QString::fromStdString(v);
}
struct Read
{
    QString path;
    QVector<float> peaks;
    double seconds = 0;
    bool load()
    {
        const auto bytes=voice::audio(path);
        if(bytes.isEmpty()) return false;
        peaks.clear();
        seconds=0;
        for (qsizetype i = 12; i + 8 <= bytes.size();)
        {
            auto n = qFromLittleEndian<quint32>(bytes.constData() + i + 4);
            if (n > bytes.size() - i - 8)
                return false;
            if (bytes.mid(i, 4) == "data" && n >= 2)
            {
                seconds = n / 44100.;
                const auto p = bytes.constData() + i + 8;
                for (quint32 j = 0; j + 1 < n; j += 2)
                {
                    if (j % 128 == 0)
                        peaks.append(0);
                    peaks.back() = std::max(peaks.back(), std::abs(qFromLittleEndian<qint16>(p + j) / 32768.f));
                }
                return true;
            }
            i += 8 + n + (n % 2);
        }
        return false;
    }
};
class Envelope : public QWidget
{
  public:
    Read read;
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), QColor("#16181d"));
        p.setPen(QColor("#30343b"));
        for (int x = 0; x < width(); x += width() / 8 + 1)
            p.drawLine(x, 0, x, height());
        int mid = height() / 2;
        p.drawLine(0, mid, width(), mid);
        if (read.peaks.isEmpty())
        {
            p.setPen(QColor("#abb3bf"));
            p.drawText(rect(), Qt::AlignCenter, "No voice recorded");
            return;
        }
        p.setPen(QColor("#e7b46d"));
        for (int x = 0; x < width(); ++x)
        {
            auto i = x * read.peaks.size() / width();
            float peak = read.peaks[i];
            for (; i < (x + 1) * read.peaks.size() / width(); ++i)
                peak = std::max(peak, read.peaks[i]);
            int h = std::clamp(int(peak * height() * .75), 1, mid - 4);
            p.drawLine(x, mid - h, x, mid + h);
        }
    }
};
class Placeholder : public QWidget
{
    AudioSync *audio;
    QString directory;
    QMap<QString, Read> drafts;
    QSet<QString> checkedFiles;
    QPushButton *place=new QPushButton("Append placeholder to Timeline");
    QString folder;
    QString script;
    uint64_t loadedSession=0;
    QString savedPath(const ScriptSession &ss,const ScriptLine &line) {
        if(!projectPath) return {};
        const auto project=projectPath();
        if(project.isEmpty()) return {};
        if(ss.identity!=loadedSession || project!=loadedProject) {
            loadedSession=ss.identity;
            loadedProject=project;
            folder=voice::projectFolder(rt::findProjectRoot(),project);
            script=ss.sourceUrl.empty()?QString::fromStdString(ss.displayName):QString::fromStdString(ss.sourceUrl);
            if(script.isEmpty()) script=voice::digest(QByteArray::fromStdString(ss.rawContent));
        }
        return folder+"/"+voice::key(script,line)+".wav";
    }
    QString loadedProject;
    void reload(const ScriptSession &ss,const ScriptLine &line) {
        const auto k=key(ss,line);
        if(drafts.contains(k) || checkedFiles.contains(k)) return;
        const auto path=savedPath(ss,line);
        if(path.isEmpty()) return;
        checkedFiles.insert(k);
        if(!QFileInfo::exists(path)) return;
        Read r;
        r.path=path;
        if(r.load()) drafts.insert(k,std::move(r));
    }
    QComboBox *rate = new QComboBox;
    QLabel *who = new QLabel, *words = new QLabel, *detail = new QLabel, *status = new QLabel;
    Envelope *wave = new Envelope;
    QPushButton *remove = new QPushButton("Remove"), *listen = new QPushButton("Play"),
                *advanced = new QPushButton("Open Voice Generator"), *take = new QPushButton("Review take");
    QThread *job = nullptr;
    QString currentKey;
    ScriptLine selected;
    int clipId = -1;
    static QString key(const ScriptSession &ss, const ScriptLine &l)
    {
        return QString::number(ss.identity) + "/" + QString::number(l.lineNumber) + "/" + str(l.character) + "\n" +
               str(l.dialogue);
    }
    const SyncClip *match(int number) const
    {
        const SyncClip *best = nullptr;
        for (auto &c : audio->audioSessions()->current().clips)
            if (c.scriptLineNumber == number && c.matchState > 0 && (!best || c.matchState > best->matchState))
                best = &c;
        return best;
    }
    void display()
    {
        const auto &ss = audio->audioSessions()->current();
        bool valid = false;
        if (ss.script)
            for (const auto &line : ss.script->lines)
                if (key(ss, line) == currentKey)
                {
                    selected = line;
                    valid = true;
                    break;
                }
        if(valid) reload(ss,selected);
        auto c = valid ? match(selected.lineNumber) : nullptr;
        clipId = c ? c->id : -1;
        const bool draft = !c && drafts.contains(currentKey);
        who->setText(valid ? QString("LINE  %1     /     %2")
                                 .arg(selected.lineNumber, 2, 10, QChar('0'))
                                 .arg(str(selected.character).toUpper())
                           : "NO LINE SELECTED");
        words->setText(valid?str(selected.dialogue):QString{});
        detail->setText(!valid ? "Select a script line"
                        : c    ? QString("%1    ·    %2 s    ·    %3")
                                  .arg(QFileInfo(str(c->sourceFile)).fileName())
                                  .arg(c->end - c->start, 0, 'f', 2)
                                  .arg(c->matchState == 2 ? "Confirmed" : "Needs review")
                        : draft ? QString("Placeholder    ·    %1 s").arg(drafts[currentKey].seconds, 0, 'f', 2)
                                : "Awaiting recording");
        wave->read = draft ? drafts[currentKey] : Read{};
        wave->update();
        wave->setVisible(valid && !c);
        for (auto b : {remove, listen})
            b->setVisible(draft);
        place->setVisible(draft && bool(append));
        place->setEnabled(draft && !job && projectPath && !projectPath().isEmpty());
        remove->setEnabled(!job);
        take->setVisible(c);
        advanced->setEnabled(valid);
        rate->setVisible(valid && !c);
        generate->setVisible(valid && !c);
        generate->setEnabled(!job);
        generate->setText(job ? "Generating…" : draft ? "Regenerate placeholder" : "Generate placeholder");
        status->setText(
            !valid ? ""
            : c    ? "This line has a recorded take. Review its timing in the waveform."
            : draft
                ? "Temporary voice for timing. A matched recording takes priority. This line still needs confirmation."
                : projectPath && !projectPath().isEmpty()
                    ? "Generate a timing read with the local Windows voice. It stays with this project on this installation."
                    : "Use a local Windows voice for timing. Save your project first to keep the read after closing.");
    }
    void start()
    {
        display();
        if (job || generate->isHidden() || currentKey.isEmpty() || match(selected.lineNumber))
            return;
        auditionRead({});
        const auto k = currentKey;
        const auto text = str(selected.dialogue);
        const auto target=savedPath(audio->audioSessions()->current(),selected);
        auto result = std::make_shared<Read>();
        result->path =
            QDir::toNativeSeparators(directory + "/" + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".wav");
        const int speed = (rate->currentIndex() - 1) * 2;
        job = QThread::create([text, result, speed]() {
            if (temporaryRead(text, result->path, speed))
                result->load();
        });
        connect(job, &QThread::finished, this, [this, k, target, result]() {
            job->deleteLater();
            job = nullptr;
            bool good = result->seconds > 0;
            const bool saved=good && !target.isEmpty() && voice::save(target,voice::audio(result->path));
            if(saved) result->path=target;
            if(good) drafts.insert(k,*result);
            display();
            if (changed)
                changed();
            if(good && !saved && k==currentKey) status->setText("This read is available this session only. Save the project and regenerate to keep it.");
            if (!good)
                status->setText("Windows speech is unavailable. Try Open Voice Generator for the full voice tools.");
        });
        job->start();
        display();
    }

  public:
    std::function<void()> changed;
    std::function<QString()> projectPath;
    std::function<bool(const ScriptLine&,const QString&,double)> append;
    void selectLine(int number)
    {
        auditionRead({});
        const auto &ss = audio->audioSessions()->current();
        currentKey.clear();
        if (ss.script)
            for (const auto &line : ss.script->lines)
                if (line.lineNumber == number)
                {
                    currentKey = key(ss, line);
                    break;
                }
        display();
    }
    QString badge(const ScriptLine &line)
    {
        reload(audio->audioSessions()->current(),line);
        auto it = drafts.constFind(key(audio->audioSessions()->current(), line));
        return it == drafts.cend() ? QString("Temp voice…") : QString("Temp  %1 s").arg(it->seconds, 0, 'f', 2);
    }
    QPushButton *generate = new QPushButton;
    bool hasRead() const
    {
        return !wave->read.peaks.isEmpty();
    }
    bool busy() const
    {
        return job != nullptr;
    }
    ~Placeholder()
    {
        if (job)
        {
            job->wait();
            delete job;
        }
        auditionRead({});
    }
    void hideEvent(QHideEvent *) override
    {
        auditionRead({});
    }
    void showEvent(QShowEvent *) override
    {
        refresh();
    }
    void refresh()
    {
        display();
    }
    Placeholder(AudioSync *a, QString folder) : audio(a), directory(folder)
    {
        setObjectName("Placeholder");
        setStyleSheet(R"(
            #Placeholder QWidget{font:13px 'Segoe UI';color:#dce1ea;}
            #Placeholder QFrame#inspector{background:#22252b;border:none;}
            #Placeholder QLabel{background:transparent;border:0;}
            #Placeholder QComboBox{background:#191b21;border:1px solid #41464f;padding:6px;}
            #Placeholder QPushButton{background:#373c45;border:1px solid #474e5a;border-radius:3px;padding:7px 12px;font-weight:600;}
            #Placeholder QPushButton:hover{background:#484e5a;}
            #Placeholder QPushButton#generate{background:#80baff;color:#101b26;border:0;}
            #Placeholder QPushButton#generate:hover{background:#a0cbff;}
        )");
        auto root = new QVBoxLayout(this);
        root->setContentsMargins(0, 0, 0, 0);
        auto aside = new QFrame;
        aside->setObjectName("inspector");

        root->addWidget(aside);
        auto ins = new QVBoxLayout(aside);
        ins->setContentsMargins(14, 12, 14, 12);
        ins->setSpacing(8);
        who->setStyleSheet("font:600 12px 'Segoe UI';color:#94bef2;");
        words->setStyleSheet("font:600 20px 'Segoe UI';");
        words->setWordWrap(true);
        for (auto l : {who, words, detail, status})
            l->setTextFormat(Qt::PlainText);
        auto top = new QHBoxLayout;
        top->addWidget(who);
        top->addStretch();
        auto close = new QPushButton("Close");
        top->addWidget(close);
        ins->addLayout(top);
        connect(close, &QPushButton::clicked, this, [this] { audio->findChild<QPushButton *>("VoiceTools")->click(); });
        ins->addWidget(words);
        detail->setStyleSheet("color:#b4bfcb;");
        detail->setWordWrap(true);
        ins->addWidget(detail);
        wave->setFixedHeight(68);
        ins->addWidget(wave);
        auto transport = new QHBoxLayout;
        transport->addWidget(listen);
        transport->addWidget(remove);
        transport->addStretch();
        ins->addLayout(transport);
        place->setObjectName("AppendTimingVoice");
        ins->addWidget(place);
        ins->addWidget(take);
        auto cap = new QLabel("Temporary voice");
        cap->setStyleSheet("border-top:1px solid #40454d;padding-top:7px;font:600 16px 'Segoe UI';");
        ins->addWidget(cap);
        status->setWordWrap(true);
        status->setStyleSheet("color:#adb6c4;");
        ins->addWidget(status);
        rate->addItems({"Windows voice  /  Slower", "Windows voice  /  Normal", "Windows voice  /  Faster"});
        rate->setCurrentIndex(1);
        ins->addWidget(rate);
        generate->setObjectName("generate");
        auto actions = new QHBoxLayout;
        actions->addWidget(generate);
        actions->addWidget(advanced);
        ins->addLayout(actions);
        ins->addStretch();
        connect(generate, &QPushButton::clicked, this, [this] { start(); });
        connect(remove, &QPushButton::clicked, this, [this] {
            auditionRead({});
            display();
            if(job || remove->isHidden()) return;
            const auto file=savedPath(audio->audioSessions()->current(),selected);
            if(!file.isEmpty() && QFileInfo::exists(file) && !QFile::remove(file)) {
                status->setText("Could not remove the saved timing read.");
                return;
            }
            drafts.remove(currentKey);
            if (changed)
                changed();
            refresh();
        });
        connect(place,&QPushButton::clicked,this,[this] {
            display();
            if(job || !append || !projectPath || projectPath().isEmpty() || !place->isVisible()) return;
            auditionRead({});
            auto project=voice::projectFolder(rt::findProjectRoot(),projectPath());
            auto pinned=voice::pin(project,wave->read.path,selected);
            if(pinned.isEmpty() || !append(selected,pinned,wave->read.seconds))
                status->setText("Could not place this read. Check the project, audio file and existing line links.");
        });
        connect(listen, &QPushButton::clicked, this, [this] {
            if (!auditionRead(wave->read.path))
                status->setText("Unable to play this read.");
        });
        connect(take, &QPushButton::clicked, this, [this] {
            if (clipId >= 0)
                audio->openTakePlayerForClipId(clipId);
            refresh();
        });
        connect(advanced, &QPushButton::clicked, this, [this] {
            auto line = selected;
            audio->showVoiceGenerationPanel();
            emit audio->voiceLineRequested(line.lineNumber, str(line.character), str(line.dialogue), str(line.segment));
        });
    }
};
} // namespace review
