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

#pragma once

#include "DensityMap.h"

#include <QList>
#include <QScrollBar>

QT_BEGIN_NAMESPACE
class QTimer;
QT_END_NAMESPACE

namespace loftail {

class Document;
class LogModel;
class LogView;

// The log view's vertical scrollbar, with the density marks drawn INSIDE it
// (SPEC.md §5, ARCHITECTURE.md §7.1.7): where in the WHOLE view the highlighted records
// and the current Find matches sit, in the colour the record itself wears.
//
// It IS the scrollbar rather than a strip beside one, and that is the whole of why the
// marks agree with the thumb. A separate widget cannot line up with a scrollbar: its
// marks are a fraction of its own height while the thumb is a fraction of the GROOVE,
// which a style shortens by an arrow button at each end and which spans the view's top
// viewport margin (the header) that the strip sat below. Both errors are silent, both
// move with the style and the font, and there is no arithmetic that removes them from
// outside the bar — so the bar is where this lives. It is Kate's minimap scrollbar, for
// the same reason Kate has one.
//
// The mapping is then exact by construction rather than by agreement. LogView's scroll
// range is in LINE units and spans 0..total-page with a page-sized thumb, so a record
// whose first line is L has thumb-top fraction L/total — which is precisely
// LogView::scrollFractionOfRow(), the one mapping, shared with the mark placement and
// with the click that jumps there. That fraction is taken of the TRACK (trackRect), not
// of the widget: the widget spans the frame contents, which includes the header row the
// viewport begins below, so a fraction of the widget's height puts every mark and the
// thumb with it a header's height above the row it is pointing at — the same class of
// error being the bar removed two of, arriving from the one direction being the bar
// does not answer by itself.
//
// The thumb carries a CENTRE LINE, level with the middle of the viewport, so a mark can
// be read against what is on screen: a mark on the line is the record in the middle of
// the view. It is placed through the very division and truncation the marks are, which
// is what makes that true to the pixel rather than to within a few of them.
//
// A navigation aid, not a chart (SPEC.md §11 rules out charts and statistics, and this
// counts nothing and reports no quantity): it says "there is an ERROR two thirds of the
// way down" and lets the reader click on it.
//
// The scan behind it is the interesting part and it lives in DensityMap: bounded per
// slice, resumable, and driven from here by a timer that only runs while the bar is on
// screen — a background tab must not scan, or ten open logs are ten scans.
class DensityScrollBar : public QScrollBar
{
    Q_OBJECT

public:
    // `view` is the log table this bar scrolls. Never a digest strip: that view shows a
    // handful of rows and has no vertical scrollbar at all.
    DensityScrollBar(LogView *view, const Document *document, LogModel *model);
    ~DensityScrollBar() override;

    // Wider than a plain scrollbar, because it carries several lanes of marks — measured
    // in the log font's own characters, the unit everything else in the view is measured
    // in (ARCHITECTURE.md §7.1), so it tracks a zoom instead of staying a pixel constant
    // that is fat at 7 pt and a hairline at 30. Never NARROWER than the style's own
    // scrollbar extent: the thumb is still a thumb and has to be draggable.
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

    // The row space was REPLACED — a filter re-apply, a rotation rescan, a run switch.
    // Everything is dropped: a view row now names a different record.
    void rebind();

    // The same row space, resized. Cheap by construction (see DensityMap::setRows), so
    // this is safe on the ingest path.
    void rowsChanged();

    // Those rows' CONTENT moved under an unchanged row space — the trailing record a
    // live log rewrites in place. Both lanes re-scan the buckets holding them and keep
    // everything else; see DensityMap::invalidateRows for why it is a rewind and not a
    // clear. This is the only thing on the ingest path that ever revisits a scanned row.
    void invalidateRows(int firstRow, int lastRow);

    // The highlight rules moved: re-scan the rule lane, keep the find lane.
    void invalidateRules();

    // The Find query moved: re-scan the find lane, keep the rule lane. Kept separate
    // from the rules lane precisely because this fires on every keystroke in the bar.
    void invalidateFind();

    // The line mapping moved (records appended, a wrap-mode change, a font change) so
    // the marks belong at different heights. Repaint only — nothing is rescanned.
    void refresh();

    // Test seam: how much of each lane has been scanned, and whether it finished.
    const DensityMap &map() const { return m_map; }
    // Run the scan to completion now, rather than over the next few frames. For tests
    // and for nothing else: it is exactly the unbounded pass the slicing exists to
    // avoid.
    void scanNowForTests();

