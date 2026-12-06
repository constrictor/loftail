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
#include <QRawFont>
#include <QTextLayout>

#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHeaderView>
#include <QImage>
#include <QScrollBar>
#include <QHelpEvent>
#include <QItemSelectionModel>
#include <QPaintEngine>
#include <QProgressDialog>
#include <QProxyStyle>
#include <QSignalSpy>
#include <QStyle>
#include <QStyleOptionHeader>
#include <QTemporaryFile>
#include <QTextLayout>
#include <QTimer>
#include <QToolTip>
#include <QWheelEvent>
#include <QtMath>

#include "Document.h"
#include "Filter.h"
#include "Highlight.h"
#include "LiveController.h"
#include "LogFormat.h"
#include "LogModel.h"
#include "Fonts.h"
#include "LogView.h"
#include "Palette.h"
#include "Priority.h"
#include "Record.h"
#include "RecordIndex.h"
#include "UiColors.h"
#include "WrapMetrics.h"

#include <limits>
#include <memory>
#include <utility>

using namespace loftail;

namespace {

// Whether a REAL font resolves here, which is what every case below that measures a
// glyph is bounded by.
//
// The obvious spelling is QFontDatabase::families().isEmpty(), and it is the SYMPTOM of
// one platform rather than the question: the offscreen plugin on Windows uses Qt's own
// font database, which looks in $QTDIR/lib/fonts, and Qt ships none -- so the family
// list comes back empty there. Point FONTCONFIG_FILE at a config naming an empty
// directory and Linux reaches the same last-resort box engine by the other road, where
// fontconfig still reports Monospace/Sans Serif/Serif and the family list is NOT empty.
// That environment is strictly harsher than the Windows one, so every guard written for
// Windows has to be written in terms of what it actually needs or it silently stops
// firing exactly where it is needed most.
//
// What both cases have in common is that nothing resolved: QFontInfo reports the font
// actually in use, and its family is the empty string for the box engine. Which is also
// the whole of why the cases guarded on this cannot run -- the box engine draws every
// glyph as a filled rectangle the full height of the line, so "fixed pitch" is not
// reported and a glyph cannot be told from a mark by how deep it inks its line box.
bool aRealFontResolves()
{
    if (QFontDatabase::families().isEmpty())
        return false;
    return !QFontInfo(monospaceFont()).family().isEmpty();
}

} // namespace

// LogView coverage that does not need a shown window: the pure line<->record
// geometry mapping (exact mode, wrap off and selected-record-only), the
// copy-as-columns text builders, and the QHeaderView column hide/reorder state
// round-trip that backs "column layout is remembered" (SPEC.md §5). Runs under an
// offscreen QApplication (forced in main) so QWidget construction is legal.
class TestLogView : public QObject
{
    Q_OBJECT

private:
    // A synthetic index spanning several blocks with known line counts.
    static RecordIndex makeIndex(int n)
    {
        RecordIndex idx;
        idx.records.reserve(n);
        for (int i = 0; i < n; ++i) {
            Record r{};
            r.lineCount = quint16((i % 4) + 1); // 1..4 physical lines, under the cap
            idx.records.append(r);
        }
        idx.rebuildBlockSums();
        return idx;
    }

    static bool writeLog(QTemporaryFile &file, const QByteArray &bytes)
    {
        if (!file.open())
            return false;
        file.write(bytes);
        file.flush();
        return true;
    }

    // A log with `n` records whose messages are long enough to wrap in AlwaysOn.
    static QByteArray makeLog(int n)
    {
        QByteArray bytes;
        for (int i = 0; i < n; ++i) {
            bytes += "2026-07-21 14:32:05,123 [main] INFO  net.socket - ";
            // A ~200-char message so it wraps to several visual lines at any
            // realistic viewport width, driving the expansion factor above 1.
            bytes += QByteArray("payload ").repeated(25);
            bytes += "\n";
        }
        return bytes;
    }

    // Six records of alternating HEIGHT: the even ones one physical line, the odd ones
    // three (a message plus two continuation lines, which do not match recordStartRe —
    // invariant #2). Records 2 and 3 carry a word a highlight rule can key on, and they
    // are deliberately one even and one odd so a rule spans a band boundary.
    static QByteArray makeTallShortLog()
    {
        QByteArray bytes;
        for (int i = 0; i < 6; ++i) {
            bytes += "2026-07-21 10:00:0";
            bytes += QByteArray::number(i);
            bytes += ",000 [main] INFO  net.socket - record ";
            bytes += QByteArray::number(i);
            if (i == 2 || i == 3)
                bytes += " special";
            bytes += "\n";
            if (i % 2)
                bytes += "    continued\n    continued\n";
        }
        return bytes;
    }

    // Vertical runs of identical pixels down one column of a rendered viewport: the
    // painted band boundaries, read back without knowing the font's line height.
    static QVector<std::pair<QRgb, int>> columnRuns(const QImage &img, int x)
    {
        QVector<std::pair<QRgb, int>> runs;
        for (int y = 0; y < img.height(); ++y) {
            const QRgb px = img.pixel(x, y);
            if (!runs.isEmpty() && runs.last().first == px)
                ++runs.last().second;
            else
                runs.append({px, 1});
        }
        return runs;
    }

    // How many columns of `band` are painted in `c` over at least `minShare` of its
    // height — how a filled MARK is told apart from the glyphs around it, which are
    // drawn in that same colour (see the find-mark cases at the bottom of this file).
    static int markedColumns(const QImage &img, const QRect &band, const QColor &c,
                             double minShare = 0.5);

    static bool isColour(QRgb px, const QColor &c)
    {
        return qAbs(qRed(px) - c.red()) <= 1 && qAbs(qGreen(px) - c.green()) <= 1
            && qAbs(qBlue(px) - c.blue()) <= 1;
    }

    // A log for the filter-anchor cases: `n` single-line records, every 4th of them
    // ERROR and the rest INFO, each numbered so one record can be named exactly by a
    // text filter and each message long enough to wrap under SelectedRecordOnly.
    // ONE physical line per record, so in WrapMode::Off a scroll line index IS a view
    // row and every expectation below is arithmetic rather than a second geometry
    // implementation.
    static QByteArray makeMixedLog(int n)
    {
        QByteArray bytes;
        for (int i = 0; i < n; ++i) {
            bytes += "2026-07-21 14:32:05,123 [main] ";
            bytes += (i % 4 == 0) ? "ERROR " : "INFO  ";
            bytes += "net.socket - record ";
            bytes += QByteArray::number(i).rightJustified(4, '0');
            bytes += " ";
            bytes += QByteArray("payload ").repeated(25); // ~200 chars: wraps
            bytes += "\n";
        }
        return bytes;
    }

    static bool openMixedLog(Document &doc, QTemporaryFile &file, int n)
    {
        if (!writeLog(file, makeMixedLog(n)))
            return false;
        return doc.open(file.fileName(),
                        QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                        Encoding::Utf8, QTimeZone::utc());
    }

    // The records of makeMixedLog() as they stand in the FILE — the oracle a raw copy
    // is judged against, since one record is one line here.
    static QStringList rawLines(int n)
    {
        return QString::fromUtf8(makeMixedLog(n)).split(QLatin1Char('\n'));
    }

    // The five calls MainWindow::applyFiltersFor() makes, in its order.
    static void refilter(LogView &view, LogModel &model, Document &doc, const FilterSet &fs)
    {
        doc.filters() = fs;
        view.beginFilterUpdate();
        model.beginFilterReset();
        doc.applyFilters();
        model.endFilterReset();
        view.endFilterUpdate();
    }

    // Priority >= WARN, which over makeMixedLog keeps exactly every 4th record.
    static FilterSet everyFourth()
    {
        FilterSet fs;
        fs.priorityEnabled = true;
        fs.minPriority = Priority::Warn;
        return fs;
    }

    static FilterSet messageContaining(const QString &needle)
    {
        FilterSet fs;
        fs.text.enabled = true;
        fs.text.matcher.set(needle, false, Qt::CaseInsensitive);
        return fs;
    }

    // The source ordinal of the record the view is scrolled to the top of. Single-line
    // records under WrapMode::Off, so the scroll value is the top view row.
    static int topSourceRow(const LogView &view, const Document &doc)
    {
        return doc.filtered().sourceRow(view.verticalScrollBar()->value());
    }

    static int currentSourceRow(const LogView &view, const Document &doc)
    {
        return view.currentRecord() < 0 ? -1 : doc.filtered().sourceRow(view.currentRecord());
    }

    static bool openLog(Document &doc, QTemporaryFile &file, int n)
    {
        if (!writeLog(file, makeLog(n)))
            return false;
        return doc.open(file.fileName(),
                        QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                        Encoding::Utf8, QTimeZone::utc());
    }

private slots:
    void wrapOffMappingMatchesBase();
    void selectedRecordWrapPatchesGeometry();
    void flattenAndTsvBuilders();
    void columnStateRoundTrips();
    void everyColumnRendersFixedPitch();
    void alwaysOnMeasuresAndRefines();
    void switchingToExactKeepsEstimationCache();
    void alwaysOnUnreachableFromExactPath();
    void alwaysOnPaintRefinesWhileScrolling();
    void anAppendIntoAMeasuredBlockIsMeasuredAndNotReadPastTheEndOfIt();
    void aTrailingRecordThatGrowsInPlaceGrowsTheViewWithIt();
    void filterRestrictsVisibleSetAndGeometry();
    void followDetachesAndReattaches();
    void rightClickReportsTheRecordUnderIt();
    void aFilterKeepsTheSelectedRecordAtTheSameOffset();
    void aFilterThatHidesTheSelectionKeepsThePlaceInTheFile();
    void aHiddenSelectionComesBackWhenTheFilterIsWidened();
    void clickingAnotherRecordForgetsAHiddenSelection();
    void aRescanForgetsAHiddenSelection();
    void aFilterNeverChangesTheFollowState();
    void aFilterWithNothingSelectedStillKeepsThePlace();
    void anEmptyResultLandsAtZeroWithNothingSelected();
    void clearingAFilterPutsTheViewBackWhereItWas();
    void theWrappedSelectionIsFoldedInBeforeTheViewIsRepositioned();
    void theAlternatingBandChangesAtRecordsAndNotAtLines();
    void aValueTooWideForItsColumnNamesItselfInFullOnHover();
    void aValueThatFitsItsColumnOffersNoTooltip();
    void aWrappedMessageOffersNoTooltipAndAnUnwrappedOneDoes();
    void aHeaderCaptionTooNarrowToReadNamesItselfOnHover();
    void everyColumnStartsWideEnoughForItsOwnHeading();
    void everyCaptionFitsTheRectTheStylePutsItIn();
    void aFittedColumnFitsItsCaptionUnderAWideHeaderMargin();
    void theTimeColumnOpensWideEnoughForItsOwnTimestampAtEveryZoom();
    void aColumnSeedsFromTheWidestInternedName();
    void aWidthTheUserDraggedSurvivesEverySeed();
    void aRestoredColumnLayoutIsNeverReseeded();
    void theSeedKeepsTheMessageColumnOnScreenWhereTheNamesAreLong();
    void aViewWithRoomToSpareIsSeededFromTheWidestNameAsBefore();
    void theViewportBoundLeavesAWidthTheUserSetAlone();
    void resetWidthsRescuesALayoutRestoredWithTheMessageOffScreen();
    void fittingAColumnShowsItsWidestValueAndKeepsIt();
    void aFitIsBoundedHoweverWideTheValueIs();
    void doubleClickingASectionDividerFitsThatColumn();
    void draggingThePointerSelectsEveryRecordItPassesOver();
    void ctrlClickingTakesOneRecordInAndOutOfTheSelection();
    void aDragPastTheViewportEdgeScrollsAndGoesOnSelecting();
    void aModelResetEndsADragInFlight();
    void aRightPressLeavesAMultiRecordSelectionAlone();
    void aDoubleClickReportsTheRecordAndColumnUnderThePointer();
    void aDoubleClickBelowTheLastRecordReportsNothing();
    void aDoubleClickLeavesNoDragArmedBehindIt();
    void theFilterChordsReportTheRecordAndColumnUnderThePointer();
    void aFilterChordBelowTheLastRecordReportsNothing();
    void aFilterChordMovesNothingAndArmsNoDrag();
    void selectAllTakesEveryRecordAndLeavesTheReaderWhereTheyAre();
    void selectAllStopsAtWhatTheFilterLeftVisible();
    void whatFindMatchedIsMarkedInsideTheRecordsOnScreen();
    void aMarkGlowsAndTheGlowPulsesOnlyWhileAMarkIsOnScreen();
    void aRuleColouredRecordShowsItsColourAndTheMarkTogether();
    void aMatchStraddlingAWrappedLineIsMarkedOnBothOfThem();

    // --- the line pitch is the one Qt lays out at (ARCHITECTURE.md §7.1.1) ------
    void everyWrappedLineOfARecordIsDrawnInsideTheRowItWasGiven();
    void aSelectedRecordIsGivenExactlyTheLinesItsWrappedTextTakes();
    void aGrowingSelectedRecordIsGivenTheLinesItsNewTextTakes();
    void aFilteredLogsSelectedRecordIsRemeasuredWhenItsRowIsPutBack();

    // --- both wrapped-cell paths break lines the same way (bugs.md 4) -----------
    void aTabbedRecordBreaksWhereItAlwaysDidWhenFindIsArmed();
    void theSelectedRecordBreaksWhereItAlwaysDidWhenFindIsArmed();

    // --- marking a cell costs one redraw of it, not one per match (bugs.md 12) ---
    void aMarkedCellIsRedrawnOncePerCellAndNotOncePerMatch();
    void aLongUnwrappedLineIsReachedBySidewaysScrollingWhereTheMessageIsLast();
    void aLongUnwrappedLineIsStillCutWhereAColumnFollowsTheMessage();
    void aRecordPastTheDisplayCapSaysHowMuchIsNotShown();
    void aWrappedRecordPastTheDisplayCapSaysSoToo();
    void aRepaintMeasuresNothingItHasAlreadyMeasuredAndATailMeasuresWhatGrew();
    void everyMatchOfAWrappedCellIsMarkedWhenTheyAreBatched();
    void anElidedMarkSitsOverTheGlyphsOfTheRunAndNotOverALogicalPrefix();

    // --- the wrap width is remeasured wherever the message origin moves (bugs.md 9) ---
    void aMovedColumnRemeasuresEveryRowUnderAlwaysOn();
    void aMovedColumnRemeasuresTheSelectedRecord();
    void aHorizontalScrollRemeasuresEveryRowUnderAlwaysOn();

    // --- the wrap width has a floor, in characters (bugs.md 11) ----------------
    void aMessageColumnAtTheViewportEdgeStillFitsSeveralRecordsOnAScreen();
    void aRecordWhoseColumnIsPastTheEdgeIsOneOfSeveralBandsOnScreen();
    void theSelectedRecordIsLaidOutInTheWidthItWasMeasuredIn();

    // --- the column count is the characters that fit, unrounded (bugs.md 17) ---
    void theHeightsAreKeyedOnTheWidthTheLayoutIsGiven();
    void aRecordAsLongAsItsColumnFitsIsDrawnWholeAndSoAreTheOnesJustPastIt();
    void theFlooredWrapWidthHoldsEveryColumnItIsFlooredAt();

    // --- the height is measured glyph by glyph, not divided (bugs.md 21, 22) ---
    void aRecordOfWideOrOverhangingGlyphsIsDrawnWhole();
    void aRecordEndingInASpaceThatFitsGainsNoBlankRow();
    void theHeightModelCountsTheLinesTheLayoutPlaces();

    // --- Zoom (SPEC.md §5, ARCHITECTURE.md §7.1.5) ------------------------------
    void theLogTextSizeStopsAtBothBoundsAndComesBackOnReset();
    void aBiggerFontFitsFewerRecordsInTheSameViewport();
    void aZoomDropsTheWrappedHeightsMeasuredAtTheOldFont();
    void aZoomLeavesTheReaderOnTheRecordTheyWereReading();
    void aZoomThatShrinksTheLineSpaceDoesNotStartFollowingAgain();
    void aZoomWidensTheSeededColumnsAndLeavesADraggedOneAlone();
    void ctrlWheelAsksForAZoomAndAPlainWheelStillScrolls();

    // --- a wrapped message stays inside its own column (bugs.md 18) ------------
    void aWrappedMessageMovedOffTheEndIsDrawnInsideItsOwnColumn();
    void aSelectedRecordMovedOffTheEndIsDrawnInsideItsOwnColumn();
    void aMessageColumnTheFormatItselfPutsFirstIsDrawnInsideItsOwnColumn();
    void aMessageColumnNarrowerThanTheWrapFloorIsCutAtItsDivider();
    void aMessageColumnThatIsLastStillWrapsToTheViewportEdge();
    void aHiddenMessageColumnGivesEveryRecordItsPhysicalHeight();

    // --- Copying a selection is bounded (SPEC.md §5, ARCHITECTURE.md §7.1.6) ------
    void aSmallCopyYieldsTheSelectedRecordsAndNothingElse();
    void aCtrlClickedSelectionCopiesEveryRangeItNamesExactlyOnce();
    void aCopyBigEnoughToWaitForOffersToStopAndCopiesTheSameText();
    void cancellingACopyLeavesTheClipboardAsItWas();
};

// --- what does not fit says so (SPEC.md §5) ----------------------------------
//
// The columns elide and hovering a cut-short value shows it in full; a value that fits
// says nothing, which is what makes the tooltip mean "there is more here". These drive
// the real QEvent::ToolTip rather than a seam of their own — the decision is the view's
// answer to that event and to nothing else.
//
// Every case needs a resolved font: the whole question is whether text fits a width, and
// with no font at all (Windows offscreen, which ships none) nothing measures.

namespace {

// Let a remeasure that is already in flight land before the gesture under test. The
// debounce is 120 ms and everything in the setup goes through it — the wrap mode, each
// column resize, and a hidden view's own deferred layout — so a case that did not wait
// here could read the setup's remeasure as the gesture's answer.
//
// It WAITS FOR THE TIMERS rather than sleeping past them. A fixed 200 ms held on Linux and
// lost on the macOS runner, where the 120 ms timer fired late often enough to fail a
// different case on different runs — and a late fire is worse than a missing one, since
// it re-keys the estimator AFTER a case has measured and silently drops what it measured.
// Every live LogView is asked, because several cases settle two views in turn and the
// first one's debounce is the one that lands during the second one's wait. The 200 ms
// stays as a floor: what a case sets up before calling this may still have a layout of its
// own to deliver first.
void settleRemeasure()
{
    QTest::qWait(200);
    const auto anyPending = [] {
        for (QWidget *w : QApplication::allWidgets())
            if (auto *view = qobject_cast<LogView *>(w); view && view->remeasurePending())
                return true;
        return false;
    };
    QTRY_VERIFY_WITH_TIMEOUT(!anyPending(), 5000);
}

// Hover a viewport point and report the tooltip it produced, or a null string.
//
// QToolTip hides on a timer rather than at once, so the previous case's tip has to be
// waited out before this one is asked — otherwise every answer is the last one's and a
// "nothing is offered here" assertion can never fail. Showing, by contrast, is
// immediate, so what is on screen straight after the event is this hover's answer.
QString tooltipAt(QWidget *target, const QPoint &pos)
{
    QToolTip::hideText();
    QElapsedTimer waited;
    waited.start();
    while (QToolTip::isVisible() && waited.elapsed() < 2000)
        QTest::qWait(20);

    QHelpEvent event(QEvent::ToolTip, pos, target->mapToGlobal(pos));
    QApplication::sendEvent(target, &event);
    return QToolTip::isVisible() ? QToolTip::text() : QString();
}

// Which column carries a field, since the format decides the order.
int columnOfRole(const Document &doc, FieldRole role)
{
    const QVector<Field> &fields = doc.format().fields;
    for (int c = 0; c < fields.size(); ++c)
        if (fields.at(c).role == role)
            return c;
    return -1;
}

} // namespace

void TestLogView::wrapOffMappingMatchesBase()
{
    const RecordIndex idx = makeIndex(RecordIndex::kBlockSize * 2 + 9);
    const int n = idx.records.size();

    // Wrap off => selRecord == -1: the view mapping is exactly the base mapping.
    QCOMPARE(LogView::totalScrollLines(idx, -1, 0), idx.totalLines());

    qint64 acc = 0;
    for (int r = 0; r < n; ++r) {
        QCOMPARE(LogView::scrollLineOfRecord(idx, -1, 0, r), acc);
        QCOMPARE(LogView::recordAtScrollLine(idx, -1, 0, acc), r);
        const qint64 mid = acc + RecordIndex::displayLines(idx.records.at(r)) - 1;
        QCOMPARE(LogView::recordAtScrollLine(idx, -1, 0, mid), r);
        acc += RecordIndex::displayLines(idx.records.at(r));
    }
    QCOMPARE(acc, idx.totalLines());
}

void TestLogView::selectedRecordWrapPatchesGeometry()
{
    RecordIndex idx = makeIndex(50);
    const int sel = 20;
    const int base = RecordIndex::displayLines(idx.records.at(sel)); // its unwrapped height
    const int extra = 6;
    const int selWrap = base + extra; // the wrapped selected record is taller

    const qint64 selStart = idx.firstLineOfRecord(sel);

    // Total grows by exactly the extra lines.
    QCOMPARE(LogView::totalScrollLines(idx, sel, selWrap), idx.totalLines() + extra);

    // Records before the selection are unshifted; records after shift by `extra`.
    QCOMPARE(LogView::scrollLineOfRecord(idx, sel, selWrap, sel), selStart);
    QCOMPARE(LogView::scrollLineOfRecord(idx, sel, selWrap, sel - 1),
             idx.firstLineOfRecord(sel - 1));
    QCOMPARE(LogView::scrollLineOfRecord(idx, sel, selWrap, sel + 1),
             idx.firstLineOfRecord(sel + 1) + extra);

    // Every line inside the wrapped selected record maps back to it.
    QCOMPARE(LogView::recordAtScrollLine(idx, sel, selWrap, selStart), sel);
    QCOMPARE(LogView::recordAtScrollLine(idx, sel, selWrap, selStart + selWrap - 1), sel);
    // The first line past it is the next record.
    QCOMPARE(LogView::recordAtScrollLine(idx, sel, selWrap, selStart + selWrap), sel + 1);

    // Round-trip for a record after the selection.
    const qint64 after = LogView::scrollLineOfRecord(idx, sel, selWrap, 40);
    QCOMPARE(LogView::recordAtScrollLine(idx, sel, selWrap, after), 40);
}

void TestLogView::flattenAndTsvBuilders()
{
    // Flattening keeps TSV structure intact against embedded tabs/newlines.
    QCOMPARE(LogView::flattenCell(QStringLiteral("a\tb\nc\rd")), QStringLiteral("a b c d"));

    QVector<QVector<QString>> rows = {
        {QStringLiteral("2026"), QStringLiteral("INFO"), QStringLiteral("hello")},
        {QStringLiteral("2027"), QStringLiteral("WARN"), QStringLiteral("world")},
    };
    QCOMPARE(LogView::columnsToTsv(rows),
             QStringLiteral("2026\tINFO\thello\n2027\tWARN\tworld"));
    QCOMPARE(LogView::columnsToTsv({}), QString());
}

void TestLogView::columnStateRoundTrips()
{
    QTemporaryFile file;
    QVERIFY(writeLog(file,
        "2026-07-21 14:32:05,123 [main] INFO  net.socket - a\n"
        "2026-07-21 14:32:06,000 [worker] WARN  db.pool - b\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    QCOMPARE(model.columnCount(), 5);

    LogView v1(&doc, &model);
    // Hide the Priority column (logical 2) and move Message (logical 4) to the front.
    v1.header()->setSectionHidden(2, true);
    v1.header()->moveSection(v1.header()->visualIndex(4), 0);
    const QByteArray state = v1.saveColumnState();

    // A fresh view restores the same hidden flags and visual order.
    LogView v2(&doc, &model);
    QVERIFY(!v2.header()->isSectionHidden(2)); // default: visible before restore
    QVERIFY(v2.restoreColumnState(state));
    QVERIFY(v2.header()->isSectionHidden(2));
    QCOMPARE(v2.header()->logicalIndex(0), 4); // Message moved to the front
    QCOMPARE(v2.header()->visualIndex(4), 0);
}

// Every column renders in a fixed-pitch font, header included. This is load-bearing
// for the estimated-geometry path, which models a wrapped record's height as
// per-codepoint advances instead of shaping text (ARCHITECTURE.md §7.1.1), and it is
// what makes columns line up vertically.
void TestLogView::everyColumnRendersFixedPitch()
{
    // Nothing can resolve as fixed-pitch where nothing resolves at all, and there are
    // two roads to that -- a platform plugin with no font database, and a fontconfig
    // naming an empty directory -- of which only the first empties the family list.
    // aRealFontResolves() asks the question rather than either symptom. Skip rather
    // than assert: this says nothing about monospaceFont(), and weakening the
    // assertions would drop a real SPEC.md §5 requirement.
    if (!aRealFontResolves())
        QSKIP("no fonts available to this platform plugin; cannot test font resolution");

    QTemporaryFile file;
    QVERIFY(writeLog(file, "2026-07-21 14:32:05,123 [main] INFO  net.socket - a\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);

    // QFontInfo reports the font actually resolved, not the one requested, so this
    // fails if the family falls back to a proportional face.
    QVERIFY2(QFontInfo(view.font()).fixedPitch(),
             qPrintable(QStringLiteral("resolved to \"%1\"").arg(QFontInfo(view.font()).family())));
    // Which face, on every platform: the one line that says what the rest of this file's
    // pixel cases were measured against, on a leg nobody here can run.
    qInfo("log font resolves to \"%s\" at %g pt", qPrintable(QFontInfo(view.font()).family()),
          QFontInfo(view.font()).pointSizeF());
    // Cells are painted on the viewport and headings by the header view; both must
    // inherit the same font rather than the proportional application default.
    QVERIFY(QFontInfo(view.viewport()->font()).fixedPitch());
    QVERIFY(QFontInfo(view.header()->font()).fixedPitch());
    QCOMPARE(view.header()->font().family(), view.font().family());

    // A fixed-pitch font is only useful to the geometry model if the advance really
    // is uniform: narrow and wide characters must measure the same.
    const QFontMetrics fm(view.font());
    QCOMPARE(fm.horizontalAdvance(QStringLiteral("iiiiiiiiii")),
             fm.horizontalAdvance(QStringLiteral("WWWWWWWWWW")));
}

// AlwaysOn engages the estimated geometry: measuring the visible block records
// their exact wrapped heights and refines the total toward truth (§7.1.1).
void TestLogView::alwaysOnMeasuresAndRefines()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 40), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400); // a finite viewport so wrapping has a width to work with

    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    const EstimatedGeometry &g = view.estimatedGeometry();
    QVERIFY(g.isBound());
    QVERIFY(g.blockCount() >= 1);
    QVERIFY(!g.isBlockMeasured(0)); // nothing measured until painted/forced

    const qint64 beforeTotal = g.totalLines();

    // Force the block containing record 0 to be measured (what painting does
    // lazily) and confirm the wrapped total exceeds the unwrapped physical total.
    view.measureBlockOfRecord(0);
    QVERIFY(g.isBlockMeasured(0));
    QVERIFY(g.expansionFactor() > 1.0);
    QVERIFY(g.totalLines() > beforeTotal);
    QCOMPARE(g.totalLines(), g.firstLineOfRecord(doc.index().records.size()));
}

// Switching to an exact wrap mode must NOT touch the estimation cache: the exact
// path never reads it, and a round-trip back to AlwaysOn should not re-measure.
void TestLogView::switchingToExactKeepsEstimationCache()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 30), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);

    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    view.measureBlockOfRecord(0);
    const EstimatedGeometry &g = view.estimatedGeometry();
    QVERIFY(g.isBlockMeasured(0));
    const int cols = g.wrapWidth();
    const int measured = g.measuredBlockCount();
    const qint64 total = g.totalLines();

    // Switch to each exact mode; the cache is left exactly as it was.
    view.setWrapMode(LogView::WrapMode::Off);
    QVERIFY(g.isBlockMeasured(0));
    QCOMPARE(g.measuredBlockCount(), measured);
    QCOMPARE(g.wrapWidth(), cols);
    QCOMPARE(g.totalLines(), total);

    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.setCurrentRecord(5); // exercises the exact selected-record wrap path
    QVERIFY(g.isBlockMeasured(0));
    QCOMPARE(g.measuredBlockCount(), measured);
    QCOMPARE(g.wrapWidth(), cols);

    // Returning to AlwaysOn at the same width keeps the measurements (no reset).
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    QVERIFY(g.isBlockMeasured(0));
    QCOMPARE(g.measuredBlockCount(), measured);
}

// In the exact modes the estimator is never bound at all — proof the estimation
// machinery is unreachable from the exact path (invariant #6).
void TestLogView::alwaysOnUnreachableFromExactPath()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 12), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);

    // Default mode is Off; geometry queries and navigation exercise the exact
    // path, which must never construct/bind the estimator.
    QVERIFY(!view.estimatedGeometry().isBound());
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.setCurrentRecord(3);
    QVERIFY(!view.estimatedGeometry().isBound());
    // measureBlockOfRecord is a no-op outside AlwaysOn.
    view.measureBlockOfRecord(0);
    QVERIFY(!view.estimatedGeometry().isBound());
}

// The real paint path (not the forced measure hook) drives measurement lazily:
// rendering the viewport measures the visible block, and scrolling into a second
// block measures it too, refining the total further. Uses a >1-block synthetic
// log and QWidget::render to trigger paintEvent synchronously, headless.
void TestLogView::alwaysOnPaintRefinesWhileScrolling()
{
    QTemporaryFile file;
    Document doc;
    // 5000 records spans two index blocks (kBlockSize == 4096).
    QVERIFY2(openLog(doc, file, 5000), qPrintable(doc.lastError()));
    QVERIFY(doc.index().records.size() > RecordIndex::kBlockSize);

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    const EstimatedGeometry &g = view.estimatedGeometry();
    QVERIFY(g.blockCount() >= 2);

    auto paint = [&view]() {
        QPixmap pm(view.viewport()->size());
        view.viewport()->render(&pm); // invokes LogView::paintEvent synchronously
    };

    // First paint at the top measures block 0 and refines the total upward.
    const qint64 estTotal = g.totalLines(); // pre-measurement estimate
    paint();
    QVERIFY(g.isBlockMeasured(0));
    QCOMPARE(g.measuredBlockCount(), 1);
    QVERIFY(g.totalLines() > estTotal);

    // Scroll into the second block and paint: it gets measured too.
    view.setCurrentRecord(4500); // scrolls the target into view
    paint();
    QVERIFY(g.isBlockMeasured(1));
    QVERIFY(g.measuredBlockCount() >= 2);
    // Fully measured blocks make their portion of the mapping exact.
    QCOMPARE(g.totalLines(), g.firstLineOfRecord(doc.index().records.size()));
}

