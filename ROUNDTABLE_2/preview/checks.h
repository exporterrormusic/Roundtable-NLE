#pragma once
int checks(Review &r)
{
    r.setAttribute(Qt::WA_DontShowOnScreen);
    r.resize(1600, 900);
    r.show();
    QApplication::setActiveWindow(&r);
    auto settle = []() {
        QApplication::processEvents();
        QApplication::processEvents();
    };
    settle();
    auto t = r.t;
    auto check = [](bool ok, const char *what) {
        if (!ok)
        {
            fprintf(stderr, "Failed: %s\n", what);
            fflush(stderr);
            std::exit(2);
        }
    };
    auto snapshot = [&](QString name) {
        settle();
        check(r.grab().save(QCoreApplication::applicationDirPath() + "/../" + name + ".png"), "Capture failed");
    };
    snapshot("Editing");
    auto original = t->shots;
    auto folders = r.bin->findItems("Raw Audio", Qt::MatchExactly);
    check(r.media->count() == 1 && folders.size() == 1 && folders.first()->childCount() == 2,
          "Raw Audio folder in Project Bin");
    int replacement = (t->shots[2].image + 1) % t->assets.size();
    r.shotChoice->setCurrentIndex(replacement);
    r.shotChoice->activated(replacement);
    check(t->shots[2].image == replacement, "Shot choice in Properties");
    t->undo();
    check(t->shots == original, "Undo shot choice");
    for (int i = 0; i < t->stills.size(); i++)
        if (t->stills[i].isNull())
            fprintf(stderr, "Missing optional local preset thumbnail %d\n", i);
    auto oldSizes = r.upper->sizes();
    check(r.rows->isVisible() && !r.matching->isVisible(), "Timeline opens alone");
    snapshot("Timeline");
    QTest::mouseClick(r.tabs[Review::Library], Qt::LeftButton);
    check(!t->isVisible() && r.characters->isVisible(), "Dedicated character page");
    snapshot("Characters");
    r.characters->download->click();
    r.characters->open->click();
    check(r.builder->presets->currentRow() == 2 && !t->isVisible() && r.builder->isVisible(),
          "Open character in builder");
    r.builder->presets->setCurrentRow(0);
    r.builder->zoom->setValue(112);
    r.builder->assign->click();
    check(t->defaults["Chime"].scale == 112 && t->shots == original, "Show default leaves existing shots alone");
    snapshot("ShotBuilder");
    QTest::keyClick(&r, Qt::Key_1, Qt::ControlModifier);
    settle();
    check(r.rows->isVisible() && t->head == 312 && t->selected == 2, "Restore timeline context");
    r.scale->setValue(150);
    check(r.program->zoom == 150, "Scale change");
    QTest::keyClick(&r, Qt::Key_Z, Qt::ControlModifier);
    check(t->shots == original, "Undo scale");
    QTest::keyClick(&r, Qt::Key_1, Qt::ControlModifier);
    check(r.workspaces->currentWidget() == r.rows, "Keyboard workspace");
    check(r.upper->sizes() == oldSizes, "Restore editing split");
    QTest::keyClick(t, Qt::Key_N);
    check(!t->snap, "Snapping off");
    QTest::keyClick(t, Qt::Key_N);
    check(t->snap, "Snapping on");
    QPoint a(t->xpos(310), t->ruler + t->track() * 3 / 2);
    QTest::mousePress(t, Qt::LeftButton, {}, a);
    QTest::mouseMove(t, a + QPoint(50, 0));
    QTest::mouseRelease(t, Qt::LeftButton, {}, a + QPoint(50, 0));
    check(t->shots[2].start == 284, "Bounded drag");
    t->undo();
    check(t->shots == original, "Undo drag");
    t->undo(true);
    check(t->shots[2].start == 284, "Redo drag");
    t->undo();
    QTest::mousePress(t, Qt::LeftButton, {}, a);
    QTest::mouseMove(t, a + QPoint(50, 0));
    QTest::keyClick(t, Qt::Key_Escape);
    QTest::mouseRelease(t, Qt::LeftButton, {}, a + QPoint(50, 0));
    check(t->shots == original, "Cancel drag");
    QTest::mouseClick(t, Qt::LeftButton, {}, QPoint(t->xpos(610), 8));
    check(qAbs(t->head - 610) <= 1, "Scrub ruler");
    QTest::keyClick(t, Qt::Key_Space);
    check(r.timer.isActive(), "Playback started");
    r.stop();
    t->seek(312);
    r.page(Review::Sync);
    check(!t->isVisible() && !r.lower->isVisible() && r.matching->isVisible(), "Sync uses full window");
    auto m = r.matching;
    snapshot("Sync");
    m->table->setCurrentCell(1, 0);
    settle();
    check(t->head == 312 && t->selected == 2, "Browsing script leaves timeline parked");
    QTest::keyClick(m->table, Qt::Key_Space);
    check(!r.timer.isActive(), "Hidden timeline ignores playback key");
    auto target = m->table->visualItemRect(m->table->item(1, 2)).center();
    QTest::mouseClick(m->table->viewport(), Qt::LeftButton, {}, target);
    QTest::mouseDClick(m->table->viewport(), Qt::LeftButton, {}, target);
    check(r.rows->isVisible() && t->head == 150 && t->selected == 1, "Double click opens linked edit");
    t->select(2);
    r.page(Review::Sync);
    settle();
    QTest::mouseClick(m->wave, Qt::LeftButton, {}, QPoint(40, 20));
    check(m->in->value() > 0 && m->apply->isHidden(), "Drag trim requires confirmation");
    m->in->setValue(0);
    m->confirm->click();
    m->table->setCurrentCell(2, 0);
    auto shot = t->shots[2];
    shot.scale = 127;
    shot.image = 3;
    t->edit(shot);
    m->apply->click();
    check(t->end == 1020 && t->shots[2].take == 2 && t->shots[2].scale == 127 && t->shots[2].image == 3 &&
              t->shots[3].start == 481,
          "Retake preserves framing and shifts following dialogue");
    t->undo();
    t->undo();
    check(t->shots == original && t->end == 960, "Undo retake and framing");
    m->append->click();
    check(t->shots.size() == 8 && t->shots.last().manual && t->shots.last().start == 960 &&
              t->shots.mid(0, 7) == original,
          "Append leaves original sequence intact");
    check(m->append->isHidden(), "Prevent repeated append");
    t->undo();
    m->table->setCurrentCell(4, 0);
    m->reserve->click();
    check(t->shots[4].placeholder && t->shots[5].start == 630, "Placeholder");
    check(t->shots[4].image == 0 && t->shots[4].scale == 112, "New line uses show default");
    snapshot("Placeholder");
    m->confirm->click();
    m->out->setValue(129);
    m->in->setValue(9);
    check(m->apply->isHidden(), "Trim needs confirmation");
    m->confirm->click();
    m->apply->click();
    check(!t->shots[4].placeholder && t->shots[4].sourceIn == 9 && t->shots[4].length == 120 && t->end == 1080,
          "Fill reserved line");
    t->undo();
    t->undo();
    check(t->shots == original && t->end == 960, "Undo placeholder");
    m->table->setCurrentCell(2, 0);
    r.resize(1280, 720);
    snapshot("SyncLaptop");
    r.page(Review::Editing);
    t->seek(312);
    r.resize(1280, 720);
    snapshot("Laptop");
    r.resize(2560, 1080);
    snapshot("Wide");
    return 0;
}