    // The band the marks and the thumb are placed in: the rows of the bar that stand
    // level with the VIEWPORT, which begins below the header row and ends at the bar's
    // own bottom. Public for the same reason thumbRect() is — the claim is about where
    // something is drawn, and there is nowhere else to check it.
    QRect trackRect() const;
    // Where the thumb is drawn, in this widget's coordinates. Public because the one
    // claim the design turns on — a mark sits where the thumb that shows that record
    // goes — is only checkable against it.
    //
    // Where kMinThumbPx stretches it, the stretch is split EQUALLY above and below the
    // band the viewport really shows, so the centre line stays at the thumb's centre.
    // Anchored at its top instead, a floored thumb's middle sits several pixels below
    // what the reader is actually looking at on every long log.
    QRect thumbRect() const;
    // The row of the thumb's centre line: level with the line painted under the middle
    // of the viewport, placed through LogView::scrollFractionOfLine and truncated
    // exactly as a mark's top is (bandOf), so the mark of the record in the middle of
    // the view is the one the line crosses — on the same pixel, not merely near it.
    // Public for the same reason thumbRect() is.
    int centreLineY() const;
    // Where the marks of one highlight rule are drawn, and where a find match is. Null
    // when that rule has nothing in this log (a colour with no records gets no width) or
    // when Find is not armed. Public because the columns are the answer to "a lone mark
    // must not be covered by a commoner one", and a rendered pixel is where that shows.
    QRect ruleColumnRect(int ruleIndex) const;
    QRect findColumnRect() const;

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;
    // The scan runs only while the bar can be seen. A tab in the background is not
    // being read, and its scan would be competing with the one that is.
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    // One column of marks: which classes it draws, and where it sits across the bar.
    //
    // A column per colour is what keeps a single ERROR line among ten thousand WARNs
    // visible. With one shared column the two fight for the same pixels twice over —
    // once in the map, where a bucket of a big log covers thousands of rows, and once in
    // the paint, where a mark is never thinner than kMinMarkPx and so spills over its
    // neighbours — and the loser disappears from the bar entirely. Given a column each
    // neither can cover the other, and the horizontal position says which rule it was.
    struct MarkColumn {
        DensityMap::Marks classes = DensityMap::kNone;
        int x = 0;
        int width = 0;
        // Which lane this column draws. A flag rather than "the last column is the find
        // one": the find column is not appended at all when there is no room for it, and
        // a positional rule would then read the quietest rules' column as the find lane.
        bool find = false;
    };

    void syncRows();
    void startScanning();
    void scanSlice();
    bool findArmed() const;
    // The columns across the bar: one per highlight rule that has anything in this log,
    // plus the find lane's when Find is armed, laid out with equal margins either side so
    // the marks sit CENTRED in the bar rather than packed against one edge. Where there
    // is not room for a column per rule the tail of them share the last column, resolved
    // per pixel by severity.
    //
    // While the rule lane's scan is still running the allocation also takes in every
    // rule that could still turn up (candidateRuleMask), and it collapses back to what
    // was actually found when the lane completes. Allocating from the found set alone
    // re-lays the columns out each time the scan meets a new colour, so on a large log
    // the marks slide sideways under the reader for the length of the scan — and before
    // the first mark is found there are no columns at all, so there is nothing to wash.
    // This is the find lane's own rule (a column on the query being ARMED, not on its
    // having matched) applied to the lane that scans; the collapse at the end is what
    // keeps "a colour with nothing in this log gets no width" true of the settled bar.
    QList<MarkColumn> layoutColumns() const;
    // Paint one column's marks, resolving per PIXEL rather than per bucket: several
    // buckets land on one pixel row on any large log, and each one's kMinMarkPx floor
    // spills onto its neighbours, so painting them in bucket order lets whichever comes
    // last win. The lowest class wins instead, which is the loudest rule.
    void paintColumn(QPainter &painter, const MarkColumn &column, DensityMap::Lane lane,
                     const QColor *fixed) const;
    // Wash over the part of one column its lane's scan has not reached yet. An unmarked
    // pixel means two different things while a scan is running — "nothing here" and
    // "not looked at yet" — and on a big log the second is most of the bar for several
    // seconds, so the bar reads as a settled answer that keeps changing. The wash says
    // which part is still a question, and it recedes as the scan converges: nothing is
    // drawn once the lane is complete, so a finished bar carries no chrome at all.
    // Per COLUMN and per lane, because the two lanes converge at wildly different rates
    // — the rule lane compares integers and the find lane decodes every column of every
    // record — so one wash over the whole bar would report the slower lane's progress
    // about the faster one's marks.
    void paintUnscanned(QPainter &painter, const MarkColumn &column,
                        DensityMap::Lane lane) const;
    // The classes the rule lane could still turn up: every enabled rule carrying this
    // model's action and matching on something. A class with nothing found YET is not a
    // class with nothing in the log, so while the scan is running the columns are
    // allocated from this as well as from what has been found — see layoutColumns().
    DensityMap::Marks candidateRuleMask() const;
    // The colour a rule's marks are drawn in: its background where it sets one, its
    // foreground where it sets only that, and the theme's text where it sets neither —
    // a rule that colours nothing can still be the reason a record matters.
    QColor markColour(int ruleIndex) const;
    // Where bucket `bucket` starts and ends down the bar, in widget pixels. `track` is
    // passed in rather than asked for: it costs a walk up the parent chain and this runs
    // once per bucket per column, which is thousands of times per repaint.
    void bandOf(int bucket, const QRect &track, int &top, int &bottom) const;
    // The scroll range as the thumb geometry sees it: total lines, which is
    // (maximum - minimum) + pageStep, never less than 1.
    qint64 spanLines() const;
    // The EXACT band the viewport shows, in track pixels from the track's top: before
    // any kMinThumbPx floor, and so not necessarily where the thumb is drawn.
    qreal exactThumbTopF() const;
    qreal exactThumbHeightF() const;
    // Scroll so that the exact band's top lands at `topPx` (widget coordinates). It
    // inverts exactThumbTopF and NOT the drawn top: the drawn thumb is padded around the
    // exact band and clamped at both ends, so inverting it would make a grab jump by the
    // padding. Goes through setSliderPosition, which is what makes this the user
    // scrolling — follow detaches here exactly as it does on any other scrollbar drag.
    void scrollToExactTop(qreal topPx);

    LogView        *m_view = nullptr;
    const Document *m_document = nullptr;
    LogModel       *m_model = nullptr;
    DensityMap m_map;
    QTimer   *m_scanTimer = nullptr;
    // Set between a press and its release. QScrollBar's own press handling is bypassed
    // for the left button: on a minimap a click means "go there", not "page down".
    bool  m_dragging = false;
    // From the pointer to the EXACT band's top (see scrollToExactTop), not the drawn one.
    qreal m_dragOffset = 0;
};

} // namespace loftail