// THE ONE THAT USED TO READ PAST THE MEASURED BLOCK (bugs.md 1). A block is measured
// as a whole and cached as a per-record vector of heights, but the index it was
// measured from is LIVE (invariant #5) and grows under it — and the estimator used to
// rebind only when the BLOCK COUNT moved, which is once every 4096 records. So the
// first 4095 appends into a partly-filled block left a measured block answering out of
// a vector one entry short per appended record: an abort in a debug build, and an
// unchecked read into allocation slack in a release one.
//
// Driven through LiveController::checkNow(), which is the real ingest step, with a
// paint either side of it because painting is what measures and what reads back.
void TestLogView::anAppendIntoAMeasuredBlockIsMeasuredAndNotReadPastTheEndOfIt()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 60), qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 60);

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    LiveController live(&doc, &model);

    auto paint = [&view]() {
        QPixmap pm(view.viewport()->size());
        view.viewport()->render(&pm); // invokes LogView::paintEvent synchronously
    };

    const EstimatedGeometry &g = view.estimatedGeometry();
    paint();
    QVERIFY(g.isBlockMeasured(0));                 // one block, measured whole
    QCOMPARE(g.measuredRecordsInBlock(0), 60);
    QCOMPARE(g.blockCount(), 1);                   // 60 records is far short of kBlockSize

    // One ordinary record appended: the block count does not move, and the block the
    // estimator holds is now one record shorter than the block it describes.
    file.write(makeLog(1));
    file.flush();
    live.checkNow();
    QCOMPARE(doc.index().records.size(), 61);
    QCOMPARE(g.blockCount(), 1);

    // Before anything re-measures, the appended record is ESTIMATED rather than read
    // out of the short vector — this is the read that used to go off the end.
    const int newHeight = g.recordHeightLines(60);
    QVERIFY2(newHeight >= 1 && newHeight <= int(RecordIndex::kDisplayLineCap),
             qPrintable(QStringLiteral("record 60 answered %1 display lines").arg(newHeight)));
    // The measured prefix kept the 59 records nothing can have touched, so the next
    // paint decodes two records and not the whole block. Record 59 is given back with
    // the new one because one tick may both grow the trailing record and append after
    // it, and the estimator is told only what the index looks like now.
    QCOMPARE(g.measuredRecordsInBlock(0), 59);
    QVERIFY(!g.isBlockMeasured(0));

    // And after the paint the block is whole again and the mapping is exact end to end.
    paint();
    QVERIFY(g.isBlockMeasured(0));
    QCOMPARE(g.measuredRecordsInBlock(0), 61);
    qint64 acc = 0;
    for (int r = 0; r < 61; ++r) {
        QCOMPARE(g.firstLineOfRecord(r), acc);
        const int h = g.recordHeightLines(r);
        QVERIFY(h >= 1 && h <= int(RecordIndex::kDisplayLineCap));
        acc += h;
    }
    QCOMPARE(acc, g.totalLines());
    QCOMPARE(g.totalLines(), g.firstLineOfRecord(61));
}

// The same seam, the other trigger. Continuation lines appended to the record already
// at the end of the file grow it in place: no row is inserted, so the record COUNT does
// not move either, and tracking only the count would leave this one exactly as broken.
// The record went on being drawn at its stale height with the new lines clipped, and
// the scroll range never grew far enough to reach them.
void TestLogView::aTrailingRecordThatGrowsInPlaceGrowsTheViewWithIt()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    LiveController live(&doc, &model);

    auto paint = [&view]() {
        QPixmap pm(view.viewport()->size());
        view.viewport()->render(&pm);
    };

    const EstimatedGeometry &g = view.estimatedGeometry();
    paint();
    QVERIFY(g.isBlockMeasured(0));
    const int staleHeight = g.recordHeightLines(59);
    const int staleMax = view.verticalScrollBar()->maximum();
    QCOMPARE(doc.index().records.at(59).lineCount, quint16(1));

    // Twenty lines that do NOT match recordStartRe, so they attach to record 59
    // (invariant #2) rather than starting records of their own.
    QByteArray grown;
    for (int i = 0; i < 20; ++i)
        grown += "    at some.frame(Source.java:1)\n";
    file.write(grown);
    file.flush();
    live.checkNow();

    QCOMPARE(doc.index().records.size(), 60);                    // no new row
    QCOMPARE(doc.index().records.at(59).lineCount, quint16(21));  // twenty lines taller

    // The height the view answers with follows the record, and the scroll range grows
    // to hold it — both WITHOUT waiting for a paint, because handleTailChanged() is
    // where a live append lands and it is the scrollbar it has to fix.
    QVERIFY2(g.recordHeightLines(59) > staleHeight,
             "the trailing record kept the height it was measured at");
    QVERIFY2(view.verticalScrollBar()->maximum() > staleMax,
             "the scroll range never grew to reach the appended lines");

    // Re-measured, the last record is at least its twenty-one physical lines and the
    // mapping is exact again.
    paint();
    QVERIFY(g.isBlockMeasured(0));
    QVERIFY(g.recordHeightLines(59) >= 21);
    QCOMPARE(g.totalLines(), g.firstLineOfRecord(60));
}

// A filter narrows the visible set: the model presents only visible rows and the
// view's line-unit geometry runs over the FILTERED subset (M4, invariant #6). The
// model reset that wraps the recompute is what the UI drives on a filter change.
void TestLogView::filterRestrictsVisibleSetAndGeometry()
{
    QTemporaryFile file;
    QVERIFY(writeLog(file,
        "2026-07-21 10:00:00,000 [main] INFO  net.socket - a\n"   // 0 hidden
        "2026-07-21 10:00:01,000 [main] WARN  net.socket - b\n"   // 1 shown
        "2026-07-21 10:00:02,000 [main] ERROR net.socket - c\n"   // 2 shown
        "2026-07-21 10:00:03,000 [main] DEBUG net.socket - d\n"   // 3 hidden
        "2026-07-21 10:00:04,000 [main] FATAL net.socket - e\n")); // 4 shown

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 5);

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    QCOMPARE(model.rowCount(), 5); // unfiltered: identity

    // Apply priority >= WARN via the model-reset path the UI uses.
    doc.filters().priorityEnabled = true;
    doc.filters().minPriority = Priority::Warn;
    model.beginFilterReset();
    doc.applyFilters();
    model.endFilterReset();

    // The model now presents only the 3 visible rows, in order.
    QCOMPARE(model.rowCount(), 3);
    const int prioCol = 2; // Time, Thread, Priority, Subsystem, Message
    QCOMPARE(model.cellText(0, prioCol), QStringLiteral("WARN"));
    QCOMPARE(model.cellText(1, prioCol), QStringLiteral("ERROR"));
    QCOMPARE(model.cellText(2, prioCol), QStringLiteral("FATAL"));

    // The view's geometry runs over the FILTERED index: total lines == the visible
    // rows' display lines, and the last scroll line resolves to the last view row.
    const RecordIndex &geo = doc.filtered().geometry();
    QCOMPARE(geo.records.size(), 3);
    QCOMPARE(LogView::totalScrollLines(geo, -1, 0), geo.totalLines());
    QCOMPARE(LogView::recordAtScrollLine(geo, -1, 0, 0), 0);
    QCOMPARE(LogView::recordAtScrollLine(geo, -1, 0, geo.totalLines() - 1), 2);

    // Navigation stays inside the filtered set.
    view.setCurrentRecord(99);
    QCOMPARE(view.currentRecord(), 2); // clamped to the last visible row

    // Clearing the filter restores the identity view.
    doc.filters() = FilterSet{};
    model.beginFilterReset();
    doc.applyFilters();
    model.endFilterReset();
    QCOMPARE(model.rowCount(), 5);
}

// Follow mode (SPEC.md §3, M6): every open follows the tail; scrolling away detaches;
// scrolling back to the bottom OR the return-to-bottom control re-attaches.
void TestLogView::followDetachesAndReattaches()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 300), qPrintable(doc.lastError())); // enough to scroll

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(400, 120); // a small viewport so a vertical scroll range exists

    QSignalSpy spy(&view, &LogView::followingChanged);

    // Normalize to "following at the bottom" (as an open does).
    view.followTail();
    QVERIFY(view.following());
    QScrollBar *sb = view.verticalScrollBar();
    QVERIFY(sb->maximum() > 0);
    QCOMPARE(sb->value(), sb->maximum());

    // Scrolling up detaches follow.
    sb->setValue(sb->maximum() / 2);
    QVERIFY(!view.following());

    // Scrolling back to the bottom re-attaches.
    sb->setValue(sb->maximum());
    QVERIFY(view.following());

    // Detach again, then re-attach via the return-to-bottom control.
    sb->setValue(0);
    QVERIFY(!view.following());
    view.followTail();
    QVERIFY(view.following());
    QCOMPARE(sb->value(), sb->maximum());

    // The state actually toggled (not stuck): several transitions were signalled.
    QVERIFY(spy.count() >= 3);
}

// The record context menu's near end (SPEC.md §5). The view's whole part in it is to
// answer WHERE the click landed — the window builds the menu — and the answer has to
// survive the coordinate hop that made this worth a test: a context menu event is
// delivered to the VIEWPORT and forwarded to the scroll area, so its position is in
// viewport coordinates, the same ones the hit test and the header expect. Reading it
// as widget coordinates would shift every row by the header's height.
void TestLogView::rightClickReportsTheRecordUnderIt()
{
    QTemporaryFile file;
    Document doc;
    // Few enough records that the viewport has empty space below them, which the
    // second half of this case needs.
    QVERIFY2(openLog(doc, file, 5), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(600, 300);

    QSignalSpy spy(&view, &LogView::recordMenuRequested);

    // Two lines into the viewport is the second record — every record here is one
    // line tall with wrap off.
    const int lineHeight = view.fontMetrics().height();
    const QPoint at(50, lineHeight * 2 + lineHeight / 2);
    QContextMenuEvent event(QContextMenuEvent::Mouse, at, view.viewport()->mapToGlobal(at));
    QApplication::sendEvent(view.viewport(), &event);

    QCOMPARE(spy.count(), 1);
    const QList<QVariant> args = spy.takeFirst();
    QCOMPARE(args.at(0).toInt(), 2);
    // Right-clicking a record the selection did not cover moves the selection to it,
    // so the menu's copy items act on what is under the cursor.
    QCOMPARE(view.currentRecord(), 2);

    // A click in the empty space BELOW the last record reports nothing rather than
    // the nearest row: there is no record under the cursor to build a menu from.
    QContextMenuEvent below(QContextMenuEvent::Mouse, QPoint(50, 295),
                            view.viewport()->mapToGlobal(QPoint(50, 295)));
    QApplication::sendEvent(view.viewport(), &below);
    QCOMPARE(spy.count(), 0);
}

// --- the filter anchor (SPEC.md §6) ------------------------------------------
//
// Changing a filter remaps every view row, so the scroll value — a line index in the
// view's own line space — and the selected VIEW row both stop meaning what they meant.
// beginFilterUpdate()/endFilterUpdate() carry them across in SOURCE-record terms. The
// cases below run in WrapMode::Off over single-line records, where a scroll line IS a
// view row, so each expectation is arithmetic and not a second copy of the geometry.

void TestLogView::aFilterKeepsTheSelectedRecordAtTheSameOffset()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    QScrollBar *sb = view.verticalScrollBar();
    sb->setValue(100);
    view.setCurrentRecord(104);      // inside the viewport, and a survivor (104 % 4 == 0)
    QCOMPARE(sb->value(), 100);      // already visible: selecting it did not scroll
    const int offsetBefore = 104 - sb->value();

    refilter(view, model, doc, everyFourth());

    QCOMPARE(currentSourceRow(view, doc), 104);            // same record, new row
    QCOMPARE(view.currentRecord(), 26);                    // 104/4
    QCOMPARE(view.currentRecord() - sb->value(), offsetBefore); // same place in the window
}

void TestLogView::aFilterThatHidesTheSelectionKeepsThePlaceInTheFile()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    QScrollBar *sb = view.verticalScrollBar();
    sb->setValue(100);
    view.setCurrentRecord(101); // 101 % 4 != 0: the filter below will hide it

    refilter(view, model, doc, everyFourth());

    // Nothing is selected — the selection is never moved to a neighbour...
    QCOMPARE(view.currentRecord(), -1);
    // ...but the viewport still shows the same part of the file: record 100 survives,
    // so it is what the view is scrolled to.
    QCOMPARE(topSourceRow(view, doc), 100);
}

void TestLogView::aHiddenSelectionComesBackWhenTheFilterIsWidened()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    view.verticalScrollBar()->setValue(100);
    view.setCurrentRecord(101);

    refilter(view, model, doc, everyFourth());
    QCOMPARE(view.currentRecord(), -1); // hidden

    // Widening brings it back: the ordinal was kept while it was out of view.
    refilter(view, model, doc, FilterSet{});
    QCOMPARE(currentSourceRow(view, doc), 101);
}

void TestLogView::clickingAnotherRecordForgetsAHiddenSelection()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    view.verticalScrollBar()->setValue(100);
    view.setCurrentRecord(101);
    refilter(view, model, doc, everyFourth());
    QCOMPARE(view.currentRecord(), -1);

    // The user picks a different record while the old one is hidden. Widening must
    // honour that choice rather than re-selecting what they moved away from.
    view.setCurrentRecord(30); // view row 30 == source 120
    QCOMPARE(currentSourceRow(view, doc), 120);
    refilter(view, model, doc, FilterSet{});
    QCOMPARE(currentSourceRow(view, doc), 120);
}

void TestLogView::aRescanForgetsAHiddenSelection()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    view.verticalScrollBar()->setValue(100);
    view.setCurrentRecord(101);
    refilter(view, model, doc, everyFourth());
    QCOMPARE(view.currentRecord(), -1);

    // A model reset that is NOT a filter re-apply — a rotation rescan is the real one —
    // replaces the record space, where the remembered ordinal means something else.
    model.beginFilterReset();
    model.endFilterReset();

    refilter(view, model, doc, FilterSet{});
    QCOMPARE(view.currentRecord(), -1);
}

void TestLogView::aFilterNeverChangesTheFollowState()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(400, 300);

    QScrollBar *sb = view.verticalScrollBar();

    // Following: still following, still pinned to the newest record.
    view.followTail();
    QVERIFY(view.following());
    refilter(view, model, doc, everyFourth());
    QVERIFY(view.following());
    QCOMPARE(sb->value(), sb->maximum());

    // Detached: stays detached even when the new subset is SHORTER THAN A PAGE, so the
    // clamp inside endResetModel() lands the old value at the bottom. That clamp used to
    // arrive as an ordinary scroll and silently re-attach follow.
    refilter(view, model, doc, FilterSet{});
    sb->setValue(100);
    QVERIFY(!view.following());

    QSignalSpy spy(&view, &LogView::followingChanged);
    refilter(view, model, doc, messageContaining(QStringLiteral("record 0007")));
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(sb->maximum(), 0); // one row, so the bottom IS the top
    QVERIFY(!view.following());
    QCOMPARE(spy.count(), 0);   // and the state never even wobbled
}

void TestLogView::aFilterWithNothingSelectedStillKeepsThePlace()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    view.verticalScrollBar()->setValue(101); // top is 101, which the filter hides
    QCOMPARE(view.currentRecord(), -1);

    refilter(view, model, doc, everyFourth());

    QCOMPARE(view.currentRecord(), -1);
    // The nearest survivor AT OR AFTER the old top comes to the top: reading direction,
    // so what has already been read scrolls off rather than back into view.
    QCOMPARE(topSourceRow(view, doc), 104);
}

void TestLogView::anEmptyResultLandsAtZeroWithNothingSelected()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    view.verticalScrollBar()->setValue(100);
    view.setCurrentRecord(104);

    refilter(view, model, doc, messageContaining(QStringLiteral("no such record")));

    QCOMPARE(model.rowCount(), 0);
    QCOMPARE(view.currentRecord(), -1);
    QCOMPARE(view.verticalScrollBar()->value(), 0);

    // And the selection was only hidden, not forgotten: it comes back with the records.
    refilter(view, model, doc, FilterSet{});
    QCOMPARE(currentSourceRow(view, doc), 104);
}

void TestLogView::clearingAFilterPutsTheViewBackWhereItWas()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    QScrollBar *sb = view.verticalScrollBar();
    sb->setValue(100);
    view.setCurrentRecord(104);

    refilter(view, model, doc, everyFourth());
    refilter(view, model, doc, FilterSet{});

    QCOMPARE(currentSourceRow(view, doc), 104);
    QCOMPARE(sb->value(), 100); // exactly where it started
}

void TestLogView::theWrappedSelectionIsFoldedInBeforeTheViewIsRepositioned()
{
    // The selection is part of the line space in SelectedRecordOnly, so the target
    // scroll line has to be computed AFTER the selection is restored — otherwise a
    // record BELOW the selection is placed by a mapping that does not know the
    // selected record grew, and the view lands short by its extra lines.
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve under this QPA plugin; nothing wraps to measure");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.resize(320, 400); // narrow, so the ~200-char message wraps hard

    QScrollBar *sb = view.verticalScrollBar();
    // A survivor selected near the TOP of the file, then scrolled away from: the top
    // anchor drives the scroll, and it sits below the selection.
    view.setCurrentRecord(8);
    sb->setValue(200);

    // Where the view actually is, in RECORD terms. Read back through the public statics
    // rather than assumed: in this mode the scroll line of a record below the selection
    // already carries the selection's extra wrapped lines, which is the whole point.
    int topBefore = 0;
    qint64 topOffset = 0;
    {
        const RecordIndex &before = doc.filtered().geometry();
        const qint64 extraBefore = qint64(sb->maximum()) + sb->pageStep() - before.totalLines();
        if (extraBefore <= 0)
            QSKIP("the selected record did not wrap in this environment");
        const int selWrapBefore = int(extraBefore) + 1; // one display line unwrapped
        topBefore = LogView::recordAtScrollLine(before, 8, selWrapBefore, sb->value());
        topOffset = sb->value()
                  - LogView::scrollLineOfRecord(before, 8, selWrapBefore, topBefore);
    }

    refilter(view, model, doc, everyFourth());

    QCOMPARE(currentSourceRow(view, doc), 8);
    const int selRow = view.currentRecord();
    const int topRow = doc.filtered().viewRowAtOrAfter(topBefore);
    QVERIFY(topRow < model.rowCount());
    QVERIFY(topRow > selRow); // the anchor is BELOW the selection: the case that bites

    const RecordIndex &geo = doc.filtered().geometry();
    const qint64 extra = qint64(sb->maximum()) + sb->pageStep() - geo.totalLines();
    if (extra <= 0)
        QSKIP("the selected record did not wrap in this environment");

    // `+ extra` is the assertion: the anchor row is placed by a mapping that already
    // knows the restored selection wraps. Computing the target before restoring the
    // selection lands the view `extra` lines short.
    qint64 expected = geo.firstLineOfRecord(topRow) + extra;
    if (doc.filtered().sourceRow(topRow) == topBefore)
        expected += topOffset;
    QCOMPARE(qint64(sb->value()), expected);
}

// The Logger column carries "net.socket" in every record of this log. Squeezed to a
// width no font can fit it in, the cell is painted with an ellipsis and the tooltip
// hands back the whole name — the value is not otherwise recoverable without resizing
// the column, which is exactly the complaint.
void TestLogView::aValueTooWideForItsColumnNamesItselfInFullOnHover()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 5), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(600, 300);

    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    view.header()->resizeSection(logger, 20); // narrower than any rendering of the name

    const QPoint at(view.header()->sectionViewportPosition(logger) + 2,
                    view.fontMetrics().height() / 2); // the first record
    QCOMPARE(tooltipAt(view.viewport(), at), model.cellText(0, logger));
    QCOMPARE(QToolTip::text(), QStringLiteral("net.socket"));
    QToolTip::hideText();
}

// The other half of the rule, and the half that is easy to lose: a tooltip repeating a
// value that is already fully on screen tells the reader nothing and trains them to
// ignore the ones that do.
void TestLogView::aValueThatFitsItsColumnOffersNoTooltip()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 5), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(600, 300);

    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    view.header()->resizeSection(logger, 400); // room to spare

    const QPoint at(view.header()->sectionViewportPosition(logger) + 2,
                    view.fontMetrics().height() / 2);
    QVERIFY(tooltipAt(view.viewport(), at).isNull());

    // And nothing at all below the last record: five records occupy five lines, so the
    // bottom of a 300 px viewport is empty space that is not a cell.
    QVERIFY(tooltipAt(view.viewport(), QPoint(at.x(), 295)).isNull());
    QToolTip::hideText();
}

// The message column is the one that interacts with wrapping, so it answers by the same
// rule rather than by a rule of its own: with wrap off it is clipped exactly like the
// others and elides and tooltips like them, and with wrapping on every character is
// already on screen and there is nothing a tooltip could add.
void TestLogView::aWrappedMessageOffersNoTooltipAndAnUnwrappedOneDoes()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 5), qPrintable(doc.lastError())); // ~200-char messages

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(600, 300);

    const int message = columnOfRole(doc, FieldRole::Message);
    QVERIFY(message >= 0);
    view.header()->resizeSection(message, 120);
    // FIRST, so a column follows it. A message that is the last column is no longer
    // elided at its section at all — it runs on and is scrolled to sideways (SPEC.md §5,
    // aLongUnwrappedLineIsReachedBySidewaysScrollingWhereTheMessageIsLast) — so the
    // unwrapped half of this claim is about the one place an unwrapped line is still cut.
    view.header()->moveSection(view.header()->visualIndex(message), 0);

    const QPoint at(view.header()->sectionViewportPosition(message) + 2,
                    view.fontMetrics().height() / 2);
    QCOMPARE(tooltipAt(view.viewport(), at), model.cellText(0, message));

    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    QVERIFY(tooltipAt(view.viewport(), at).isNull());
    QToolTip::hideText();
}

// The first complaint was the HEADER, which read "Priorit" with no way to tell that from
// a field genuinely called that. It elides through the header's own elide mode and names
// itself on hover, measured against the rect the style puts the label in rather than the
// raw section — the margin either side is what turns a name that fits into one that does
// not.
void TestLogView::aHeaderCaptionTooNarrowToReadNamesItselfOnHover()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 5), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(600, 300);

    QCOMPARE(view.header()->textElideMode(), Qt::ElideRight);

    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    const QString caption = model.headerData(logger, Qt::Horizontal, Qt::DisplayRole).toString();
    QVERIFY(!caption.isEmpty());

    view.header()->resizeSection(logger, 20);
    const QPoint at(view.header()->sectionViewportPosition(logger) + 2,
                    view.header()->height() / 2);
    QCOMPARE(tooltipAt(view.header()->viewport(), at), caption);

    view.header()->resizeSection(logger, 400);
    QVERIFY(tooltipAt(view.header()->viewport(), at).isNull());
    QToolTip::hideText();
}


int main(int argc, char *argv[])
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    TestLogView tc;
    return QTest::qExec(&tc, argc, argv);
}


// The log table shades every other RECORD (SPEC.md §5), and the unit of the band is
// the record rather than the physical line (invariant #2) — which is the whole point
// of it in wrap-always-on, where nothing else says where one record ends. Rendered and
// read back off the pixels, because the band's unit and its visibility are both things
// only the painted result can be asked about. Children are deliberately NOT drawn: the
// follow-tail overlay sits in the bottom-right corner of this very column.
void TestLogView::theAlternatingBandChangesAtRecordsAndNotAtLines()
{
    QTemporaryFile file;
    QVERIFY(writeLog(file, makeTallShortLog()));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 6);
    QCOMPARE(int(doc.index().records.at(0).lineCount), 1);
    QCOMPARE(int(doc.index().records.at(1).lineCount), 3);

    LogModel model(&doc);
    LogView view(&doc, &model);
    // The theme the band was reported invisible on: a near-black table.
    QPalette pal = view.palette();
    pal.setColor(QPalette::Base, QColor(0x14, 0x16, 0x18));
    pal.setColor(QPalette::Text, QColor(0xd0, 0xd3, 0xd6));
    view.setPalette(pal);
    view.resize(700, 400);

    // The strip read below is the one past the right edge of the last column, and it
    // has to be MADE: a section is filled by its own text, and where no font resolves
    // (Windows offscreen ships none) every glyph is drawn as a box the full height of
    // the line, so the message column's text reaches the last pixel of its section
    // rather than stopping a few characters in. Narrowing every section leaves a strip
    // of nothing but row fill, which is what the band is a property of — so the whole
    // case below is asked in the same terms with a font and without one.
    view.header()->setMinimumSectionSize(10); // the style's floor is font-derived too
    for (int c = 0; c < view.header()->count(); ++c)
        view.header()->resizeSection(c, 40);
    QVERIFY(view.header()->length() < view.viewport()->width());

    const QColor base = view.palette().base().color();
    const QColor band = alternateRowColor(view.palette());

    auto render = [&view] {
        QImage img(view.viewport()->size(), QImage::Format_ARGB32);
        img.fill(Qt::transparent);
        view.viewport()->render(&img, QPoint(), QRegion(), QWidget::DrawWindowBackground);
        return img;
    };

    QImage img = render();
    // The rightmost column of the viewport: past every field's text, so what is there
    // is the row fill and nothing else.
    QVector<std::pair<QRgb, int>> runs = columnRuns(img, img.width() - 1);
    QVERIFY2(runs.size() >= 4, "nothing was painted");

    const int lh = runs.at(0).second; // record 0 is one line tall, so this IS the pitch
    QVERIFY(lh > 0);
    QVERIFY2(isColour(runs.at(0).first, base), "the first record is not on the base fill");
    QVERIFY2(isColour(runs.at(1).first, band), "the second record is not banded");
    QVERIFY2(!isColour(runs.at(1).first, base), "the band is not distinguishable from the base");
    QVERIFY2(isColour(runs.at(2).first, base), "the band did not alternate back");
    QVERIFY2(isColour(runs.at(3).first, band), "the band did not alternate again");
    // The three-line records are one band each, not three: per-line shading would make
    // every run lh tall.
    QCOMPARE(runs.at(1).second, 3 * lh);
    QCOMPARE(runs.at(2).second, lh);
    QCOMPARE(runs.at(3).second, 3 * lh);

    // A record a highlight rule coloured keeps that colour (SPEC.md §7): the band is
    // what a record wears when nothing else has claimed it, so records 2 and 3 — one
    // even, one odd — paint as ONE unbroken block of the rule's colour rather than as
    // two shades of it.
    HighlightRule rule;
    rule.match.text.enabled = true;
    rule.match.text.matcher.set(QStringLiteral("special"), /*regex=*/false,
                                Qt::CaseInsensitive);
    rule.background = 0;
    doc.highlighters().rules.append(rule);
    doc.refreshHighlighting();

    const QColor ruleBg = HighlightPalette::color(0, model.darkTheme());
    QVERIFY(ruleBg.isValid());

    img = render();
    runs = columnRuns(img, img.width() - 1);
    QVERIFY(runs.size() >= 4);
    QVERIFY2(isColour(runs.at(0).first, base), "an unmatched record lost its fill");
    QVERIFY2(isColour(runs.at(1).first, band), "an unmatched record lost its band");
    QVERIFY2(isColour(runs.at(2).first, ruleBg), "a matched record is not wearing its rule");
    QCOMPARE(runs.at(2).second, 4 * lh); // one block over both matched records
}

// --- columns start at a width that fits (SPEC.md §5) -------------------------
//
// The widths are measured from the font, so every case here needs one resolved — with
// an empty font database (Windows offscreen, which ships none) every advance is zero
// and the whole question is meaningless.

namespace {

// A log whose subsystem name is far longer than any typical-value allowance, so the
// seed taken from the intern table is tellable apart from the seed taken without one.
QByteArray makeLongNameLog(const QByteArray &logger, int n, int messageChars = 20,
                           const QByteArray &thread = "main")
{
    QByteArray bytes;
    for (int i = 0; i < n; ++i) {
        bytes += "2026-07-21 14:32:0";
        bytes += QByteArray::number(i % 10);
        bytes += ",123 [" + thread + "] INFO  " + logger + " - ";
        bytes += QByteArray("m").repeated(messageChars);
        bytes += "\n";
    }
    return bytes;
}

// A log whose subsystem AND thread names are both past the seed's kSeedNameMaxChars
// clamp, which is the shape that overruns a window: Time, Thread, Priority and Subsystem
// together then ask for more than an ordinary document area holds (bugs.md 19).
QByteArray makeWideNameLog(int n)
{
    return makeLongNameLog("com.example.deeply.nested.subsystem.of.some.service", n, 200,
                           "worker-thread-number-seventeen-of-many");
}

// What the seed asks for with NOTHING bounding it: the widths a view that has never been
// laid out takes, which is what shipped before the viewport bound existed. Summed over
// every column but the message — the sum this bound is about.
int unboundedSeedPrefix(const Document &doc, LogModel &model, int *messageColumn = nullptr)
{
    LogView bare(&doc, &model); // never resized, never shown: no viewport to consult
    const int message = columnOfRole(doc, FieldRole::Message);
    if (messageColumn)
        *messageColumn = message;
    int sum = 0;
    for (int c = 0; c < model.columnCount(); ++c)
        if (c != message)
            sum += bare.header()->sectionSize(c);
    return sum;
}

// The pixels of the message column that are actually on screen.
int visibleMessageWidth(const LogView &view, int message)
{
    return view.viewport()->width() - view.header()->sectionViewportPosition(message);
}

// A view laid out so that its VIEWPORT is `width` px wide, which is the width
// seedColumnWidths() bounds itself by. Asked for in viewport terms rather than widget
// ones because the frame around it is not a fixed number of pixels: PM_DefaultFrameWidth
// is 1 under Fusion and 0 under Breeze, so a case that resizes the WIDGET to a measured
// width and then relies on the frame to make the viewport narrower than it tests nothing
// under half the styles. The resize event is what tells the view it has a real geometry.
void layOutAt(LogView &view, int width)
{
    view.resize(width + 2 * view.frameWidth(), 300);
    view.show();
    QCoreApplication::processEvents();
}

bool openBytes(Document &doc, QTemporaryFile &file, const QByteArray &bytes)
{
    if (!file.open())
        return false;
    file.write(bytes);
    file.flush();
    return doc.open(file.fileName(),
                    QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                    Encoding::Utf8, QTimeZone::utc());
}

int captionWidth(const LogView &view, const LogModel &model, int column)
{
    return view.fontMetrics().horizontalAdvance(
        model.headerData(column, Qt::Horizontal, Qt::DisplayRole).toString());
}

} // namespace

// The complaint that started this: Priority shipped at 60 px, which cannot fit the word
// "Priority" in any font. A column that cannot say what it is is worse than a wide one.
void TestLogView::everyColumnStartsWideEnoughForItsOwnHeading()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 3), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);

    for (int c = 0; c < model.columnCount(); ++c) {
        const int caption = captionWidth(view, model, c);
        QVERIFY2(view.header()->sectionSize(c) >= caption,
                 qPrintable(QStringLiteral("column %1 (%2) starts at %3 px, narrower than "
                                           "its own heading at %4 px")
                                .arg(c)
                                .arg(model.headerData(c, Qt::Horizontal).toString())
                                .arg(view.header()->sectionSize(c))
                                .arg(caption)));
    }
}

