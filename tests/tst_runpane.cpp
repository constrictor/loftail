// loftail — a desktop viewer for log4cplus logs.
// Copyright (C) 2026 Valentyn Pavliuchenko
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QtTest>

#include <QApplication>
#include <QCheckBox>
#include <QFile>
#include <QFontDatabase>
#include <QImage>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSignalSpy>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTemporaryFile>

#include "ConfigReset.h"
#include "Document.h"
#include "Highlight.h"
#include "Palette.h"
#include "Priority.h"
#include "DocumentContext.h"
#include "DocumentView.h"
#include "LogFormat.h"
#include "LogFileStore.h"
#include "LogSettingsStore.h"
#include "MainWindow.h"
#include "RunPane.h"
#include "RunSplitting.h"
#include "UiColors.h"

using namespace loftail;

// The Runs pane lists the runs it detected (SPEC.md §3a). A LIST and not a drop-down:
// the pane's whole job is to show what the run-start pattern found, and a combo shows
// exactly one of those at a time — the user has to open it to learn whether the pattern
// split the file the way they meant. The list is also the one thing in the pane that
// GROWS, for the same reason the value lists are in the Filters pane: everything else
// here is a fixed number of rows, and how many runs a log holds is unknown when the
// pane is built and changes while it scans.
//
// Runs under an offscreen QApplication; RunPane is a QWidget.
class TestRunPane : public QObject
{
    Q_OBJECT

private:
    static constexpr auto kPattern = "%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n";

    // Three runs plus a leading preamble record, so the list has six rows counting
    // the two mode rows, and no run's row coincides with either of those.
    static constexpr auto kLog =
        "2026-01-01 10:00:00,000 [main] INFO  boot - preamble line\n"
        "2026-01-01 10:00:01,000 [main] INFO  boot - RUN START one\n"
        "2026-01-01 10:00:02,000 [main] INFO  app - working\n"
        "2026-01-01 10:00:03,000 [main] INFO  boot - RUN START two\n"
        "2026-01-01 10:00:04,000 [main] INFO  app - working\n"
        "2026-01-01 10:00:05,000 [main] INFO  boot - RUN START three\n"
        "2026-01-01 10:00:06,000 [main] INFO  app - working\n";

    // The same three runs, with something outstanding in two of them and nothing in the
    // third: run 1 has an ERROR and two WARNs, run 2 a FATAL, run 3 nothing above INFO.
    static constexpr auto kNoisyLog =
        "2026-01-01 10:00:00,000 [main] INFO  boot - preamble line\n"
        "2026-01-01 10:00:01,000 [main] INFO  boot - RUN START one\n"
        "2026-01-01 10:00:02,000 [main] WARN  app - careful\n"
        "2026-01-01 10:00:03,000 [main] ERROR app - broken\n"
        "2026-01-01 10:00:04,000 [main] WARN  app - careful again\n"
        "2026-01-01 10:00:05,000 [main] INFO  boot - RUN START two\n"
        "2026-01-01 10:00:06,000 [main] FATAL app - gone\n"
        "2026-01-01 10:00:07,000 [main] INFO  boot - RUN START three\n"
        "2026-01-01 10:00:08,000 [main] INFO  app - working\n";

    static bool openLog(Document &doc, QTemporaryFile &file, const char *text = kLog)
    {
        if (!file.open())
            return false;
        file.write(text);
        file.flush();
        if (!doc.open(file.fileName(), QString::fromLatin1(kPattern),
                      Encoding::Utf8, QTimeZone::utc()))
            return false;
        doc.setRunStart(QStringLiteral("RUN START"), false, Qt::CaseInsensitive);
        return doc.runs().size() == 4; // preamble + three
    }

    // By object name, never by the text a row shows: a run label is built from the
    // log's own first line and "All runs" is translated prose (CLAUDE.md §9.1).
    static QListWidget *runList(RunPane &pane)
    {
        return pane.findChild<QListWidget *>(QStringLiteral("runList"));
    }

    static QLabel *label(RunPane &pane, const char *name)
    {
        return pane.findChild<QLabel *>(QString::fromLatin1(name));
    }

    // The window-level cases below have to be: what they claim is about the route from
    // the pane's button through Preferences to MainWindow::applySettings(), which is
    // where a new run-start pattern re-splits the open log.
    QTemporaryDir m_dir;

    // A real file carrying the same log the pane cases use, for MainWindow to open.
    bool writeLog(const QString &path) const
    {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        f.write(kLog);
        f.close();
        return true;
    }

    static QTabWidget *tabs(const MainWindow &w)
    {
        return w.findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    }

    static Document *documentOf(const MainWindow &w)
    {
        auto *view = qobject_cast<DocumentView *>(tabs(w)->widget(0));
        DocumentContext *ctx = view ? view->context() : nullptr;
        return ctx ? ctx->doc.get() : nullptr;
    }

    static void waitUntilIndexed(const MainWindow &w)
    {
        QTRY_VERIFY([&w]() {
            QTabWidget *t = tabs(w);
            if (!t || t->count() == 0)
                return false;
            for (int i = 0; i < t->count(); ++i)
                if (t->tabText(i).contains(QStringLiteral("indexing")))
                    return false;
            return true;
        }());
    }

