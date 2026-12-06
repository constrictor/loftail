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

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QImage>
#include <QLineEdit>
#include <QScrollBar>
#include <QSettings>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>

#include "ConfigReset.h"
#include "DensityMap.h"
#include "DensityScrollBar.h"
#include "Document.h"
#include "DocumentContext.h"
#include "DocumentView.h"
#include "LiveController.h"
#include "FindBar.h"
#include "Highlight.h"
#include "LogModel.h"
#include "LogView.h"
#include "MainWindow.h"
#include "Palette.h"
#include "UiColors.h"

using namespace loftail;

// The density marks inside the scrollbar (SPEC.md §5, ARCHITECTURE.md §7.1.7), driven
// through a REAL MainWindow like tst_multidoc and tst_find.
//
// Almost everything here has to be read off RENDERED PIXELS, because that is the only
// place any of it shows: the widget holds the right buckets whether or not they are
// drawn where the thumb would put them, and the whole claim of the feature is about
// where a mark sits.
class TestDensityBar : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dir;

    // One FATAL among `lines` INFO records at `fatalAt`, which the seeded rules
    // (HighlighterSet::defaults) colour and nothing else in the log matches.
    // Records below `tallBefore` get continuation lines every `tallEvery`, which makes
    // the file's LINE space and its RECORD space differ NON-UNIFORMLY. Uniformly would
    // not do: stretching every record equally leaves the two coordinates proportional,
    // so a bar placing marks by record index would land in the same place and the
    // placement case would assert nothing.
    static void writeLog(const QString &path, int lines, int fatalAt, int tallEvery = 0,
                         int tallBefore = 0)
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        for (int i = 0; i < lines; ++i) {
            f.write(QStringLiteral("2026-08-25 10:00:%1,000 [main] %2 app.svc - line %3 needle%4\n")
                        .arg(i % 60, 2, 10, QLatin1Char('0'))
                        .arg(i == fatalAt ? QStringLiteral("FATAL") : QStringLiteral("INFO "))
                        .arg(i)
                        .arg(i % 100 == 3 ? QStringLiteral("!") : QString())
                        .toUtf8());
            if (tallEvery > 0 && i < tallBefore && i % tallEvery == 0)
                for (int k = 0; k < 16; ++k)
                    f.write("    at continuation line\n"); // no timestamp: same record
        }
        f.close();
    }

    static LogView *logView(const MainWindow &w)
    {
        return w.findChild<LogView *>(QStringLiteral("logView"));
    }

    static DensityScrollBar *bar(const MainWindow &w)
    {
        LogView *v = logView(w);
        return v ? v->densityBar() : nullptr;
    }

    // `records` is how many the log holds, and waiting for ALL of them is the point of
    // the argument. The highlight rules are resolved when the INDEX FINISHES, not when
    // the first records arrive — so a rule lane scanned after "recordCount() > 0" can be
    // complete and empty, and nothing rescans a complete lane until the rules move. That
    // is a race the log's size and the machine's speed decide, which is what it looks
    // like from CI: green twice and red once on the same commit, on three builds of the
    // same source. So: wait for every record, let the finish land, and only then take
    // the lane — dropped first, since it may have been taken too early already.
    static void openAndSettle(MainWindow &w, const QString &path, int records)
    {
        w.openFile(path);
        QTRY_VERIFY(logView(w) != nullptr);
        QTRY_COMPARE(logView(w)->recordCount(), records);
        QTRY_VERIFY(bar(w) != nullptr);
        QCoreApplication::processEvents();
        // The scan is sliced over the next few frames by design; a test wants the
        // finished answer, so it asks for it directly.
        bar(w)->invalidateRules();
        bar(w)->scanNowForTests();
        QCoreApplication::processEvents();
    }

    // The vertical run of pixels in the bar that are neither its base fill nor its
    // divider — i.e. the marks. Returns {-1, -1} when there are none.
    //
    // Rows under the THUMB are skipped: it is drawn translucent over the marks, so its
    // own pixels differ from the base too and would otherwise read as a mark the length
    // of a viewport. Every case that reads a band therefore parks the thumb away from
    // the mark it is asking about.
    static QPair<int, int> markBand(DensityScrollBar *s, int fromX, int toX)
    {
        const QImage img = s->grab().toImage();
        const QColor base = s->palette().base().color();
        const QRect thumb = s->thumbRect();
        int top = -1;
        int bottom = -1;
        for (int y = 0; y < img.height(); ++y) {
            if (y >= thumb.top() && y <= thumb.bottom())
                continue;
            bool marked = false;
            for (int x = fromX; x < qMin(toX, img.width()); ++x)
                if (QColor(img.pixel(x, y)) != base)
                    marked = true;
            if (!marked)
                continue;
            if (top < 0)
                top = y;
            bottom = y;
        }
        return {top, bottom};
    }

    // Where the marks of the rules and of Find are drawn. Asked of the bar rather than
    // written down as a fraction of its width: the columns are allocated per rule that
    // fires and per armed query, so a lane's x range moves with the log — and a test
    // sampling a hard-coded strip reads the rule lane's marks as the find lane's the
    // moment the split changes.
    static QRect rulesArea(DensityScrollBar *s)
    {
        QRect area;
        for (int rule = 0; rule < 8; ++rule)
            area = area.united(s->ruleColumnRect(rule));
        return area;
    }
    static QPair<int, int> rulesBand(DensityScrollBar *s)
    {
        const QRect area = rulesArea(s);
        if (area.isNull())
            return {-1, -1};
        return markBand(s, area.left(), area.right() + 1);
    }
    static QPair<int, int> findBand(DensityScrollBar *s)
    {
        const QRect area = s->findColumnRect();
        if (area.isNull())
            return {-1, -1};
        return markBand(s, area.left(), area.right() + 1);
    }

    // Park the thumb at the top of the range, so a mark anywhere else in the log is not
    // hidden under it. Also detaches follow, which none of the band cases cares about.
    static void scrollToTop(MainWindow &w)
    {
        logView(w)->verticalScrollBar()->setValue(0);
        QCoreApplication::processEvents();
    }


    // The thumb's ink either side of its own row, measured from the divider on the left
    // and from the bar's edge on the right.
    static QPair<int, int> thumbMargins(DensityScrollBar *s)
    {
        const QImage img = s->grab().toImage();
        const QColor base = s->palette().base().color();
        const int y = s->thumbRect().center().y();
        int firstX = -1;
        int lastX = -1;
        for (int x = 1; x < img.width(); ++x) { // x 0 is the divider, not the bar's ground
            if (QColor(img.pixel(x, y)) == base)
                continue;
            if (firstX < 0)
                firstX = x;
            lastX = x;
        }
        if (firstX < 0)
            return {-1, -1};
        return {firstX - 1, img.width() - 1 - lastX};
    }

    // Whether `colour` is drawn anywhere in the bar outside the thumb.
    static bool barShows(DensityScrollBar *s, const QColor &colour)
    {
        const QImage img = s->grab().toImage();
        const QRect thumb = s->thumbRect();
        for (int y = 0; y < img.height(); ++y) {
            if (y >= thumb.top() && y <= thumb.bottom())
                continue;
            for (int x = 0; x < img.width(); ++x)
                if (QColor(img.pixel(x, y)) == colour)
                    return true;
        }
        return false;
    }

    // The colour the bar draws one of the seeded rules' records in.
    static QColor ruleColour(DensityScrollBar *s, int rule)
    {
        return HighlightPalette::color(HighlighterSet::defaults().rules.at(rule).background,
                                       isDarkPalette(s->palette()));
    }