// The case the one above cannot see. A header section is not its label: the style
// spends PM_HeaderMargin either side before the caption starts, and a caption that fits
// the SECTION can still be the one painted "Priori…". Breeze — the style on the
// reference KDE desktop — spends 6 px a side against Fusion's 2, and this suite resolves
// Fusion, so the margin is forced here: without the proxy every assertion below passes
// against the unfixed code, which is exactly how the bug survived nine milestones.

namespace {

class WideHeaderMarginStyle : public QProxyStyle
{
public:
    int pixelMetric(PixelMetric metric, const QStyleOption *option,
                    const QWidget *widget) const override
    {
        if (metric == PM_HeaderMargin)
            return qMax(6, QProxyStyle::pixelMetric(metric, option, widget));
        return QProxyStyle::pixelMetric(metric, option, widget);
    }
};

// Empty when the caption fits the rect the STYLE leaves for it, and otherwise why not —
// measured exactly as LogView::truncatedHeaderText() measures it, since that is the
// function that decides whether the header is showing a truncation.
QString captionOverflow(LogView &view, const LogModel &model, int column)
{
    QHeaderView *h = view.header();
    if (h->isSectionHidden(column))
        return {};
    const QString text = model.headerData(column, Qt::Horizontal, Qt::DisplayRole).toString();
    if (text.isEmpty())
        return {};
    QStyleOptionHeader opt;
    opt.initFrom(h);
    opt.orientation = Qt::Horizontal;
    opt.section = column;
    opt.text = text;
    opt.rect = QRect(h->sectionViewportPosition(column), 0, h->sectionSize(column),
                     qMax(1, h->height()));
    const int label = h->style()->subElementRect(QStyle::SE_HeaderLabel, &opt, h).width();
    const int caption = h->fontMetrics().horizontalAdvance(text);
    if (caption <= label)
        return {};
    return QStringLiteral("column %1 (\"%2\") is %3 px wide, which leaves the style %4 px "
                          "for a caption needing %5 — it renders as \"%6\"")
        .arg(column)
        .arg(text)
        .arg(h->sectionSize(column))
        .arg(label)
        .arg(caption)
        .arg(h->fontMetrics().elidedText(text, Qt::ElideRight, label));
}

} // namespace

void TestLogView::everyCaptionFitsTheRectTheStylePutsItIn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 3), qPrintable(doc.lastError()));

    LogModel model(&doc);
    WideHeaderMarginStyle style; // declared first, so it outlives the view using it
    LogView view(&doc, &model);
    view.header()->setStyle(&style);
    view.seedColumnWidths(); // the seed MainWindow runs when the scan finishes

    for (int c = 0; c < model.columnCount(); ++c)
        QVERIFY2(captionOverflow(view, model, c).isEmpty(),
                 qPrintable(captionOverflow(view, model, c)));

    // Priority is the one the per-role allowance never rescues — "Priority" is 8
    // characters against an allowance of 5 — so the caption term is the whole of its
    // width and it is where the missing inset showed.
    const int priority = columnOfRole(doc, FieldRole::Priority);
    QVERIFY(priority >= 0);
    QVERIFY(captionOverflow(view, model, priority).isEmpty());
}

// Fit to Contents asks the same question of contentWidthOf(), and a fix confined to the
// seed would leave it: any column whose values are all shorter than its caption — Thread
// over a log written by one thread, and an Elapsed or a Location over short values —
// opens truncated immediately after being asked to show everything.
void TestLogView::aFittedColumnFitsItsCaptionUnderAWideHeaderMargin()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 3), qPrintable(doc.lastError()));

    LogModel model(&doc);
    WideHeaderMarginStyle style;
    LogView view(&doc, &model);
    view.resize(900, 400);
    view.header()->setStyle(&style);
    view.fitColumnsToContents();

    for (int c = 0; c < model.columnCount(); ++c)
        QVERIFY2(captionOverflow(view, model, c).isEmpty(),
                 qPrintable(captionOverflow(view, model, c)));

    // And the claim is not vacuous: the Thread column's every value in this log is
    // "main", four characters against a six-character caption, so its fitted width is
    // the caption's and nothing else.
    const int thread = columnOfRole(doc, FieldRole::Thread);
    QVERIFY(thread >= 0);
    QVERIFY(view.fontMetrics().horizontalAdvance(model.cellText(0, thread))
            < view.fontMetrics().horizontalAdvance(
                model.headerData(thread, Qt::Horizontal, Qt::DisplayRole).toString()));
}

namespace {
struct LogFontRestore
{
    ~LogFontRestore() { resetLogFontPointSize(); }
};
} // namespace

// The seed's whole premise is that the per-role allowance is "what a TYPICAL value of
// the field takes", so a column that elides the very value it was seeded for is the
// premise failing. It did, at four sizes: the allowance was one glyph's INTEGER advance
// multiplied out, and 23 characters of that rounding came to a whole character — at
// 29 pt the Time column opened one pixel narrower than its own timestamp. Style-
// independent, unlike the caption half above.
void TestLogView::theTimeColumnOpensWideEnoughForItsOwnTimestampAtEveryZoom()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; a point size buys no pixels here");
    LogFontRestore restore;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 3), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    const int time = columnOfRole(doc, FieldRole::Date);
    QVERIFY(time >= 0);
    const QString stamp = model.cellText(0, time);
    QVERIFY(!stamp.isEmpty());

    for (int pt = kMinLogFontPointSize; pt <= kMaxLogFontPointSize; ++pt) {
        setLogFontPointSize(pt);
        view.setFont(logTextFont()); // the one channel LogView notices; it re-seeds
        const int section = view.header()->sectionSize(time);
        const int text = view.fontMetrics().horizontalAdvance(stamp);
        QVERIFY2(section >= text,
                 qPrintable(QStringLiteral("at %1 pt the Time column opened at %2 px for a "
                                           "timestamp %3 px wide, which draws as \"%4\"")
                                .arg(pt)
                                .arg(section)
                                .arg(text)
                                .arg(view.fontMetrics().elidedText(stamp, Qt::ElideRight,
                                                                   section))));
    }
}

// The second seed, the one that runs when the scan finishes: the intern table holds
// every subsystem name in the file exactly once (invariant #4), so the Subsystem column
// can be opened to the widest of them without touching a record.
void TestLogView::aColumnSeedsFromTheWidestInternedName()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    const QByteArray longName = "com.example.deeply.nested.subsystem";

    QTemporaryFile shortFile;
    Document shortDoc;
    QVERIFY2(openBytes(shortDoc, shortFile, makeLongNameLog("db", 5)),
             qPrintable(shortDoc.lastError()));
    LogModel shortModel(&shortDoc);
    LogView shortView(&shortDoc, &shortModel);
    shortView.seedColumnWidths();

    QTemporaryFile longFile;
    Document longDoc;
    QVERIFY2(openBytes(longDoc, longFile, makeLongNameLog(longName, 5)),
             qPrintable(longDoc.lastError()));
    LogModel longModel(&longDoc);
    LogView longView(&longDoc, &longModel);
    longView.seedColumnWidths(); // what MainWindow::onIndexFinished calls

    const int logger = columnOfRole(longDoc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    QVERIFY(longView.header()->sectionSize(logger)
            >= longView.fontMetrics().horizontalAdvance(QString::fromLatin1(longName)));
    // And it is the NAME doing it, not the format: the same column over a log whose
    // subsystem is "db" stays at its typical-value allowance.
    QVERIFY(shortView.header()->sectionSize(logger) < longView.header()->sectionSize(logger));
}

// The trap in the whole feature: a seed arrives after the user has already dragged a
// divider, and must leave it exactly where they put it. Reset Widths is the way back.
void TestLogView::aWidthTheUserDraggedSurvivesEverySeed()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeLongNameLog("com.example.deeply.nested.subsystem", 5)),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    const int seeded = view.header()->sectionSize(logger);

    view.header()->resizeSection(logger, 37); // the user drags it narrow
    view.seedColumnWidths();
    QCOMPARE(view.header()->sectionSize(logger), 37);
    view.seedColumnWidths(); // and a second scan does not get a second chance either
    QCOMPARE(view.header()->sectionSize(logger), 37);

    // Reset Widths forgets every user width, which is what makes the drag undoable —
    // and re-seeds, so the column comes back at least as wide as it opened.
    view.resetColumnWidths();
    QVERIFY(view.header()->sectionSize(logger) >= seeded);
}

// Session restore runs BEFORE indexing starts (MainWindow::restoreSession), so the seed
// that fires at the end of the scan is the one thing that could quietly widen a column
// the user had narrowed in the last session.
void TestLogView::aRestoredColumnLayoutIsNeverReseeded()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeLongNameLog("com.example.deeply.nested.subsystem", 5)),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);

    LogView saved(&doc, &model);
    saved.header()->resizeSection(logger, 45);
    const QByteArray state = saved.saveColumnState();

    LogView restored(&doc, &model);
    QVERIFY(restored.restoreColumnState(state));
    QCOMPARE(restored.header()->sectionSize(logger), 45);
    restored.seedColumnWidths();
    QCOMPARE(restored.header()->sectionSize(logger), 45);
}

// The seed is measured from the font and the data, and the SUM of what it measures can
// be wider than the view: at the shipped size a 40-character subsystem and a 40-character
// thread name put the message column's origin at or past the right edge, and they do it
// at the moment the scan finishes and MainWindow::onIndexFinished re-seeds those two
// columns from the complete intern tables. Nothing renders wrongly — the message is
// simply not on screen any more, on a log that was readable a moment earlier (bugs.md 19).
//
// The width here is derived from the seed rather than written down, so the case means the
// same thing at every font: exactly the widths the unbounded seed asks for, which is the
// one width at which the old behaviour leaves precisely zero pixels of message.
void TestLogView::theSeedKeepsTheMessageColumnOnScreenWhereTheNamesAreLong()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeWideNameLog(5)), qPrintable(doc.lastError()));

    LogModel model(&doc);
    int message = -1;
    const int unbounded = unboundedSeedPrefix(doc, model, &message);
    QVERIFY(message >= 0);

    LogView view(&doc, &model);
    layOutAt(view, unbounded - 1); // a viewport one pixel short of what the seed asks for
    QVERIFY2(view.viewport()->width() < unbounded,
             "the viewport is not narrower than the widths the seed asks for; nothing "
             "is being tested");
    view.seedColumnWidths(); // the seed MainWindow runs when the scan finishes

    const int visible = visibleMessageWidth(view, message);
    QVERIFY2(visible >= view.fontMetrics().horizontalAdvance(QString(20, QLatin1Char('0'))),
             qPrintable(QStringLiteral("the message column has %1 px on screen of a %2 px "
                                       "viewport: the columns before it take %3 px")
                            .arg(visible)
                            .arg(view.viewport()->width())
                            .arg(view.header()->sectionViewportPosition(message))));

    // And the columns that gave the room back still say what they are.
    for (int c = 0; c < model.columnCount(); ++c) {
        if (c == message || view.header()->isSectionHidden(c))
            continue;
        QVERIFY2(view.header()->sectionSize(c) >= captionWidth(view, model, c),
                 qPrintable(QStringLiteral("column %1 was squeezed below its own heading")
                                .arg(model.headerData(c, Qt::Horizontal).toString())));
    }
}

// The other half of the same rule: the bound is about a view with no room, and must not
// bite where there is some. Given the width the seed asks for plus the message column's
// own share, every column opens exactly as it did before the bound existed.
void TestLogView::aViewWithRoomToSpareIsSeededFromTheWidestNameAsBefore()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    const QByteArray longName = "com.example.deeply.nested.subsystem.of.some.service";

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeWideNameLog(5)), qPrintable(doc.lastError()));

    LogModel model(&doc);
    int message = -1;
    const int unbounded = unboundedSeedPrefix(doc, model, &message);
    QVERIFY(message >= 0);

    LogView view(&doc, &model);
    // Room for every seeded column and a wide message column besides.
    layOutAt(view, unbounded + 800);
    view.seedColumnWidths();

    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    // Clamped at kSeedNameMaxChars = 40 characters of the name, which is what the seed
    // has always offered a name this long.
    QVERIFY2(view.header()->sectionSize(logger)
                 >= view.fontMetrics().horizontalAdvance(
                     QString::fromLatin1(longName.left(40))),
             "a view with room to spare did not take the widest interned name");
    int prefix = 0;
    for (int c = 0; c < model.columnCount(); ++c)
        if (c != message)
            prefix += view.header()->sectionSize(c);
    QCOMPARE(prefix, unbounded);
}

// The bound may no more overwrite a chosen width than the seed it lives in may. A column
// the user dragged WIDE is the case: it is exactly what a bound looking only at the sum
// would want to take back, and it is the one width that is not the seed's to give.
void TestLogView::theViewportBoundLeavesAWidthTheUserSetAlone()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeWideNameLog(5)), qPrintable(doc.lastError()));

    LogModel model(&doc);
    int message = -1;
    const int unbounded = unboundedSeedPrefix(doc, model, &message);
    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);

    LogView view(&doc, &model);
    layOutAt(view, unbounded);
    view.header()->resizeSection(logger, 420); // the user drags it wide on purpose
    view.seedColumnWidths();
    QCOMPARE(view.header()->sectionSize(logger), 420);
}

// The escape hatch, and the reason it had to be one. A session restored from before this
// fix comes back with the collapsed widths verbatim, and restoreColumnState() marks every
// column as the user's — so no later seed touches them. "Reset Widths" forgets those
// marks and re-seeds, which used to land on exactly the same collapsed layout and now
// puts the message column back on screen.
void TestLogView::resetWidthsRescuesALayoutRestoredWithTheMessageOffScreen()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeWideNameLog(5)), qPrintable(doc.lastError()));

    LogModel model(&doc);
    int message = -1;
    const int unbounded = unboundedSeedPrefix(doc, model, &message);
    QVERIFY(message >= 0);

    // The layout the old seed saved: the unbounded widths, in a view too narrow for them.
    LogView saved(&doc, &model);
    const QByteArray collapsed = saved.saveColumnState();

    LogView view(&doc, &model);
    layOutAt(view, unbounded - 1);
    QVERIFY(view.restoreColumnState(collapsed));
    QVERIFY2(visibleMessageWidth(view, message) <= 0,
             "the restored layout was expected to leave the message column off screen");
    view.seedColumnWidths(); // a scan finishing does NOT undo it: those widths are the user's
    QVERIFY(visibleMessageWidth(view, message) <= 0);

    view.resetColumnWidths();
    QVERIFY2(visibleMessageWidth(view, message)
                 >= view.fontMetrics().horizontalAdvance(QString(20, QLatin1Char('0'))),
             "Reset Widths re-seeded the same collapsed layout");
}

// "Fit to Contents" is the other question: not what a typical value takes but what the
// widest one does. Over the metadata columns that answer comes from the intern table.
void TestLogView::fittingAColumnShowsItsWidestValueAndKeepsIt()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    const QByteArray longName = "com.example.a.name.longer.than.any.seed.allowance.at.all";

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeLongNameLog(longName, 5)), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(800, 400);
    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);

    const int full = view.fontMetrics().horizontalAdvance(QString::fromLatin1(longName));
    QVERIFY(view.header()->sectionSize(logger) < full); // the seed clamps; a fit does not
    view.fitColumnsToContents();
    QVERIFY(view.header()->sectionSize(logger) >= full);

    // A fit is the user's choice as much as a drag is, so the next seed leaves it alone.
    const int fitted = view.header()->sectionSize(logger);
    view.seedColumnWidths();
    QCOMPARE(view.header()->sectionSize(logger), fitted);

    // And the message column fits its message rather than the 200-character allowance
    // it opened with — fitting is allowed to make a column NARROWER.
    const int message = columnOfRole(doc, FieldRole::Message);
    QVERIFY(message >= 0);
    QVERIFY(view.header()->sectionSize(message)
            >= view.fontMetrics().horizontalAdvance(model.cellText(0, message)));
    QVERIFY(view.header()->sectionSize(message) < 400);
}

// A fit measures real values, and a log may hold one that is 20,000 characters wide. The
// resulting column is bounded, or "fit to contents" hands the user a header they cannot
// scroll to the end of.
void TestLogView::aFitIsBoundedHoweverWideTheValueIs()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeLongNameLog("db", 3, /*messageChars=*/20000)),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(800, 400);
    const int message = columnOfRole(doc, FieldRole::Message);
    QVERIFY(message >= 0);

    view.fitColumnToContents(message);
    QVERIFY2(view.header()->sectionSize(message) <= 2400,
             qPrintable(QStringLiteral("a fit produced %1 px")
                            .arg(view.header()->sectionSize(message))));
}

// Double-clicking a divider fits the column to its left. QHeaderView emits the signal
// and does nothing with it on its own, so before this it was a gesture with no effect.
void TestLogView::doubleClickingASectionDividerFitsThatColumn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    const QByteArray longName = "com.example.a.name.longer.than.any.seed.allowance.at.all";

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeLongNameLog(longName, 5)), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(900, 400);
    view.show();

    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    QHeaderView *header = view.header();
    const int before = header->sectionSize(logger);

    // The right-hand grip of the Subsystem section, which is the handle that resizes it.
    const int x = header->sectionViewportPosition(logger) + header->sectionSize(logger) - 1;
    QTest::mouseDClick(header->viewport(), Qt::LeftButton, Qt::KeyboardModifiers(),
                       QPoint(x, qMax(2, header->viewport()->height() / 2)));

    QVERIFY2(header->sectionSize(logger) > before, "the divider double-click did nothing");
    QVERIFY(header->sectionSize(logger)
            >= view.fontMetrics().horizontalAdvance(QString::fromLatin1(longName)));
}

// --- building a selection with the pointer (SPEC.md §5) -----------------------
//
// Multi-record selection has always existed and both copy commands act on it; until now
// the only way to build one was a click and a Shift+click. These drive real mouse events
// at the viewport rather than the handlers, because the whole of what is being added is
// the gesture — every one of them passes against handlers called directly.
//
// All of them run in WrapMode::Off over makeMixedLog's single-line records, so a view row
// is one line tall and a viewport y is arithmetic rather than a second geometry.

namespace {

// Which view rows are selected, ascending. The selection MODEL, not the copy commands:
// what a Ctrl+click has to be judged on is the set, and the copy path's own range walk
// falls back to the focused record when the set is empty.
QVector<int> selectedRows(const LogView &view)
{
    QVector<int> rows;
    for (const QModelIndex &i : view.selectionModel()->selectedRows(0))
        rows.push_back(i.row());
    std::sort(rows.begin(), rows.end());
    return rows;
}

// A move with the left button still down. QTest::mouseMove tracks the buttons a
// QTest::mousePress left down, so it is the right tool DURING a drag — but once the
// release has cleared them it moves the cursor and sends no event at all, which is
// exactly the case "a move after the release must not extend" needs to observe.
void dragMoveTo(QWidget *target, const QPoint &pos)
{
    QMouseEvent move(QEvent::MouseMove, pos, target->mapToGlobal(pos),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(target, &move);
}

} // namespace

void TestLogView::draggingThePointerSelectsEveryRecordItPassesOver()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    const int lh = view.fontMetrics().height();
    QVERIFY(view.viewport()->height() > lh * 8); // room for every row this drag covers
    const auto rowAt = [&](int row) {
        return QPoint(50, (row - view.verticalScrollBar()->value()) * lh + lh / 2);
    };

    QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(1));
    QCOMPARE(selectedRows(view), QVector<int>({1}));

    QTest::mouseMove(view.viewport(), rowAt(4));
    QCOMPARE(selectedRows(view), QVector<int>({1, 2, 3, 4}));
    QCOMPARE(view.currentRecord(), 4);

    // Back toward the anchor SHRINKS the range: a drag names its two ends, not every
    // record the pointer has ever been over.
    QTest::mouseMove(view.viewport(), rowAt(2));
    QCOMPARE(selectedRows(view), QVector<int>({1, 2}));

    QTest::mouseRelease(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(2));
    // The release ends the drag, so a move that arrives afterwards is not one.
    dragMoveTo(view.viewport(), rowAt(6));
    QCOMPARE(selectedRows(view), QVector<int>({1, 2}));
}

void TestLogView::ctrlClickingTakesOneRecordInAndOutOfTheSelection()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    const int lh = view.fontMetrics().height();
    QVERIFY(view.viewport()->height() > lh * 8);
    const auto rowAt = [&](int row) {
        return QPoint(50, (row - view.verticalScrollBar()->value()) * lh + lh / 2);
    };

    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(1));
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ShiftModifier, rowAt(3));
    QCOMPARE(selectedRows(view), QVector<int>({1, 2, 3}));

    // A record nowhere near the range joins it, and the range survives.
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, rowAt(6));
    QCOMPARE(selectedRows(view), QVector<int>({1, 2, 3, 6}));
    QCOMPARE(view.currentRecord(), 6);

    // And the same gesture takes one back out, leaving the rest where it was.
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, rowAt(2));
    QCOMPARE(selectedRows(view), QVector<int>({1, 3, 6}));

    // The anchor followed the pointer, so a Shift+click extends from the record last
    // Ctrl+clicked rather than from wherever the previous range began.
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ShiftModifier, rowAt(4));
    QCOMPARE(selectedRows(view), QVector<int>({2, 3, 4}));

    // Shift outranks Ctrl: both held is still an extend.
    QTest::mouseClick(view.viewport(), Qt::LeftButton,
                      Qt::ShiftModifier | Qt::ControlModifier, rowAt(6));
    QCOMPARE(selectedRows(view), QVector<int>({2, 3, 4, 5, 6}));
}

void TestLogView::aDragPastTheViewportEdgeScrollsAndGoesOnSelecting()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 400), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 300);
    view.show(); // a hide has to have something to undo, for the second half

    QScrollBar *sb = view.verticalScrollBar();
    sb->setValue(0);
    const int lh = view.fontMetrics().height();
    const int onScreen = view.viewport()->height() / lh;
    QVERIFY(onScreen > 4);
    const QPoint belowTheEdge(50, view.viewport()->height() + 4 * lh);

    QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(),
                      QPoint(50, lh / 2));
    QTest::mouseMove(view.viewport(), belowTheEdge);
    QTest::qWait(300); // several autoscroll ticks

    QVERIFY2(sb->value() > 0, "a drag held past the bottom edge must scroll");
    const QVector<int> rows = selectedRows(view);
    QVERIFY2(rows.size() > onScreen, "the selection must have grown past one screenful");
    QCOMPARE(rows.first(), 0);                      // still anchored where the press was
    QCOMPARE(rows.last(), rows.size() - 1);         // and contiguous throughout
    QCOMPARE(view.currentRecord(), rows.last());

    // The release stops it: a timer left running would go on scrolling a view nobody is
    // dragging any more.
    QTest::mouseRelease(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(),
                        belowTheEdge);
    const int stopped = sb->value();
    QTest::qWait(200);
    QCOMPARE(sb->value(), stopped);

    // So does a hide — a view whose tab is switched away mid-drag never sees a release.
    QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(),
                      QPoint(50, lh / 2));
    QTest::mouseMove(view.viewport(), belowTheEdge);
    QTest::qWait(150);
    QVERIFY(sb->value() > 0);
    view.hide();
    const int hidden = sb->value();
    QTest::qWait(200);
    QCOMPARE(sb->value(), hidden);
}

void TestLogView::aModelResetEndsADragInFlight()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    const int lh = view.fontMetrics().height();
    const auto rowAt = [&](int row) { return QPoint(50, row * lh + lh / 2); };

    QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(1));
    QTest::mouseMove(view.viewport(), rowAt(3));
    QCOMPARE(selectedRows(view), QVector<int>({1, 2, 3}));

    // A rotation rescan: the record space is replaced, so the anchor the drag extends
    // from is gone with it.
    model.beginFilterReset();
    model.endFilterReset();
    QCOMPARE(view.currentRecord(), -1);
    QVERIFY(selectedRows(view).isEmpty());

    dragMoveTo(view.viewport(), rowAt(6));
    QVERIFY2(selectedRows(view).isEmpty(), "a drag must not survive the reset that dropped its anchor");
    QCOMPARE(view.currentRecord(), -1);
}

// A right press must leave the selection alone, because the context menu that follows it
// decides for itself: it moves the selection onto the record under the cursor ONLY when
// that record is not already in it, which is what makes "these five records" survive
// long enough to be acted on. The press used to collapse it first, which nothing could
// observe while a multi-record selection took a Shift+click to build.
void TestLogView::aRightPressLeavesAMultiRecordSelectionAlone()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    const int lh = view.fontMetrics().height();
    const auto rowAt = [&](int row) { return QPoint(50, row * lh + lh / 2); };

    QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(1));
    QTest::mouseMove(view.viewport(), rowAt(3));
    QTest::mouseRelease(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(3));
    QCOMPARE(selectedRows(view), QVector<int>({1, 2, 3}));

    QSignalSpy spy(&view, &LogView::recordMenuRequested);
    QTest::mousePress(view.viewport(), Qt::RightButton, Qt::KeyboardModifiers(), rowAt(2));
    QContextMenuEvent menu(QContextMenuEvent::Mouse, rowAt(2),
                           view.viewport()->mapToGlobal(rowAt(2)));
    QApplication::sendEvent(view.viewport(), &menu);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.takeFirst().at(0).toInt(), 2);
    QCOMPARE(selectedRows(view), QVector<int>({1, 2, 3}));

    // Outside it, the menu still moves the selection onto what was clicked.
    QTest::mousePress(view.viewport(), Qt::RightButton, Qt::KeyboardModifiers(), rowAt(8));
    QContextMenuEvent elsewhere(QContextMenuEvent::Mouse, rowAt(8),
                                view.viewport()->mapToGlobal(rowAt(8)));
    QApplication::sendEvent(view.viewport(), &elsewhere);
    QCOMPARE(selectedRows(view), QVector<int>({8}));
}

// --- the double-click gesture (SPEC.md §5) -------------------------------------------
//
// The view decides nothing about what a double-click MEANS — that is the window's, and
// tst_recordmenu drives it end to end. What is the view's is the report: which record,
// which column, and the two cases where there is nothing to report.

void TestLogView::aDoubleClickReportsTheRecordAndColumnUnderThePointer()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(900, 400);

    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    QHeaderView *header = view.header();
    const int x = header->sectionViewportPosition(logger) + header->sectionSize(logger) / 2;
    const int lh = view.fontMetrics().height();
    const QPoint pos(x, 3 * lh + lh / 2);

    QSignalSpy spy(&view, &LogView::recordDoubleClicked);
    QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), pos);
    QCOMPARE(spy.count(), 1);
    QList<QVariant> args = spy.takeFirst();
    QCOMPARE(args.at(0).toInt(), 3);
    QCOMPARE(args.at(1).toInt(), logger);
    // The record double-clicked is the one focused afterwards, whatever the press that
    // began the pair did with the selection.
    QCOMPARE(view.currentRecord(), 3);

    // A modifier already means something on the press that begins the pair, so a
    // double-click carrying one is not this gesture.
    QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, pos);
    QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::ShiftModifier, pos);
    QCOMPARE(spy.count(), 0);

    // Nor is a right-button one, which is the context menu's gesture.
    QTest::mouseDClick(view.viewport(), Qt::RightButton, Qt::KeyboardModifiers(), pos);
    QCOMPARE(spy.count(), 0);
}

void TestLogView::aDoubleClickBelowTheLastRecordReportsNothing()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 3), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(900, 400);

    const int lh = view.fontMetrics().height();
    QVERIFY(view.viewport()->height() > 10 * lh); // there really is empty space below

    QSignalSpy spy(&view, &LogView::recordDoubleClicked);
    QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(),
                       QPoint(50, view.viewport()->height() - lh / 2));
    QCOMPARE(spy.count(), 0);
}

// A real double-click is a press, a release, and then this event — so the drag the press
// armed is over by the time it arrives. It has to stay over: the gesture applies a
// filter, which replaces the record space, and a drag still live across that would
// extend from an anchor naming a record that has moved.
void TestLogView::aDoubleClickLeavesNoDragArmedBehindIt()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(900, 400);

    const int lh = view.fontMetrics().height();
    const auto rowAt = [&](int row) { return QPoint(50, row * lh + lh / 2); };

    // The real sequence: the press and release of the first click, then the second
    // press arriving as a double-click.
    QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(2));
    QTest::mouseRelease(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(2));
    QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(2));
    QCOMPARE(selectedRows(view), QVector<int>({2}));

    // A move with the button still down (which is where QTest::mouseDClick leaves it)
    // must not extend anything.
    dragMoveTo(view.viewport(), rowAt(7));
    QCOMPARE(selectedRows(view), QVector<int>({2}));
    QTest::mouseRelease(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(2));
}

// --- the two filter chords (SPEC.md §5) ---------------------------------------------
//
// The view answers only WHERE, exactly as it does for the menu and the double-click.
// What these pin is the seam and the modifier gating: which chord is which, that the two
// chords are matched by EXACT equality so Shift keeps outranking them, and that the press
// is taken — nothing selected, nothing focused, no drag armed.

void TestLogView::theFilterChordsReportTheRecordAndColumnUnderThePointer()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 20), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(900, 400);

    const int logger = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(logger >= 0);
    QHeaderView *header = view.header();
    const int x = header->sectionViewportPosition(logger) + header->sectionSize(logger) / 2;
    const int lh = view.fontMetrics().height();
    const QPoint pos(x, 3 * lh + lh / 2);

    QSignalSpy only(&view, &LogView::recordShowOnlyRequested);
    QSignalSpy hide(&view, &LogView::recordHideRequested);

    QTest::mouseClick(view.viewport(), Qt::LeftButton,
                      Qt::ControlModifier | Qt::AltModifier, pos);
    QCOMPARE(only.count(), 1);
    QCOMPARE(hide.count(), 0);
    QList<QVariant> args = only.takeFirst();
    QCOMPARE(args.at(0).toInt(), 3);
    QCOMPARE(args.at(1).toInt(), logger);

    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::AltModifier, pos);
    QCOMPARE(hide.count(), 1);
    QCOMPARE(only.count(), 0);
    args = hide.takeFirst();
    QCOMPARE(args.at(0).toInt(), 3);
    QCOMPARE(args.at(1).toInt(), logger);

    // A second chord-click in quick succession arrives as a double-click, and is taken
    // there too, so the chord answers every time rather than every other time.
    QTest::mouseDClick(view.viewport(), Qt::LeftButton,
                       Qt::ControlModifier | Qt::AltModifier, pos);
    QCOMPARE(only.count(), 1);
    only.clear();

    // Exact equality: adding Shift is not this chord, it is Shift's own "extend to
    // here". Ctrl alone and Alt+right are not it either.
    QTest::mouseClick(view.viewport(), Qt::LeftButton,
                      Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier, pos);
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, pos);
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), pos);
    QTest::mouseClick(view.viewport(), Qt::RightButton, Qt::AltModifier, pos);
    QCOMPARE(only.count(), 0);
    QCOMPARE(hide.count(), 0);
}

void TestLogView::aFilterChordBelowTheLastRecordReportsNothing()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 3), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(900, 400);

    const int lh = view.fontMetrics().height();
    QVERIFY(view.viewport()->height() > 10 * lh); // there really is empty space below
    const QPoint below(50, view.viewport()->height() - lh / 2);

    QSignalSpy only(&view, &LogView::recordShowOnlyRequested);
    QSignalSpy hide(&view, &LogView::recordHideRequested);
    QTest::mouseClick(view.viewport(), Qt::LeftButton,
                      Qt::ControlModifier | Qt::AltModifier, below);
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::AltModifier, below);
    QCOMPARE(only.count(), 0);
    QCOMPARE(hide.count(), 0);
}