    // What this log's own stored record says its run-start pattern is — read back through
    // a second store over the same directory, so it is the file on disk being asked and
    // not the copy the window is holding. Empty when the log has no record at all.
    static QString storedRunStart(const QString &path)
    {
        LogFileStore store(LogFileStore::defaultDir());
        store.load();
        const LogFileSettings s = store.read(path);
        return s.profile ? s.profile->format.runStartPattern : QString();
    }

private slots:
    // The window-level cases each close a window, which saves a session the next one
    // would restore; and a log's run-start pattern outlives its tab. Start each clean.
    void init();
    void theRunsAreAListWithTheSelectedRunOnIt();
    void pickingTheRunThatIsLastIsHowYouAskToFollowIt();
    void aRuleSeparatesTheWholeFileFromTheRunsUnderIt();
    void aLogWithNoRunsIsTheWholeFileAndNothingElse();
    void theRunListTakesTheSpareHeight();
    void arrowingThroughTheListSelectsARun();
    void repopulatingTheListIsNotAChoice();
    void withNoLogOpenTheListStillExplainsItself();
    void thePaneEditsNoPatternAndPointsAtPreferencesFromUnderTheList();
    void theDescriptionNamesThePatternInForce();
    void theButtonOpensPreferencesWithTheKeyboardInTheRunStartField();
    void settingTheRunStartInPreferencesResplitsTheOpenLog();

    // A run row is three lines — its name, the span it covers, what is outstanding in
    // it (SPEC.md §3a) — and none of that is reachable through the item's own text, so
    // the parts are asserted where the delegate reads them and the chips are read back
    // off rendered pixels, which is the only place a colour exists at all.
    void aRunRowCarriesItsNameItsSpanAndItsCounts();
    void theAllRunsRowSaysWhatItWillShow();
    void aRunRowIsGivenThreeLinesOfHeight();
    void aRunRowIsNoWiderThanTheListSoItsLinesElide();
    void theCountsAreDrawnInTheDefaultLevelColours();
    void theRowsAlternateInABandThatIsVisibleOnThisTheme();
};

void TestRunPane::init()
{
    QSettings s;
    s.remove(QStringLiteral("session"));
    s.sync();
    clearLogSettings();
}

void TestRunPane::theRunsAreAListWithTheSelectedRunOnIt()
{
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);

    QListWidget *list = runList(pane);
    QVERIFY(list);
    QCOMPARE(list->count(), 6);          // "All runs" + rule + preamble + three runs
    // The newest run is what is on screen, and it is the row that is selected: there is
    // no separate entry standing for it, because BEING on the last run is what following
    // it means.
    QCOMPARE(list->currentRow(), RunPane::kFirstRunRow + 3);
    QVERIFY(doc.followingLastRun());
    QCOMPARE(doc.selectedRun(), 3);

    // Every row is readable at a dock's width without widening the pane past it: the
    // labels elide and the full text is on the tooltip, rather than the view growing a
    // horizontal scrollbar and pushing the pane's minimum width out.
    QCOMPARE(list->horizontalScrollBarPolicy(), Qt::ScrollBarAlwaysOff);
    QCOMPARE(list->textElideMode(), Qt::ElideRight);
    QVERIFY(!list->item(5)->toolTip().isEmpty());
}

void TestRunPane::pickingTheRunThatIsLastIsHowYouAskToFollowIt()
{
    // THERE IS NO "FOLLOW THE LAST" ROW, and this is the case that says what replaced
    // it: every row travels as an ordinal, and the document arms its follow mode from
    // whether the ordinal named the run that is last. Two names for one answer is what
    // the removed row was — it sat directly beside the run it resolved to, and a reader
    // could not tell from the list which of the two they were on.
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    QListWidget *list = runList(pane);
    QVERIFY(list);
    QSignalSpy spy(&pane, &RunPane::runSelected);

    // The list reads in file order and ends on the newest run — there is nothing under
    // it — so the only row that is not a run is "All runs" at the top.
    QCOMPARE(RunPane::kAllRunsRow, 0);
    QCOMPARE(list->count() - 1, RunPane::kFirstRunRow + 3);

    // A run in the middle is a PIN: the ordinal travels bare and the mode goes off.
    list->setCurrentRow(RunPane::kFirstRunRow + 1);
    QCOMPARE(spy.size(), 1);
    QCOMPARE(spy.takeFirst().at(0).toInt(), 1);
    doc.selectRun(1);
    QVERIFY(!doc.followingLastRun());

    // The last run carries its own ordinal too — no sentinel — and it is the DOCUMENT
    // that reads the pick as "follow whichever run is last", so the pane, the record
    // menu and a restored session all mean the same thing by it.
    list->setCurrentRow(RunPane::kFirstRunRow + 3);
    QCOMPARE(spy.size(), 1);
    QCOMPARE(spy.takeFirst().at(0).toInt(), 3);
    doc.selectRun(3);
    QVERIFY(doc.followingLastRun());
    QCOMPARE(doc.selectedRun(), 3);

    // "All runs" is not a run and clears the mode, whatever was in force before it.
    doc.selectRun(RunPane::kAllRuns);
    QVERIFY(!doc.followingLastRun());
    QCOMPARE(doc.selectedRun(), -1);

    // A repopulation puts the current row back on the document's ordinal and reports
    // nothing — neither of these is a choice.
    doc.selectRun(1);
    pane.refresh();
    QCOMPARE(list->currentRow(), RunPane::kFirstRunRow + 1);
    doc.selectLastRun();
    pane.refresh();
    QCOMPARE(list->currentRow(), RunPane::kFirstRunRow + 3);
    QCOMPARE(spy.size(), 0);
}