private slots:

    void init()
    {
        clearLogSettings();
        // The marks' on/off is an APPLICATION preference in plain QSettings, not one of
        // the per-log stores — so a case that switches them off leaves them off for every
        // case after it, and this suite would pass or fail on the order QtTest ran them
        // in. The same trap ConfigReset.h exists for, one store over.
        QSettings().remove(QStringLiteral("densityStrip"));
    }

    // --- what the scan COSTS, counted (ARCHITECTURE.md §7.1.7) --------------
    //
    // The marks are never sampled: every row is asked, which is the whole point of a
    // FATAL among ten million records. What makes that affordable is stated as a budget
    // — 4 ms every 20 ms — and a budget in milliseconds is not something to assert on a
    // shared runner. What CAN be asserted exactly is the bookkeeping the budget rests
    // on: the scan is sliced and RESUMES rather than restarting, so it converges and
    // asks about each row exactly once; and it does not run at all while the bar is off
    // screen, which is what keeps ten open logs from being ten scans.
    //
    // Rows scanned is the counted quantity, and DensityMap::scanned() only ever counts
    // rows a probe was actually run for.
    void aHiddenBarScansNothingAndAVisibleOneConvergesWithoutRescanningARow()
    {
        const QString path = m_dir.filePath(QStringLiteral("cost.log"));
        constexpr int kRecords = 4000;
        writeLog(path, kRecords, 3000);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, kRecords);

        DensityScrollBar *s = bar(w);
        QVERIFY(s);
        const DensityMap &map = s->map();
        QCOMPARE(map.rows(), kRecords);

        // Off screen, with a lane that has everything still to do: the timer is stopped
        // by the hide, so nothing is scanned however long the event loop runs.
        w.hide();
        QVERIFY(!s->isVisible());
        s->invalidateRules();
        QCOMPARE(map.scanned(DensityMap::Lane::Rules), 0);
        for (int turn = 0; turn < 20; ++turn)
            QTest::qWait(20);
        QCOMPARE(map.scanned(DensityMap::Lane::Rules), 0);

        // Back on screen it picks the scan up and finishes it in slices, each one
        // resuming where the last stopped: scanned() is monotonic and lands exactly on
        // the row count, which is every row asked about once and no row asked twice.
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        int last = 0;
        bool sliced = false;
        for (int turn = 0; turn < 400 && !map.complete(DensityMap::Lane::Rules); ++turn) {
            QTest::qWait(10);
            const int now = map.scanned(DensityMap::Lane::Rules);
            QVERIFY2(now >= last, "the scan went backwards: a slice restarted it");
            if (now > 0 && now < map.rows())
                sliced = true; // caught mid-flight, which is what "in slices" means
            last = now;
        }
        QVERIFY2(map.complete(DensityMap::Lane::Rules), "the sliced scan never converged");
        QCOMPARE(map.scanned(DensityMap::Lane::Rules), map.rows());
        Q_UNUSED(sliced) // a fast machine may finish a 4000-row lane in one slice
        QVERIFY(map.anyMark(DensityMap::Lane::Rules)); // and it found the FATAL

        // A finished scan stops paying for itself: the slice timer is not left running.
        QTest::qWait(60);
        const auto timers = s->findChildren<QTimer *>();
        for (QTimer *t : timers)
            QVERIFY2(!t->isActive(), "the slice timer is still running with nothing to scan");
    }

    // The marks are IN the scrollbar, so there is one control and not two: the view's
    // own verticalScrollBar() is the marked bar, and switching the marks off leaves an
    // ordinary — narrower — scrollbar behind.
    void theMarksLiveInTheScrollbarItselfAndGiveTheirWidthBackWhenSwitchedOff()
    {
        const QString path = m_dir.filePath(QStringLiteral("a.log"));
        writeLog(path, 400, 200);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 400);

        LogView *v = logView(w);
        QVERIFY(v->densityStripVisible());
        DensityScrollBar *s = bar(w);
        QVERIFY(s);
        // Not a widget BESIDE the scrollbar: the view has exactly one, and this is it.
        QCOMPARE(static_cast<QScrollBar *>(s), v->verticalScrollBar());
        QVERIFY(s->isVisible());
        const int withMarks = v->viewport()->width();
        const int markedWidth = s->width();

        QAction *toggle = w.findChild<QAction *>(QStringLiteral("densityStripAction"));
        QVERIFY(toggle);
        QVERIFY(toggle->isChecked());
        toggle->trigger();
        QVERIFY(!v->densityStripVisible());
        QVERIFY(v->densityBar() == nullptr); // replaced, so it stops scanning
        QVERIFY(v->verticalScrollBar() != nullptr);
        QCoreApplication::processEvents();
        // A plain bar is narrower, and every pixel it gives up goes to the text.
        const int plainWidth = v->verticalScrollBar()->width();
        QVERIFY2(plainWidth <= markedWidth, "a plain scrollbar is not wider than the marked one");
        QCOMPARE(v->viewport()->width(), withMarks + (markedWidth - plainWidth));
    }

    // The claim the whole design turns on: a mark sits where the SCROLLBAR would put
    // that record, in line units — not at its record index, which on a log carrying
    // multi-line records is somewhere else entirely.
    void aMarkSitsWhereTheScrollbarWouldPutItsRecord()
    {
        const QString path = m_dir.filePath(QStringLiteral("tall.log"));
        // The FIRST 300 records carry the continuation lines and the FATAL is three
        // quarters of the way through by record — so by line it is nine tenths of the
        // way down, and the two candidate positions are some ninety pixels apart.
        writeLog(path, 800, 600, 4, 300);
        MainWindow w;
        w.resize(900, 700);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 800);
        scrollToTop(w);

        LogView *v = logView(w);
        DensityScrollBar *s = bar(w);
        const auto band = rulesBand(s);
        QVERIFY2(band.first >= 0, "the seeded FATAL rule marked nothing at all");

        const int fatalRow = 600;
        const int h = s->height();
        // Both fractions are counted from the file that was WRITTEN, not asked of the
        // view: an expectation taken from scrollFractionOfRow() would move with the very
        // function under test and the case would pass however that function was spelled.
        // 800 records; the first 300 carry 16 continuation lines every 4th, so 75 x 16 =
        // 1200 extra lines, all of them ABOVE the FATAL. 2000 lines in all, 1800 of them
        // before it.
        QCOMPARE(v->recordCount(), 800);
        const int lineY = int(1800.0 / 2000.0 * h);
        const int rowY = int(qreal(fatalRow) / 800.0 * h);
        QVERIFY2(qAbs(lineY - rowY) > 20, "line space and record space did not diverge");
        // The band is a bucket wide plus the minimum mark height, so it is a range and
        // not a point; what matters is which of the two candidate positions it covers.
        QVERIFY(band.first <= lineY + 4 && band.second >= lineY - 4);
        QVERIFY(!(band.first <= rowY + 4 && band.second >= rowY - 4));
    }

    // What uniting the two controls BUYS, and the thing a separate strip could not do:
    // scroll until the marked record is the one at the top of the viewport, and the mark
    // is under the thumb. A strip beside the bar was out by the header's height plus
    // whatever the style spends on arrow buttons, and by the page step besides.
    void theMarkForARecordIsCoveredByTheThumbThatShowsIt()
    {
        const QString path = m_dir.filePath(QStringLiteral("thumb.log"));
        writeLog(path, 800, 600, 4, 300);
        MainWindow w;
        w.resize(900, 700);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 800);

        LogView *v = logView(w);
        DensityScrollBar *s = bar(w);
        // The band while the thumb is parked out of the way, so markBand can see it.
        scrollToTop(w);
        const auto band = rulesBand(s);
        QVERIFY2(band.first >= 0, "the seeded FATAL rule marked nothing at all");

        // Now put the FATAL record at the top of the viewport — the scroll position the
        // reader lands on by clicking that mark — and ask where the thumb went.
        const qreal f = v->scrollFractionOfRow(600);
        v->verticalScrollBar()->setValue(
            int(f * (v->verticalScrollBar()->maximum() + v->verticalScrollBar()->pageStep())));
        QCoreApplication::processEvents();
        const QRect thumb = s->thumbRect();
        QVERIFY2(band.first <= thumb.bottom() && band.second >= thumb.top(),
                 "the mark and the thumb showing that record are in different places");
        // And in its UPPER half, at or above the centre line — not merely somewhere along
        // a viewport-tall thumb. Not at its top to the pixel: where the floor stretches a
        // thumb the stretch is split equally above and below the exact band, so the record
        // at the top of the viewport sits half the stretch below the drawn top.
        QVERIFY(band.first >= thumb.top() - 1);
        QVERIFY(band.first <= s->centreLineY());
    }

    // Find marks go in their own lane, and arming Find must not throw away the rule
    // lane — that is the whole reason there are two lanes over one bucket geometry.
    void findMarksItsOwnLaneAndLeavesTheRuleLaneAlone()
    {
        const QString path = m_dir.filePath(QStringLiteral("find.log"));
        writeLog(path, 400, 200);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 400);
        scrollToTop(w);

        DensityScrollBar *s = bar(w);
        QVERIFY(rulesBand(s).first >= 0);
        QCOMPARE(findBand(s).first, -1); // nothing is being searched for yet

        FindBar *fb = w.findChild<FindBar *>();
        QVERIFY(fb);
        QLineEdit *box = fb->findChild<QLineEdit *>();
        QVERIFY(box);
        fb->activate();
        QTest::keyClicks(box, QStringLiteral("needle!"));
        QTRY_VERIFY(!logView(w)->findMatcher().isEmpty());
        s->scanNowForTests();
        scrollToTop(w);

        QVERIFY2(findBand(s).first >= 0, "the armed query marked nothing");
        QVERIFY2(rulesBand(s).first >= 0, "arming Find threw the rule lane away");

        // And closing the bar takes the find marks with it, exactly as it takes the
        // in-table ones: the query is off the screen, so a mark claiming it is not.
        logView(w)->clearFindMatcher();
        s->scanNowForTests();
        QCOMPARE(findBand(s).first, -1);
        QVERIFY(rulesBand(s).first >= 0);
    }

    // A click is a scroll, and it is the USER's scroll — so it detaches follow exactly
    // as dragging the thumb does, rather than being fought by the next append. On a
    // minimap a click means "go there", never the page-step an ordinary scrollbar does.
    void clickingTheBarScrollsThereAndDetachesFollow()
    {
        const QString path = m_dir.filePath(QStringLiteral("click.log"));
        writeLog(path, 4000, 3000);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 4000);

        LogView *v = logView(w);
        DensityScrollBar *s = bar(w);
        QVERIFY(v->following()); // every open follows the tail

        QTest::mouseClick(s, Qt::LeftButton, Qt::NoModifier, QPoint(s->width() / 2, 10));
        QVERIFY(!v->following());
        // Near the TOP of the range, because that is where the click landed — a page
        // step would have moved it by one screen and left it near the bottom.
        QVERIFY(v->verticalScrollBar()->value() < v->verticalScrollBar()->maximum() / 4);
    }

    // The bar takes the whole left-button sequence itself — the press latches the drag
    // and puts the slider down, the release clears both — so every other way the sequence
    // can END has to clear them too. A tab switched away mid-drag never sees the release,
    // and a bar left latched wears the held-thumb fill and tells QAbstractSlider a drag is
    // in progress that nobody is holding. LogView::hideEvent() already ends its own drag
    // for exactly this reason (CLAUDE.md, "taking one event of a gesture means taking its
    // whole SEQUENCE").
    void aDragAbandonedByHidingTheBarDoesNotStayDown()
    {
        const QString path = m_dir.filePath(QStringLiteral("abandon.log"));
        writeLog(path, 4000, 3000);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 4000);

        LogView *v = logView(w);
        DensityScrollBar *s = bar(w);

        // Press and hold, then hide the bar with the button still down.
        QTest::mousePress(s, Qt::LeftButton, Qt::NoModifier, QPoint(s->width() / 2, 10));
        QVERIFY(s->isSliderDown());
        s->hide();
        QVERIFY(!s->isSliderDown());

        s->show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        QVERIFY(!s->isSliderDown());

        // And the next click is an ordinary one: it jumps to where it was aimed rather
        // than continuing a drag nobody is holding.
        const int lowDown = s->height() - 20;
        QTest::mouseClick(s, Qt::LeftButton, Qt::NoModifier, QPoint(s->width() / 2, lowDown));
        QVERIFY(!s->isSliderDown());
        QVERIFY(v->verticalScrollBar()->value() > v->verticalScrollBar()->maximum() / 2);
    }

    // A background tab must not scan: ten open logs would otherwise be ten scans, and
    // nine of them for marks nobody can see.
    void aBackgroundTabDoesNotScan()
    {
        const QString first = m_dir.filePath(QStringLiteral("bg1.log"));
        const QString second = m_dir.filePath(QStringLiteral("bg2.log"));
        writeLog(first, 300, 100);
        writeLog(second, 300, 100);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        w.openFile(first);
        w.openFile(second);
        QTRY_COMPARE(w.findChildren<LogView *>(QStringLiteral("logView")).size(), 2);
        const auto views = w.findChildren<LogView *>(QStringLiteral("logView"));
        QTRY_VERIFY(views.at(0)->recordCount() > 0 && views.at(1)->recordCount() > 0);

        QTabWidget *tabs = w.findChild<QTabWidget *>(QStringLiteral("documentTabs"));
        QVERIFY(tabs);
        LogView *background = views.at(tabs->currentIndex() == 0 ? 1 : 0);
        QVERIFY(background->densityBar());
        QVERIFY(!background->densityBar()->isVisible());
        // Let a good many slices' worth of timer fire. The visible tab's bar finishes;
        // the hidden one has not started, because its timer never runs.
        QTest::qWait(200);
        QCOMPARE(background->densityBar()->map().scanned(DensityMap::Lane::Rules), 0);
    }

    // The marks and the thumb stand level with the ROWS, not with the frame. The bar is
    // laid out over the whole frame contents while the viewport starts below the header,
    // so a mark placed at a fraction of the widget sits a header's height above the
    // record it points at — 18 px at the reference face, at the top of the log, tapering
    // to nothing at the bottom, which is exactly what "not quite aligned" looks like.
    void theMarksSitLevelWithTheRowsAndNotWithTheHeader()
    {
        const QString path = m_dir.filePath(QStringLiteral("track.log"));
        writeLog(path, 400, 0); // the FATAL is the FIRST record
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 400);

        LogView *v = logView(w);
        DensityScrollBar *s = bar(w);
        const int header = v->viewport()->mapTo(v, QPoint(0, 0)).y() - s->mapTo(v, QPoint(0, 0)).y();
        QVERIFY2(header > 0, "the view has no header, so this case tests nothing");
        QCOMPARE(s->trackRect().top(), header);
        QCOMPARE(s->trackRect().height(), v->viewport()->height());

        // Park the thumb at the far end so the mark for record 0 is not under it.
        v->verticalScrollBar()->setValue(v->verticalScrollBar()->maximum());
        QCoreApplication::processEvents();
        const auto band = rulesBand(s);
        QVERIFY2(band.first >= 0, "the seeded FATAL rule marked nothing at all");
        // Level with the first row of text, not with the header above it.
        QVERIFY(qAbs(band.first - s->trackRect().top()) <= 1);
    }

    // A lone ERROR among ten thousand WARNs is precisely what the bar exists to point
    // at, and it used to be invisible: the two shared one lane, so the ERROR lost the
    // pixels twice over — in the map, where a bucket of a big log covers dozens of rows
    // and kept one winning rule, and in the paint, where every mark is floored at two
    // pixels and the bucket drawn last won. A column per rule settles both.
    void aLoneMarkIsNotCoveredByACommonerOne()
    {
        const QString path = m_dir.filePath(QStringLiteral("crowd.log"));
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            for (int i = 0; i < 20000; ++i)
                f.write(QStringLiteral("2026-08-25 10:00:%1,000 [main] %2 app.svc - line %3\n")
                            .arg(i % 60, 2, 10, QLatin1Char('0'))
                            .arg(i == 10000 ? QStringLiteral("ERROR") : QStringLiteral("WARN "))
                            .arg(i)
                            .toUtf8());
        }
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 20000);
        scrollToTop(w);

        DensityScrollBar *s = bar(w);
        const QColor error = ruleColour(s, 1); // the seeded rules are FATAL, ERROR, WARN
        const QColor warn = ruleColour(s, 2);
        QVERIFY(error.isValid() && warn.isValid() && error != warn);
        QVERIFY2(barShows(s, warn), "the WARNs are not on the bar at all");
        QVERIFY2(barShows(s, error), "the one ERROR was covered by the WARNs around it");
        // And it is somewhere else across the bar, which is what makes that true however
        // the two happen to round into pixels.
        const QRect errorColumn = s->ruleColumnRect(1);
        const QRect warnColumn = s->ruleColumnRect(2);
        QVERIFY(!errorColumn.isNull() && !warnColumn.isNull());
        QVERIFY(!errorColumn.intersects(warnColumn));
    }

    // THE ROW THAT CHANGED AFTER IT WAS SCANNED (bugs.md 39). The map is a forward scan
    // behind a watermark, and until this was fixed the only things that ever moved a row
    // back behind it were a lane being cleared, a rebind and setRows()'s shrink. A live
    // log's trailing record grows IN PLACE — no row is inserted and none is removed — so
    // a record indexed while it was still being written, and scanned within a slice or
    // two of that, kept the answer its incomplete text gave for the life of the tab.
    //
    // Driven through the Find lane because its probe reads the record's whole text,
    // continuation lines included, which is exactly the OutOfMemoryError-inside-a-stack-
    // trace shape the entry names. The tick is driven by hand (tst_lastrun's route)
    // rather than waited for, so the watermark can be read before the scan timer runs.
    void aRecordThatGrowsAfterItWasScannedIsScannedAgain()
    {
        const QString path = m_dir.filePath(QStringLiteral("grow.log"));
        writeLog(path, 400, 200);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 400);

        // "needle!" is on records 3, 103, 203 and 303 and on nothing near the end.
        FindBar *fb = w.findChild<FindBar *>();
        QVERIFY(fb);
        QLineEdit *box = fb->findChild<QLineEdit *>();
        QVERIFY(box);
        fb->activate();
        QTest::keyClicks(box, QStringLiteral("needle!"));
        QTRY_VERIFY(!logView(w)->findMatcher().isEmpty());

        DensityScrollBar *s = bar(w);
        s->scanNowForTests();
        scrollToTop(w);
        QCOMPARE(s->map().scanned(DensityMap::Lane::Find), 400);
        const int lastBucket = s->map().bucketOf(399);
        QCOMPARE(s->map().at(DensityMap::Lane::Find, lastBucket), DensityMap::kNone);
        const QPair<int, int> before = findBand(s);
        QVERIFY2(before.first >= 0, "the armed query marked nothing to begin with");

        // The record at the end of the file goes on being written: a continuation line,
        // which does not start a record (invariant #2) and so moves no row count at all.
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::Append));
            f.write("    at some.frame(Source.java:1) needle!\n");
        }
        auto *dv = qobject_cast<DocumentView *>(
            w.findChild<QTabWidget *>(QStringLiteral("documentTabs"))->widget(0));
        QVERIFY(dv && dv->context() && dv->context()->live);
        dv->context()->live->checkNow();
        QCOMPARE(logView(w)->recordCount(), 400); // no new row: the same record, longer

        // Rewound to that row's bucket and no further — a rewind and not a clear, or an
        // ingest tick would cost what a keystroke in Find costs the find lane.
        const int firstRow = s->map().firstRowOf(lastBucket);
        QCOMPARE(s->map().scanned(DensityMap::Lane::Find), firstRow);
        QCOMPARE(s->map().scanned(DensityMap::Lane::Rules), firstRow);
        QVERIFY2(firstRow > 0, "the whole lane was thrown away");

        s->scanNowForTests();
        scrollToTop(w);
        QVERIFY2(s->map().at(DensityMap::Lane::Find, lastBucket) != DensityMap::kNone,
                 "the grown record was never looked at again");
        // ...and it is on the bar, further down than anything the query had matched
        // before, which is the only place the reader can see any of it.
        const QPair<int, int> after = findBand(s);
        QVERIFY2(after.second > before.second, "the new match is not drawn on the bar");
        // The rule lane came through the rewind with its own marks intact.
        QVERIFY2(rulesBand(s).first >= 0, "the ingest tick threw the rule lane away");
    }

    // --- what an unmarked pixel MEANS while the scan is still running -------------
    //
    // A bar with no mark at a place says "nothing here", and while a lane is still
    // being walked that is a claim it cannot make. On a half-million-record log most of
    // the bar is unanswered for several seconds, so the marks arrive out of an
    // apparently settled bar — which is the churn a reader sees and reports. The part a
    // lane has NOT reached is washed over instead, per column and per lane, and the wash
    // recedes as the scan converges.
    //
    // The half that no amount of watching it fill in would catch is the other end: the
    // wash has to leave nothing at all behind when the lane completes, a finished bar
    // being the rendering of a finished answer. Both ends are read off rendered pixels,
    // because a wash is not a value any widget holds.
    void theUnreachedPartOfALaneIsWashedAndTheWashGoesWhenItFinishes()
    {
        const QString path = m_dir.filePath(QStringLiteral("wash.log"));
        constexpr int kRecords = 4000;
        writeLog(path, kRecords, 3000);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, kRecords);
        scrollToTop(w); // parks the thumb at the top, clear of every row measured here

        DensityScrollBar *s = bar(w);
        QVERIFY(s);
        QVERIFY(s->map().complete(DensityMap::Lane::Rules));

        const QRect track = s->trackRect();
        const QRect column = s->ruleColumnRect(0); // the FATAL rule's own column
        QVERIFY(!column.isNull());
        const int x = column.center().x();
        const QColor base = s->palette().base().color();

        // A row halfway down with no FATAL in it: with the lane whole, that pixel is the
        // bar's own ground and nothing else.
        const int probeY = track.top()
            + int(logView(w)->scrollFractionOfRow(kRecords / 2) * track.height());
        QVERIFY(probeY > s->thumbRect().bottom());
        QCOMPARE(QColor(s->grab().toImage().pixel(x, probeY)), base);

        // Rewind the lane to a quarter of the way down — the same rewind a record
        // growing in place costs, and the way to hold a half-scanned lane still: no
        // event loop turns between here and the grab, so no slice can move it.
        s->invalidateRows(kRecords / 4, kRecords / 4);
        const int scanned = s->map().scanned(DensityMap::Lane::Rules);
        QVERIFY(scanned > 0 && scanned < kRecords);
        const int edgeY =
            track.top() + int(logView(w)->scrollFractionOfRow(scanned) * track.height());
        QVERIFY(edgeY - 2 > s->thumbRect().bottom());
        QVERIFY(edgeY + 2 < probeY);

        const QImage mid = s->grab().toImage();
        QCOMPARE(s->map().scanned(DensityMap::Lane::Rules), scanned); // the grab ran no slice
        // Above the watermark the log has been answered, and reads exactly as it did.
        QCOMPARE(QColor(mid.pixel(x, edgeY - 2)), base);
        // Below it the answer is still owed, and the ground says so rather than leaving
        // an unmarked pixel to be read as "there is nothing here".
        const QColor washed = QColor(mid.pixel(x, probeY));
        QVERIFY2(washed != base, "the unreached part of the lane is drawn as answered");
        QVERIFY2(washed != ruleColour(s, 0), "the wash is mistakable for a mark");

        // And it is gone the moment the lane is whole again.
        s->scanNowForTests();
        QVERIFY(s->map().complete(DensityMap::Lane::Rules));
        QCOMPARE(QColor(s->grab().toImage().pixel(x, probeY)), base);
        QVERIFY2(rulesBand(s).first >= 0, "the FATAL mark went with the wash");
    }

    // The other end of the same rule, which the big-log case above cannot see. The
    // watermark lands ON the row count when a lane finishes, and scrollFractionOfRow()
    // clamps a row to the last one — so "scanned == rows" reads as the LAST RECORD'S OWN
    // BAND, which a log of millions rounds away to nothing and a short one does not. A
    // wash that is not switched off when the lane completes therefore sits over the last
    // record of a small log for the life of the tab, and only a small log can say so.
    void aFinishedLaneLeavesNoWashOverTheLastRecord()
    {
        const QString path = m_dir.filePath(QStringLiteral("short.log"));
        constexpr int kRecords = 60;
        // Every record 17 lines tall: few enough records that one is several pixels of
        // bar, and enough LINES that the thumb stays out of the way at the top.
        writeLog(path, kRecords, 40, 1, kRecords);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, kRecords);
        scrollToTop(w);

        DensityScrollBar *s = bar(w);
        QVERIFY(s);
        QVERIFY(s->map().complete(DensityMap::Lane::Rules));
        const QRect track = s->trackRect();
        const QRect column = s->ruleColumnRect(0);
        QVERIFY(!column.isNull());
        const int lastY =
            track.top() + int(logView(w)->scrollFractionOfRow(kRecords - 1) * track.height());
        // Without this the case asserts nothing: a band shorter than the wash's own floor
        // would not be drawn even by a bar that never switched the wash off.
        QVERIFY2(track.bottom() + 1 - lastY >= 8, "the last record's band is too short to test with");
        QVERIFY(lastY > s->thumbRect().bottom());

        const QImage img = s->grab().toImage();
        const QColor base = s->palette().base().color();
        for (int y = lastY + 1; y <= track.bottom(); ++y)
            QVERIFY2(QColor(img.pixel(column.center().x(), y)) == base,
                     "a finished lane is still drawing the wash over its last record");
    }

    // A class with nothing found YET is not a class with nothing in the log, so the
    // columns are allocated from the rules that could still turn up while the scan is
    // running and collapse to what was found when it finishes. Allocated from the found
    // set throughout, the columns re-lay out every time the scan meets a new colour —
    // the marks slide sideways under the reader for the length of the scan — and before
    // the first mark is found there is no column at all, so there is nothing to wash on
    // exactly the log this was reported from.
    void aScanStillRunningGivesEveryRuleThatCouldFireAColumn()
    {
        const QString path = m_dir.filePath(QStringLiteral("columns.log"));
        constexpr int kRecords = 2000;
        writeLog(path, kRecords, 1500); // one FATAL; nothing matches ERROR or WARN
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, kRecords);
        scrollToTop(w); // the thumb parks at the top, clear of the row measured here

        DensityScrollBar *s = bar(w);
        QVERIFY(s);
        // Settled: the one rule that fires has the marks to itself, which is what keeps
        // a lone FATAL a mark somebody can see (a colour with nothing in this log gets
        // no width).
        const QRect settled = s->ruleColumnRect(0);
        QVERIFY(!settled.isNull());
        const QColor base = s->palette().base().color();
        const QRect track = s->trackRect();

        // Nothing scanned: the three seeded rules could each still turn up, so the marks
        // area is split between them and every part of it is washed — including the two
        // thirds that will turn out to hold nothing.
        s->rebind();
        QCOMPARE(s->map().scanned(DensityMap::Lane::Rules), 0);
        const QImage fresh = s->grab().toImage();
        const int y = track.top() + track.height() / 2;
        QVERIFY(y > s->thumbRect().bottom());
        int washedPx = 0;
        for (int px = settled.left(); px <= settled.right(); ++px)
            if (QColor(fresh.pixel(px, y)) != base)
                ++washedPx;
        QVERIFY2(washedPx >= settled.width() - 2,
                 "the scan that has answered nothing draws the bar as answered");
    }

    // The marks and the thumb sit CENTRED across the bar. Both used to lean left: the
    // columns were laid out from the divider with nothing kept back on the right, and
    // the thumb was inset 1.5 px on the left against 0.5 on the right.
    void theMarksAndTheThumbAreCentredAcrossTheBar()
    {
        const QString path = m_dir.filePath(QStringLiteral("centre.log"));
        writeLog(path, 4000, 2000);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, 4000);
        scrollToTop(w);

        DensityScrollBar *s = bar(w);
        const QRect area = rulesArea(s).united(s->findColumnRect());
        QVERIFY(!area.isNull());
        // The divider at x = 0 is the seam with the table, not the bar's own margin, so
        // the left margin is measured from it.
        QCOMPARE(area.left() - 1, s->width() - 1 - area.right());

        const auto margins = thumbMargins(s);
        QVERIFY2(margins.first >= 0, "the thumb was not drawn at all");
        QCOMPARE(margins.first, margins.second);
    }

    // --- the centre line (SPEC.md §5, ARCHITECTURE.md §7.1.7) -----------------------
    //
    // The thumb carries a line level with the middle of the viewport, and the whole of
    // its use is to be read against the marks beside it: a mark on the line is the record
    // in the middle of the screen. That is only true if the two agree to the PIXEL, which
    // is why both cases take their expectation from the file that was written and the
    // marks that were rendered, never from the function placing the line.

    // Scroll so that `record` (single-line records, so a record IS a line) is the one
    // painted under the viewport's middle pixel.
    static void centreOnRecord(MainWindow &w, int record)
    {
        LogView *v = logView(w);
        const int offset = (v->viewport()->height() / 2) / v->lineHeight();
        v->verticalScrollBar()->setValue(record - offset);
        QCoreApplication::processEvents();
    }

    // The colour down one pixel column of the bar, one entry per row.
    static QList<QRgb> columnAt(DensityScrollBar *s, int x)
    {
        const QImage img = s->grab().toImage();
        QList<QRgb> out;
        for (int y = 0; y < img.height(); ++y)
            out.append(img.pixel(x, y));
        return out;
    }

    void theCentreLineIsLevelWithTheMarkOfTheRecordInTheMiddleOfTheView()
    {
        const QString path = m_dir.filePath(QStringLiteral("line.log"));
        // Few enough single-line records that every one is more than a pixel of bar, so
        // "the record's band" is a band and not a share of a bucket.
        constexpr int kRecords = 200;
        constexpr int kFatal = 120;
        writeLog(path, kRecords, kFatal);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, kRecords);

        LogView *v = logView(w);
        DensityScrollBar *s = bar(w);
        const QRect track = s->trackRect();
        const int h = track.height();
        QVERIFY2(qreal(h) / kRecords >= 2.0, "records are under two pixels: nothing to resolve");
        QVERIFY2(v->verticalScrollBar()->maximum() > 0, "the log does not scroll");

        // The FATAL's mark as RENDERED, with the thumb parked at the far end, and the band
        // the file says it must occupy: 200 one-line records, the FATAL the 121st.
        v->verticalScrollBar()->setValue(v->verticalScrollBar()->maximum());
        QCoreApplication::processEvents();
        const auto band = rulesBand(s);
        QVERIFY2(band.first >= 0, "the seeded FATAL rule marked nothing at all");
        const int fileTop = track.top() + int(qreal(kFatal) / kRecords * h);
        const int fileBottom =
            qMax(track.top() + int(qreal(kFatal + 1) / kRecords * h), fileTop + 2); // exclusive

        // Now the FATAL is the record in the middle of the view: the line crosses its mark.
        centreOnRecord(w, kFatal);
        const int lineY = s->centreLineY();
        QVERIFY2(lineY >= fileTop && lineY < fileBottom,
                 "the centre line is not level with the mark of the record mid-view");
        QVERIFY2(lineY >= band.first && lineY <= band.second,
                 "the centre line misses the rendered mark of the record mid-view");
        const QRect thumb = s->thumbRect();
        QVERIFY(lineY > thumb.top() && lineY < thumb.bottom());

        // And it is DRAWN there, one pixel high: where no mark is near, the rows either
        // side of it are the same translucent thumb and the line's own row is not.
        centreOnRecord(w, 60);
        const int quietY = s->centreLineY();
        const QList<QRgb> col = columnAt(s, s->width() / 2);
        QVERIFY(quietY > s->thumbRect().top() + 1 && quietY < s->thumbRect().bottom() - 1);
        QCOMPARE(col.at(quietY - 1), col.at(quietY + 1));
        QVERIFY2(col.at(quietY) != col.at(quietY - 1), "no centre line is drawn");
    }

    // On a long log the thumb is held at kMinThumbPx and its stretch is split equally
    // either side of the exact band, so the line is at the thumb's centre AND at the
    // exact position. Anchored at its top, the thumb's middle sat several pixels below
    // what the view shows — which is what this fails on. The drag and the click are
    // re-based on the exact band too, or a grab would jump by the padding.
    void aThumbHeldAtItsMinimumHeightIsCentredOnTheLine()
    {
        const QString path = m_dir.filePath(QStringLiteral("floor.log"));
        constexpr int kRecords = 4000;
        constexpr int kFatal = 2000;
        writeLog(path, kRecords, kFatal);
        MainWindow w;
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        openAndSettle(w, path, kRecords);

        LogView *v = logView(w);
        DensityScrollBar *s = bar(w);
        const QRect track = s->trackRect();
        scrollToTop(w);
        const auto band = rulesBand(s);
        QVERIFY2(band.first >= 0, "the seeded FATAL rule marked nothing at all");

        centreOnRecord(w, kFatal);
        const QRect thumb = s->thumbRect();
        // Precondition: the floor is what sized it, or this case tests nothing.
        const qreal exactH = qreal(v->verticalScrollBar()->pageStep()) / kRecords * track.height();
        QVERIFY2(thumb.height() > exactH + 6, "the thumb is not held at its floor");

        const int lineY = s->centreLineY();
        QVERIFY2(qAbs(thumb.center().y() - lineY) <= 1, "the floored thumb is not centred on the line");
        QVERIFY2(lineY >= band.first && lineY <= band.second,
                 "the centre line misses the rendered mark of the record mid-view");

        // A grab on the line that does not move does not scroll.
        QScrollBar *sb = v->verticalScrollBar();
        const int before = sb->value();
        const QPoint grab(s->width() / 2, lineY);
        QTest::mousePress(s, Qt::LeftButton, Qt::NoModifier, grab);
        QCOMPARE(sb->value(), before);
        QTest::mouseMove(s, grab);
        QCOMPARE(sb->value(), before);
        // And a drag moves it one-for-one with the pointer.
        QTest::mouseMove(s, grab + QPoint(0, 40));
        const qreal linesPerPx = qreal(kRecords) / track.height();
        QVERIFY(qAbs((sb->value() - before) - 40 * linesPerPx) <= linesPerPx + 1);
        QTest::mouseRelease(s, Qt::LeftButton, Qt::NoModifier, grab + QPoint(0, 40));

        // A click away from the thumb lands the clicked place ON the line.
        const int target = track.top() + track.height() / 5;
        QVERIFY(target < s->thumbRect().top());
        QTest::mouseClick(s, Qt::LeftButton, Qt::NoModifier, QPoint(s->width() / 2, target));
        QVERIFY2(qAbs(s->centreLineY() - target) <= 1, "the clicked place is not on the line");
    }
};

int main(int argc, char *argv[])
{
    QTemporaryDir configHome;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());
    qputenv("XDG_DATA_HOME", configHome.path().toUtf8());
    qputenv("HOME", configHome.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");

    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("loftail-test-densitybar"));
    QApplication::setApplicationName(QStringLiteral("loftail-test-densitybar"));

    TestDensityBar tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "tst_densitybar.moc"