// The press is spent entirely on the filter: it selects nothing, moves nothing, and
// leaves no drag behind it. Read against a two-record selection built beforehand, which
// a fall-through would collapse onto the record the chord landed on.
void TestLogView::aFilterChordMovesNothingAndArmsNoDrag()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(900, 400);

    const int lh = view.fontMetrics().height();
    const auto rowAt = [&](int row) { return QPoint(50, row * lh + lh / 2); };

    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(2));
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ShiftModifier, rowAt(3));
    QCOMPARE(selectedRows(view), QVector<int>({2, 3}));
    const int current = view.currentRecord();
    const int scroll = view.verticalScrollBar()->value();

    for (Qt::KeyboardModifiers mods :
         {Qt::KeyboardModifiers(Qt::ControlModifier | Qt::AltModifier),
          Qt::KeyboardModifiers(Qt::AltModifier)}) {
        QTest::mousePress(view.viewport(), Qt::LeftButton, mods, rowAt(9));
        QCOMPARE(selectedRows(view), QVector<int>({2, 3}));
        QCOMPARE(view.currentRecord(), current);
        QCOMPARE(view.verticalScrollBar()->value(), scroll);

        // No drag armed: a move with the button still down extends nothing.
        dragMoveTo(view.viewport(), rowAt(14));
        QCOMPARE(selectedRows(view), QVector<int>({2, 3}));
        QTest::mouseRelease(view.viewport(), Qt::LeftButton, mods, rowAt(14));
        QCOMPARE(selectedRows(view), QVector<int>({2, 3}));
    }
}

// --- Select All (SPEC.md §5) --------------------------------------------------------
//
// Two claims, and the second is the one that makes the command worth having: "all" is
// what is IN VIEW (invariant #6), so it narrows with the filters instead of reaching
// past them into the file. The first is that it costs one selection range whatever the
// count, and that it does not move the reader.
void TestLogView::selectAllTakesEveryRecordAndLeavesTheReaderWhereTheyAre()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    // Somewhere in the middle, with a focused record, so "did not move" can fail.
    view.setCurrentRecord(45);
    const int scrollBefore = view.verticalScrollBar()->value();
    QVERIFY(scrollBefore > 0);

    // Through the key, since Ctrl+A is the whole of how anyone will reach it.
    QTest::keyClick(&view, Qt::Key_A, Qt::ControlModifier);

    const QVector<int> rows = selectedRows(view);
    QCOMPARE(rows.size(), 60);
    QCOMPARE(rows.first(), 0);
    QCOMPARE(rows.last(), 59);
    // ONE range covering the lot — a four-million-record log must not build four
    // million anything here.
    QCOMPARE(view.selectionModel()->selection().size(), 1);
    // Selecting everything says nothing about where the reader wants to be, so neither
    // the scroll position nor the focused record moves.
    QCOMPARE(view.verticalScrollBar()->value(), scrollBefore);
    QCOMPARE(view.currentRecord(), 45);
}

void TestLogView::selectAllStopsAtWhatTheFilterLeftVisible()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    // Priority >= WARN keeps every 4th record: 15 of the 60.
    refilter(view, model, doc, everyFourth());
    QCOMPARE(view.recordCount(), 15);

    view.selectAllRecords();
    const QVector<int> rows = selectedRows(view);
    QCOMPARE(rows.size(), 15);
    QCOMPARE(rows.last(), 14);
    // View rows, and every one of them is a record the filter kept — which is what the
    // copy commands then act on.
    for (int r : rows)
        QCOMPARE(doc.filtered().sourceRow(r) % 4, 0);

    // A filter that matches nothing leaves nothing to select, and the command is inert
    // rather than wrong.
    refilter(view, model, doc, messageContaining(QStringLiteral("no record says this")));
    QCOMPARE(view.recordCount(), 0);
    view.selectAllRecords();
    QVERIFY(selectedRows(view).isEmpty());

    // Widening it again puts the whole file back within reach.
    refilter(view, model, doc, FilterSet());
    view.selectAllRecords();
    QCOMPARE(selectedRows(view).size(), 60);
}

// --- the matched substring is marked (SPEC.md §5, ARCHITECTURE.md §7.1.4) -----
//
// Find selects a RECORD; on a long message that still leaves the reader hunting for the
// words that matched. The mark is the matched run painted in the record's own two
// colours SWAPPED, so it is read off the rendered viewport and nowhere else — every
// widget involved holds the same value marked or not, and only the pixels differ.
//
// Every case here needs a resolved font: the whole question is where a character landed,
// and with no font at all (Windows offscreen, which ships none) nothing measures.

namespace {

// Render a view's viewport, the way the banding case does.
QImage renderViewport(LogView &view)
{
    QImage img(view.viewport()->size(), QImage::Format_ARGB32);
    img.fill(Qt::transparent);
    view.viewport()->render(&img, QPoint(), QRegion(), QWidget::DrawWindowBackground);
    return img;
}

} // namespace

// How many columns of `band` are painted in `c` over at least `minShare` of the band's
// height. A mark FILLS its run with the colour the text is otherwise drawn IN, so what
// tells the two apart is coverage down the line box rather than the colour itself: a
// glyph inks part of the height, a mark inks all of it but for the glyphs it inverts.
//
// "A glyph inks part of the height" is a premise about the FONT, and Qt's last-resort
// box engine breaks it: every glyph there is a filled rectangle the full height of the
// line, so an ordinary unmarked run reads as a mark and this function cannot tell the
// two apart at all. Every case below that calls it therefore guards on
// aRealFontResolves() -- including the ones whose assertions are all positive and so
// survive the over-counting, since a case that passes because everything looks marked
// is not evidence that anything was.
int TestLogView::markedColumns(const QImage &img, const QRect &band, const QColor &c,
                               double minShare)
{
    int columns = 0;
    const int height = band.height();
    if (height <= 0)
        return 0;
    for (int x = qMax(0, band.left()); x <= band.right() && x < img.width(); ++x) {
        int inked = 0;
        for (int y = qMax(0, band.top()); y <= band.bottom() && y < img.height(); ++y)
            if (isColour(img.pixel(x, y), c))
                ++inked;
        if (double(inked) >= minShare * height)
            ++columns;
    }
    return columns;
}

void TestLogView::whatFindMatchedIsMarkedInsideTheRecordsOnScreen()
{
    if (!aRealFontResolves())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    QTemporaryFile file;
    QVERIFY(writeLog(file,
                     "2026-07-21 10:00:00,000 [main] INFO  net.socket - opened the socket\n"
                     "2026-07-21 10:00:01,000 [main] INFO  net.socket - found a needle here\n"
                     "2026-07-21 10:00:02,000 [main] INFO  net.socket - closed the socket\n"
                     "2026-07-21 10:00:03,000 [main] INFO  net.socket - another needle now\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 4);

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(900, 400);

    const QColor text = view.palette().text().color();
    const int lh = view.fontMetrics().height();
    const int cw = qMax(1, view.fontMetrics().averageCharWidth());
    const int msgCol = columnOfRole(doc, FieldRole::Message);
    QVERIFY(msgCol >= 0);
    const int msgX = view.header()->sectionViewportPosition(msgCol);
    // One physical line per record and wrap off, so view row r owns exactly one line box.
    auto rowBand = [&](int r) {
        return QRect(msgX, r * lh, view.viewport()->width() - msgX - 1, lh);
    };

    // Nothing is being searched for, so nothing is marked: every column of every row is
    // glyphs on the row's fill, and no column is inked top to bottom.
    QImage img = renderViewport(view);

    TextMatcher matcher;
    matcher.set(QStringLiteral("needle"), /*regex=*/false, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);

    img = renderViewport(view);
    // The two records carrying the word wear a filled run; the two that do not are
    // untouched — the mark is per match, not per row.
    QVERIFY2(markedColumns(img, rowBand(1), text) >= 2 * cw, "the match was not marked");
    QVERIFY2(markedColumns(img, rowBand(3), text) >= 2 * cw,
             "only the first matching record was marked");
    QVERIFY2(markedColumns(img, rowBand(0), text) < cw, "a record with no match was marked");
    QVERIFY2(markedColumns(img, rowBand(2), text) < cw, "a record with no match was marked");

    // A scroll repaints, and the marks are re-derived from the query rather than stored,
    // so they come back on whatever is now on screen.
    view.verticalScrollBar()->setValue(2);
    img = renderViewport(view);
    QVERIFY2(markedColumns(img, rowBand(1), text) >= 2 * cw,
             "the mark did not survive a scroll"); // record 3, now the second row shown
    QVERIFY(markedColumns(img, rowBand(0), text) < cw);
    view.verticalScrollBar()->setValue(0);

    // A query nobody typed marks nothing, and the previous one leaves nothing behind.
    view.clearFindMatcher();
    img = renderViewport(view);
    for (int r = 0; r < 4; ++r)
        QVERIFY2(markedColumns(img, rowBand(r), text) < cw, "a cleared query left its marks");

    // The case option is the SEARCH's, read off the one matcher: a case-sensitive
    // query for the capitalised form marks nothing here.
    matcher.set(QStringLiteral("NEEDLE"), /*regex=*/false, Qt::CaseSensitive);
    view.setFindMatcher(matcher);
    img = renderViewport(view);
    for (int r = 0; r < 4; ++r)
        QVERIFY2(markedColumns(img, rowBand(r), text) < cw, "the case option was not the search's");

    // And the regex option likewise — the same query, matched the other way.
    matcher.set(QStringLiteral("n[e]+dle"), /*regex=*/true, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);
    img = renderViewport(view);
    QVERIFY(markedColumns(img, rowBand(1), text) >= 2 * cw);

    // The record that WRAPS under SelectedRecordOnly is drawn by the other half of the
    // paint path, and it marks too — in the selection's own pair swapped, since those
    // are the two colours that record is wearing.
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.setCurrentRecord(1);
    img = renderViewport(view);
    const QColor selected = view.palette().highlightedText().color();
    QVERIFY2(markedColumns(img, rowBand(1), selected) >= 2 * cw,
             "the selected, wrapping record did not show the mark");
}

// The swapped colours say where a match is, but on a log wearing a rule colour on every
// other row they are one more colour among many (SPEC.md §5). So every mark also wears a
// glow drawn OUTSIDE the run — never over it, the run's contrast being the swap's — and
// the glow breathes slowly while a mark is on screen in a window somebody is looking at,
// and stops, rather than ticking for ever, once nothing is marked.
void TestLogView::aMarkGlowsAndTheGlowPulsesOnlyWhileAMarkIsOnScreen()
{
    if (!aRealFontResolves())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    QTemporaryFile file;
    QVERIFY(writeLog(file,
                     "2026-07-21 10:00:00,000 [main] INFO  net.socket - opened the socket\n"
                     "2026-07-21 10:00:01,000 [main] INFO  net.socket - found a needle here\n"
                     "2026-07-21 10:00:02,000 [main] INFO  net.socket - closed the socket\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(900, 300);
    view.show();
    view.activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(&view));

    TextMatcher matcher;
    matcher.set(QStringLiteral("needle"), /*regex=*/false, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);

    // With and without the glow, the same instant: the glow is held at full strength
    // while the pulse is stopped, so the two renders differ by the halo alone.
    view.setFindGlowEnabled(false);
    const QImage plain = renderViewport(view);
    QVERIFY2(!view.findGlowAnimating(), "a glow that is switched off still pulses");
    view.setFindGlowEnabled(true);
    const QImage glowing = renderViewport(view);
    const QRegion area = view.findGlowArea();
    QVERIFY2(!area.isEmpty(), "the match left no glow area");

    int insideHalo = 0;
    int elsewhere = 0;
    for (int y = 0; y < plain.height(); ++y)
        for (int x = 0; x < plain.width(); ++x) {
            if (plain.pixel(x, y) == glowing.pixel(x, y))
                continue;
            if (area.contains(QPoint(x, y)))
                ++insideHalo;
            else
                ++elsewhere;
        }
    QVERIFY2(insideHalo > 20, "the mark wears no glow");
    QCOMPARE(elsewhere, 0);

    // It breathes: a window in front, a mark on screen, and the level moves over a pulse.
    QTRY_VERIFY(view.findGlowAnimating());
    qreal lo = 1.0;
    qreal hi = 0.0;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 2200) {
        lo = qMin(lo, view.findGlowLevel());
        hi = qMax(hi, view.findGlowLevel());
        QTest::qWait(40);
    }
    QVERIFY2(hi - lo > 0.4, "the glow does not pulse");

    // And it stops once nothing is marked, rather than repainting an empty viewport.
    view.clearFindMatcher();
    QTRY_VERIFY(!view.findGlowAnimating());
    QVERIFY(view.findGlowArea().isEmpty());

    // A query that matches nothing on screen has nothing to glow round.
    matcher.set(QStringLiteral("absent"), /*regex=*/false, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);
    renderViewport(view);
    QTest::qWait(150);
    QVERIFY(!view.findGlowAnimating());
}

void TestLogView::aRuleColouredRecordShowsItsColourAndTheMarkTogether()
{
    if (!aRealFontResolves())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    QTemporaryFile file;
    QVERIFY(writeLog(file,
                     "2026-07-21 10:00:00,000 [main] INFO  net.socket - quiet line\n"
                     "2026-07-21 10:00:01,000 [main] INFO  net.socket - special needle line\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(900, 300);

    HighlightRule rule;
    rule.match.text.enabled = true;
    rule.match.text.matcher.set(QStringLiteral("special"), /*regex=*/false, Qt::CaseInsensitive);
    rule.background = 0;
    rule.foreground = HighlightPalette::readableTextSlot(0);
    doc.highlighters().rules.append(rule);
    doc.refreshHighlighting();

    const QColor ruleBg = HighlightPalette::color(rule.background, model.darkTheme());
    const QColor ruleFg = HighlightPalette::color(rule.foreground, model.darkTheme());
    QVERIFY(ruleBg.isValid() && ruleFg.isValid());

    TextMatcher matcher;
    matcher.set(QStringLiteral("needle"), /*regex=*/false, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);

    // Rendered twice: a resize on an unshown widget reaches the viewport when it paints,
    // so the first image is the pre-layout 640 px one and the rightmost pixel of it can
    // land inside the message text rather than past it — which it does under a style
    // with a wide header margin, since that pushes the message column's origin right.
    renderViewport(view);
    const QImage img = renderViewport(view);
    const int lh = view.fontMetrics().height();
    const int cw = qMax(1, view.fontMetrics().averageCharWidth());
    const int msgCol = columnOfRole(doc, FieldRole::Message);
    const QRect band(view.header()->sectionViewportPosition(msgCol), lh,
                     view.viewport()->width() - view.header()->sectionViewportPosition(msgCol) - 1,
                     lh);

    // The rule still colours the whole record — the rightmost column is past every
    // field's text, so what is there is the row fill and nothing else.
    QVERIFY2(isColour(img.pixel(img.width() - 1, lh + lh / 2), ruleBg),
             "the rule's colour was lost under the mark");
    // And the mark inside it is the rule's own PAIR swapped, so it is as readable as the
    // rule made the record and can never be a colour of its own choosing.
    QVERIFY2(markedColumns(img, band, ruleFg) >= 2 * cw,
             "a rule-coloured record did not show the mark");
}

void TestLogView::aMatchStraddlingAWrappedLineIsMarkedOnBothOfThem()
{
    if (!aRealFontResolves())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    // Two passes, because the crafted message has to be positioned against a column
    // layout that only exists once a view does: the first view is opened only to be
    // asked where the message column starts and how wide a character is.
    QTemporaryFile probeFile;
    QVERIFY(writeLog(probeFile,
                     "2026-07-21 10:00:00,000 [main] INFO  net.socket - filler\n"));
    Document probeDoc;
    const QString pattern =
        QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n");
    QVERIFY(probeDoc.open(probeFile.fileName(), pattern, Encoding::Utf8, QTimeZone::utc()));
    LogModel probeModel(&probeDoc);
    LogView probe(&probeDoc, &probeModel);
    probe.resize(900, 400);
    renderViewport(probe); // a resize on an unshown widget reaches the viewport when it paints
    const int msgCol = columnOfRole(probeDoc, FieldRole::Message);
    QVERIFY(msgCol >= 0);
    const int msgX = probe.header()->sectionViewportPosition(msgCol);
    // The advance of the character the filler is made of, not averageCharWidth: the
    // question here is where the PAINTED line breaks, and that is decided by the
    // advance of the glyphs actually on it.
    const int cw = qMax(1, probe.fontMetrics().horizontalAdvance(QStringLiteral("x")));
    const int cols = qMax(1, (probe.viewport()->width() - msgX) / cw);
    QVERIFY(cols > 30);

    // One record whose message carries the token exactly once, straddling the wrap: it
    // starts seven characters before the break and runs fifteen, so a break anywhere
    // within seven characters of where the model puts it still falls inside the token.
    const QByteArray token = "ZEBRACROSSINGXX"; // 15 characters, once in the file
    QByteArray message = QByteArray("x").repeated(cols - 7) + token
                       + QByteArray("x").repeated(30);
    QTemporaryFile file;
    QVERIFY(writeLog(file, "2026-07-21 10:00:00,000 [main] INFO  net.socket - " + message + "\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(), pattern, Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 1);

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(900, 400);
    renderViewport(view); // as for the probe: the resize reaches the viewport when it paints
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    view.measureBlockOfRecord(0);
    // The same column layout and the same width the token was positioned against.
    QCOMPARE(view.header()->sectionViewportPosition(msgCol), msgX);
    QCOMPARE(view.viewport()->width(), probe.viewport()->width());

    TextMatcher matcher;
    matcher.set(QString::fromLatin1(token), /*regex=*/false, Qt::CaseSensitive);
    view.setFindMatcher(matcher);

    const QImage img = renderViewport(view);
    const QColor text = view.palette().text().color();
    const int lh = view.fontMetrics().height();
    const QRect area(msgX, 0, view.viewport()->width() - msgX - 1, lh);

    // The one occurrence is marked on TWO display lines: the end of the first and the
    // start of the second. A mark drawn from a single rectangle would show on one.
    int linesMarked = 0;
    for (int line = 0; line * lh + lh <= view.viewport()->height(); ++line) {
        if (markedColumns(img, area.translated(0, line * lh), text) >= cw)
            ++linesMarked;
    }
    QCOMPARE(linesMarked, 2);
}

// --- Zoom (SPEC.md §5, ARCHITECTURE.md §7.1.5) -------------------------------
//
// The log text size is ONE application-wide point size (Fonts.h), pushed into every
// view as an ordinary QWidget font. What these pin is the half that is the view's: that
// everything derived from the line height and the character advance is invalidated when
// the font moves, and that the reader is left where they were reading.
//
// Each case puts the size back, because it is a process-wide setting and the cases below
// it in this binary measure fonts.

namespace {
// Set the log text size and push it into `view`, exactly as MainWindow does — via the
// widget's font, which is the only channel LogView notices (QEvent::FontChange).
void zoomTo(LogView &view, int points)
{
    setLogFontPointSize(points);
    view.setFont(logTextFont());
}

struct FontSizeGuard
{
    ~FontSizeGuard() { resetLogFontPointSize(); }
};
} // namespace

void TestLogView::theLogTextSizeStopsAtBothBoundsAndComesBackOnReset()
{
    FontSizeGuard guard;

    const int base = defaultLogFontPointSize();
    QVERIFY(base >= kMinLogFontPointSize && base <= kMaxLogFontPointSize);

    // Asking past either end lands ON it rather than being refused, so a held key walks
    // to the bound and stops there...
    QVERIFY(setLogFontPointSize(1000));
    QCOMPARE(logFontPointSize(), kMaxLogFontPointSize);
    // ...and the next press is a no-op, which is what tells the window not to re-font
    // every view and not to rewrite the setting.
    QVERIFY(!setLogFontPointSize(kMaxLogFontPointSize + 5));

    QVERIFY(setLogFontPointSize(-20));
    QCOMPARE(logFontPointSize(), kMinLogFontPointSize);
    QVERIFY(!setLogFontPointSize(0));

    // Reset is back to the platform's own size, in the platform's own unit: the font
    // is monospaceFont() itself again, not that size rounded to a point.
    QVERIFY(resetLogFontPointSize());
    QCOMPARE(logFontPointSize(), base);
    QCOMPARE(logTextFont(), monospaceFont());
    QVERIFY(!resetLogFontPointSize()); // already there
}

// The line height is what a zoom is FOR, and the view's page step is that height read
// back through the geometry: a viewport of a fixed pixel height holds fewer display
// lines in a bigger font. Nothing else in the exact path moves — a record's line COUNT
// is a property of the text, not of the font — which is why this is the assertion.
void TestLogView::aBiggerFontFitsFewerRecordsInTheSameViewport()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; a point size buys no pixels here");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 200), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);

    zoomTo(view, 9);
    renderViewport(view); // a resize on an unshown widget reaches the viewport when it paints
    const int viewportHeight = view.viewport()->height();
    const int smallPage = view.verticalScrollBar()->pageStep();
    QVERIFY(smallPage > 0);

    zoomTo(view, 20);
    renderViewport(view);
    const int bigPage = view.verticalScrollBar()->pageStep();
    QVERIFY2(bigPage < smallPage,
             "a bigger font drew the same number of lines in the same viewport");

    // The header band grows with the font too — it renders in the same one — so the
    // viewport itself is a little shorter at 20 pt, which only sharpens the claim.
    QVERIFY(view.viewport()->height() <= viewportHeight);

    // And back down again, to exactly what it was: every quantity here is recomputed
    // from the font rather than adjusted, the header band included.
    zoomTo(view, 9);
    renderViewport(view);
    QCOMPARE(view.viewport()->height(), viewportHeight);
    QCOMPARE(view.verticalScrollBar()->pageStep(), smallPage);
}

// THE ONE THAT CATCHES A STALE ESTIMATOR, and it got sharper when the cache stopped being
// keyed on a column count. Under AlwaysOn every measured height is the FONT's as much as
// the width's, and the key is now the wrap width in PIXELS — which a zoom need not move at
// all. This case pins the columns so that it does not: the message column is the same
// number of pixels wide at 9 pt and at 20 pt, so setWrapWidth() answers false and the
// unconditional drop in applyFontChange() is the only thing standing between the reader
// and every height measured at the old face. ensureEstimatorBound() will not notice
// either: it rebinds on the index's ADDRESS and folds in tail growth, and a font moves
// neither.
void TestLogView::aZoomDropsTheWrappedHeightsMeasuredAtTheOldFont()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; every point size has the same advance");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 40), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    // A hidden widget keeps the size it was born at until something renders it, and every
    // width below is measured against the viewport — so settle it before, or the two
    // readings straddle the pending resize and differ for that reason alone.
    (void)renderViewport(view);
    zoomTo(view, 9);
    // Pin the columns before the message, which claims them from the zoom's re-seed:
    // the message column then keeps the same PIXELS at both sizes, which is exactly the
    // case the width key cannot see. Left to the seed, a 20 pt re-seed pushes the message
    // origin past the right edge and the width comes back as the kMinWrapCols floor
    // (bugs.md 11), which would invalidate the cache for a reason that is not this one.
    view.header()->setMinimumSectionSize(4);
    for (int c = 0; c < view.header()->count() - 1; ++c)
        view.header()->resizeSection(c, 30);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);

    const EstimatedGeometry &g = view.estimatedGeometry();
    view.measureBlockOfRecord(0);
    QVERIFY(g.isBlockMeasured(0));
    const int smallWidth = g.wrapWidth();
    QVERIFY(smallWidth > 0);

    zoomTo(view, 20);
    // The width did NOT move — that is the setup, not an accident — so nothing keyed on
    // it could have noticed...
    QCOMPARE(g.wrapWidth(), smallWidth);
    // ...and every height measured at the old face is gone all the same, rather than
    // being reported as fact at a size where it is wrong.
    QVERIFY2(!g.isBlockMeasured(0), "the estimator kept heights measured at the old font");

    // Measuring again at the new size gives taller records: wider glyphs across the same
    // pixels is more visual lines.
    const qint64 wideTotal = g.totalLines();
    view.measureBlockOfRecord(0);
    QVERIFY(g.isBlockMeasured(0));
    QVERIFY(g.totalLines() >= wideTotal);
}

// A zoom is a change of size, not of place. In the exact path a record's first line does
// not move at all, so the scroll position is simply kept; under AlwaysOn the whole line
// space is re-scaled, and what is kept is the RECORD at the top of the viewport — the
// same anchor the debounced resize uses, and deliberately not the filter bracket's
// source ordinals, which exist because a refilter replaces the record space.
void TestLogView::aZoomLeavesTheReaderOnTheRecordTheyWereReading()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; no size change reaches the geometry");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 200), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    zoomTo(view, 9);

    // Detached from the tail and parked in the middle of the file: following the tail
    // outranks the anchor, so a view still following would legitimately move.
    QScrollBar *sb = view.verticalScrollBar();
    sb->setValue(sb->maximum() / 2);
    QVERIFY(!view.following());
    const int exactLine = sb->value();

    zoomTo(view, 20);
    QCOMPARE(sb->value(), exactLine); // exact path: the line space did not move
    QVERIFY(!view.following());       // and the re-anchor is not read as the reader scrolling

    // AlwaysOn: the line space DOES move, so the assertion is about the record.
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    view.measureBlockOfRecord(0);
    const EstimatedGeometry &g = view.estimatedGeometry();
    sb->setValue(sb->maximum() / 2);
    const int topRecord = g.recordAtLine(sb->value());
    QVERIFY(topRecord > 0);

    zoomTo(view, 12);
    QCOMPARE(g.recordAtLine(sb->value()), topRecord);
    QVERIFY(!view.following());
}

// The other half of the anchor, and the one that shows only when the line space actually
// SHRINKS. Under AlwaysOn a smaller font fits more characters across the message column,
// so the whole estimated line space contracts — and Qt clamps the old scroll value into
// the narrower range. That clamp lands at the bottom, which reads as the reader having
// scrolled there, so a view they had deliberately detached starts following the tail and
// the zoom throws them to the end of the log instead of leaving them where they were.
void TestLogView::aZoomThatShrinksTheLineSpaceDoesNotStartFollowingAgain()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; no size change reaches the geometry");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 200), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    zoomTo(view, 20);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    view.measureBlockOfRecord(0);

    QScrollBar *sb = view.verticalScrollBar();
    sb->setValue(sb->maximum() / 2);
    QVERIFY(!view.following());
    const int parked = sb->value();

    zoomTo(view, 12);
    // The precondition is the whole point of the case, and it is a property of the font
    // rather than of the code: with an 8 px advance at every size (a platform whose font
    // database resolves nothing but is not empty) the column count does not move and
    // there is no clamp to misread.
    if (sb->maximum() >= parked)
        QSKIP("this font's zoom did not narrow the range past the reader; nothing to clamp");
    QVERIFY2(!view.following(),
             "a zoom that narrowed the scroll range re-attached follow on a detached view");
    QVERIFY2(sb->value() < sb->maximum(), "a zoom threw the reader to the end of the log");
}

// A zoom re-seeds the columns nobody has spoken for — they hold text, and the text just
// changed size — and leaves alone any width the user set, which is a statement about
// their layout and not about the font (SPEC.md §5).
void TestLogView::aZoomWidensTheSeededColumnsAndLeavesADraggedOneAlone()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; every seed lands on the same floor");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 20), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(900, 400);
    zoomTo(view, 9);

    const int seeded = columnOfRole(doc, FieldRole::Priority);
    const int dragged = columnOfRole(doc, FieldRole::Logger);
    QVERIFY(seeded >= 0 && dragged >= 0);

    const int seededWas = view.header()->sectionSize(seeded);
    view.header()->resizeSection(dragged, 313); // the user, dragging a divider
    QCOMPARE(view.header()->sectionSize(dragged), 313);

    zoomTo(view, 20);
    QVERIFY2(view.header()->sectionSize(seeded) > seededWas,
             "a seeded column did not grow with the font");
    QCOMPARE(view.header()->sectionSize(dragged), 313);
}

// Ctrl+wheel is REPORTED, never acted on: the size is one application-wide setting, so
// a view that re-fonted itself would leave every other open view behind. A plain wheel
// is untouched and still scrolls.
void TestLogView::ctrlWheelAsksForAZoomAndAPlainWheelStillScrolls()
{
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 200), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    renderViewport(view);

    QSignalSpy zoom(&view, &LogView::zoomStepRequested);
    const QPointF pos(100, 100);
    const auto wheel = [&](Qt::KeyboardModifiers mods, int delta) {
        QWheelEvent e(pos, view.viewport()->mapToGlobal(pos.toPoint()), QPoint(),
                      QPoint(0, delta), Qt::NoButton, mods, Qt::NoScrollPhase, false);
        QApplication::sendEvent(view.viewport(), &e);
    };

    // One mouse notch up is one step up. The font itself does not move — that is the
    // window's answer to this signal, not the view's.
    const QFont before = view.font();
    wheel(Qt::ControlModifier, 120);
    QCOMPARE(zoom.size(), 1);
    QCOMPARE(zoom.takeFirst().at(0).toInt(), 1);
    QCOMPARE(view.font(), before);

    // A trackpad's stream of small deltas ADDS UP to the same gesture rather than being
    // rounded away: four quarter-notches are one step, and the fifth is not a second one.
    for (int i = 0; i < 4; ++i)
        wheel(Qt::ControlModifier, 30);
    QCOMPARE(zoom.size(), 1);
    QCOMPARE(zoom.takeFirst().at(0).toInt(), 1);

    // And with no Ctrl the wheel is the scroll it always was.
    QScrollBar *sb = view.verticalScrollBar();
    sb->setValue(200);
    wheel(Qt::NoModifier, -120);
    QCOMPARE(zoom.size(), 0);
    QVERIFY2(sb->value() != 200, "a plain wheel stopped scrolling the log");
}


// --- copying a selection is bounded (SPEC.md §5, ARCHITECTURE.md §7.1.6) ------------
//
// The copy path is the one place that spends the whole selection's text at once, and
// Select All puts it one keystroke away on a file of any size. What is asserted here is
// that the bound changed nothing about what an ordinary copy produces — the range walk
// answers what selectedRows() answered, including for a Ctrl+clicked selection of
// several ranges — and that above the threshold the copy says so, can be stopped, and
// leaves the clipboard alone when it is.