void TestRunPane::aRuleSeparatesTheWholeFileFromTheRunsUnderIt()
{
    // "All runs" is a different kind of answer from any one run, and a run row is three
    // lines tall — so without a rule under it the top entry reads as the first member of
    // a list it is not a member of. The rule is a row of the list because that is the
    // only place a rule between two rows can be; everything else about it is arranged so
    // that it is not one a reader can reach.
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    pane.show();
    QVERIFY(QTest::qWaitForWindowExposed(&pane));
    QListWidget *list = runList(pane);
    QVERIFY(list);
    QSignalSpy spy(&pane, &RunPane::runSelected);

    QListWidgetItem *rule = list->item(RunPane::kSeparatorRow);
    QVERIFY(rule->data(RunPane::kSeparatorRole).isValid());
    QCOMPARE(rule->flags(), Qt::NoItemFlags);
    // It is neither a run nor a mode row, so it carries none of what the delegate
    // composes and nothing a type-ahead or an accessibility client would read out.
    QVERIFY(!rule->data(RunPane::kRunTitleRole).isValid());
    QVERIFY(rule->text().isEmpty());

    // ...and it is SHORTER than either kind of row it separates, which is the whole of
    // what makes it read as a rule rather than as a blank entry — and it is actually
    // INKED, which no assertion about geometry can see: a colour that came out equal to
    // the list's own ground is a row of empty space, which is the thing this replaced.
    if (!QFontDatabase::families().isEmpty()) {
        list->resize(300, 420);
        const QRect ruleRect = list->visualItemRect(rule);
        const int runH = list->visualItemRect(list->item(RunPane::kFirstRunRow)).height();
        QVERIFY2(ruleRect.height() > 0 && ruleRect.height() < runH / 2,
                 qPrintable(QStringLiteral("rule %1 px, run row %2 px")
                                .arg(ruleRect.height()).arg(runH)));

        QImage shot(list->viewport()->size(), QImage::Format_ARGB32);
        shot.fill(Qt::transparent);
        list->viewport()->render(&shot);
        // The ground is taken from INSIDE the row, at its very left edge — the line is
        // inset by the same margin the text keeps, so x == 0 is this row's own
        // background whatever the zebra band did with it. Comparing against the row
        // above instead reads the band as ink and passes against a line nothing drew.
        const int mid = ruleRect.center().y();
        const QRgb ground = shot.pixel(0, mid);
        int inked = 0;
        for (int y = ruleRect.top(); y <= ruleRect.bottom() && y < shot.height(); ++y)
            for (int x = 0; x < shot.width(); ++x)
                if (shot.pixel(x, y) != ground)
                    ++inked;
        QVERIFY2(inked > shot.width() / 2,
                 qPrintable(QStringLiteral("%1 pixels differ from the ground").arg(inked)));
    }

    // The arrow keys step straight over it — that is what the flags buy, and it is why
    // the row above and the row below are still one key press apart.
    list->setCurrentRow(RunPane::kFirstRunRow);
    spy.clear();
    list->setFocus();
    QTest::keyClick(list, Qt::Key_Up);
    QCOMPARE(list->currentRow(), RunPane::kAllRunsRow);
    QCOMPARE(spy.size(), 1);
    QCOMPARE(spy.takeFirst().at(0).toInt(), RunPane::kAllRuns);
}