namespace {

// The offscreen platform serves an in-process clipboard, which is what these read back.
// A platform whose clipboard does not round-trip has nothing to say about this path.
bool clipboardRoundTrips()
{
    QClipboard *cb = QApplication::clipboard();
    cb->setText(QStringLiteral("loftail-clipboard-probe"));
    return cb->text() == QStringLiteral("loftail-clipboard-probe");
}

// Copy-as-columns exactly as it was built BEFORE the bound: a grid of flattened cells
// through the two public builders. The oracle for "the output did not move".
QString expectedColumns(const LogView &view, const LogModel &model, const QVector<int> &rows)
{
    QVector<QVector<QString>> grid;
    for (int r : rows) {
        QVector<QString> cells;
        for (int vi = 0; vi < model.columnCount(); ++vi) {
            const int logical = view.header()->logicalIndex(vi);
            if (logical < 0 || view.header()->isSectionHidden(logical))
                continue;
            cells << LogView::flattenCell(model.cellText(r, logical));
        }
        grid << cells;
    }
    return LogView::columnsToTsv(grid);
}

QString joinedRawLines(const QStringList &lines, const QVector<int> &rows)
{
    QStringList wanted;
    for (int r : rows)
        wanted << lines.at(r);
    return wanted.join(QLatin1Char('\n'));
}

} // namespace

void TestLogView::aSmallCopyYieldsTheSelectedRecordsAndNothingElse()
{
    if (!clipboardRoundTrips())
        QSKIP("this platform's clipboard does not round-trip in process");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 10), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    // Well under the threshold, so this is the plain synchronous loop with no dialog
    // and no event processing at all — the case every other test in the tree relies on.
    QVERIFY(view.copyProgressThreshold() > 10);

    view.setCurrentRecord(2);
    view.setCurrentRecord(4, true);
    QCOMPARE(selectedRows(view), QVector<int>({2, 3, 4}));

    view.copySelectionRaw();
    QCOMPARE(QApplication::clipboard()->text(),
             joinedRawLines(rawLines(10), {2, 3, 4}));
    QVERIFY(view.findChild<QProgressDialog *>(QStringLiteral("copyProgress")) == nullptr);

    view.copySelectionAsColumns();
    QCOMPARE(QApplication::clipboard()->text(), expectedColumns(view, model, {2, 3, 4}));

    // Nothing selected copies the FOCUSED record, which is the fallback the per-row
    // form carried and the range walk had to keep.
    view.selectionModel()->clearSelection();
    view.copySelectionRaw();
    QCOMPARE(QApplication::clipboard()->text(), rawLines(10).at(4));
}

void TestLogView::aCtrlClickedSelectionCopiesEveryRangeItNamesExactlyOnce()
{
    if (!clipboardRoundTrips())
        QSKIP("this platform's clipboard does not round-trip in process");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 12), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    const int lh = view.fontMetrics().height();
    QVERIFY(view.viewport()->height() > lh * 9);
    const auto rowAt = [&](int row) {
        return QPoint(50, (row - view.verticalScrollBar()->value()) * lh + lh / 2);
    };

    // Three ranges, two of which touch: 1-2 built by a Shift+click, 3 added on its own
    // so it abuts them, and 7 far away. A record named by two ranges must still be
    // copied once, which answering in rows gave for free and merging is what keeps.
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::KeyboardModifiers(), rowAt(1));
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ShiftModifier, rowAt(2));
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, rowAt(3));
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, rowAt(7));
    const QVector<int> rows = selectedRows(view);
    QCOMPARE(rows, QVector<int>({1, 2, 3, 7}));

    // The selection MODEL is the oracle: what the copy walks must be what it reports.
    view.copySelectionRaw();
    QCOMPARE(QApplication::clipboard()->text(), joinedRawLines(rawLines(12), rows));

    view.copySelectionAsColumns();
    QCOMPARE(QApplication::clipboard()->text(), expectedColumns(view, model, rows));

    // And a record taken back out is not copied.
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, rowAt(2));
    QCOMPARE(selectedRows(view), QVector<int>({1, 3, 7}));
    view.copySelectionRaw();
    QCOMPARE(QApplication::clipboard()->text(), joinedRawLines(rawLines(12), {1, 3, 7}));
}

void TestLogView::aCopyBigEnoughToWaitForOffersToStopAndCopiesTheSameText()
{
    if (!clipboardRoundTrips())
        QSKIP("this platform's clipboard does not round-trip in process");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 10), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);

    view.selectAllRecords();
    view.copySelectionRaw();
    const QString unbounded = QApplication::clipboard()->text();
    QCOMPARE(unbounded, joinedRawLines(rawLines(10), {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}));

    // The threshold is a record COUNT, so it can be driven at ten rather than at the
    // four million it ships for. Above it the copy announces itself and can be stopped.
    view.setCopyProgressThreshold(2);
    QApplication::clipboard()->setText(QStringLiteral("untouched"));

    bool sawDialog = false;
    bool cancelWasOffered = false;
    QTimer::singleShot(0, &view, [&]() {
        if (QProgressDialog *dlg =
                view.findChild<QProgressDialog *>(QStringLiteral("copyProgress"))) {
            sawDialog = true;
            cancelWasOffered = !dlg->wasCanceled();
        }
    });
    view.copySelectionRaw();

    QVERIFY2(sawDialog, "a copy above the threshold showed no progress dialog");
    QVERIFY(cancelWasOffered);
    // Same text, whichever side of the threshold it was copied on.
    QCOMPARE(QApplication::clipboard()->text(), unbounded);
    // And the dialog is gone with the copy, not left parented on the view.
    QVERIFY(view.findChild<QProgressDialog *>(QStringLiteral("copyProgress")) == nullptr);
}

void TestLogView::cancellingACopyLeavesTheClipboardAsItWas()
{
    if (!clipboardRoundTrips())
        QSKIP("this platform's clipboard does not round-trip in process");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openMixedLog(doc, file, 10), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 400);
    view.setCopyProgressThreshold(0); // every copy takes the bounded path

    view.selectAllRecords();

    // Pressing Cancel is what this posts, one event pass into the copy. The clipboard
    // is written once at the end, so a cancelled copy leaves it whole rather than half
    // filled — including a cancel that lands after the last record was read.
    const QString before = QStringLiteral("what was on the clipboard before");
    for (int i = 0; i < 2; ++i) {
        QApplication::clipboard()->setText(before);
        QTimer::singleShot(0, &view, [&]() {
            if (QProgressDialog *dlg =
                    view.findChild<QProgressDialog *>(QStringLiteral("copyProgress")))
                dlg->cancel();
        });
        if (i == 0)
            view.copySelectionRaw();
        else
            view.copySelectionAsColumns();
        QCOMPARE(QApplication::clipboard()->text(), before);
    }
}

// --- the view's line pitch is the number Qt lays text out at -----------------
//
// §7.1.1's whole height model is `n` display lines of lineHeight() pixels, and the
// painter is what places them: QPainter::drawText() steps a wrapped cell by
// QTextLine::height(), which is ceil(ascentF + descentF). QFontMetrics::height() rounds
// the two SEPARATELY and comes out a pixel short at over half the sizes this font is
// offered at — so a wrapped record is given fewer pixels than its own text needs and the
// bottom of it is clipped, silently: a wrapped message is deliberately not elided and
// offers no tooltip (SPEC.md §5), so there is nothing on screen to say text is missing.
//
// Neither symptom is observable except in pixels, so both cases render the viewport and
// read the ink back. Both need a resolved font — with an empty font database (Windows
// offscreen, which ships none) there is no ascent to round — and both need a point size
// at which the two metrics actually DISAGREE: the offscreen default is one of the sizes
// where they happen to agree, which is exactly why nothing caught this.

namespace {

// The height Qt gives one laid-out line of `f` — the number drawWrappedCell's unmarked
// drawText steps by, and the one its marked QTextLayout path positions on. Measured
// rather than derived, so the case states the rule instead of restating the code.
int laidOutLineHeight(const QFont &f)
{
    QTextLayout layout(QStringLiteral("Ag"), f);
    layout.beginLayout();
    QTextLine line = layout.createLine();
    if (!line.isValid()) {
        layout.endLayout();
        return 0;
    }
    line.setLineWidth(10000);
    layout.endLayout();
    return int(line.height());
}

// A point size at which QFontMetrics::height() and the pitch Qt lays out at differ, or 0
// where they agree everywhere in range. At a size where they agree the defect cannot
// show, which is exactly why nothing caught it: the offscreen default is one of those.
// Readable sizes are tried first — the cases below tell the painted lines apart by the
// gap between them, and at 6 pt a glyph inks the whole pitch and leaves none.
int aPointSizeWhereTheMetricsDisagree()
{
    const auto disagrees = [](int pt) {
        QFont f = monospaceFont();
        f.setPointSize(pt);
        const int laid = laidOutLineHeight(f);
        return laid > 0 && laid != QFontMetrics(f).height();
    };
    for (int pt = 9; pt <= 16; ++pt)
        if (disagrees(pt))
            return pt;
    for (int pt = kMinLogFontPointSize; pt < 9; ++pt)
        if (disagrees(pt))
            return pt;
    return 0;
}

// The rows of `area` that carry ink, as {firstRow, rowCount} runs — one run per painted
// text line. Everything that is not the row's own fill counts, antialiased edges
// included.
QVector<std::pair<int, int>> inkRuns(const QImage &img, const QRect &area, const QColor &fill)
{
    QVector<std::pair<int, int>> runs;
    for (int y = area.top(); y <= area.bottom(); ++y) {
        bool ink = false;
        for (int x = area.left(); x <= area.right() && !ink; ++x) {
            const QRgb px = img.pixel(x, y);
            ink = !(qAbs(qRed(px) - fill.red()) <= 1 && qAbs(qGreen(px) - fill.green()) <= 1
                    && qAbs(qBlue(px) - fill.blue()) <= 1);
        }
        if (!ink)
            continue;
        if (!runs.isEmpty() && runs.last().first + runs.last().second == y)
            ++runs.last().second;
        else
            runs.append({y, 1});
    }
    return runs;
}

// One record whose message is `chars` characters of ordinary words: long enough to wrap
// to many lines, and with nothing tall enough to close the gap between two of them.
QByteArray makeOneLongRecord(int chars)
{
    QByteArray msg;
    while (msg.size() < chars)
        msg += "connection reset by peer on socket ";
    msg.truncate(chars);
    return "2026-07-21 14:32:05,123 [main] INFO  net.socket - " + msg + "\n";
}

// Put the message column where a `chars`-character message wraps to about `targetLines`
// of them, whatever the font resolved to: the wrap width is what decides the count, and
// the count has to clear lineHeight() for the missing pixel to add up to a whole lost
// line while staying under the 100-line display cap. The message column is last, so
// everything before it shares what is left.
void aimWrapWidth(LogView &view, int chars, int targetLines)
{
    const int cols = qMax(8, chars / qMax(1, targetLines));
    const int vw = view.viewport()->width();
    const int avail = qBound(60, cols * qMax(1, view.fontMetrics().averageCharWidth()), vw - 16);
    const int lead = view.header()->count() - 1;
    view.header()->setMinimumSectionSize(4);
    for (int c = 0; c < lead; ++c)
        view.header()->resizeSection(c, qMax(4, (vw - avail) / qMax(1, lead)));
}

// The rectangle a wrapped message cell is drawn into, for a record at the top of the
// view. From the column's origin, and then as far as the column is ENTITLED to: to the
// right edge of the viewport while it is the last visible column, and to its own divider
// otherwise, which is where the paint clips it (bugs.md 18). Hidden sections are walked
// past, since switching off the column after the message leaves the message last.
QRect wrappedCellBand(LogView &view, int messageColumn, int lines)
{
    QHeaderView *h = view.header();
    const int x = qMax(0, h->sectionViewportPosition(messageColumn));
    bool last = true;
    for (int vi = h->visualIndex(messageColumn) + 1; vi < h->count(); ++vi) {
        const int logical = h->logicalIndex(vi);
        if (logical >= 0 && !h->isSectionHidden(logical))
            last = false;
    }
    const int w = last ? view.viewport()->width() - x : h->sectionSize(messageColumn);
    return QRect(x, 0, w, lines * view.lineHeight());
}

// The same, for the ordinary case these cases are written in: the message is the last
// field of the pattern and nothing has been moved.
QRect messageBand(LogView &view, int lines)
{
    return wrappedCellBand(view, view.header()->count() - 1, lines);
}

} // namespace

// Line Wrap ▸ Always On. The record is given recordHeightLines() rows of lineHeight()
// pixels, and every one of those rows has to hold a drawn line. A pitch one pixel short
// per line clips the bottom of every wrapped record, and from lineHeight() lines up —
// about thirteen at the shipped size, an ordinary payload record — the last line is not
// drawn at all.
void TestLogView::everyWrappedLineOfARecordIsDrawnInsideTheRowItWasGiven()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; nothing has an ascent to round");
    const int pt = aPointSizeWhereTheMetricsDisagree();
    if (pt == 0)
        QSKIP("QFontMetrics::height() is the layout pitch at every size here");
    FontSizeGuard guard;

    constexpr int kChars = 1200;
    QTemporaryFile file;
    QVERIFY(writeLog(file, makeOneLongRecord(kChars)));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 1);

    LogModel model(&doc);
    LogView view(&doc, &model);
    // A near-black table, so what is fill and what is ink is not a matter of taste.
    QPalette pal = view.palette();
    pal.setColor(QPalette::Base, QColor(0x14, 0x16, 0x18));
    pal.setColor(QPalette::Text, QColor(0xd0, 0xd3, 0xd6));
    view.setPalette(pal);
    view.resize(700, 400);
    zoomTo(view, pt);

    // The claim, before anything is painted: the view measures in the unit the painter
    // draws in. Everything below is that same statement read off the pixels.
    const int lh = view.lineHeight();
    QCOMPARE(lh, laidOutLineHeight(view.font()));

    aimWrapWidth(view, kChars, lh + 3);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    view.measureBlockOfRecord(0);
    const int lines = view.estimatedGeometry().recordHeightLines(0);
    QVERIFY2(lines > lh, "the record has to be tall enough for the deficit to lose a line");
    QVERIFY(lines < RecordIndex::kDisplayLineCap);

    // Tall enough that the whole record is on screen: what is counted is the lines the
    // record was GIVEN, so the viewport must not be what cuts any of them off. Only the
    // height moves, so the wrap width — and therefore `lines` — does not.
    view.resize(view.width(), view.height() + (lines + 2) * lh);
    QCOMPARE(view.estimatedGeometry().recordHeightLines(0), lines);
    QVERIFY(view.viewport()->height() >= lines * lh);

    QImage img(view.viewport()->size(), QImage::Format_ARGB32);
    img.fill(Qt::transparent);
    view.viewport()->render(&img, QPoint(), QRegion(), QWidget::DrawWindowBackground);

    const QRect band = messageBand(view, lines);
    const QVector<std::pair<int, int>> ink = inkRuns(img, band, pal.base().color());
    QVERIFY2(ink.size() > 1, "this font's glyphs leave no gap between painted lines");

    // The lines are spaced at the pitch the rows were measured in: a 16 px stride through
    // 15 px rows is the whole of the defect, and it is stated here in pixels.
    for (int i = 1; i < ink.size(); ++i)
        QCOMPARE(ink.at(i).first - ink.at(i - 1).first, lh);
    // Every drawn line has a row of its own. The count may be one under the model's
    // measured estimate — that estimate is what AlwaysOn is, §7.1.1 — but it
    // can never be over it, which is what "the text was given fewer pixels than it needs"
    // looks like from here.
    QVERIFY2(ink.size() <= lines, "the text takes more lines than the record was given");
    // ...and the last of them ends within the band's own rows rather than against the clip
    // edge, which is where clipping leaves it: a run cut off by the clip reaches the band's
    // bottom ROW, so its exclusive end is one past the bottom. The comparison is against
    // that end and not a pixel short of it, because the count is exact now (bugs.md 17) —
    // the record is given the lines its text takes and no spare one, so an unclipped last
    // line's descenders may legitimately reach the row's last pixel.
    QVERIFY2(ink.last().first + ink.last().second <= band.bottom(), "the last line is cut off");
}

// Line Wrap ▸ Selected record only — the mirror symptom, and the reason fixing one end
// alone only moves the error. measureWrappedLines() divides a boundingRect height, which
// is in Qt's pitch, by the view's: while the two differ the answer is a line too many and
// the record wears a blank strip under its own text.
void TestLogView::aSelectedRecordIsGivenExactlyTheLinesItsWrappedTextTakes()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; nothing has an ascent to round");
    const int pt = aPointSizeWhereTheMetricsDisagree();
    if (pt == 0)
        QSKIP("QFontMetrics::height() is the layout pitch at every size here");
    FontSizeGuard guard;

    constexpr int kChars = 900;
    QTemporaryFile file;
    QVERIFY(writeLog(file, makeOneLongRecord(kChars)));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    QPalette pal = view.palette();
    pal.setColor(QPalette::Highlight, QColor(0x1e, 0x28, 0x3c));
    pal.setColor(QPalette::HighlightedText, QColor(0xe8, 0xea, 0xec));
    view.setPalette(pal);
    view.resize(700, 400);
    zoomTo(view, pt);

    const int lh = view.lineHeight();
    QCOMPARE(lh, laidOutLineHeight(view.font()));

    aimWrapWidth(view, kChars, 8);
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.setCurrentRecord(0);

    // What measureWrappedLines() answered, which is what the record's rows are counted
    // in and what its band is filled to.
    const int claimed = view.selWrapLines();
    QVERIFY(claimed > 2);
    QVERIFY(claimed < RecordIndex::kDisplayLineCap);

    view.resize(view.width(), view.height() + (claimed + 2) * lh);
    QCOMPARE(view.selWrapLines(), claimed);
    QVERIFY(view.viewport()->height() >= claimed * lh);

    QImage img(view.viewport()->size(), QImage::Format_ARGB32);
    img.fill(Qt::transparent);
    view.viewport()->render(&img, QPoint(), QRegion(), QWidget::DrawWindowBackground);

    // The record is selected, so its fill is the selection's rather than the band's.
    const QRect band = messageBand(view, claimed);
    const QVector<std::pair<int, int>> ink = inkRuns(img, band, pal.highlight().color());
    QVERIFY2(ink.size() > 1, "this font's glyphs leave no gap between painted lines");

    // Exactly as many painted lines as the record was given rows for: one more than the
    // text takes is a blank strip under it, one fewer is text cut off.
    QCOMPARE(ink.size(), claimed);
    for (int i = 1; i < ink.size(); ++i)
        QCOMPARE(ink.at(i).first - ink.at(i - 1).first, lh);
}

// THE ONE WHERE THE SELECTED RECORD GREW UNDER THE MEASUREMENT (bugs.md 33). The exact
// path's twin of the estimated path's bugs.md 1, and it lasted longer because
// m_selWrapCache has no syncTail(): the three live handlers refreshed the scrollbars and
// repainted, and nothing re-measured. So while a reader had the trailing record selected
// — the record a live log keeps rewriting — selWrapLines() went on answering the count it
// was given before the growth, the paint laid the new text into those rows and dropped
// the rest, and there is no ellipsis and no tooltip to say so.
//
// Read off the PIXELS, because that is the only place it shows: the record's every
// physical line has to be drawn, and a record given nine rows for forty-nine lines of
// text draws nine of them and looks perfectly ordinary.
void TestLogView::aGrowingSelectedRecordIsGivenTheLinesItsNewTextTakes()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; nothing has an advance to wrap at");

    constexpr int kChars = 300;
    constexpr int kGrownBy = 20; // continuation lines appended to the one record

    QTemporaryFile file;
    QVERIFY(writeLog(file, makeOneLongRecord(kChars)));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 1);

    LogModel model(&doc);
    LogView view(&doc, &model);
    QPalette pal = view.palette();
    pal.setColor(QPalette::Highlight, QColor(0x1e, 0x28, 0x3c));
    pal.setColor(QPalette::HighlightedText, QColor(0xe8, 0xea, 0xec));
    view.setPalette(pal);
    LiveController live(&doc, &model);
    const auto settle = [&view] {
        QPixmap pm(view.viewport()->size());
        view.viewport()->render(&pm); // delivers the pending resize; nothing is read back
    };

    // Room for the whole GROWN record from the start, and settled with a render before
    // anything is measured: the wrap width is the message column's origin to the
    // viewport's right edge, so a resize taking effect after the measurement would move
    // the very quantity the case turns on — and a following view's scrollToEnd() then
    // has nowhere to go, which leaves the record at the top where its band is.
    const int lh = view.lineHeight();
    view.resize(700, (kGrownBy + 14) * lh);
    settle();
    aimWrapWidth(view, kChars, 5);
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.setCurrentRecord(0);
    settle();

    const int stale = view.selWrapLines();
    QVERIFY2(stale > 1, "the record has to wrap before it grows");

    // Continuation lines: they do not match recordStartRe, so they grow record 0 in
    // place (invariant #2) rather than starting records of their own.
    QByteArray grown;
    for (int i = 0; i < kGrownBy; ++i)
        grown += "    at some.frame(Source.java:1)\n";
    file.write(grown);
    file.flush();
    live.checkNow();

    QCOMPARE(doc.index().records.size(), 1);                            // no new row
    QCOMPARE(doc.index().records.at(0).lineCount, quint16(1 + kGrownBy));

    // The measurement followed the record, WITHOUT waiting for a paint: the handler is
    // where a live append lands and the scroll range is decided there.
    const int grownLines = view.selWrapLines();
    QVERIFY2(grownLines > stale, "the selected record kept the height it was measured at");
    QVERIFY(grownLines < RecordIndex::kDisplayLineCap);
    QVERIFY(view.viewport()->height() >= grownLines * lh);

    QImage img(view.viewport()->size(), QImage::Format_ARGB32);
    img.fill(Qt::transparent);
    view.viewport()->render(&img, QPoint(), QRegion(), QWidget::DrawWindowBackground);

    // The record is selected, so its fill is the selection's rather than the band's.
    const QRect band = messageBand(view, grownLines);
    const QVector<std::pair<int, int>> ink = inkRuns(img, band, pal.highlight().color());
    QVERIFY2(ink.size() > 1, "this font's glyphs leave no gap between painted lines");

    // Every one of the record's physical lines was drawn. This is what the stale
    // measurement cost: the band was `stale` rows tall and could hold no more than that
    // many, so the twenty continuation lines were laid out into rows the cell had not
    // been given and simply not drawn.
    QVERIFY2(ink.size() >= 1 + kGrownBy,
             qPrintable(QStringLiteral("only %1 of the record's %2 lines were drawn")
                            .arg(ink.size())
                            .arg(1 + kGrownBy)));
    // ...and exactly as many as it was given rows for, on the view's own pitch: one more
    // is a blank strip under the text, one fewer is text cut off.
    QCOMPARE(ink.size(), grownLines);
    for (int i = 1; i < ink.size(); ++i)
        QCOMPARE(ink.at(i).first - ink.at(i - 1).first, lh);
}

// The same growth, the other route into the view — and the reason all three handlers had
// to be fixed rather than only the dataChanged one. Under an active filter a tick does
// not report the provisional record as changed at all: LiveController POPS its view row
// and re-emits it, so the growth arrives as a rowsRemoved and a rowsInserted and
// handleTailChanged() is never called. A fix confined to that handler leaves every
// filtered live log exactly as broken, which is the ordinary case rather than a corner.
void TestLogView::aFilteredLogsSelectedRecordIsRemeasuredWhenItsRowIsPutBack()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; nothing has an advance to wrap at");

    constexpr int kChars = 300;
    constexpr int kGrownBy = 20;

    QTemporaryFile file;
    QVERIFY(writeLog(file, makeOneLongRecord(kChars)));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    QPalette pal = view.palette();
    pal.setColor(QPalette::Highlight, QColor(0x1e, 0x28, 0x3c));
    pal.setColor(QPalette::HighlightedText, QColor(0xe8, 0xea, 0xec));
    view.setPalette(pal);
    const int lh = view.lineHeight();
    view.resize(700, (kGrownBy + 14) * lh);
    LiveController live(&doc, &model);
    const auto settle = [&view] {
        QPixmap pm(view.viewport()->size());
        view.viewport()->render(&pm);
    };
    settle();

    // A filter the one record passes: what matters is that the view is MATERIALIZED, so
    // the live tick takes the filtered branch and withdraws the provisional row.
    doc.filters().priorityEnabled = true;
    doc.filters().minPriority = Priority::Info;
    model.beginFilterReset();
    doc.applyFilters();
    model.endFilterReset();
    QVERIFY(doc.filtered().active());
    QCOMPARE(model.rowCount(), 1);

    aimWrapWidth(view, kChars, 5);
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.setCurrentRecord(0);
    settle();

    const int stale = view.selWrapLines();
    QVERIFY(stale > 1);

    QByteArray grown;
    for (int i = 0; i < kGrownBy; ++i)
        grown += "    at some.frame(Source.java:1)\n";
    file.write(grown);
    file.flush();
    live.checkNow();

    QCOMPARE(model.rowCount(), 1); // the same row, popped and put back
    QCOMPARE(doc.index().records.at(0).lineCount, quint16(1 + kGrownBy));

    const int grownLines = view.selWrapLines();
    QVERIFY2(grownLines > stale,
             "the popped-and-re-added row kept the height it was measured at");

    QImage img(view.viewport()->size(), QImage::Format_ARGB32);
    img.fill(Qt::transparent);
    view.viewport()->render(&img, QPoint(), QRegion(), QWidget::DrawWindowBackground);

    // Read against the ordinary row fill and not the selection's: QItemSelectionModel
    // drops a selected row when it is REMOVED, so the pop takes the highlight with it
    // and only the CURRENT record survives — which is what selRecordForGeometry() reads
    // and therefore all this case needs.
    const QRect band = messageBand(view, grownLines);
    const QVector<std::pair<int, int>> ink = inkRuns(img, band, pal.base().color());
    QVERIFY2(ink.size() >= 1 + kGrownBy,
             qPrintable(QStringLiteral("only %1 of the record's %2 lines were drawn")
                            .arg(ink.size())
                            .arg(1 + kGrownBy)));
    QCOMPARE(ink.size(), grownLines);
}

// --- the two wrapped-cell paths break lines identically ----------------------
//
// `drawWrappedCell()` lays a cell out with a QTextLayout whether or not there is
// anything to mark, and `measureWrappedLines()` counts through the same function. It did
// not always: the unmarked path was `QPainter::drawText()` with flags, and Qt maps NO
// flag pair onto `QTextOption::WrapAtWordBoundaryOrAnywhere` — `TextWordWrap |
// TextWrapAnywhere` behaves as plain `WrapAnywhere`. So the two disagreed, and the record
// the reader was in the middle of re-broke the moment a search armed. A tab made it worse
// and on the other mode: drawText gives U+0009 the width of one character, a QTextLayout
// advances it to the default 80 px tab stop, so a TAB-indented stack trace re-flowed
// under Always On too and the lines it gained past its allotted rows were clipped away.
//
// Neither is observable anywhere but in the pixels — every widget holds the same values
// marked or not — so both cases render the viewport twice and compare where the lines
// end. Both need a resolved font: with an empty font database (Windows offscreen, which
// ships none) nothing has an advance to wrap at.

namespace {

// Where each of `lines` line boxes down `band` stops inking, or -1 for a box with nothing
// drawn in it. This is where the line BREAKING is observable: a different break puts
// different characters on the line, so the line ends somewhere else. A mark cannot move
// it — the mark fills a run of glyphs that are already there, so it can only ink columns
// the text already reaches.
QVector<int> lineEnds(const QImage &img, const QRect &band, int lineHeight, int lines,
                      const QColor &fill)
{
    const auto isFill = [&](QRgb px) {
        return qAbs(qRed(px) - fill.red()) <= 1 && qAbs(qGreen(px) - fill.green()) <= 1
            && qAbs(qBlue(px) - fill.blue()) <= 1;
    };
    QVector<int> ends;
    for (int i = 0; i < lines; ++i) {
        int end = -1;
        const int y0 = band.top() + i * lineHeight;
        for (int y = y0; y < y0 + lineHeight && y <= band.bottom(); ++y) {
            for (int x = band.right(); x > end; --x) {
                if (!isFill(img.pixel(x, y))) {
                    end = x;
                    break;
                }
            }
        }
        ends.append(end);
    }
    return ends;
}

// A stack trace: one exception line and TAB-indented frames under it, which are
// continuations of the SAME record (invariant #2) and so are paragraphs of the one
// wrapped message cell. The frames are long enough to wrap and the last one is short, so
// the record's final row is the end of its text rather than the middle of it — which is
// what makes clipped text visible rather than merely different.
QByteArray makeTabbedStackTrace()
{
    QByteArray bytes = "2026-07-21 14:32:05,123 [main] ERROR net.socket - "
                       "java.lang.NullPointerException: the Handler could not dispatch\n";
    for (int i = 0; i < 5; ++i) {
        bytes += "\tat com.example.Handler.dispatch(Handler.java:";
        bytes += QByteArray::number(40 + i);
        bytes += ") ~[app.jar:1.0.0] while serving the request from 10.0.0.7\n";
    }
    bytes += "\tCaused by: read timed out\n";
    return bytes;
}

// The palette the pixel cases below read against: fixed rather than the desktop's, so the
// fill a line box is measured against is known.
void useKnownPalette(LogView &view)
{
    QPalette pal = view.palette();
    pal.setColor(QPalette::Base, QColor(0x18, 0x1a, 0x1c));
    pal.setColor(QPalette::Text, QColor(0xe0, 0xe2, 0xe4));
    pal.setColor(QPalette::Highlight, QColor(0x1e, 0x28, 0x3c));
    pal.setColor(QPalette::HighlightedText, QColor(0xe8, 0xea, 0xec));
    view.setPalette(pal);
}

} // namespace

// Line Wrap ▸ Always On over a record carrying tabs. Arming Find must not move a single
// break: the unmarked rendering is the one the greedy-fill height model was
// measured against, and a tab worth eleven columns re-flows the record and pushes its
// tail past the rows it was given, where the clip silently eats it.
void TestLogView::aTabbedRecordBreaksWhereItAlwaysDidWhenFindIsArmed()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    QTemporaryFile file;
    QVERIFY(writeLog(file, makeTabbedStackTrace()));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 1);

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(900, 900);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    // The viewport takes its geometry on the first paint, and the wrap width is measured
    // from it — so settle it before deciding where the message column goes, and again
    // after, or every width below is one the view never had.
    renderViewport(view);
    aimWrapWidth(view, 380, 8);
    renderViewport(view);
    settleRemeasure(); // the debounced resize is what re-keys the estimator to this width

    const int lh = view.lineHeight();
    view.measureBlockOfRecord(0);
    const int lines = view.estimatedGeometry().recordHeightLines(0);
    QVERIFY2(lines > 6, "the record did not wrap; nothing here is being tested");
    QVERIFY(view.viewport()->height() >= lines * lh);

    const QRect band = messageBand(view, lines);
    const QColor fill = view.palette().base().color();

    const QImage plain = renderViewport(view);
    const QVector<int> before = lineEnds(plain, band, lh, lines, fill);
    // Every row the record was given holds a drawn line: with none of the tabs widened,
    // the text takes exactly the rows the height model counted.
    for (int i = 0; i < lines; ++i)
        QVERIFY2(before.at(i) >= 0, "a row of the unmarked record was left blank");
    QVERIFY2(before.last() < band.right() - 8, "the record's last row is not the end of it");

    TextMatcher matcher;
    matcher.set(QStringLiteral("Handler"), /*regex=*/false, Qt::CaseInsensitive);
    // The glow round a mark is ink that is not text, reaching a few pixels into the rows
    // either side; what is asked here is where the TEXT breaks.
    view.setFindGlowEnabled(false);
    view.setFindMatcher(matcher);
    const QImage marked = renderViewport(view);
    const QVector<int> after = lineEnds(marked, band, lh, lines, fill);

    QCOMPARE(after, before);
    // And the record still ends where it ended: a break that moved would have pushed the
    // tail past the rows it was given, and the clip takes what does not fit.
    QVERIFY2(after.last() < band.right() - 8,
             "the record's last row is mid-text: arming Find dropped the end of it");
}