void TestRunPane::aLogWithNoRunsIsTheWholeFileAndNothingElse()
{
    // No run-start pattern: nothing is detected, so "All runs" is the ONLY row — no rule
    // under it, since there is nothing for it to separate, and no run row to pick. The
    // document is still following the last run, which with no runs is the whole file,
    // exactly as a log with no run-start pattern has always been.
    Document doc;
    QTemporaryFile file;
    QVERIFY(file.open());
    file.write(kLog);
    file.flush();
    QVERIFY2(doc.open(file.fileName(), QString::fromLatin1(kPattern),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    QListWidget *list = runList(pane);
    QVERIFY(list);
    QCOMPARE(list->count(), 1);
    QCOMPARE(list->currentRow(), RunPane::kAllRunsRow);
    QVERIFY(doc.followingLastRun());
    QCOMPARE(doc.selectedRun(), -1);
    QVERIFY(!doc.viewRestricted()); // ...which is the whole file, as it always was
}

void TestRunPane::theRunListTakesTheSpareHeight()
{
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    pane.show();
    QVERIFY(QTest::qWaitForWindowExposed(&pane));

    auto settle = [&pane](int h) {
        pane.resize(360, h);
        for (int i = 0; i < 8; ++i)
            QApplication::processEvents();
    };

    settle(400);
    QListWidget *list = runList(pane);
    QVERIFY(list);
    const int list0 = list->height();
    // What sits under the list is a fixed number of rows and must stay one.
    auto *info = label(pane, "runInfo");
    auto *button = pane.findChild<QPushButton *>(QStringLiteral("runPreferences"));
    QVERIFY(info && button);
    const int info0 = info->height();
    const int button0 = button->height();
    QVERIFY(list0 > 0);

    settle(800);
    const int list1 = list->height();

    // 400 px more pane is 400 px more list, and none of it anyone else's — which is
    // what an addStretch(1) between the run box and the bottom row would silently undo.
    QVERIFY2(list1 >= list0 + 380,
             qPrintable(QString("list %1 -> %2").arg(list0).arg(list1)));
    QCOMPARE(info->height(), info0);
    QCOMPARE(button->height(), button0);
}

void TestRunPane::arrowingThroughTheListSelectsARun()
{
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    pane.show();
    QVERIFY(QTest::qWaitForWindowExposed(&pane));

    QListWidget *list = runList(pane);
    QVERIFY(list);
    QSignalSpy spy(&pane, &RunPane::runSelected);

    // A list is walked with the arrow keys as much as it is clicked, so the selection
    // travels on currentRowChanged rather than on a click signal. The pane opens on the
    // newest run, so the move that starts this is off it.
    QCOMPARE(list->currentRow(), RunPane::kFirstRunRow + 3);
    list->setCurrentRow(RunPane::kFirstRunRow); // the preamble, pinned
    QCOMPARE(spy.size(), 1);
    spy.clear();
    list->setCurrentRow(RunPane::kFirstRunRow + 3); // ...and back onto the newest run
    QCOMPARE(spy.size(), 1);
    spy.clear();
    list->setFocus();
    QTest::keyClick(list, Qt::Key_Up); // one row up == the run before it
    QCOMPARE(spy.size(), 1);
    QCOMPARE(spy.takeFirst().at(0).toInt(), 2);

    // Row 1 is "All runs", which is run index -1 and not a run.
    list->setCurrentRow(RunPane::kAllRunsRow);
    QCOMPARE(spy.size(), 1);
    QCOMPARE(spy.takeFirst().at(0).toInt(), RunPane::kAllRuns);
}

void TestRunPane::repopulatingTheListIsNotAChoice()
{
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    QListWidget *list = runList(pane);
    QVERIFY(list);
    QSignalSpy spy(&pane, &RunPane::runSelected);

    // refresh() runs on every live append, and it rebuilds the list — which clears it
    // (current row -1) and then sets the row back. Neither is the user choosing a run:
    // reporting one would yank the view to another run while the log was merely growing.
    pane.refresh();
    QCOMPARE(spy.size(), 0);
    QCOMPARE(list->currentRow(), RunPane::kFirstRunRow + 3);

    pane.setDocument(nullptr);
    QCOMPARE(spy.size(), 0);
}

void TestRunPane::withNoLogOpenTheListStillExplainsItself()
{
    // The list keeps its italic "All runs" row with no document bound, so it reads as
    // something to act on; the description under the list is what says there is
    // nothing behind it, and it must not be the one thing that falls silent here.
    RunPane pane;
    pane.setDocument(nullptr);

    QLabel *info = label(pane, "runInfo");
    QVERIFY(info);
    QVERIFY(!info->text().isEmpty());
    QCOMPARE(runList(pane)->count(), 1);
}

void TestRunPane::thePaneEditsNoPatternAndPointsAtPreferencesFromUnderTheList()
{
    // The run-start pattern is a setting of the log and is set in Preferences alone
    // (SPEC.md §3a). What the pane keeps is the description of what is in force and a
    // button to it — UNDER the list, since the list is what the pane is for.
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    pane.resize(360, 600);
    pane.show();
    QVERIFY(QTest::qWaitForWindowExposed(&pane));

    // No editor of any kind: a second place to type the pattern is what was removed.
    QVERIFY(pane.findChildren<QLineEdit *>().isEmpty());
    QVERIFY(pane.findChildren<QCheckBox *>().isEmpty());
    QCOMPARE(pane.findChildren<QPushButton *>().size(), 1);

    QListWidget *list = runList(pane);
    QLabel *info = label(pane, "runInfo");
    auto *button = pane.findChild<QPushButton *>(QStringLiteral("runPreferences"));
    QVERIFY(list && info && button);
    QVERIFY(info->isVisible() && button->isVisible());

    // Geometry and not text: the description and then the button, both below the list.
    const auto topIn = [&pane](QWidget *w) { return w->mapTo(&pane, QPoint(0, 0)).y(); };
    const int listBottom = topIn(list) + list->height();
    QVERIFY2(topIn(info) >= listBottom,
             qPrintable(QString("info at %1, list ends at %2").arg(topIn(info)).arg(listBottom)));
    QVERIFY(topIn(button) >= topIn(info) + info->height());

    QSignalSpy spy(&pane, &RunPane::preferencesRequested);
    QTest::mouseClick(button, Qt::LeftButton);
    QCOMPARE(spy.size(), 1);

    // ...and it is there with no log as well: the defaults carry a pattern too, and a
    // disabled button would swallow the click with nothing to say why.
    pane.setDocument(nullptr);
    QVERIFY(button->isEnabled());
    QTest::mouseClick(button, Qt::LeftButton);
    QCOMPARE(spy.size(), 2);
}

void TestRunPane::theDescriptionNamesThePatternInForce()
{
    // The field that used to show the pattern is gone, so the line under the list has to
    // say what the runs were split at — "4 runs" alone does not.
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    QLabel *info = label(pane, "runInfo");
    QVERIFY(info);
    QVERIFY2(info->text().contains(QStringLiteral("RUN START")), qPrintable(info->text()));

    // The pattern is the user's text and is shown as typed, never as markup.
    QCOMPARE(info->textFormat(), Qt::PlainText);

    // ...and it follows the matcher, so a pattern changed elsewhere is what it says.
    doc.setRunStart(QStringLiteral("<nothing here>"), false, Qt::CaseInsensitive);
    pane.refresh();
    QVERIFY2(info->text().contains(QStringLiteral("<nothing here>")), qPrintable(info->text()));

    doc.setRunStart(QString(), false, Qt::CaseInsensitive);
    pane.refresh();
    QVERIFY(!info->text().contains(QStringLiteral("<nothing here>")));
    QVERIFY(!info->text().isEmpty());
}

void TestRunPane::theButtonOpensPreferencesWithTheKeyboardInTheRunStartField()
{
    const QString path = m_dir.filePath(QStringLiteral("reveal.log"));
    QVERIFY(writeLog(path));

    MainWindow w;
    w.resize(1000, 700);
    w.show();
    QVERIFY(QTest::qWaitForWindowExposed(&w));
    QVERIFY(w.openFile(path));
    waitUntilIndexed(w);

    const RunSplittingResult r =
        setRunStartThroughPreferences(w, QString(), /*accept=*/false);
    QVERIFY2(r.otherModal.isEmpty(), qPrintable(r.otherModal));
    QVERIFY(r.sawDialog);
    QVERIFY(r.focusWasInTheField);

    // Cancelled: nothing was stored and nothing was split.
    Document *doc = documentOf(w);
    QVERIFY(doc);
    QCOMPARE(doc->runs().size(), 0);
    QVERIFY(storedRunStart(path).isEmpty());
}

void TestRunPane::settingTheRunStartInPreferencesResplitsTheOpenLog()
{
    // Preferences is the only place the pattern is set, so OK there has to re-split the
    // log in front — MainWindow::applySettings() diffed only the format fields, and a
    // change to the pattern alone was stored and left the open log split the old way
    // until it was next opened.
    const QString path = m_dir.filePath(QStringLiteral("resplit.log"));
    QVERIFY(writeLog(path));

    MainWindow w;
    w.resize(1000, 700);
    w.show();
    QVERIFY(QTest::qWaitForWindowExposed(&w));
    QVERIFY(w.openFile(path));
    waitUntilIndexed(w);

    Document *doc = documentOf(w);
    auto *list = w.findChild<QListWidget *>(QStringLiteral("runList"));
    auto *info = w.findChild<QLabel *>(QStringLiteral("runInfo"));
    QVERIFY(doc && list && info);
    QCOMPARE(doc->runs().size(), 0);

    const RunSplittingResult r = setRunStartThroughPreferences(w, QStringLiteral("RUN START"));
    QVERIFY2(r.otherModal.isEmpty(), qPrintable(r.otherModal));
    QVERIFY(r.sawDialog);

    QCOMPARE(documentOf(w), doc);    // the same document, not a reopen
    QCOMPARE(doc->runs().size(), 4); // preamble + three
    QCOMPARE(list->count(), RunPane::kFirstRunRow + 4);
    QVERIFY(info->text().contains(QStringLiteral("RUN START")));
    QCOMPARE(storedRunStart(path), QStringLiteral("RUN START"));
    // A new split starts on the newest run, following it.
    QVERIFY(doc->followingLastRun());
    QCOMPARE(list->currentRow(), RunPane::kFirstRunRow + 3);

    // And back: clearing it in Preferences is the whole file again.
    setRunStartThroughPreferences(w, QString());
    QCOMPARE(doc->runs().size(), 0);
    QCOMPARE(list->count(), 1);
}

// The pane's own reading of a run: what the three lines are built from. Asserted at the
// item-data seam rather than on a label, because there is no label — the delegate
// composes the row from these and the DisplayRole string is a one-line fallback for
// type-ahead and accessibility.
void TestRunPane::aRunRowCarriesItsNameItsSpanAndItsCounts()
{
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file, kNoisyLog), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    QListWidget *list = runList(pane);
    QVERIFY(list);
    QCOMPARE(list->count(), 6); // "All runs" + rule + preamble + three runs

    // The preamble is named for what it is; every other row is named by its ORDINAL,
    // which is what runSelected() carries and what the session stores.
    QCOMPARE(list->item(RunPane::kFirstRunRow + 1)->data(RunPane::kRunTitleRole).toString(),
             QStringLiteral("Run 1"));

    QListWidgetItem *run1 = list->item(RunPane::kFirstRunRow + 1);
    QCOMPARE(run1->data(RunPane::kRunErrorRole).toInt(), 1);
    QCOMPARE(run1->data(RunPane::kRunWarnRole).toInt(), 2);
    QCOMPARE(run1->data(RunPane::kRunFatalRole).toInt(), 0);

    QListWidgetItem *run2 = list->item(RunPane::kFirstRunRow + 2);
    QCOMPARE(run2->data(RunPane::kRunFatalRole).toInt(), 1);
    QCOMPARE(run2->data(RunPane::kRunErrorRole).toInt(), 0);

    // Nothing outstanding is zeros and not an absent role: the delegate distinguishes a
    // run row from a mode row by the TITLE role, so a run with a quiet log is still a
    // three-line row.
    QListWidgetItem *run3 = list->item(RunPane::kFirstRunRow + 3);
    QVERIFY(run3->data(RunPane::kRunTitleRole).isValid());
    QCOMPARE(run3->data(RunPane::kRunFatalRole).toInt(), 0);
    QCOMPARE(run3->data(RunPane::kRunErrorRole).toInt(), 0);
    QCOMPARE(run3->data(RunPane::kRunWarnRole).toInt(), 0);

    // The span is the run's own first and last instant, rendered in the DISPLAY zone
    // (invariant #10 — the stored value is UTC ms and the digits are a rendering of it).
    // Run 1 spans 10:00:01 to 10:00:04; the second stamp drops its date, which is the
    // same date, and that is what keeps the line inside a dock's width.
    const QString times = run1->data(RunPane::kRunTimesRole).toString();
    QVERIFY2(times.contains(QStringLiteral("2026-01-01 10:00:01")), qPrintable(times));
    QVERIFY2(times.endsWith(QStringLiteral("10:00:04")), qPrintable(times));
    QVERIFY2(!times.contains(QStringLiteral("2026-01-01 10:00:04")), qPrintable(times));

    // Whatever the row cannot fit is on the tooltip, counts included.
    QVERIFY(run1->toolTip().contains(QStringLiteral("1 ERROR")));
    QVERIFY(run1->toolTip().contains(QStringLiteral("2 WARN")));
}

void TestRunPane::theAllRunsRowSaysWhatItWillShow()
{
    // "All runs" resolves to a stretch of this log, so a reader picking it is asking
    // exactly what they ask of a run: what does it cover, and is there anything wrong in
    // it. It carries the same three lines a run row does, and what it reports is what it
    // will actually SHOW — the whole file. It stays ITALIC, because saying what a row
    // will show does not make it a run: a log may well start a run with a line that
    // reads like that name.
    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file, kNoisyLog), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    QListWidget *list = runList(pane);
    QVERIFY(list);

    QListWidgetItem *allRuns = list->item(RunPane::kAllRunsRow);
    QVERIFY(allRuns->data(RunPane::kRunTitleRole).isValid());
    QVERIFY(!allRuns->data(RunPane::kRunTimesRole).toString().isEmpty());
    QVERIFY(allRuns->font().italic());
    QVERIFY(!allRuns->text().isEmpty());

    // It is the fold over the file: the ERROR and the two WARNs of run 1 and the FATAL
    // of run 2, which is also the sum of the run rows below it — one fold behind both,
    // so the row cannot claim a total the rows under it do not add up to.
    QCOMPARE(allRuns->data(RunPane::kRunFatalRole).toInt(), 1);
    QCOMPARE(allRuns->data(RunPane::kRunErrorRole).toInt(), 1);
    QCOMPARE(allRuns->data(RunPane::kRunWarnRole).toInt(), 2);
    const QString allTimes = allRuns->data(RunPane::kRunTimesRole).toString();
    QVERIFY2(allTimes.contains(QStringLiteral("2026-01-01 10:00:00")), qPrintable(allTimes));
    QVERIFY2(allTimes.endsWith(QStringLiteral("10:00:08")), qPrintable(allTimes));

    // The last run is a RUN row and says only what is in that run — run 3 has nothing
    // above INFO — so the two rows say DIFFERENT things, which is what makes this a test
    // of the mapping and not of "some numbers".
    QListWidgetItem *lastRun = list->item(RunPane::kFirstRunRow + 3);
    QCOMPARE(lastRun->data(RunPane::kRunFatalRole).toInt(), 0);
    QCOMPARE(lastRun->data(RunPane::kRunErrorRole).toInt(), 0);
    QCOMPARE(lastRun->data(RunPane::kRunWarnRole).toInt(), 0);
    // ...and only it says what selecting it additionally means, that being the one thing
    // about the row a reader can no longer read off a row of its own.
    QVERIFY(lastRun->toolTip().contains(QStringLiteral("newest")));
    QVERIFY(!list->item(RunPane::kFirstRunRow + 2)->toolTip().contains(QStringLiteral("newest")));

    // With NO document there is nothing to report, so "All runs" falls back to the
    // one-line italic entry the pane opens with — a span and a count made of nothing is
    // worse than neither, and the absence of the title role is exactly how the delegate
    // leaves such a row to the base class. Nothing else is in the list at all.
    pane.setDocument(nullptr);
    QCOMPARE(list->count(), 1);
    QListWidgetItem *unbound = list->item(RunPane::kAllRunsRow);
    QVERIFY(!unbound->data(RunPane::kRunTitleRole).isValid());
    QVERIFY(!unbound->data(RunPane::kRunTimesRole).isValid());
    QVERIFY(unbound->font().italic());
    QVERIFY(!unbound->text().isEmpty());
    QVERIFY(!unbound->toolTip().isEmpty());
}

void TestRunPane::aRunRowIsGivenThreeLinesOfHeight()
{
    // A height claim, so it needs a resolved font: Windows offscreen has no font
    // database at all and every advance there comes back 0 (CLAUDE.md).
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolvable on this platform");

    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file, kNoisyLog), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    QListWidget *list = runList(pane);
    QVERIFY(list);
    list->resize(300, 420);

    // NOT uniform, and still not: Qt measures the FIRST item under that flag, and with no
    // document bound the first item is a one-line "All runs" row — so a pane that is bound
    // after it is shown would give every run row a third of the height it needs.
    QVERIFY(!list->uniformItemSizes());

    const int oneLine = QFontMetrics(list->font()).height();
    const int modeRow = list->visualItemRect(list->item(RunPane::kAllRunsRow)).height();
    const int runRow = list->visualItemRect(list->item(RunPane::kFirstRunRow + 1)).height();
    QVERIFY2(runRow >= 3 * oneLine,
             qPrintable(QStringLiteral("run row %1 px, one line %2 px").arg(runRow).arg(oneLine)));
    // "All runs" is three lines too now that it reports what it will show, and they are
    // the same three lines — a list whose rows were a different height for the same
    // content would read as two lists.
    QCOMPARE(modeRow, runRow);

    // With no document it goes back to one line, which is what the flag above is about.
    pane.setDocument(nullptr);
    const int unbound = list->visualItemRect(list->item(RunPane::kAllRunsRow)).height();
    QVERIFY2(unbound < 2 * oneLine,
             qPrintable(QStringLiteral("unbound All-runs row %1 px, one line %2 px")
                            .arg(unbound).arg(oneLine)));
}