// Line Wrap ▸ Selected record only, which wraps at WORD boundaries — what the mode is for
// is reading one record in full. The break must not depend on whether a search is armed,
// and `measureWrappedLines()` must be counting the wrapping the paint performs, or the
// record is given the wrong number of rows in the first place.
void TestLogView::theSelectedRecordBreaksWhereItAlwaysDidWhenFindIsArmed()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    QTemporaryFile file;
    QVERIFY(writeLog(file,
                     "2026-07-21 14:32:05,123 [main] INFO  net.socket - Listening for "
                     "incoming connections on port 8780 from 10.0.0.7 and waiting for the "
                     "handler to accept them one at a time\n"
                     "2026-07-21 14:32:06,000 [main] INFO  net.socket - done\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 2);

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(900, 900);
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    // The viewport takes its geometry on the first paint, and the wrap width is measured
    // from it — so settle it before deciding where the message column goes, and again
    // after, or every width below is one the view never had.
    renderViewport(view);
    aimWrapWidth(view, 150, 6);
    renderViewport(view);
    view.setCurrentRecord(0);

    const int lh = view.lineHeight();
    // What measureWrappedLines() answered — the rows the record is given and filled to.
    const int lines = view.selWrapLines();
    QVERIFY2(lines > 3, "the record did not wrap; nothing here is being tested");
    QVERIFY(view.viewport()->height() >= lines * lh);

    const QRect band = messageBand(view, lines);
    // The record is selected, so its fill is the selection's rather than the band's.
    const QColor fill = view.palette().highlight().color();

    const QImage plain = renderViewport(view);
    const QVector<int> before = lineEnds(plain, band, lh, lines, fill);
    for (int i = 0; i < lines; ++i)
        QVERIFY2(before.at(i) >= 0,
                 "the record was given a row its own text does not reach: the measurement "
                 "and the paint are wrapping differently");
    QVERIFY2(before.last() < band.right() - 8, "the record's last row is not the end of it");

    TextMatcher matcher;
    matcher.set(QStringLiteral("connections"), /*regex=*/false, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);
    const QImage marked = renderViewport(view);
    const QVector<int> after = lineEnds(marked, band, lh, lines, fill);

    QCOMPARE(after, before);
    QVERIFY2(after.last() < band.right() - 8,
             "the record's last row is mid-text: arming Find dropped the end of it");
}

// --- marking a cell costs one redraw of it, not one per match (bugs.md 12) ---
//
// `paintMark()`'s contract is that the glyphs are redrawn by the SAME call that drew
// them, merely clipped (§7.1.4) — and that call draws the WHOLE cell. Issued once per
// matched run, a wrapped cell was therefore redrawn in full once per (display line x
// intersecting run) pair: both multipliers are capped rather than small, at 64 runs
// (`kMaxCellMarks`) over 100 display lines (`RecordIndex::kDisplayLineCap`), so a
// single-letter query took one repaint of one record from 2 ms to 32 ms. The cap on the
// number of runs is what makes the multiplier reachable, not what makes it cheap.
//
// The runs are collected into a QRegion and the redraw is issued ONCE through it, so the
// cost is O(runs) rectangles and O(1) redraws. That is not observable in any value the
// widget holds, and a wall clock on a shared runner is not a thing to assert on — so the
// draws themselves are counted, through a paint device that does nothing but tally what
// the painter asks of it.

namespace {

// A paint engine that records how many text runs and how many fills it was asked for and
// draws none of them. Everything QPainter can decompose into something else is a no-op,
// so nothing recurses back into the two counters.
class DrawCounter : public QPaintEngine
{
public:
    DrawCounter() : QPaintEngine(QPaintEngine::AllFeatures) {}

    bool begin(QPaintDevice *) override { return true; }
    bool end() override { return true; }
    void updateState(const QPaintEngineState &) override {}
    void drawPixmap(const QRectF &, const QPixmap &, const QRectF &) override {}
    void drawImage(const QRectF &, const QImage &, const QRectF &,
                   Qt::ImageConversionFlags) override {}
    void drawRects(const QRect *, int n) override { fills += n; }
    void drawRects(const QRectF *, int n) override { fills += n; }
    void drawLines(const QLine *, int) override {}
    void drawLines(const QLineF *, int) override {}
    void drawPolygon(const QPoint *, int, PolygonDrawMode) override {}
    void drawPolygon(const QPointF *, int, PolygonDrawMode) override {}
    void drawPath(const QPainterPath &) override {}
    void drawTextItem(const QPointF &, const QTextItem &item) override
    {
        textRuns += 1;
        texts.append(item.text());
        if (item.font().italic())
            italicRuns += 1;
    }
    Type type() const override { return QPaintEngine::User; }

    int textRuns = 0;
    int fills = 0;
    QStringList texts; // every run's text, in the order it was drawn
    int italicRuns = 0;
};

class CountingDevice : public QPaintDevice
{
public:
    explicit CountingDevice(const QSize &size) : m_size(size) {}

    QPaintEngine *paintEngine() const override { return &m_engine; }

    int metric(PaintDeviceMetric m) const override
    {
        switch (m) {
        case PdmWidth: return m_size.width();
        case PdmHeight: return m_size.height();
        case PdmWidthMM: return m_size.width() * 254 / 960;
        case PdmHeightMM: return m_size.height() * 254 / 960;
        case PdmNumColors: return 1 << 24;
        case PdmDepth: return 32;
        case PdmDpiX:
        case PdmPhysicalDpiX: return 96;
        case PdmDpiY:
        case PdmPhysicalDpiY: return 96;
        case PdmDevicePixelRatio: return 1;
        case PdmDevicePixelRatioScaled: return int(devicePixelRatioFScale());
        // Qt adds metrics (6.8 added the two encoded device-pixel-ratio ones) and this
        // enumerates the ones it needs; a default keeps a newer Qt from turning -Wswitch
        // into a build failure over a metric no caller here asks for.
        default: break;
        }
        return 0;
    }

    mutable DrawCounter m_engine;

private:
    QSize m_size;
};

// One repaint of `view`'s viewport, counted rather than rendered.
struct DrawTally
{
    int textRuns = 0;
    int fills = 0;
};

DrawTally countOneRepaint(LogView &view)
{
    CountingDevice device(view.viewport()->size());
    view.viewport()->render(&device, QPoint(), QRegion(), QWidget::DrawWindowBackground);
    return DrawTally{ device.m_engine.textRuns, device.m_engine.fills };
}

// A view of one long record under Line Wrap ▸ Always On, wrapped to many display lines
// with a run of `matches` matching "socket" spread down them.
int prepareWrappedMarkView(LogView &view, int chars)
{
    useKnownPalette(view);
    view.resize(900, 900);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    renderViewport(view);
    aimWrapWidth(view, chars, 30);
    renderViewport(view);
    settleRemeasure(); // the debounced resize is what re-keys the estimator to this width
    view.measureBlockOfRecord(0);
    return view.estimatedGeometry().recordHeightLines(0);
}

} // namespace

// --- what a repaint MEASURES, counted (ARCHITECTURE.md §7.1.1) --------------
//
// Under AlwaysOn a record's height is worked out by decoding its message and walking it
// (WrapMetrics::recordLines), so a paint that re-measured what it already knew would put
// a decode of every visible block on every frame — scroll, tail tick, tab switch and all.
// §7.1.1 states the two halves as costs rather than behaviour: a measured block is
// measured ONCE ("the whole thing is cached, so subsequent frames measure nothing"), and
// after a tail sync `measureBlock()` starts at `measuredRecordsInBlock()` so a live log
// re-measures the record that grew "and not the other 4095".
//
// Neither is observable in any value the view holds — the geometry is right either way,
// only the bill differs — and a millisecond is not a thing to assert on a shared runner.
// So the measurements themselves are counted, on WrapMetrics' own cold path, which is
// one decoded message and one width walk each.
void TestLogView::aRepaintMeasuresNothingItHasAlreadyMeasuredAndATailMeasuresWhatGrew()
{
    constexpr int kRecords = 1000; // one block, and a hundredfold over what a tail owes
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, kRecords), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(700, 400);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);

    const WrapMetrics &metrics = view.wrapMetrics();
    auto paint = [&view]() {
        QPixmap pm(view.viewport()->size());
        view.viewport()->render(&pm); // invokes LogView::paintEvent synchronously
    };

    // The first paint measures the block it lands in — every record of it, the block
    // being the unit, and not merely the twenty rows on screen.
    metrics.resetCosts();
    paint();
    QCOMPARE(metrics.costs().records, kRecords);

    // Every frame after it measures nothing at all, however many there are.
    metrics.resetCosts();
    for (int frame = 0; frame < 5; ++frame)
        paint();
    QCOMPARE(metrics.costs().records, 0);

    // A record arrives. The old trailing record may have grown in place and the new one
    // is unmeasured, so two records are owed — and the other 999 are not re-decoded.
    LiveController live(&doc, &model);
    {
        QFile f(file.fileName());
        QVERIFY(f.open(QIODevice::Append));
        f.write(makeLog(1));
        f.close();
    }
    metrics.resetCosts();
    live.checkNow();
    paint();
    QCOMPARE(view.recordCount(), kRecords + 1);
    QVERIFY2(metrics.costs().records > 0, "the appended record was never measured at all");
    QVERIFY2(metrics.costs().records <= 2,
             qPrintable(QStringLiteral("a one-record append re-measured %1 records of a "
                                       "block of %2: the trailing block was dropped rather "
                                       "than topped up")
                            .arg(metrics.costs().records)
                            .arg(kRecords)));

    // And the frame after the tick is free again, exactly as before it.
    metrics.resetCosts();
    paint();
    QCOMPARE(metrics.costs().records, 0);
}

void TestLogView::aMarkedCellIsRedrawnOncePerCellAndNotOncePerMatch()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; nothing wraps and nothing is marked");

    constexpr int kChars = 3000;
    QTemporaryFile file;
    QVERIFY(writeLog(file, makeOneLongRecord(kChars)));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 1);

    LogModel model(&doc);
    LogView view(&doc, &model);
    const int lines = prepareWrappedMarkView(view, kChars);
    QVERIFY2(lines >= 10, "the record did not wrap far enough for the multiplier to show");

    const int plain = countOneRepaint(view).textRuns;
    QVERIFY2(plain > 0, "nothing was drawn at all; the counting device saw no text");

    // "socket" occurs about once per 35 characters of this message, so the 64-run cap is
    // reached and the runs are spread down most of the record's display lines.
    TextMatcher matcher;
    matcher.set(QStringLiteral("socket"), /*regex=*/false, Qt::CaseInsensitive);
    QVERIFY2(matcher.spans(model.cellText(0, view.header()->count() - 1), 64).size() >= 40,
             "the query did not match often enough for the multiplier to show");
    view.setFindMatcher(matcher);

    const DrawTally marked = countOneRepaint(view);
    QVERIFY2(marked.textRuns > plain, "arming Find drew nothing extra: nothing was marked");
    QVERIFY2(marked.fills > 0, "no run was filled: nothing was marked");

    // One redraw of the cell per paragraph, whatever the number of runs — so at most a
    // small multiple of the unmarked repaint. Redrawing per run costs the whole record
    // once per matched run, tens of times this.
    QVERIFY2(marked.textRuns <= 3 * plain,
             qPrintable(QStringLiteral("marking cost %1 text runs against %2 unmarked: the "
                                       "cell is being redrawn once per match")
                            .arg(marked.textRuns)
                            .arg(plain)));
}

// The other half of the same change: batching the runs into one region must not lose
// any of them. A region filled after the redraw would erase its own glyphs, and a region
// carrying only the last run would leave every earlier match unmarked — neither is
// visible in any value the widget holds, so this reads the marks off the pixels.
void TestLogView::everyMatchOfAWrappedCellIsMarkedWhenTheyAreBatched()
{
    if (!aRealFontResolves())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    constexpr int kChars = 3000;
    QTemporaryFile file;
    QVERIFY(writeLog(file, makeOneLongRecord(kChars)));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    const int lines = prepareWrappedMarkView(view, kChars);
    QVERIFY2(lines >= 10, "the record did not wrap far enough to hold marks on many lines");

    const int lh = view.lineHeight();
    const QRect band = messageBand(view, lines);
    QVERIFY(view.viewport()->height() >= lines * lh);
    const QColor text = view.palette().text().color();

    TextMatcher matcher;
    matcher.set(QStringLiteral("socket"), /*regex=*/false, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);
    const QImage img = renderViewport(view);

    // The runs are capped at 64 and this message holds more matches than that, so the
    // marks stop partway down the record — but every line up to there carries one, and
    // that is what a lost patch takes away. Count the lines that show a mark: the run is
    // filled with the colour the text is drawn in, so a marked line inks whole columns
    // of it where an unmarked one inks only glyph strokes.
    int markedLines = 0;
    int lastMarked = -1;
    for (int i = 0; i < lines; ++i) {
        if (markedColumns(img, QRect(band.left(), i * lh, band.width(), lh), text) >= 4) {
            ++markedLines;
            lastMarked = i;
        }
    }
    QVERIFY2(markedLines >= 10,
             qPrintable(QStringLiteral("only %1 of %2 display lines carried a mark")
                            .arg(markedLines)
                            .arg(lines)));
    // Not merely the last one, and not merely the first: a region that kept one patch
    // would show exactly one line here.
    QVERIFY2(lastMarked > 0, "only the record's first display line was marked");
}

// A mark over an ELIDED cell is placed by a layout of the string as drawn, and the
// difference only shows where the shaped run is not where the logical prefix ends: a sum
// of per-character advances is the width of the first n characters, which is the run's
// visual left edge for Latin and is somewhere else entirely for Arabic, Hebrew or Indic
// text, where the bidi algorithm reorders the runs. It hits the message column in the
// default wrap-off mode as well as every metadata column in both modes.
void TestLogView::anElidedMarkSitsOverTheGlyphsOfTheRunAndNotOverALogicalPrefix()
{
    if (!aRealFontResolves())
        QSKIP("no fonts resolve on this platform; where a character landed is unanswerable");

    const QString message = QString::fromUtf8("log مرحبا بالعالم end");
    const QString query = QString::fromUtf8("مرحبا");
    const int at = message.indexOf(query);
    QVERIFY(at > 0);

    QTemporaryFile file;
    QVERIFY(writeLog(file, QByteArray("2026-07-21 14:32:05,123 [main] INFO  net.socket - ")
                               + message.toUtf8() + "\n"));

    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 1);

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(1000, 200);
    view.setWrapMode(LogView::WrapMode::Off); // the elided path, and the shipped default
    renderViewport(view);

    // The message column last and wide enough that nothing is elided away: what is being
    // tested is where a run landed, not what the ellipsis took.
    const int msgCol = view.header()->count() - 1;
    aimWrapWidth(view, 400, 1);
    view.header()->resizeSection(msgCol, 600);
    renderViewport(view);

    // Where the run actually is, asked of a layout of the very string the view draws —
    // the oracle, and the thing the advance sum disagrees with.
    QTextLayout layout(message, view.font());
    QTextOption option;
    option.setWrapMode(QTextOption::NoWrap);
    layout.setTextOption(option);
    layout.beginLayout();
    QTextLine line = layout.createLine();
    QVERIFY(line.isValid());
    line.setLineWidth(std::numeric_limits<int>::max());
    layout.endLayout();
    const int shaped0 = int(qMin(line.cursorToX(at), line.cursorToX(at + query.size())));
    const int shaped1 = int(qMax(line.cursorToX(at), line.cursorToX(at + query.size())));

    const QFontMetrics fm(view.font());
    const int logical1 = fm.horizontalAdvance(message, at + query.size());
    if (qAbs(logical1 - shaped1) <= 2)
        QSKIP("nothing here shapes Arabic; the reordered run cannot be told from the prefix");

    const int lh = view.lineHeight();
    const int left = view.header()->sectionViewportPosition(msgCol);
    const QColor text = view.palette().text().color();

    // A mark is told from a glyph by how much of the line box it inks, so a face that
    // draws every character as a filled box — Qt's last-resort engine, which is what an
    // empty font directory gets — leaves the two indistinguishable.
    if (markedColumns(renderViewport(view), QRect(left, 0, 600, lh), text) > 0)
        QSKIP("this face draws filled boxes; a mark cannot be told from a glyph");

    TextMatcher matcher;
    matcher.set(query, /*regex=*/false, Qt::CaseInsensitive);
    view.setFindMatcher(matcher);
    const QImage img = renderViewport(view);
    int first = -1;
    int last = -1;
    for (int x = left; x < left + 600 && x < img.width(); ++x) {
        if (markedColumns(img, QRect(x, 0, 1, lh), text) == 1) {
            if (first < 0)
                first = x;
            last = x;
        }
    }
    QVERIFY2(first >= 0, "the match was not marked at all");
    QVERIFY2(qAbs(first - (left + shaped0)) <= 2,
             qPrintable(QStringLiteral("the mark starts at %1, the run at %2")
                            .arg(first - left)
                            .arg(shaped0)));
    QVERIFY2(qAbs(last - (left + shaped1)) <= 2,
             qPrintable(QStringLiteral("the mark ends at %1, the run at %2 (the logical "
                                       "prefix ends at %3)")
                            .arg(last - left)
                            .arg(shaped1)
                            .arg(logical1)));
}

// --- the wrap width follows the message column's origin (bugs.md 9) ----------
//
// Under Line Wrap ▸ Always On a record is given the rows a greedy fill measures, and the width is
// measured from the message column's ORIGIN to the right edge of the viewport (§7.1.1).
// Three gestures move that origin and only one of them used to say so. A column resize
// remeasured; a column MOVE across the message column did not, and neither did a
// horizontal scroll, which slides the origin left by exactly the value of the bar. Both
// left every row on screen measured against a width it no longer has — a blank band
// under every record where the wrap area grew, and the tail of every message clipped
// away where it shrank, since the paint clips the cell to the rows it was given.
//
// Only the pixels can tell. Every widget holds the right value throughout, the model is
// untouched, and each record is drawn from its own text either way: what is wrong is the
// number of rows it was drawn into. So all three cases render the viewport and read the
// ink back, and all three need a resolved font — with an empty font database (Windows
// offscreen, which ships none) there is no advance to wrap at.

namespace {

// The pixels between the last inked row of `band` and its bottom edge: the blank strip a
// record wears when it was measured against a narrower message column than it is drawn
// in. A whole line of it is a row the record did not need.
int blankTail(const QImage &img, const QRect &band, const QColor &fill)
{
    const QVector<std::pair<int, int>> ink = inkRuns(img, band, fill);
    if (ink.isEmpty())
        return band.height();
    return band.bottom() - (ink.last().first + ink.last().second - 1);
}

// Wait out the 120 ms remeasure debounce (§7.1.1) — the same delay a drag-resize pays,
// and the reason a corrected height lands just after the gesture rather than during it.
// On the wrap width rather than on the clock, so a loaded runner cannot decide the
// case; a view that never remeasures at all arrives at the assertions with its old
// width, which is exactly what they are about.
void settleWrapWidth(const EstimatedGeometry &g, int wasWidth)
{
    QElapsedTimer waited;
    waited.start();
    while (g.wrapWidth() == wasWidth && waited.elapsed() < 2000)
        QTest::qWait(20);
}

// Send a hidden view its pending resize: QWidget::resize() on something never shown
// leaves the event queued, and the viewport keeps the size it was born at until somebody
// renders it. Everything below measures a column width against the viewport, so it has
// to be the real one.
void settleLayout(LogView &view)
{
    (void)renderViewport(view);
}

// A NARROW message section with the viewport's remainder left empty after it. The two
// widths a wrapped message may be laid out in — the section, and the section plus
// everything after it — are then far apart, so which of the two it took is readable off
// the row count and off the ink.
void narrowSectionWideRemainder(LogView &view, int messageColumn)
{
    QHeaderView *h = view.header();
    h->setMinimumSectionSize(4);
    const int adv = qMax(1, view.fontMetrics().averageCharWidth());
    for (int c = 0; c < h->count(); ++c)
        h->resizeSection(c, qMax(4, (c == messageColumn ? 26 : 8) * adv));
}

} // namespace

// A column dragged ACROSS the message column, both ways. Two things have to follow the
// drop and this is where both are pinned. The rows have to be remeasured — a record
// measured at the old origin is one blank row per record too tall, or one row too short
// and cut off mid-text (bugs.md 9). And the width they are measured in has to be the one
// the message is ENTITLED to: with something after it the message wraps within its own
// section, so moving a column past it narrows the wrap area from the viewport's
// remainder to the section, whatever the origin does (bugs.md 18).
void TestLogView::aMovedColumnRemeasuresEveryRowUnderAlwaysOn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    QTemporaryFile file;
    Document doc;
    // A PRIME number of message characters: the last row of a wrapped record has to be
    // the end of its text rather than a full line, or "the tail was clipped away" and
    // "the text happened to fill the last row exactly" are the same picture — and which
    // of the two it is would then depend on the advance the platform's font resolved to.
    QVERIFY2(openBytes(doc, file, makeLongNameLog("net.socket", 60, 197)),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(880, 400);
    // The first render is what sends a hidden widget its pending resize, so the viewport
    // reaches its final width HERE. Measure a column against it before that and every
    // width below is computed against the default 640 the widget was born at.
    settleLayout(view);

    const int msg = view.header()->count() - 1; // the message is the last field
    // A narrow message SECTION with plenty of viewport left after it: while the message
    // is last it wraps into all of that and takes few rows, and the moment anything is
    // moved after it, it wraps into the section alone and takes many.
    narrowSectionWideRemainder(view, msg);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    settleRemeasure();
    view.measureBlockOfRecord(0);

    const EstimatedGeometry &g = view.estimatedGeometry();
    const int lh = view.lineHeight();
    const QColor fill = view.palette().base().color(); // record 0 is an even row
    const int wideWidth = g.wrapWidth();
    const int wideLines = g.recordHeightLines(0);
    QVERIFY2(wideLines >= 2, "the message must wrap for the remeasure to show at all");

    const QImage baseline = renderViewport(view);
    const QRect wideBand = wrappedCellBand(view, msg, wideLines);
    QCOMPARE(wideBand.width(), view.viewport()->width() - wideBand.x());
    QVERIFY2(blankTail(baseline, wideBand, fill) < lh,
             "the record is already drawn into more rows than its text fills");

    // Drag the FIRST column to the end, past the message. The message column has not
    // moved and its section has not changed size — what changed is that it is no longer
    // the last thing on the row, so the space after it belongs to the column now sitting
    // there and the message wraps within its own divider.
    view.header()->moveSection(0, view.header()->count() - 1);
    settleWrapWidth(g, wideWidth);
    view.measureBlockOfRecord(0);
    const int narrowWidth = g.wrapWidth();
    const int narrowLines = g.recordHeightLines(0);

    // The symptom, in pixels: whatever rows the record was given, its text has to reach
    // the bottom of them.
    const QRect narrowBand = wrappedCellBand(view, msg, narrowLines);
    QCOMPARE(narrowBand.width(), view.header()->sectionSize(msg));
    QVERIFY2(blankTail(renderViewport(view), narrowBand, fill) < lh,
             "every record is drawn into rows measured against the old, wider column");
    QVERIFY2(narrowWidth < wideWidth, "the move left the estimator on the old wrap width");
    QVERIFY(narrowLines > wideLines);

    // ...and back, which is the other symptom: rows measured at the narrow width are far
    // more than the wide one needs, and the record wears the difference as a blank band.
    view.header()->moveSection(view.header()->count() - 1, 0);
    settleWrapWidth(g, narrowWidth);
    QCOMPARE(g.wrapWidth(), wideWidth);
    view.measureBlockOfRecord(0);
    QCOMPARE(g.recordHeightLines(0), wideLines);

    const QImage back = renderViewport(view);
    const QVector<int> ends = lineEnds(back, wideBand, lh, wideLines, fill);
    for (int i = 0; i < wideLines; ++i)
        QVERIFY2(ends.at(i) >= 0, "a row of the record was left blank or was never drawn");
    QVERIFY2(ends.last() < wideBand.right() - 8,
             "the record's last row is mid-text: its tail was clipped away");
    // The move was a round trip, so the view is back where it started, pixel for pixel.
    QCOMPARE(back, baseline);
}

// The same drop under Line Wrap ▸ Selected record only, where there is no debounce and
// no estimator: what has to be remeasured is the one record's wrapped height, which is
// what its band is filled to. This is why the fix is not scoped to AlwaysOn.
void TestLogView::aMovedColumnRemeasuresTheSelectedRecord()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openBytes(doc, file, makeLongNameLog("net.socket", 60, 197)),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(880, 400);
    // The first render is what sends a hidden widget its pending resize, so the viewport
    // reaches its final width HERE. Measure a column against it before that and every
    // width below is computed against the default 640 the widget was born at.
    settleLayout(view);

    const int msg = view.header()->count() - 1;
    narrowSectionWideRemainder(view, msg);
    view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
    view.setCurrentRecord(0);
    settleRemeasure();

    const int lh = view.lineHeight();
    const QColor fill = view.palette().highlight().color(); // the selected record's band
    const int wide = view.selWrapLines();
    QVERIFY2(wide >= 2, "the message must wrap for the remeasure to show at all");
    QVERIFY2(blankTail(renderViewport(view), wrappedCellBand(view, msg, wide), fill) < lh,
             "the record is already drawn into more rows than its text fills");

    view.header()->moveSection(0, view.header()->count() - 1);
    const int narrow = view.selWrapLines();
    QVERIFY2(blankTail(renderViewport(view), wrappedCellBand(view, msg, narrow), fill) < lh,
             "the selected record is banded to a height its text no longer takes");
    QVERIFY2(narrow > wide, "the selected record kept the height it had at the old origin");
}

// Scrolling sideways, which the message column being seeded wider than the viewport makes
// the ordinary case. The bar's value is subtracted from every section's position, so the
// message column's origin slides left and the space it wraps within grows by exactly as
// much — with nothing to remeasure it, every record on screen keeps the height it had at
// the left edge and wears the difference as a blank band.
void TestLogView::aHorizontalScrollRemeasuresEveryRowUnderAlwaysOn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(880, 400);
    // The first render is what sends a hidden widget its pending resize, so the viewport
    // reaches its final width HERE. Measure a column against it before that and every
    // width below is computed against the default 640 the widget was born at.
    settleLayout(view);

    const int msg = view.header()->count() - 1;
    aimWrapWidth(view, 200, 8);
    // Wide enough that the header runs past the right edge: without a horizontal
    // scrollbar there is nothing to drag.
    view.header()->resizeSection(msg, view.viewport()->width());
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    QScrollBar *hb = view.horizontalScrollBar();
    QVERIFY2(hb->maximum() > 0, "the header has to be wider than the viewport");
    settleRemeasure();
    view.measureBlockOfRecord(0);

    const EstimatedGeometry &g = view.estimatedGeometry();
    const int lh = view.lineHeight();
    const QColor fill = view.palette().base().color();
    const int narrowWidth = g.wrapWidth();
    const int narrowLines = g.recordHeightLines(0);
    QVERIFY2(narrowLines >= 4, "the message must wrap to several rows for a gap to show");

    const QImage baseline = renderViewport(view);
    QVERIFY2(blankTail(baseline, wrappedCellBand(view, msg, narrowLines), fill) < lh,
             "the record is already drawn into more rows than its text fills");

    // Right, to within 40 px of the message column's own origin.
    const int msgX = view.header()->sectionViewportPosition(msg);
    hb->setValue(qMin(hb->maximum(), msgX - 40));
    QVERIFY(view.header()->sectionViewportPosition(msg) < msgX);
    settleWrapWidth(g, narrowWidth);
    view.measureBlockOfRecord(0);
    const int wideWidth = g.wrapWidth();
    const int wideLines = g.recordHeightLines(0);
    QVERIFY2(blankTail(renderViewport(view), wrappedCellBand(view, msg, wideLines), fill) < lh,
             "every record keeps the height it was given at the left edge of the log");
    QVERIFY2(wideWidth > narrowWidth, "the scroll left the estimator on the old wrap width");
    QVERIFY(wideLines < narrowLines);

    // ...and scrolling back is a round trip, exactly as the resize it behaves like is.
    hb->setValue(0);
    settleWrapWidth(g, wideWidth);
    QCOMPARE(g.wrapWidth(), narrowWidth);
    view.measureBlockOfRecord(0);
    QCOMPARE(g.recordHeightLines(0), narrowLines);
    QCOMPARE(renderViewport(view), baseline);
}

// --- the wrap width has a floor, and it is in characters (bugs.md 11) --------
//
// A wrapped message is laid out from the message column's ORIGIN to the right edge of
// the viewport (§7.1.1), and the columns before it are seeded from the intern tables
// when the scan finishes — so on a narrow window their sum can reach or pass that edge.
// The width was floored at one pixel, so every record wrapped at one character per line,
// measured the 100-line display cap, and filled the whole viewport by itself: 1400 px of
// record against a 466 px viewport, one record per screen at both ends of the file, and a
// scrollbar whose whole travel was a hundredth of a record per notch.
//
// The floor is kMinWrapCols CHARACTERS because log text zooms (Fonts.h): a pixel constant
// would be 28 columns at 7 pt and 6 at 30 pt. Nothing else in this file goes below 60 px
// of available width, which is why the whole pathological range was unguarded.

namespace {

// Put the message column's origin `avail` pixels from the viewport's right edge by
// widening everything before it. `avail` at or below zero is the origin AT or PAST the
// edge, which is what a 34-character logger name and a 23-character thread name seed on
// a 640 px document area. Resizing a section claims it, so the scan-completion re-seed
// leaves these widths alone.
void putMessageOriginAt(LogView &view, int avail)
{
    QHeaderView *h = view.header();
    const int msg = h->count() - 1;
    const int want = qMax(0, view.viewport()->width() - avail);
    h->setMinimumSectionSize(4);
    const int each = qMax(4, want / qMax(1, msg));
    for (int c = 0; c < msg; ++c)
        h->resizeSection(c, c == 0 ? want - each * (msg - 1) : each);
}

// The pixel width kMinWrapCols characters come to at the size the view is drawn at. The
// advance is the fractional one and the product is rounded UP, exactly as minWrapWidth()
// does it: an integer advance is a rounded one, and rounded down this width holds one
// character fewer than the count it is floored at (bugs.md 17).
int floorWidth(const LogView &view)
{
    return qCeil(LogView::kMinWrapCols
                 * qMax(qreal(1), QFontMetricsF(view.font()).horizontalAdvance(QLatin1Char('0'))));
}

} // namespace