void TestRunPane::aRunRowIsNoWiderThanTheListSoItsLinesElide()
{
    // The delegate elides its three lines against the row's rect, and a non-wrapping
    // QListView makes that rect max(the delegate's hint, the viewport) wide — so a hint
    // carrying the row's NATURAL width made every row whose span line was wider than the
    // list wider than the list too. Its lines were then cut off at the viewport's edge
    // with no ellipsis, and a chip could be drawn half, the "not drawn unless it fits
    // whole" rule having been asked about an edge nobody can see. Only an empty font
    // database made that happen in the default pane width (a box glyph is a whole em
    // wide), so the overflow is made here instead, by a font scaled from what was
    // measured rather than written down — which is what lets this case see it under the
    // ordinary font as well.
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolvable on this platform");

    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file, kNoisyLog), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    pane.show();
    QVERIFY(QTest::qWaitForWindowExposed(&pane));
    pane.resize(360, 700);
    for (int i = 0; i < 8; ++i)
        QApplication::processEvents();

    QListWidget *list = runList(pane);
    QVERIFY(list);
    // Run 1's span is a range, the longest second line in the list.
    const QString times =
        list->item(RunPane::kFirstRunRow + 1)->data(RunPane::kRunTimesRole).toString();
    const int viewportWidth = list->viewport()->width();
    const int timesWidth = QFontMetrics(list->font()).horizontalAdvance(times);
    QVERIFY(viewportWidth > 0 && timesWidth > 0);

    QFont big = list->font();
    const qreal scale = qMax(2.0, 2.0 * viewportWidth / timesWidth);
    if (big.pointSizeF() > 0)
        big.setPointSizeF(big.pointSizeF() * scale);
    else
        big.setPixelSize(qRound(big.pixelSize() * scale));
    list->setFont(big);
    for (int i = 0; i < 8; ++i)
        QApplication::processEvents();

    // Or the case tests nothing: a span line that still fits elides nowhere.
    QVERIFY2(QFontMetrics(list->font()).horizontalAdvance(times) > list->viewport()->width(),
             qPrintable(QStringLiteral("the span line is %1 px in a %2 px viewport")
                            .arg(QFontMetrics(list->font()).horizontalAdvance(times))
                            .arg(list->viewport()->width())));

    for (int row = 0; row < list->count(); ++row) {
        const QRect r = list->visualItemRect(list->item(row));
        QVERIFY2(r.left() >= 0 && r.right() < list->viewport()->width(),
                 qPrintable(QStringLiteral("row %1 spans x %2..%3 in a %4 px viewport")
                                .arg(row).arg(r.left()).arg(r.right())
                                .arg(list->viewport()->width())));
    }
}