// Line Wrap ▸ Always On with the message column's origin at 40 px from the right edge, on
// it, and 60 px past it. Whatever the columns before it do, a record of ordinary length
// keeps a height a screen can hold several of — and the scrollbar keeps a range measured
// in those heights rather than in hundreds of lines a record.
void TestLogView::aMessageColumnAtTheViewportEdgeStillFitsSeveralRecordsOnAScreen()
{
    constexpr int kRecords = 60;
    constexpr int kChars = 200; // makeLog()'s "payload " x 25

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, kRecords), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(640, 500);
    settleLayout(view);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);

    const EstimatedGeometry &g = view.estimatedGeometry();
    const int lh = view.lineHeight();
    const int vh = view.viewport()->height();
    // No record of this length may be taller than this at ANY origin: the floor is the
    // narrowest the text is ever laid out in, and one line of slack is the greedy fill's
    // own last, part-filled row.
    const int tallest = (kChars + LogView::kMinWrapCols - 1) / LogView::kMinWrapCols + 1;
    QVERIFY2(tallest * lh < vh, "the probe has to fit several records on a screen to begin with");

    for (int avail : {40, 0, -60}) {
        putMessageOriginAt(view, avail);
        settleRemeasure();
        view.measureBlockOfRecord(0);

        QVERIFY2(g.wrapWidth() >= floorWidth(view),
                 "the wrap width was taken below its floor");
        const int lines = g.recordHeightLines(0);
        QVERIFY2(lines <= tallest,
                 qPrintable(QStringLiteral("record 0 is %1 lines at avail %2; nothing this "
                                           "long may exceed %3")
                                .arg(lines)
                                .arg(avail)
                                .arg(tallest)));
        QVERIFY2(lines < RecordIndex::kDisplayLineCap,
                 "the record measured the display cap, which is the collapse itself");
        QVERIFY2(lines * lh < vh / 2, "one record takes half the viewport or more");
        // Which is the whole of it from the reader's side: several records on the screen,
        // at the top of the log and at the end of it alike.
        QVERIFY2(g.recordAtLine(qint64(vh / lh) - 1) > 0, "the first screen holds one record");
        QVERIFY2(g.recordAtLine(g.totalLines() - 1) > g.recordAtLine(g.totalLines() - qint64(vh / lh)),
                 "the last screen holds one record");

        // And the scroll range is the sum of those heights rather than 100 lines apiece.
        // (The int overflow the cap used to reach at 21 million records is clamped rather
        // than cast, which no test can reach at this scale; what is asserted here is the
        // total it is computed from.)
        QVERIFY2(g.totalLines() <= qint64(kRecords) * tallest, "the total is the capped one");
        QVERIFY(view.verticalScrollBar()->maximum() > 0);
        QVERIFY(view.verticalScrollBar()->maximum() <= g.totalLines());
    }
}

// The same collapse read off the pixels, at the one origin where nothing else can see it:
// past the right edge the message is drawn wholly outside the viewport, so all that is on
// screen is the records' own alternating bands. One band is one record filling the screen.
void TestLogView::aRecordWhoseColumnIsPastTheEdgeIsOneOfSeveralBandsOnScreen()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 60), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(640, 500);
    settleLayout(view);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    putMessageOriginAt(view, -60);
    settleRemeasure();
    view.measureBlockOfRecord(0);

    // The rightmost pixel column: past every section and past the message's own origin,
    // so nothing is drawn there but the band each record is filled with.
    const QImage img = renderViewport(view);
    const int x = img.width() - 1;
    int bands = 0;
    for (int y = 0; y < img.height(); ++y)
        if (y == 0 || img.pixel(x, y) != img.pixel(x, y - 1))
            ++bands;
    QVERIFY2(bands >= 3,
             qPrintable(QStringLiteral("%1 record band(s) on a %2 px viewport: the record is "
                                       "taller than the screen")
                            .arg(bands)
                            .arg(img.height())));
}

// Line Wrap ▸ Selected record only. The rows the record is GIVEN and the width its text is
// laid out IN come from one expression, so below the floor the record is measured and
// drawn at the floor — not measured at one width and painted at another, which dropped
// the tail of the record with no ellipsis and no tooltip to say so.
//
// Two views over the same record: one wide enough that the floor's own width is entirely
// on screen, one narrow enough that the floor binds. Both must give the record the same
// rows, and the narrow one's visible strip must be pixel-identical to the same strip of
// the reference — which is the paint's half of the claim, since a cell laid out in 80 px
// rather than 140 breaks its lines in different places.
void TestLogView::theSelectedRecordIsLaidOutInTheWidthItWasMeasuredIn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    QTemporaryFile file;
    QVERIFY(writeLog(file, makeOneLongRecord(400)
                         + "2026-07-21 14:32:06,000 [main] INFO  net.socket - done\n"));
    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    const auto prepare = [&](LogView &view, int avail) {
        useKnownPalette(view);
        settleLayout(view);
        view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
        putMessageOriginAt(view, avail);
        view.setCurrentRecord(0);
        settleRemeasure();
    };

    LogModel wideModel(&doc);
    LogView wide(&doc, &wideModel);
    wide.resize(900, 800);
    const int floorPx = floorWidth(wide);
    prepare(wide, floorPx); // the floor's own width, every pixel of it on screen

    LogModel narrowModel(&doc);
    LogView narrow(&doc, &narrowModel);
    narrow.resize(640, 800);
    const int strip = floorPx - 60; // below the floor: the width is taken up to it
    QVERIFY(strip > 0);
    prepare(narrow, strip);

    const int lines = wide.selWrapLines();
    QVERIFY2(lines > 3, "the record did not wrap; nothing here is being tested");
    QVERIFY(lines < RecordIndex::kDisplayLineCap);
    QVERIFY(wide.viewport()->height() >= lines * wide.lineHeight());
    QCOMPARE(narrow.selWrapLines(), lines);

    // The strip compared stops ONE CHARACTER short of the narrow view's right edge. The
    // narrow view's last glyph on each line is cut by its viewport, and a glyph cut by a clip
    // is not obliged to rasterize to the pixels it has whole: under FreeType it does, under
    // CoreText (the macOS leg, its first run) the last 5 px of every line differed while
    // every line broke in the same place. Where the lines break is this case's whole claim,
    // and a character short of the edge says it exactly as well.
    const int compared = strip - qCeil(QFontMetricsF(wide.font()).horizontalAdvance(QLatin1Char('0')));
    QVERIFY(compared > 0);
    const int msg = wide.header()->count() - 1;
    const QRect from(wide.header()->sectionViewportPosition(msg), 0, compared,
                     lines * wide.lineHeight());
    const QRect to(narrow.header()->sectionViewportPosition(msg), 0, compared,
                   lines * narrow.lineHeight());
    QVERIFY(to.right() < narrow.viewport()->width());
    const QImage got = renderViewport(narrow).copy(to).convertToFormat(QImage::Format_ARGB32);
    const QImage want = renderViewport(wide).copy(from).convertToFormat(QImage::Format_ARGB32);
    // How they differ, not merely that they do: QCOMPARE on two images says nothing more, and
    // this has failed on a leg nobody here can run.
    int differing = 0;
    QRect where;
    for (int y = 0; y < qMin(got.height(), want.height()); ++y) {
        for (int x = 0; x < qMin(got.width(), want.width()); ++x) {
            if (got.pixel(x, y) != want.pixel(x, y)) {
                ++differing;
                where |= QRect(x, y, 1, 1);
            }
        }
    }
    // Both images go where CI picks them up, when it says where that is: a mismatch on a
    // leg nobody here can run is otherwise a sentence about pixels nobody can see.
    if (differing != 0 || got.size() != want.size()) {
        if (const QByteArray dir = qgetenv("LOFTAIL_TEST_ARTIFACTS"); !dir.isEmpty()) {
            QDir().mkpath(QString::fromLocal8Bit(dir));
            got.save(QString::fromLocal8Bit(dir) + QStringLiteral("/selected-narrow.png"));
            want.save(QString::fromLocal8Bit(dir) + QStringLiteral("/selected-wide.png"));
            renderViewport(narrow).save(QString::fromLocal8Bit(dir) + QStringLiteral("/narrow-whole.png"));
            renderViewport(wide).save(QString::fromLocal8Bit(dir) + QStringLiteral("/wide-whole.png"));
        }
    }
    QVERIFY2(got.size() == want.size() && differing == 0,
             qPrintable(QStringLiteral("%1 of %2 pixels differ, within %3,%4 %5x%6 (font \"%7\")")
                            .arg(differing).arg(got.width() * got.height())
                            .arg(where.x()).arg(where.y()).arg(where.width()).arg(where.height())
                            .arg(QFontInfo(wide.font()).family())));
}

// --- the column count is the characters that fit, unrounded (bugs.md 17) -----
//
// AlwaysOn gives a record the rows the height model measures and then CLIPS its text to them
// (§7.1.1), so `cols` may never be more than the characters Qt actually places on a line
// of that width. It was `messageWrapWidth() / QFontMetrics::averageCharWidth()`, and every
// integer advance Qt offers is a rounded one: at the reference face's shipped 9 pt both
// averageCharWidth() and horizontalAdvance() answer 7 where the advance is 7.21875, so a
// 379 px column counted 54 characters where 52 fit. The record was given one row too few
// and everything past the fold was drawn nowhere — no ellipsis and no tooltip, because a
// wrapped message deliberately offers neither (SPEC.md §5). Rounding up instead is the
// mirror fault, a blank line hung off every wrapped record, so the advance stays
// fractional and the division is floored.
//
// This is the horizontal sibling of the pitch cases above: QFontMetrics rounds and the
// layout does not, one axis over.

namespace {

// A point size at which the integer advances Qt offers are BELOW the one it lays text out
// at, or 0 where none in range is. At a size where they agree the defect cannot show, in
// exactly the way aPointSizeWhereTheMetricsDisagree() records for the vertical axis.
// Readable sizes are tried first, and the shipped default is one of the 15 that diverge.
int aPointSizeWhereTheAdvanceIsTruncated()
{
    const auto truncates = [](int pt) {
        QFont f = monospaceFont();
        f.setPointSize(pt);
        const qreal advF = QFontMetricsF(f).horizontalAdvance(QLatin1Char('0'));
        const QFontMetrics fm(f);
        return advF > qreal(fm.averageCharWidth()) && advF > qreal(fm.horizontalAdvance(QLatin1Char('0')));
    };
    for (int pt = 9; pt <= 16; ++pt)
        if (truncates(pt))
            return pt;
    for (int pt = kMinLogFontPointSize; pt <= kMaxLogFontPointSize; ++pt)
        if (truncates(pt))
            return pt;
    return 0;
}

// The characters Qt actually places on one line `width` px wide — measured through a
// layout with AlwaysOn's own wrap mode, so the answer is the paint's and not arithmetic
// restated. It is what the fixtures below compute their record lengths from.
//
// Measured in DIGITS because the fixtures are written in digits: a run of one character
// is what makes "the fold is at N" a length a record can be built to. It used to be
// digits for a second reason as well — an overhanging glyph broke a line earlier than the
// height model could predict, and a digit kept those cases clear of this one (bugs.md 22)
// — and that reason is gone: the model walks per-codepoint metrics now and takes the
// bearing into account, which theHeightModelCountsTheLinesTheLayoutPlaces sweeps in 'W',
// in CJK and in emoji as well as in digits.
int laidOutFit(const QFont &f, int width)
{
    QTextLayout layout(QString(4000, QLatin1Char('0')), f);
    QTextOption option;
    option.setWrapMode(QTextOption::WrapAnywhere);
    layout.setTextOption(option);
    layout.beginLayout();
    QTextLine line = layout.createLine();
    if (!line.isValid()) {
        layout.endLayout();
        return 0;
    }
    line.setLineWidth(width);
    layout.endLayout();
    return int(line.textLength());
}

// One record whose message is `chars` digits: no space, so nothing but the width decides
// where it breaks, and no overhanging glyph, so where it breaks is what laidOutFit()
// measured. Every wrapped line carries ink to its end and the last one is a run the pixels
// can be read for.
QByteArray makeOneUnbrokenRecord(int chars)
{
    QByteArray msg;
    while (msg.size() < chars)
        msg += "0123456789";
    msg.truncate(chars);
    return "2026-07-21 14:32:05,123 [main] INFO  net.socket - " + msg + "\n";
}

// The last pixel column of `area` carrying anything but `fill`, or -1 where none does.
int lastInkColumn(const QImage &img, const QRect &area, const QColor &fill)
{
    for (int x = area.right(); x >= area.left(); --x)
        for (int y = area.top(); y <= area.bottom(); ++y)
            if (img.pixel(x, y) != fill.rgb())
                return x;
    return -1;
}

} // namespace

// The claim in one line, at every size the zoom offers and at four widths apiece: the
// width the height model measures at is the width the paint lays the cell out in, and at
// that width the model counts the lines the layout places. The first half used to be
// stated in COLUMNS — the height model divided the width by an advance — and it is stated
// in pixels now, because two characters of one font need not be the same width (bugs.md
// 21, 22); the second half is what the count used to stand in for, and is now asked
// directly.
void TestLogView::theHeightsAreKeyedOnTheWidthTheLayoutIsGiven()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is nothing to lay text out with");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 8), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(1000, 400);
    settleLayout(view);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);

    for (int avail : {160, 250, 400, 617}) {
        putMessageOriginAt(view, avail);
        settleRemeasure();
        // A font change re-divides the width there and then, so the sweep inside needs no
        // second wait: only the section widths go through the debounce.
        for (int pt = kMinLogFontPointSize; pt <= kMaxLogFontPointSize; ++pt) {
            zoomTo(view, pt);
            const int width = view.messageWrapWidth();
            const int fits = laidOutFit(view.font(), width);
            QVERIFY(fits > 0);
            QCOMPARE(view.estimatedGeometry().wrapWidth(), width);
            // And a line of exactly what the layout fits is one row, one character more
            // is two. This is the entry-17 claim in the unit the model now works in.
            const WrapMetrics &metrics = view.wrapMetrics();
            QCOMPARE(metrics.linesForParagraph(QString(fits, QLatin1Char('0')), width), 1);
            QCOMPARE(metrics.linesForParagraph(QString(fits + 1, QLatin1Char('0')), width), 2);
        }
    }
}

// And the same claim read off the pixels, at the three lengths that straddle the fold: a
// record of exactly the characters that fit, one longer and two longer. Each is given the
// rows its text takes and each is drawn whole. Against the truncated advance the first is
// fine and the other two are given one row, drawn to it and cut off there — which is the
// user-visible defect, a message whose tail exists nowhere on screen.
void TestLogView::aRecordAsLongAsItsColumnFitsIsDrawnWholeAndSoAreTheOnesJustPastIt()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");
    const int pt = aPointSizeWhereTheAdvanceIsTruncated();
    if (pt == 0)
        QSKIP("every integer advance here is the one the layout uses; nothing can be lost");
    FontSizeGuard guard;

    constexpr int kAvail = 400; // the wrap width putMessageOriginAt() leaves the message
    QFont probe = monospaceFont();
    probe.setPointSize(pt);
    const int fit = laidOutFit(probe, kAvail);
    QVERIFY2(fit > 8, "the probe width has to hold a line worth reading");

    QByteArray bytes;
    for (int n : {fit, fit + 1, fit + 2})
        bytes += makeOneUnbrokenRecord(n);

    QTemporaryFile file;
    QVERIFY(writeLog(file, bytes));
    Document doc;
    QVERIFY2(doc.open(file.fileName(),
                      QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), 3);

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(900, 500);
    settleLayout(view);
    zoomTo(view, pt);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    putMessageOriginAt(view, kAvail);
    settleRemeasure();
    // The estimator follows a column resize on a 120 ms debounce, and one apply can move the
    // geometry enough to restart it, so a fixed sleep is not a promise that it has caught up:
    // the macOS leg twice found it a pixel behind (399 against 400) at the assertion below.
    // Wait for the condition itself, and only then measure — a measurement taken at the old
    // width is dropped the moment the late apply re-keys the cache.
    QTRY_COMPARE_WITH_TIMEOUT(view.estimatedGeometry().wrapWidth(), view.messageWrapWidth(), 5000);
    view.measureBlockOfRecord(0);

    // The setup is the one the lengths were computed against.
    QCOMPARE(view.messageWrapWidth(), kAvail);
    QCOMPARE(laidOutFit(view.font(), kAvail), fit);
    QCOMPARE(view.estimatedGeometry().wrapWidth(), kAvail);

    const EstimatedGeometry &g = view.estimatedGeometry();
    const int lh = view.lineHeight();
    const int x = view.header()->sectionViewportPosition(view.header()->count() - 1);
    QVERIFY(g.totalLines() * lh <= view.viewport()->height());

    const QImage img = renderViewport(view);
    for (int r = 0; r < 3; ++r) {
        const int chars = fit + r;
        const int needed = (chars + fit - 1) / fit; // AlwaysOn wraps ANYWHERE: `fit` a line
        const int rows = g.recordHeightLines(r);
        QCOMPARE(rows, needed);

        const QRect band(x, int(g.firstLineOfRecord(r)) * lh, kAvail, rows * lh);
        // The band's own fill, sampled from the corner past the end of its last line, and
        // not the palette's Base: every other record is drawn on the alternating band
        // colour (§7.1), which would otherwise read as ink over the whole rectangle.
        const QColor fill = img.pixelColor(band.right(), band.bottom());
        const QVector<std::pair<int, int>> ink = inkRuns(img, band, fill);
        QCOMPARE(ink.size(), needed);
        // Nothing was clipped away at the bottom of the band on the way: a run cut off by
        // the clip reaches the band's bottom row, so its exclusive end is one past it.
        // ...and the tail is on the LAST of them rather than nowhere: the first line runs
        // the width of the column and the last carries only the characters left over, so
        // reading the ink's right edge off both says the text was broken where it was
        // measured to break and that every character of it landed somewhere.
        const qreal advF = QFontMetricsF(view.font()).horizontalAdvance(QLatin1Char('0'));
        const QRect firstRow(band.x(), band.y(), band.width(), lh);
        const QRect lastRow(band.x(), band.y() + (needed - 1) * lh, band.width(), lh);
        QVERIFY2(lastInkColumn(img, firstRow, fill) > band.x() + qRound((fit - 2) * advF),
                 "the first line of the record does not fill the column");
        const int tail = chars - fit * (needed - 1);
        QVERIFY2(lastInkColumn(img, lastRow, fill) > band.x(),
                 "the last line of the record was not drawn");
        QVERIFY2(lastInkColumn(img, lastRow, fill) < band.x() + qRound((tail + 1) * advF),
                 "the last line holds more than the characters left over");
    }
}

// The floor is stated in CHARACTERS (SPEC.md §5) and has to come to that many of them
// (bugs.md 17): minWrapWidth() is the pixels kMinWrapCols characters come to, and a
// truncating multiply leaves it a pixel or two short — a width that cannot hold the twenty
// columns it promises, which is one column of clipping at 15 of the 27 sizes. At the
// message origin past the viewport's right edge the floor is the whole wrap width, so this
// reads it directly, at every size the zoom offers.
void TestLogView::theFlooredWrapWidthHoldsEveryColumnItIsFlooredAt()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to floor");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 8), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(640, 400);
    settleLayout(view);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    putMessageOriginAt(view, -60); // past the edge: the floor is the whole width
    settleRemeasure();

    for (int pt = kMinLogFontPointSize; pt <= kMaxLogFontPointSize; ++pt) {
        zoomTo(view, pt);
        const int width = view.messageWrapWidth();
        QCOMPARE(width, floorWidth(view));
        QCOMPARE(view.estimatedGeometry().wrapWidth(), width);
        QCOMPARE(laidOutFit(view.font(), width), LogView::kMinWrapCols);
    }
}

// --- a wrapped message is drawn inside its own column (bugs.md 18) -----------
//
// The message cell used to be laid out from its origin to the RIGHT EDGE of the viewport
// whatever its section width, and the columns are painted in visual order, so everything
// after the message was drawn on top of it: two strings of glyphs in the same colour on
// the same pixels, on the record's first line, which is the line carrying every field.
// It takes no gesture — `%d [%t] %-5p %m (%c)%n` is an ordinary log4cplus pattern and
// puts the subsystem after the message — and a drag reaches it from any format.
//
// Every case here renders TWO views of identical geometry, one whose records carry a long
// message and one whose records carry two characters, and counts the pixels that differ
// outside the message column. Everything out there is drawn from the same text at the
// same place in both, so a differing pixel is message ink where another column's cell
// lives. It is only observable that way: every widget holds the right value throughout.
namespace {

// The message as the last field, and the message with the subsystem after it. Only the
// pattern differs; the fields are the same five, carrying the same text.
const char kTailMessagePattern[] = "%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n";
const char kMidMessagePattern[] = "%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %m (%c)%n";

QByteArray makeMessageLog(bool messageLast, int records, int chars)
{
    QByteArray msg;
    while (msg.size() < chars)
        msg += "connection reset by peer on socket ";
    msg.truncate(qMax(1, chars));
    QByteArray bytes;
    for (int i = 0; i < records; ++i) {
        bytes += "2026-07-21 14:32:05,123 [main] INFO  ";
        bytes += messageLast ? "net.socket - " + msg : msg + " (net.socket)";
        bytes += "\n";
    }
    return bytes;
}

// One rendering rig: a log, a model and a view, held together because the view outlives
// neither and a QTemporaryFile cannot be copied. Destroyed view first, file last.
struct WrapRig
{
    QTemporaryFile             file;
    Document                   doc;
    std::unique_ptr<LogModel>  model;
    std::unique_ptr<LogView>   view;
};

std::unique_ptr<WrapRig> buildRig(const QByteArray &bytes, const char *pattern)
{
    auto rig = std::make_unique<WrapRig>();
    if (!rig->file.open())
        return {};
    rig->file.write(bytes);
    rig->file.flush();
    if (!rig->doc.open(rig->file.fileName(), QString::fromLatin1(pattern), Encoding::Utf8,
                       QTimeZone::utc()))
        return {};
    rig->model = std::make_unique<LogModel>(&rig->doc);
    rig->view = std::make_unique<LogView>(&rig->doc, rig->model.get());
    useKnownPalette(*rig->view);
    rig->view->resize(880, 400);
    settleLayout(*rig->view);
    return rig;
}

// Fixed widths for every column, so two rigs carrying different message text still lay
// out identically and their pixels can be held against each other directly.
void fixColumns(LogView &view, int messageColumn, int messageWidth, int otherWidth)
{
    QHeaderView *h = view.header();
    h->setMinimumSectionSize(4);
    for (int c = 0; c < h->count(); ++c)
        h->resizeSection(c, c == messageColumn ? messageWidth : otherWidth);
}

int differingPixels(const QImage &a, const QImage &b, const QRect &rect)
{
    int n = 0;
    for (int y = rect.top(); y <= rect.bottom(); ++y)
        for (int x = rect.left(); x <= rect.right(); ++x)
            if (a.pixel(x, y) != b.pixel(x, y))
                ++n;
    return n;
}

// Display rows of `area` carrying any drawn glyph, read against useKnownPalette()'s dark
// theme: a glyph is far lighter than either record band, so one threshold answers for
// both. What a blank row means here is a row the height model gave a record and the
// paint had nothing to put in.
int inkedRows(const QImage &img, const QRect &area, int lineHeight)
{
    int rows = 0;
    for (int top = area.top(); top + lineHeight - 1 <= area.bottom(); top += lineHeight) {
        bool ink = false;
        for (int y = top; y < top + lineHeight && !ink; ++y)
            for (int x = area.left(); x <= area.right() && !ink; ++x)
                ink = qRed(img.pixel(x, y)) > 0x60;
        if (ink)
            ++rows;
    }
    return rows;
}

} // namespace

// Line Wrap ▸ Always On with the message column dragged to the front. Its section is
// 300 px and the four columns after it occupy 300–740, and not one pixel of the message
// may land in that band: laid out to the right edge it painted 3239 of them there, over
// every field the reader moved the column to see.
void TestLogView::aWrappedMessageMovedOffTheEndIsDrawnInsideItsOwnColumn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    constexpr int kSection = 300;
    std::unique_ptr<WrapRig> with = buildRig(makeMessageLog(true, 6, 500), kTailMessagePattern);
    std::unique_ptr<WrapRig> without = buildRig(makeMessageLog(true, 6, 2), kTailMessagePattern);
    QVERIFY(with && without);

    for (WrapRig *rig : {with.get(), without.get()}) {
        LogView &view = *rig->view;
        const int msg = columnOfRole(rig->doc, FieldRole::Message);
        QCOMPARE(msg, view.header()->count() - 1);
        fixColumns(view, msg, kSection, 110);
        view.setWrapMode(LogView::WrapMode::AlwaysOn);
        view.header()->moveSection(view.header()->visualIndex(msg), 0);
        settleRemeasure();
        view.measureBlockOfRecord(0);
        QCOMPARE(view.header()->sectionViewportPosition(msg), 0);
    }
    QVERIFY2(with->view->estimatedGeometry().recordHeightLines(0) >= 3,
             "the message did not wrap; nothing here is being tested");

    const int lh = with->view->lineHeight();
    const QImage a = renderViewport(*with->view);
    const QImage b = renderViewport(*without->view);
    // The record's FIRST line: the lines below it are message alone in one rig and the
    // next records in the other, so they are not the same question.
    const QRect after(kSection, 0, a.width() - kSection, lh);
    QCOMPARE(differingPixels(a, b, after), 0);
    QVERIFY2(differingPixels(a, b, QRect(0, 0, kSection, lh)) > 0,
             "the two rigs render alike inside the message column too: nothing is drawn");
}

// The same under Line Wrap ▸ Selected record only, which is a different paint site and
// a different measurement, and was wrong in exactly the same way.
void TestLogView::aSelectedRecordMovedOffTheEndIsDrawnInsideItsOwnColumn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    constexpr int kSection = 300;
    std::unique_ptr<WrapRig> with = buildRig(makeMessageLog(true, 6, 500), kTailMessagePattern);
    std::unique_ptr<WrapRig> without = buildRig(makeMessageLog(true, 6, 2), kTailMessagePattern);
    QVERIFY(with && without);

    for (WrapRig *rig : {with.get(), without.get()}) {
        LogView &view = *rig->view;
        const int msg = columnOfRole(rig->doc, FieldRole::Message);
        fixColumns(view, msg, kSection, 110);
        view.setWrapMode(LogView::WrapMode::SelectedRecordOnly);
        view.header()->moveSection(view.header()->visualIndex(msg), 0);
        view.setCurrentRecord(0);
        settleRemeasure();
    }
    QVERIFY2(with->view->selWrapLines() >= 3,
             "the selected record did not wrap; nothing here is being tested");

    const int lh = with->view->lineHeight();
    const QImage a = renderViewport(*with->view);
    const QImage b = renderViewport(*without->view);
    const QRect after(kSection, 0, a.width() - kSection, lh);
    QCOMPARE(differingPixels(a, b, after), 0);
    QVERIFY2(differingPixels(a, b, QRect(0, 0, kSection, lh)) > 0,
             "the two rigs render alike inside the message column too: nothing is drawn");
}

// No gesture at all: `%d [%t] %-5p %m (%c)%n` puts the subsystem after the message, so
// the columns open in that order and turning on Always On is the whole of what the
// reader did. The Subsystem cell is 630–740 and had 818 pixels of message drawn over it.
void TestLogView::aMessageColumnTheFormatItselfPutsFirstIsDrawnInsideItsOwnColumn()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    constexpr int kSection = 300;
    constexpr int kOther = 110;
    std::unique_ptr<WrapRig> with = buildRig(makeMessageLog(false, 6, 500), kMidMessagePattern);
    std::unique_ptr<WrapRig> without = buildRig(makeMessageLog(false, 6, 2), kMidMessagePattern);
    QVERIFY(with && without);
    // The pattern parsed as five fields and the log as six records: a message caught by
    // the wrong group would make every assertion below meaningless.
    QCOMPARE(with->doc.index().records.size(), 6);
    const int msg = columnOfRole(with->doc, FieldRole::Message);
    QCOMPARE(msg, 3);
    QCOMPARE(columnOfRole(with->doc, FieldRole::Logger), 4);

    for (WrapRig *rig : {with.get(), without.get()}) {
        LogView &view = *rig->view;
        fixColumns(view, msg, kSection, kOther);
        view.setWrapMode(LogView::WrapMode::AlwaysOn);
        settleRemeasure();
        view.measureBlockOfRecord(0);
    }
    QVERIFY2(with->view->estimatedGeometry().recordHeightLines(0) >= 3,
             "the message did not wrap; nothing here is being tested");

    const int lh = with->view->lineHeight();
    const int end = 3 * kOther + kSection; // the message column's right-hand divider
    QCOMPARE(with->view->header()->sectionViewportPosition(4), end);
    const QImage a = renderViewport(*with->view);
    const QImage b = renderViewport(*without->view);
    QCOMPARE(differingPixels(a, b, QRect(end, 0, a.width() - end, lh)), 0);
    QVERIFY2(differingPixels(a, b, QRect(end - kSection, 0, kSection, lh)) > 0,
             "the two rigs render alike inside the message column too: nothing is drawn");
}

// The residual, and the reason the paint clips rather than merely laying out narrower.
// The wrap width has a floor of kMinWrapCols characters (bugs.md 11), so a section
// narrower than that is still MEASURED at the floor — and what is measured at the floor
// would be drawn at the floor, back over the column after it. It is clipped at the
// divider instead, which loses the tail of each line: there is nothing to scroll
// sideways to here, since scrolling right reveals the next column and not more message
// (SPEC.md §5). Nothing outside the section, in either case.
void TestLogView::aMessageColumnNarrowerThanTheWrapFloorIsCutAtItsDivider()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    constexpr int kSection = 40; // well under kMinWrapCols characters at any size
    std::unique_ptr<WrapRig> with = buildRig(makeMessageLog(true, 6, 500), kTailMessagePattern);
    std::unique_ptr<WrapRig> without = buildRig(makeMessageLog(true, 6, 2), kTailMessagePattern);
    QVERIFY(with && without);

    for (WrapRig *rig : {with.get(), without.get()}) {
        LogView &view = *rig->view;
        const int msg = columnOfRole(rig->doc, FieldRole::Message);
        fixColumns(view, msg, kSection, 110);
        view.setWrapMode(LogView::WrapMode::AlwaysOn);
        view.header()->moveSection(view.header()->visualIndex(msg), 0);
        settleRemeasure();
        view.measureBlockOfRecord(0);
    }
    LogView &view = *with->view;
    QVERIFY2(view.messageWrapWidth() > kSection,
             "the section already clears the floor; the clip is not being exercised");

    const int lh = view.lineHeight();
    const QImage a = renderViewport(view);
    const QImage b = renderViewport(*without->view);
    QCOMPARE(differingPixels(a, b, QRect(kSection, 0, a.width() - kSection, lh)), 0);
    QVERIFY2(differingPixels(a, b, QRect(0, 0, kSection, lh)) > 0,
             "nothing of the message is drawn at all");
}

// The other side of the same rule, and the one that must not move: while the message IS
// the last visible column it goes on being laid out to the right edge of the viewport
// whatever its section width, and goes on being drawn out there. There is nothing after
// it to draw over, and the width it wraps in is the whole of what "always on" means.
void TestLogView::aMessageColumnThatIsLastStillWrapsToTheViewportEdge()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    constexpr int kSection = 300;
    constexpr int kOther = 110;
    std::unique_ptr<WrapRig> with = buildRig(makeMessageLog(true, 6, 500), kTailMessagePattern);
    std::unique_ptr<WrapRig> without = buildRig(makeMessageLog(true, 6, 2), kTailMessagePattern);
    QVERIFY(with && without);

    for (WrapRig *rig : {with.get(), without.get()}) {
        LogView &view = *rig->view;
        fixColumns(view, columnOfRole(rig->doc, FieldRole::Message), kSection, kOther);
        view.setWrapMode(LogView::WrapMode::AlwaysOn);
        settleRemeasure();
        view.measureBlockOfRecord(0);
    }
    LogView &view = *with->view;
    const int msg = columnOfRole(with->doc, FieldRole::Message);
    const int origin = 4 * kOther;
    QCOMPARE(view.header()->sectionViewportPosition(msg), origin);
    QCOMPARE(view.messageWrapWidth(), view.viewport()->width() - origin);
    QVERIFY2(view.messageWrapWidth() > view.header()->sectionSize(msg),
             "the section already fills the viewport; the two widths are the same number");

    const int lh = view.lineHeight();
    const QImage a = renderViewport(view);
    const QImage b = renderViewport(*without->view);
    // Past its own divider and still the message's, because nothing else is there.
    QVERIFY2(differingPixels(a, b, QRect(origin + kSection, 0, a.width() - origin - kSection, lh)) > 0,
             "the last column no longer wraps into the space after it");
}

// Hiding the message column from the header menu. Nothing else measures the message, so
// with the column off there is no width-dependent height left: every record is its own
// physical line count, and the scroll space shrinks with it. It used to keep the wrapped
// heights and draw one line of fields followed by three empty rows, per record, for ever,
// with the scrollbar still spanning the lines nothing was in.
void TestLogView::aHiddenMessageColumnGivesEveryRecordItsPhysicalHeight()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");

    constexpr int kRecords = 100;
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, kRecords), qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.size(), kRecords);

    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(880, 400);
    settleLayout(view);

    const int msg = view.header()->count() - 1;
    aimWrapWidth(view, 200, 4);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    settleRemeasure();
    view.measureBlockOfRecord(0);

    const int lh = view.lineHeight();
    const int rows = view.viewport()->height() / lh;
    if (rows < 4)
        QSKIP("this font's line pitch leaves too few rows in the viewport to read");
    QVERIFY(rows < kRecords);
    const int wrapped = view.estimatedGeometry().recordHeightLines(0);
    QVERIFY2(wrapped >= 3, "the message did not wrap; hiding it would change nothing");
    const int wrappedRange = view.verticalScrollBar()->maximum();
    QVERIFY(wrappedRange > kRecords);

    const int origin = view.header()->sectionViewportPosition(msg);
    const QRect fields(0, 0, origin, rows * lh);
    QVERIFY2(inkedRows(renderViewport(view), fields, lh) < rows,
             "the records are not wrapped: every row already carries a field");

    view.header()->setSectionHidden(msg, true);
    settleRemeasure();

    // Every record is one physical line now, so the line space is the record count.
    QCOMPARE(view.verticalScrollBar()->maximum(), kRecords - rows);
    QCOMPARE(inkedRows(renderViewport(view), fields, lh), rows);

    // And putting it back is putting it back.
    view.header()->setSectionHidden(msg, false);
    settleRemeasure();
    view.measureBlockOfRecord(0);
    QCOMPARE(view.estimatedGeometry().recordHeightLines(0), wrapped);
    QCOMPARE(view.verticalScrollBar()->maximum(), wrappedRange);
}

// --- a record's height is MEASURED, glyph by glyph (bugs.md 21, 22) ------------
//
// The height model was `ceil(chars / cols)`, one column count for the whole view, which
// assumes every glyph is drawn at the primary face's advance. Two kinds of character are
// not. A character the fixed-pitch face does not carry resolves through a FALLBACK face —
// Han, Kana, Hangul and emoji advance 1.53x to 1.77x the Latin advance at the reference
// face — and a character whose INK OVERHANGS its advance breaks a line one place earlier
// than any width-over-advance arithmetic predicts, because QTextLine's break test allows
// for the last glyph's right bearing ('W' at 15 of the 27 point sizes here, 'x' at 7 pt).
// Either way the record was given fewer rows than its text needs and drawn into them, and
// a QTextLayout clipped at a rect draws no ellipsis — the same silence entry 17 had.
//
// It is a greedy fill over per-codepoint metrics now (WrapMetrics), so the claim below is
// the direct one: the model's row count is the layout's, and every one of those rows
// carries ink.

namespace {

// The display lines a QTextLayout actually places for `text` at `width`, in AlwaysOn's own
// wrap mode and through the same '\t'-for-blank substitution the paint makes. This is the
// ground truth the model is held against; nothing here restates the model's arithmetic.
int laidOutLines(const QString &text, const QFont &f, int width)
{
    int total = 0;
    for (const QStringView &paragraph : QStringView(text).split(QLatin1Char('\n'))) {
        QString s = paragraph.toString();
        s.replace(QLatin1Char('\t'), QLatin1Char(' '));
        QTextLayout layout(s, f);
        QTextOption option;
        option.setWrapMode(QTextOption::WrapAnywhere);
        layout.setTextOption(option);
        layout.beginLayout();
        int n = 0;
        while (true) {
            QTextLine line = layout.createLine();
            if (!line.isValid())
                break;
            line.setLineWidth(width);
            ++n;
        }
        layout.endLayout();
        total += qMax(1, n);
    }
    return qMax(1, total);
}

// What the height model USED to answer: ceil(chars / cols) per paragraph, with cols the
// floored division of the wrap width by the primary face's own advance. Written out here
// and nowhere in src/ any more, because a regression case for a model that has been
// replaced has to be able to say what the replaced one said.
int flooredDivisionLines(const QString &text, const QFont &f, int width)
{
    const qreal advance = qMax(qreal(1), QFontMetricsF(f).horizontalAdvance(QLatin1Char('0')));
    const int cols = qMax(LogView::kMinWrapCols, qFloor(width / advance));
    int lines = 0;
    for (const QStringView &paragraph : QStringView(text).split(QLatin1Char('\n'))) {
        const int chars = int(paragraph.size());
        lines += chars <= cols ? 1 : (chars + cols - 1) / cols;
    }
    return qMax(1, qMin(lines, int(RecordIndex::kDisplayLineCap)));
}

// A point size and a wrap width at which the OLD model loses a line of `text` — it counts
// fewer rows than the layout places — searched rather than written down, because which
// sizes a face's advances go wrong at is the face's business and the reference face is not
// the only one this runs on. Returns false where the resolved face makes the case
// impossible, which is what the box-glyph font of a runner with no font database does:
// every glyph one advance, and nothing for the count to be wrong about.
bool findLostLineSetup(const QString &text, int &pointSize, int &wrapWidth, int &lines)
{
    // The shipped size first and the rest after it, the order
    // aPointSizeWhereTheAdvanceIsTruncated() searches in and for the same reason: where the
    // ordinary size reproduces the defect, that is the case worth reporting on a failure.
    QVector<int> sizes;
    for (int pt = 9; pt <= kMaxLogFontPointSize; ++pt)
        sizes.append(pt);
    for (int pt = kMinLogFontPointSize; pt < 9; ++pt)
        sizes.append(pt);
    for (int pt : sizes) {
        QFont f = monospaceFont();
        f.setPointSize(pt);
        const QFontMetricsF fm(f);
        const qreal advance = qMax(qreal(1), fm.horizontalAdvance(QLatin1Char('0')));
        // Only the widths that can put this text on between two rows and a viewport's
        // worth of them are worth laying out — the text's own natural width bounds them
        // from both ends — because this runs per probe per size and a layout is not free.
        const qreal natural = fm.horizontalAdvance(text);
        const int rows = qMax(2, qMin(6, 300 / qMax(1, qCeil(fm.height()))));
        const int first = qMax(qCeil(LogView::kMinWrapCols * advance), int(natural / rows) - 4);
        const int last = qMin(820, int(natural) + 4);
        for (int width = first; width <= last; ++width) {
            const int real = laidOutLines(text, f, width);
            if (real <= 1)
                break; // wider still only ever fits it on one line
            if (real * qCeil(fm.height()) > 300)
                continue; // the band has to fit a modest viewport
            if (flooredDivisionLines(text, f, width) >= real)
                continue;
            pointSize = pt;
            wrapWidth = width;
            lines = real;
            return true;
        }
    }
    return false;
}

// One record carrying `message`, in the pattern every case in this file opens with.
QByteArray makeRecordWithMessage(const QString &message)
{
    return QByteArray("2026-07-21 14:32:05,123 [main] INFO  net.socket - ") + message.toUtf8()
           + "\n";
}

QString repeated(char32_t cp, int n)
{
    QString s;
    s.reserve(n * 2);
    for (int i = 0; i < n; ++i)
        s += QString::fromUcs4(&cp, 1);
    return s;
}

// Open one record of `message` under Always On at `pointSize`, with the message column
// exactly `wrapWidth` px wide, and hand back the rendered viewport with the band the
// record was drawn into. Everything the cases below share.
struct WrappedRender
{
    QImage image;
    QRect band;
    QColor fill;
    int modelLines = 0;
};

void renderOneWrappedRecord(LogView &view, int pointSize, int wrapWidth, WrappedRender &out)
{
    view.resize(1000, 600);
    settleLayout(view);
    zoomTo(view, pointSize);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    putMessageOriginAt(view, wrapWidth);
    // Until the width-change DEBOUNCE has fired, the estimator is still keyed on the old
    // width and measureBlockOfRecord() measures at it — one row, for a record that wraps
    // to four at the new one. settleRemeasure()'s fixed 200 ms against a 120 ms timer
    // held on Linux and lost on a loaded macOS runner, so this waits for the thing itself.
    QTRY_COMPARE_WITH_TIMEOUT(view.estimatedGeometry().wrapWidth(), view.messageWrapWidth(), 5000);
    view.measureBlockOfRecord(0);
    out.modelLines = view.estimatedGeometry().recordHeightLines(0);
    out.band = messageBand(view, out.modelLines);
    out.image = renderViewport(view);
    // The band's own fill, sampled past the end of its last line rather than taken from
    // the palette: record 0 may be drawn on the alternating band colour (§7.1).
    out.fill = out.image.pixelColor(out.band.right(), out.band.bottom());
}

} // namespace

// The four shapes of text the old model lost a line of, each at a size and width where it
// did: wide fallback glyphs, a realistic Latin sentence ending in them, an overhanging
// ASCII glyph, and the status emoji a log marks its lines with. Every one of them is given
// the rows the layout places and every one of those rows is drawn into.
void TestLogView::aRecordOfWideOrOverhangingGlyphsIsDrawnWhole()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");
    FontSizeGuard guard;

    struct Probe
    {
        const char *name;
        QString text;
    };
    const QVector<Probe> probes = {
        // bugs.md 21's own case: forty Han characters, which at 9 pt in a 379 px column
        // the layout puts on two lines and ceil(40/52) put on one.
        {"forty Han characters", repeated(0x4E2D, 40)},
        // ...and the realistic form of it, which is what makes it more than a curiosity:
        // an ordinary English sentence that names something in Chinese.
        {"Latin then Han", QStringLiteral("user login failed for ") + repeated(0x4E2D, 30)},
        // bugs.md 22: an ASCII glyph whose ink overhangs its advance, so QTextLine breaks
        // one character before the arithmetic does.
        {"a line of W", QString(54, QLatin1Char('W'))},
        // Kana and Hangul are the same fallback family as Han...
        {"Kana", repeated(0x3042, 40)},
        {"Hangul", repeated(0xD55C, 40)},
        // ...and so, at 1.77x, is an emoji: a log that marks its lines with these is
        // reading ordinary ASCII everywhere else. U+2705 and U+274C are the ones that
        // reach this, and it is worth saying why the emoji BEYOND the BMP are not here:
        // a surrogate pair counted TWO characters by the arithmetic model, which happens
        // to more than pay for the fallback face's wider advance, so it overcounted them
        // and lost nothing. theHeightModelCountsTheLinesTheLayoutPlaces covers them.
        {"status emoji", [] {
             QString s;
             for (int i = 0; i < 6; ++i)
                 s += QString(QChar(0x2705)) + QStringLiteral(" ok ") + QString(QChar(0x274C))
                      + QStringLiteral(" fail ");
             return s;
         }()},
    };

    int exercised = 0;
    for (const Probe &probe : probes) {
        int pt = 0, width = 0, lines = 0;
        if (!findLostLineSetup(probe.text, pt, width, lines))
            continue; // this face draws it at one advance; there was never a line to lose
        ++exercised;

        QTemporaryFile file;
        QVERIFY(writeLog(file, makeRecordWithMessage(probe.text)));
        Document doc;
        QVERIFY2(doc.open(file.fileName(),
                          QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                          Encoding::Utf8, QTimeZone::utc()),
                 qPrintable(doc.lastError()));
        QCOMPARE(doc.index().records.size(), 1);

        LogModel model(&doc);
        LogView view(&doc, &model);
        useKnownPalette(view);
        WrappedRender rendered;
        renderOneWrappedRecord(view, pt, width, rendered);

        const QString where = QStringLiteral("%1 at %2 pt in %3 px")
                                  .arg(QLatin1String(probe.name))
                                  .arg(pt)
                                  .arg(width);
        QCOMPARE(view.messageWrapWidth(), width);
        // The claim, in rows: the model counts what the layout places. Against the old
        // model this is short by at least one, which is exactly how the setup was chosen.
        // What the first non-ASCII codepoint measured, three ways — the numbers a failure
        // here is about, on a leg (macOS) nobody here can run, where it has failed
        // intermittently with the code unchanged.
        QString measured;
        for (const QChar c : probe.text) {
            if (c.unicode() < 0x80 || c.isSurrogate())
                continue;
            const QString one(c);
            QTextLayout layout(one, view.font());
            layout.beginLayout();
            QTextLine line = layout.createLine();
            if (line.isValid())
                line.setLineWidth(1.0e6);
            layout.endLayout();
            measured = QStringLiteral(" [U+%1: metrics %2, layout %3, in primary face %4]")
                           .arg(uint(c.unicode()), 4, 16, QLatin1Char('0'))
                           .arg(QFontMetricsF(view.font()).horizontalAdvance(one))
                           .arg(line.isValid() ? line.naturalTextWidth() : -1.0)
                           .arg(QRawFont::fromFont(view.font()).supportsCharacter(c) ? "yes" : "no");
            break;
        }
        QVERIFY2(rendered.modelLines == lines,
                 qPrintable(QStringLiteral("%1: the record was given %2 rows where the "
                                           "layout places %3%4")
                                .arg(where)
                                .arg(rendered.modelLines)
                                .arg(lines)
                                .arg(measured)));
        QVERIFY2(flooredDivisionLines(probe.text, view.font(), width) < lines,
                 qPrintable(where + QStringLiteral(": the setup no longer reproduces the "
                                                   "arithmetic model's undercount")));

        // And in pixels: every row the record was given carries drawn text, so nothing was
        // clipped away at the fold. This is the half no other kind of test can see — the
        // widget holds the right value throughout and only the rows are wrong.
        const QVector<int> ends =
            lineEnds(rendered.image, rendered.band, view.lineHeight(), lines, rendered.fill);
        for (int i = 0; i < lines; ++i)
            QVERIFY2(ends.at(i) >= 0,
                     qPrintable(QStringLiteral("%1: row %2 of the record is blank")
                                    .arg(where)
                                    .arg(i)));
    }
    if (exercised == 0)
        QSKIP("this face draws every glyph at one advance; no width can lose a line");
}

// The benign direction, which the fix must not buy the other one with: a record whose text
// and its trailing blank both fit is ONE row, not one row and an empty strip under it.
// qCeil()ing the advance was the rejected fix that would have hung such a strip off every
// wrapped record (§7.1.1), and a greedy fill that counted the blank twice would do it here.
void TestLogView::aRecordEndingInASpaceThatFitsGainsNoBlankRow()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is no advance to wrap at");
    FontSizeGuard guard;

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openLog(doc, file, 4), qPrintable(doc.lastError()));
    LogModel model(&doc);
    LogView view(&doc, &model);
    useKnownPalette(view);
    view.resize(1000, 600);
    settleLayout(view);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);

    constexpr int kWidth = 400;
    putMessageOriginAt(view, kWidth);
    settleRemeasure();
    for (int pt = kMinLogFontPointSize; pt <= kMaxLogFontPointSize; ++pt) {
        zoomTo(view, pt);
        const int width = view.messageWrapWidth();
        const int fit = laidOutFit(view.font(), width);
        if (fit < 4)
            continue;
        // Exactly what fits, with the last character a blank: the model must not read the
        // blank as a character that did not fit and open a row for it.
        const QString text = QString(fit - 1, QLatin1Char('a')) + QLatin1Char(' ');
        const WrapMetrics &metrics = view.wrapMetrics();
        QCOMPARE(metrics.linesForParagraph(text, width), 1);
        QCOMPARE(metrics.linesForParagraph(text, width), laidOutLines(text, view.font(), width));
        // And an empty message is still one row, not none.
        QCOMPARE(metrics.recordLines(QString(), width, RecordIndex::kDisplayLineCap), 1);
    }
}

// The whole claim, swept: at every point size the zoom offers, at eight widths apiece, over
// text in nine scripts, the model counts the lines a real QTextLayout places.
//
// The two halves are asserted differently on purpose. NOTHING may be counted SHORT — that
// is the clip, the defect, and it holds for every probe including the ones Qt shapes into
// clusters. Equality holds for the scripts whose characters are laid out one glyph each,
// which is every script a log is realistically written in; where Qt reorders, ligates or
// stacks marks (Arabic, Devanagari, Thai, Hebrew, ZWJ emoji) a per-codepoint walk
// necessarily counts the parts separately, and so does a line with a space in it, where
// QTextLine absorbs the blank at a break rather than carrying it to the next row. Both are
// overcounts: a row the record does not fill, never a row of text that is not there.
void TestLogView::theHeightModelCountsTheLinesTheLayoutPlaces()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts resolve on this platform; there is nothing to lay text out with");

    struct Probe
    {
        const char *name;
        QString text;
        bool exact; // false where Qt shapes the text into something other than one glyph
                    // per codepoint, and the walk may only be held to "not short"
    };
    const QVector<Probe> probes = {
        {"digits", QString(160, QLatin1Char('0')), true},
        {"overhanging W", QString(160, QLatin1Char('W')), true},
        {"narrow i", QString(160, QLatin1Char('i')), true},
        {"mixed ASCII", QStringLiteral("GET/api/v1/orders?page=3;status=500;thread-7;id=8823;"
                                       "took=142ms;retry;OutOfMemoryError;"), true},
        {"Han", repeated(0x4E2D, 90), true},
        {"Kana", repeated(0x3042, 90), true},
        {"Hangul", repeated(0xD55C, 90), true},
        // Not exact, and the reason is the FONT DATABASE rather than the model: where the
        // face has no emoji at all, Qt draws an astral codepoint as its two surrogates and
        // the model measures the pair as one thing. That is a difference about what a
        // glyph IS, and only on a runner with no fonts (CLAUDE.md); the not-short claim
        // holds there as everywhere.
        {"emoji", repeated(0x1F600, 60), false},
        {"Latin and Han", QStringLiteral("user-login-failed-for-") + repeated(0x4E2D, 60), true},
        {"Cyrillic", repeated(0x0416, 120), true},
        {"a message with blanks", QStringLiteral("connection reset by peer on socket 42 while "
                                                 "flushing the buffer for tenant 771 "), false},
        {"Arabic", QStringLiteral("مرحبا بالعالم هذا اختبار طويل جدا لسطر النص العربي "), false},
        {"Devanagari", QStringLiteral("नमस्ते दुनिया यह एक लंबी पंक्ति है "), false},
        {"Thai", QStringLiteral("สวัสดีชาวโลกนี่คือบรรทัดยาว "), false},
        {"Hebrew", QStringLiteral("שלום עולם זו שורה ארוכה מאוד "), false},
        {"a ZWJ family", QString::fromUcs4(U"\U0001F468‍\U0001F469‍\U0001F467").repeated(12),
         false},
        {"a flag", QString::fromUcs4(U"\U0001F1EF\U0001F1F5").repeated(20), false},
        {"an fi ligature", QStringLiteral("fi").repeated(60) + QString::fromUcs4(U"ﬁ").repeated(20),
         false},
        {"combining marks", QStringLiteral("éàô").repeated(30), false},
        {"a tab-indented trace",
         QStringLiteral("\tat com.example.Service.run(Service.java:42)\n"
                        "\tat com.example.Worker.loop(Worker.java:9)"),
         false},
    };

    for (int pt = kMinLogFontPointSize; pt <= kMaxLogFontPointSize; ++pt) {
        QFont f = monospaceFont();
        f.setPointSize(pt);
        WrapMetrics metrics;
        metrics.setFont(f);
        const qreal advance = qMax(qreal(1), QFontMetricsF(f).horizontalAdvance(QLatin1Char('0')));
        const int floorWidth = qCeil(LogView::kMinWrapCols * advance);
        for (int step = 0; step < 8; ++step) {
            const int width = floorWidth + step * 53 + step * step * 29;
            for (const Probe &probe : probes) {
                const int model =
                    metrics.recordLines(probe.text, width, RecordIndex::kDisplayLineCap);
                const int real = qMin<int>(RecordIndex::kDisplayLineCap,
                                           laidOutLines(probe.text, f, width));
                const QString where = QStringLiteral("%1 at %2 pt in %3 px: model %4, layout %5")
                                          .arg(QLatin1String(probe.name))
                                          .arg(pt)
                                          .arg(width)
                                          .arg(model)
                                          .arg(real);
                QVERIFY2(model >= real, qPrintable(where + QStringLiteral(" — a line is CLIPPED")));
                if (probe.exact)
                    QVERIFY2(model == real, qPrintable(where));
            }
        }
    }
}

// --- a long line, and a long record (SPEC.md §5) -----------------------------
//
// With wrapping off a message line used to be elided at its section, and the sideways
// range stopped at the header's length — so where the message was the last column the
// rest of a long line was somewhere no scrolling could reach. Where the message is last
// it now runs on and the range follows the widest line painted. Where a column follows it
// there is nowhere to scroll to and the section edge stands.

namespace {

QString recordOfLength(int chars)
{
    QString msg = QStringLiteral("head ");
    while (msg.size() < chars - 4)
        msg += QStringLiteral("abcdefghij");
    msg.truncate(chars - 4);
    msg += QStringLiteral("TAIL");
    return msg;
}

bool openOne(Document &doc, QTemporaryFile &file, const QByteArray &bytes)
{
    if (!file.open())
        return false;
    file.write(bytes);
    file.flush();
    return doc.open(file.fileName(),
                    QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                    Encoding::Utf8, QTimeZone::utc());
}

QByteArray recordLine(int second, const QString &message)
{
    return "2026-07-21 14:32:" + QByteArray::number(second).rightJustified(2, '0')
           + ",000 [main] INFO  net.socket - " + message.toUtf8() + '\n';
}

// Whether any pixel of `rect` in `img` is not the row's ground colour at its own top-left.
bool inked(const QImage &img, const QRect &rect)
{
    const QRect r = rect.intersected(img.rect());
    if (r.isEmpty())
        return false;
    const QRgb ground = img.pixel(r.topLeft());
    for (int y = r.top(); y <= r.bottom(); ++y)
        for (int x = r.left(); x <= r.right(); ++x)
            if (img.pixel(x, y) != ground)
                return true;
    return false;
}

struct Drawn
{
    QStringList texts;
    int italicRuns = 0;
};

Drawn drawnOnce(LogView &view)
{
    CountingDevice device(view.viewport()->size());
    view.viewport()->render(&device, QPoint(), QRegion(), QWidget::DrawWindowBackground);
    return Drawn{device.m_engine.texts, device.m_engine.italicRuns};
}

bool anyContains(const QStringList &texts, const QString &needle)
{
    for (const QString &t : texts)
        if (t.contains(needle))
            return true;
    return false;
}

} // namespace

void TestLogView::aLongUnwrappedLineIsReachedBySidewaysScrollingWhereTheMessageIsLast()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    const QString longMsg = recordOfLength(1500);
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openOne(doc, file, recordLine(1, longMsg) + recordLine(2, QStringLiteral("short"))),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 300);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));

    const int message = columnOfRole(doc, FieldRole::Message);
    QVERIFY(message >= 0);
    QHeaderView *header = view.header();
    const int lineWidth = view.fontMetrics().horizontalAdvance(model.cellText(0, message));
    QVERIFY2(lineWidth > header->sectionSize(message) + view.viewport()->width(),
             "the line has to be longer than the section for this to test anything");

    renderViewport(view); // the range follows what has been PAINTED
    QTRY_VERIFY(view.unwrappedContentWidth() >= lineWidth);

    // The sideways range reaches the END of the line, not the end of the header.
    QScrollBar *h = view.horizontalScrollBar();
    QTRY_VERIFY2(h->maximum() + view.viewport()->width()
                     >= header->sectionPosition(message) + lineWidth,
                 qPrintable(QStringLiteral("range %1 + %2 against a line ending at %3")
                                .arg(h->maximum()).arg(view.viewport()->width())
                                .arg(header->sectionPosition(message) + lineWidth)));
    QVERIFY(h->maximum() + view.viewport()->width() > header->length());

    // And scrolling there SHOWS it: the header follows the bar past its own length, and
    // the last stretch of the viewport on that row carries ink.
    h->setValue(h->maximum());
    QCOMPARE(header->offset(), h->value());
    const QImage img = renderViewport(view);
    const int lh = view.lineHeight();
    QVERIFY2(inked(img, QRect(view.viewport()->width() - 120, 0, 100, lh)),
             "scrolled to the end of the range and the line was not drawn there");

    // Nothing was cut, so there is nothing for a tooltip to add.
    h->setValue(0);
    const QPoint at(header->sectionViewportPosition(message) + 2, lh / 2);
    QVERIFY(tooltipAt(view.viewport(), at).isNull());

    // A line past the bound IS still cut, and says so on hover.
    QTemporaryFile file2;
    Document doc2;
    const QString huge = recordOfLength(LogView::kMaxUnelidedChars + 500);
    QVERIFY2(openOne(doc2, file2, recordLine(1, huge)), qPrintable(doc2.lastError()));
    LogModel model2(&doc2);
    LogView view2(&doc2, &model2);
    view2.setWrapMode(LogView::WrapMode::Off);
    view2.resize(700, 300);
    renderViewport(view2);
    const QPoint at2(view2.header()->sectionViewportPosition(message) + 2, lh / 2);
    QCOMPARE(tooltipAt(view2.viewport(), at2), model2.cellText(0, message));
    QToolTip::hideText();
}

void TestLogView::aLongUnwrappedLineIsStillCutWhereAColumnFollowsTheMessage()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    QTemporaryFile file;
    Document doc;
    QVERIFY2(openOne(doc, file, recordLine(1, recordOfLength(1500))), qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(700, 300);

    const int message = columnOfRole(doc, FieldRole::Message);
    QHeaderView *header = view.header();
    header->moveSection(header->visualIndex(message), 0);
    renderViewport(view);
    QCoreApplication::processEvents();

    // Scrolling right would reveal the next column, not more message, so the range is the
    // header's and nothing grew it.
    QCOMPARE(view.unwrappedContentWidth(), 0);
    QCOMPARE(view.horizontalScrollBar()->maximum(),
             qMax(0, header->length() - view.viewport()->width()));
    const QPoint at(header->sectionViewportPosition(message) + 2, view.lineHeight() / 2);
    QCOMPARE(tooltipAt(view.viewport(), at), model.cellText(0, message));
    QToolTip::hideText();
}

// SPEC.md §5 promised "an indicator" on a record past the 100-line display cap for longer
// than the cap has existed, and none was drawn: the table simply stopped. The last row now
// says how many lines are not shown, in italic — the run that is asserted, since the
// sentence itself is translated prose.
void TestLogView::aRecordPastTheDisplayCapSaysHowMuchIsNotShown()
{
    QString body = QStringLiteral("first");
    for (int k = 1; k < 150; ++k)
        body += QStringLiteral("\ncont-%1").arg(k, 3, 10, QLatin1Char('0'));
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openOne(doc, file, recordLine(1, body) + recordLine(2, QStringLiteral("after"))),
             qPrintable(doc.lastError()));
    QCOMPARE(doc.index().records.at(0).lineCount, quint16(150));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.setWrapMode(LogView::WrapMode::Off);
    view.resize(900, (RecordIndex::kDisplayLineCap + 4) * view.lineHeight() + 40);

    QVERIFY(view.recordIsCut(0));
    QVERIFY(!view.recordIsCut(1));

    const Drawn d = drawnOnce(view);
    // Rows 1..99 hold content; the 100th belongs to the sentence.
    QVERIFY(anyContains(d.texts, QStringLiteral("cont-098")));
    QVERIFY2(!anyContains(d.texts, QStringLiteral("cont-099")),
             "the cut record drew its 100th line where the indicator belongs");
    QCOMPARE(d.italicRuns, 1);
    QVERIFY2(anyContains(d.texts, QString::number(150 - 99)),
             "the indicator did not say how many lines are not shown");

    // And the whole of it is still there to be had.
    const QString whole = view.recordText(0);
    QVERIFY(whole.contains(QStringLiteral("cont-149")));
    QCOMPARE(whole.count(QLatin1Char('\n')), 149);
}

void TestLogView::aWrappedRecordPastTheDisplayCapSaysSoToo()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no fonts available to this platform plugin; nothing measures");

    // One line, long enough that a narrow column wraps it far past the cap.
    QTemporaryFile file;
    Document doc;
    QVERIFY2(openOne(doc, file, recordLine(1, recordOfLength(20000))
                                    + recordLine(2, QStringLiteral("short"))),
             qPrintable(doc.lastError()));

    LogModel model(&doc);
    LogView view(&doc, &model);
    view.resize(900, (RecordIndex::kDisplayLineCap + 4) * view.lineHeight() + 40);
    view.setWrapMode(LogView::WrapMode::AlwaysOn);
    renderViewport(view);
    settleRemeasure(); // the debounced resize is what re-keys the estimator to this width
    view.measureBlockOfRecord(0);
    QCOMPARE(view.estimatedGeometry().recordHeightLines(0), int(RecordIndex::kDisplayLineCap));

    QVERIFY(view.recordIsCut(0));
    QVERIFY(!view.recordIsCut(1));
    QCOMPARE(drawnOnce(view).italicRuns, 1);

    // A record that fits draws no sentence at all.
    QTemporaryFile file2;
    Document doc2;
    QVERIFY2(openOne(doc2, file2, recordLine(1, recordOfLength(300))), qPrintable(doc2.lastError()));
    LogModel model2(&doc2);
    LogView view2(&doc2, &model2);
    view2.resize(900, 400);
    view2.setWrapMode(LogView::WrapMode::AlwaysOn);
    renderViewport(view2);
    QVERIFY(!view2.recordIsCut(0));
    QCOMPARE(drawnOnce(view2).italicRuns, 0);
}

#include "tst_logview.moc"