void TestRunPane::theCountsAreDrawnInTheDefaultLevelColours()
{
    // The claim is a COLOUR, which exists nowhere but in pixels: every widget here holds
    // the same values whatever the chips are painted in. What it pins is that the pane
    // and the log make one statement rather than two — a run's ERROR count wears the
    // colour HighlighterSet::defaults() gives an ERROR record (SPEC.md §7).
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolvable on this platform");

    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file, kNoisyLog), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    // Shown and settled, because what is grabbed below is the list's LAID-OUT size: a
    // resize() on a child inside an unshown layout is redistributed the moment anything
    // activates that layout, and the grab would then be of a viewport too short to hold
    // the rows the rects are read from.
    pane.show();
    QVERIFY(QTest::qWaitForWindowExposed(&pane));
    pane.resize(360, 700);
    for (int i = 0; i < 8; ++i)
        QApplication::processEvents();

    QListWidget *list = runList(pane);
    QVERIFY(list);
    // Not the selected row: a selection fill is the style's and would be what is being
    // measured if the chip happened not to be drawn at all.
    list->setCurrentRow(RunPane::kFirstRunRow + 3);

    const bool dark = isDarkPalette(list->palette());
    QColor errorBg;
    QColor fatalBg;
    for (const HighlightRule &r : HighlighterSet::defaults().rules) {
        if (!r.match.priorityEnabled)
            continue;
        if (r.match.minPriority == Priority::Error)
            errorBg = HighlightPalette::color(r.background, dark);
        if (r.match.minPriority == Priority::Fatal)
            fatalBg = HighlightPalette::color(r.background, dark);
    }
    QVERIFY(errorBg.isValid() && fatalBg.isValid());
    QVERIFY(errorBg != fatalBg); // or the two assertions below prove nothing

    const QImage shot = list->grab().toImage().convertToFormat(QImage::Format_RGB32);

    const auto rowHolds = [&shot, list](int row, const QColor &c) {
        const QRect r = list->visualItemRect(list->item(row));
        // A row read against a viewport too short to hold it would answer "no colour"
        // for the most ordinary of reasons, so the rect being on screen IS the test's
        // precondition rather than something to quietly clip away.
        if (!shot.rect().contains(r))
            return false;
        for (int y = r.top(); y <= r.bottom(); ++y)
            for (int x = r.left(); x <= r.right(); ++x)
                if (shot.pixelColor(x, y).rgb() == c.rgb())
                    return true;
        return false;
    };

    for (int row = 0; row < list->count(); ++row)
        QVERIFY2(shot.rect().contains(list->visualItemRect(list->item(row))),
                 "the list's viewport does not hold every row it is asked about");

    // Run 1 has the ERROR and run 2 the FATAL, and neither wears the other's colour —
    // which is what makes this a test of the mapping and not of "something red".
    QVERIFY(rowHolds(RunPane::kFirstRunRow + 1, errorBg));
    QVERIFY(!rowHolds(RunPane::kFirstRunRow + 1, fatalBg));
    QVERIFY(rowHolds(RunPane::kFirstRunRow + 2, fatalBg));
    QVERIFY(!rowHolds(RunPane::kFirstRunRow + 2, errorBg));

    // ...and a run with nothing outstanding wears neither.
    QVERIFY(!rowHolds(RunPane::kFirstRunRow + 3, errorBg));
    QVERIFY(!rowHolds(RunPane::kFirstRunRow + 3, fatalBg));
}

// The zebra band (SPEC.md §3a). A run row is three lines and carries no separator, so
// without it a list of runs is one block of text in which the reader has to work out
// where one run stops and the next begins. Pixels are the only place it exists — every
// widget holds the same values banded or not — and the band must be read against the
// row's OWN fill rather than against a written-down colour: QPalette::AlternateBase is
// the role the style reads and nothing obliges a theme to make it differ from Base,
// which is the whole reason this pane does not simply switch alternating colours on and
// trust the theme (the log table's own band measured 1.00:1 on a white theme).
void TestRunPane::theRowsAlternateInABandThatIsVisibleOnThisTheme()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolvable on this platform");

    Document doc;
    QTemporaryFile file;
    QVERIFY2(openLog(doc, file), qPrintable(doc.lastError()));

    RunPane pane;
    pane.setDocument(&doc);
    pane.show();
    QVERIFY(QTest::qWaitForWindowExposed(&pane));
    pane.resize(360, 700);
    for (int i = 0; i < 8; ++i)
        QApplication::processEvents();

    QListWidget *list = runList(pane);
    QVERIFY(list);
    QVERIFY(list->alternatingRowColors());
    // Row 0 is the selected one, so the two rows compared below carry no selection fill:
    // a highlight is the style's own and would be what was measured otherwise.
    list->setCurrentRow(RunPane::kFirstRunRow + 3);
    for (int i = 0; i < 4; ++i)
        QApplication::processEvents();

    const QColor base = list->palette().color(QPalette::Base);
    const QColor band = list->palette().color(QPalette::AlternateBase);
    // The band is a colour the theme may never have supplied: it is derived here, and a
    // theme that leaves AlternateBase equal to Base would take the stripe away in
    // silence — which is exactly what this asserts did not happen.
    QCOMPARE(band, alternateRowColor(list->palette()));
    QVERIFY(band != base);

    const QImage shot = list->grab().toImage().convertToFormat(QImage::Format_RGB32);
    const auto fillOf = [&shot, list](int row) {
        const QRect r = list->visualItemRect(list->item(row));
        QMap<QRgb, int> counts;
        if (!shot.rect().contains(r))
            return QRgb(0);
        for (int y = r.top(); y <= r.bottom(); ++y)
            for (int x = r.left(); x <= r.right(); ++x)
                ++counts[shot.pixelColor(x, y).rgb()];
        // The row's FILL is whatever most of it is painted in — text, chips and the
        // frame are a minority of a three-line row by construction.
        QRgb best = 0;
        int most = 0;
        for (auto it = counts.cbegin(); it != counts.cend(); ++it)
            if (it.value() > most) { most = it.value(); best = it.key(); }
        return best;
    };

    // Row 1 ("All runs") is the alternate of row 0; row 2 is the first run row and is
    // back on the base fill. Both are asserted, so a band drawn over EVERY row would
    // fail this as surely as one drawn over none.
    QCOMPARE(fillOf(1), band.rgb());
    QCOMPARE(fillOf(2), base.rgb());
    // ...and the run rows themselves alternate, which is the case the band exists for:
    // those are the three-line rows.
    QCOMPARE(fillOf(3), band.rgb());
}

int main(int argc, char *argv[])
{
    // The window-level cases build a real MainWindow, which restores a session and
    // reads and writes logsettings.json — so every persistent store is isolated under a
    // throwaway config home, exactly as tst_lastrun and tst_sessiongui do. Without it
    // these cases would open the developer's own tabs and rewrite their settings tree.
    QTemporaryDir configHome;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());
    qputenv("XDG_DATA_HOME", configHome.path().toUtf8());
    qputenv("HOME", configHome.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");

    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("loftail-test"));
    QApplication::setApplicationName(QStringLiteral("loftail-test-runpane"));

    TestRunPane tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "tst_runpane.moc"
