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

#include "CompileError.h"
#include "Decoder.h"
#include "Encoding.h"
#include "Filter.h"
#include "FilteredIndex.h"
#include "Highlight.h"
#include "LogFormat.h"
#include "LogSource.h"
#include "RecordIndex.h"
#include "TimeDisplay.h"

#include <QString>
#include <QTimeZone>
#include <QVector>

#include <limits>
#include <memory>

namespace loftail {

class RotationHistory;

class IFormatProvider;

// Why a document is waiting. The four read differently to a user and must not be
// conflated: one log has never existed, one was being read a moment ago, one is sitting
// there in plain sight with its permissions against us, and one is under a folder that
// does not exist. Saying the wrong one sends the reader looking in the wrong place
// (SPEC.md §3), which is exactly what a file with mode 000 used to do — it reported
// itself as one that had not appeared yet — and what a mistyped directory did, sending
// somebody to look for a file in a tree that was not there to look in.
enum class WaitCause {
    NotYet,      // it has not been written yet, or the host holding it is unreachable
    Gone,        // it was open and has been deleted
    NoAccess,    // it is there and this process may not read it
    NoDirectory, // the folder that would hold it is not there either
};

// The user-facing sentence for a waiting document, e.g.
//   "app.log has not appeared yet"      /  "app.log is no longer there"
// Uses logSourceDisplayName(), so a remote or archived log names itself the same way
// it does in a tab title.
QString waitingForText(const QString &path, WaitCause cause);

// Which of the four `path` deserves, given what an ABSENCE would mean here: NotYet for
// a log that has never been read, Gone for one that was open a moment ago. An
// unreadable log is NoAccess either way, and one whose folder is not there is
// NoDirectory either way, because in both cases the sentence about whether the FILE
// exists is the wrong thing to be saying. Non-blocking — logSourcePresence() is an
// attribute query, and optimistic for a remote address, which therefore never reads as
// anything but the caller's own `whenAbsent`.
WaitCause waitCauseFor(const QString &path, WaitCause whenAbsent);

// All per-file state for one open log (invariant #7, ARCHITECTURE.md §12). The
// main window holds a std::vector<std::unique_ptr<Document>> plus an active
// pointer — a vector of length one today, multi-file later — and NOTHING outside
// a Document may hold per-file state (no singletons, no "current file" global).
//
// M2a scope: Document owns the source, format, decoder, zones, and index, and can
// build the index synchronously. Moving indexing to a worker thread with batched
// model updates is M2b; the split is deliberate (PLAN.md).
class Document
{
public:
    Document();
    ~Document();

    Document(const Document &) = delete;
    Document &operator=(const Document &) = delete;

    // Open `path`, obtain the LogFormat from `provider`, resolve the encoding, and
    // build the index synchronously. Returns false ONLY when the file cannot be
    // opened AND cannot be waited for (see isWaiting()). A bad/empty/uncompilable
    // pattern is NOT a failure: the file still
    // opens with unparsed lines as plain text (SPEC.md §4), and the compile error
    // is left in formatError() for the format editor to surface.
    //
    // Routing the pattern through an IFormatProvider (ARCHITECTURE.md §9) is what
    // keeps the pattern string out of Document and everything below it — Document
    // holds only the compiled LogFormat (invariant #3).
    //
    // `requestedEncoding` defaults to Auto (the persisted default is the user's
    // choice, including Auto — §6.1). An invalid `sourceZone` means "infer": the
    // source zone comes from the pattern's date specifier (§5.1).
    //
    // There is deliberately no display argument here. Display is a pure "out"
    // concern with no bearing on indexing (§5.1), so it is set separately via
    // setTimeDisplay() and defaults to "as written".
    bool open(const QString &path,
              IFormatProvider &provider,
              Encoding requestedEncoding = Encoding::Auto,
              const QTimeZone &sourceZone = QTimeZone());

    // Everything open() does EXCEPT running the indexer: open the source, obtain
    // the format, resolve the encoding, and settle the source zone, leaving the
    // index empty. This is the split M2b needs to drive indexing on a worker
    // thread — the controller calls prepare() on the GUI thread (fast), then
    // streams records into index() from a background scan. Returns false only on an
    // unopenable file (see open() for the bad-pattern semantics).
    //
    // `rawPath` is a local path or an ssh:// URL in any accepted spelling; path()
    // afterwards is its normal form, which is what the session stores (M11).
    bool prepare(const QString &rawPath,
                 IFormatProvider &provider,
                 Encoding requestedEncoding = Encoding::Auto,
                 const QTimeZone &sourceZone = QTimeZone());

    // Convenience overloads that build a ManualFormatProvider from a pattern
    // string. They keep the pattern confined to the provider (invariant #3) while
    // giving pattern-string call sites (tests, simple opens) a one-liner.
    bool open(const QString &path,
              QStringView pattern,
              Encoding requestedEncoding = Encoding::Auto,
              const QTimeZone &sourceZone = QTimeZone());
    bool prepare(const QString &path,
                 QStringView pattern,
                 Encoding requestedEncoding = Encoding::Auto,
                 const QTimeZone &sourceZone = QTimeZone());

    // Re-derive Record::timestamp for every record under a new SOURCE zone WITHOUT
    // a rescan (§5.1, invariant #10): record boundaries and byte offsets are
    // unaffected, so this is a pass over the existing index that re-reads only the
    // %d field of each record and re-parses it in `sourceZone`. A no-op when the
    // format has no date field. An invalid `sourceZone` re-infers from the pattern.
    void reparseTimestamps(const QTimeZone &sourceZone);

    // How the timestamp column renders (SPEC.md §4, TimeDisplay.h). Per FILE, so
    // every view of the log agrees. This is free (§5.1): the view reformats from the
    // stored UTC ms on its next repaint and nothing is re-derived.
    void setTimeDisplay(TimeDisplay mode) { m_timeDisplay = mode; recomputeDisplayZone(); }
    TimeDisplay timeDisplay() const { return m_timeDisplay; }
    // Which format the wall-clock modes render in (TimeDisplay.h). Per FILE, like the
    // mode beside it; nothing to derive, since it moves no zone and no timestamp.
    void setDateStyle(DateStyle style) { m_dateStyle = style; }
    DateStyle dateStyle() const { return m_dateStyle; }

    // The compile outcome of the last prepare(). isError() when the pattern was
    // empty or uncompilable — the file opened as plain text (SPEC.md §4); the
    // dialog reads this to point a caret at the offending offset.
    const CompileError &formatError() const { return m_formatError; }

    const QString &path() const { return m_path; }
    const QString &lastError() const { return m_lastError; }

    // ---- Waiting for a log that is not there (M13, SPEC.md §3, §6.5) ------------
    //
    // A well-formed address that is not currently openable is NOT an error. The
    // Document takes the path, holds an empty index, and waits — for a log that has
    // not been written yet, a host that is down, or a file that was deleted while
    // open. There is no mode and no switch: waiting is a state the document passes
    // through, exactly as an empty file is a file that has not been appended to yet.
    //
    // A waiting document has NO SOURCE when the log is local (nothing stale is held
    // and the writer is not pinned) but KEEPS its source when the log is spooled —
    // a SpooledLogSource owns the shared spool, and dropping it would tear down the
    // very fetcher that is retrying. Callers must therefore check isWaiting() rather
    // than source() to ask "is this document showing a log".
    bool isWaiting() const { return m_waiting; }

    // Why, in the user's terms: "…has not appeared yet", "…is no longer there".
    // Empty when not waiting.
    const QString &waitReason() const { return m_waitReason; }

    // What an ABSENCE means for the wait this document is in — NotYet for a log that has
    // never been read, Gone for one that was open a moment ago.
    //
    // Kept so the sentence can be RE-DERIVED as the answer changes, which it does while
    // the wait stands: a folder somebody creates takes a log from "there is no folder X
    // either" to "has not appeared yet", and a permission somebody fixes takes it the
    // other way. Without this the restating would have to guess which of the two bases it
    // was, and guessing wrong turns "is no longer there" into "has not appeared yet"
    // about a log the user was reading a moment ago.
    WaitCause waitWhenAbsent() const { return m_waitWhenAbsent; }

    // DISCONNECTED, BUT STILL SHOWING WHAT IT FETCHED. The other half of "the log is
    // not there": a SPOOLED log whose far end has gone while records of it are already
    // indexed keeps them on screen instead of emptying the tab (SPEC.md §3). The bytes
    // are in the local spool and they are still true — they are what the log said up to
    // the moment the link dropped — so blanking the view destroys the only copy the
    // reader has of a machine they can no longer reach, which is the one moment they
    // most want to read it.
    //
    // Distinct from isWaiting() and never both at once: a waiting document has nothing
    // to show and says so in place of the records, a stale one has records and says so
    // beside them. Which of the two a vanished spooled log becomes is decided by
    // LiveController, on whether there is anything cached to keep.
    //
    // Nothing else about the document changes: the index, the source, the format, the
    // filters and the runs are all exactly as they were, and every read still comes out
    // of the spool. This is a LABEL on an otherwise ordinary document — so no code that
    // reads records needs to know about it, and none does.
    bool isStale() const { return m_stale; }

    // Why, in the transport's own words — "Lost the connection to prod-web —
    // reconnecting…". Empty when not stale.
    const QString &staleReason() const { return m_staleReason; }

    // False until the format and encoding have been resolved against REAL BYTES. A
    // document that opened into waiting has neither — there was nothing to sample — and
    // neither has one that opened on an EMPTY file, which is not waiting at all: the log
    // is right there and simply has no lines yet. Both settle through resume(), the
    // first when the log turns up and the second when it is first written to; the
    // caller that notices either is LiveController. Distinct from formatError(), which
    // reports on a pattern that WAS compiled.
    //
    // Nothing may judge a format, persist one, or ask the user about one while this is
    // false: there is nothing to judge it against, and the answer would be a guess the
    // log is then stuck with (SPEC.md §4, ARCHITECTURE.md §6.5).
    bool formatSettled() const { return m_formatSettled; }

    // Enter the waiting state from an open document: drop the index, the runs and the
    // filtered subset, and release the source unless it is spooled (see above). Keeps
    // the format, decoder, zones, filters and highlighters — those are per-file state
    // and the file is coming back (invariant #7). The caller wraps this in a model
    // reset, exactly as it wraps rescan().
    // `whenAbsent` is what an absence MEANS here and is remembered, not rendered: the
    // sentence is the caller's, because a spooled wait's reason is the transport's own
    // words and not derived from a cause at all.
    void enterWaiting(const QString &reason, WaitCause whenAbsent = WaitCause::NotYet);

    // Restate why, WITHOUT re-entering the state. The reason a document waits for is
    // not fixed at the transition: a spooled log opens on "Connecting…" and the worker
    // answers afterwards — refused, host down, no such member — so the sentence on
    // screen has to follow (ARCHITECTURE.md §6.5). This is the whole of that, and it is
    // deliberately NOT enterWaiting(): that clears the index inside a model reset, and
    // a model reset per reason change would drop every view's anchor and selection
    // while nothing about the visible set has moved. It touches m_waitReason and
    // nothing else — not the index, not m_lastError, not the source.
    //
    // No-op when the document is not waiting, so a late tick cannot leave a sentence
    // behind on a document that has since been resumed.
    void restateWaitReason(const QString &reason);

    // Mark the document as disconnected-but-readable, or clear the mark. NO model reset
    // and no index work: nothing about the visible set moves, which is the whole point —
    // the reader keeps their scroll position, their selection and their filters over the
    // records that are already there. Both are idempotent, so the watch tick may call
    // them every time round without churning anything.
    //
    // enterStale() on a WAITING document is refused: the two states are exclusive and a
    // waiting document has no records to be stale about. enterWaiting() clears the mark
    // for the same reason.
    void enterStale(const QString &reason);
    void leaveStale();

    // Leave it: (re)open the source and index it. When the format has never been
    // settled, this is also where encoding detection and the provider run, over the
    // first 64 KB of the bytes that have now arrived — which is the whole reason this
    // takes a provider rather than Document remembering a pattern (invariant #3).
    //
    // OpenPolicy::Reuse, like rescan(): this runs from the watch tick on the GUI
    // thread, so it must never turn into a connect. A spooled document's spool is
    // already live — that is what was doing the waiting.
    //
    // Returns false and stays waiting if the open did not stick (the file appeared
    // and vanished again between the check and the open, which is ordinary).
    //
    // ALSO CALLED ON A DOCUMENT THAT IS NOT WAITING, and that is not a misuse: a log
    // that opened empty is open, readable and settled about nothing, and what it needs
    // when its first bytes arrive is precisely this — reopen, settle the format and the
    // encoding from the sample, re-index from the top. Leaving the waiting state is then
    // a no-op. Do not "tidy" that into an early return for !isWaiting().
    //
    // `scan` says WHO indexes, exactly as reopen() and rescan() are split (and for the
    // same reason). Inline scans here, on the calling thread — the watch tick, which is
    // the GUI thread. Deferred leaves the index EMPTY and the source open, and the caller
    // hands the scan to an IndexController: that is what MainWindow does for a log that
    // comes back from waiting, which is every archived and every remote log's first
    // arrival, because an inline scan of a 40 MB member froze the window for the whole
    // of it with no progress shown, where the same file opened plainly scans on a worker
    // behind a notice. Inline stays the default for owners with no worker to hand to.
    enum class ResumeScan { Inline, Deferred };
    bool resume(IFormatProvider &provider, ResumeScan scan = ResumeScan::Inline);

    LogSource *source() const { return m_source.get(); }

    // Drop every rotation this local log has been continued across, so the next open reads
    // the current file alone — File ▸ Reload's fresh start (SPEC.md §3). Takes effect at the
    // next reopen; a log with no rotation scheme has nothing to drop.
    void resetRotationHistory() { m_rotationHistory.reset(); }
    bool hasRotationHistory() const { return m_rotationHistory != nullptr; }
    const LogFormat &format() const { return m_format; }
    const Decoder &decoder() const { return m_decoder; }
    const RecordIndex &index() const { return m_index; }
    RecordIndex &index() { return m_index; }

    // Filtering (M4, SPEC.md §6). The FilterSet is the per-file filter state
    // (invariant #7); the FilteredIndex is the visible subset the view scrolls over
    // (invariant #6). Mutate filters() then call applyFilters() to recompute the
    // subset. The UI wraps that in a model reset so the view/selection refresh.
    FilterSet &filters() { return m_filters; }
    const FilterSet &filters() const { return m_filters; }
    const FilteredIndex &filtered() const { return m_filtered; }
    // Mutable access for the live-append path (M6): LiveController extends the
    // visible subset in place as records arrive, under the active filter, rather
    // than recomputing it (invariant #1). Not used by the normal filter apply.
    FilteredIndex &filtered() { return m_filtered; }

    // Recompute the visible subset from the current filters over the current index.
    // Runs the predicate chain with integer axes first and message-text last
    // (invariant #4): a message is decoded ONLY for records the integer axes let
    // through. An all-inactive filter set leaves the FilteredIndex as an identity
    // view (no subset materialized). A single linear pass; §11 repaint budget.
    // With a run selected (see below) the pass ALSO restricts to that run's
    // byte-offset interval, composing the run bound with the filter predicate.
    // With filter context configured (see below) the pass also WIDENS the subset to
    // the neighbours of each match, which is the one thing the predicate cannot
    // express on its own — see ContextEmitter.h.
    void applyFilters();

    // Filter context (M15, SPEC.md §6): show `before` records ahead of and `after`
    // records behind every MESSAGE-TEXT match, tagged as context so the view dims
    // them — grep's -B/-A. Per-FILE state, beside the filters themselves (invariant
    // #7).
    //
    // It widens the message-text axis and nothing else: a context record is one the
    // message filter rejected but every other axis — priority, subsystem, thread,
    // time range — and the run bound still admit (see inContextStream() below). So
    // with the text axis inactive there is nothing left for a record to fail, every
    // in-bound record is a match, and context is inert with no gate anywhere.
    //
    // Context NEVER makes the FilteredIndex active on its own: with no filter and no
    // run there is nothing to be context TO, so applyFilters() keeps its
    // allocation-free identity early-out and a file with no filter costs nothing.
    //
    // Setting it does not re-apply; the caller wraps applyFilters() in a model reset,
    // exactly as it does for a filter edit.
    static constexpr int kMaxContext = 1000;
    int  contextBefore() const { return m_contextBefore; }
    int  contextAfter() const { return m_contextAfter; }
    void setContext(int before, int after);

    // Run selection (SPEC.md §3a). A log file often concatenates several app runs;
    // a user-supplied "run-start" regexp splits it into runs and the user views one
    // at a time. A run is a contiguous record range expressed as a half-open
    // byte-offset interval [startOffset, endOffset) over Record::offset — stable
    // across appends, and fed to the SAME FilteredIndex view as filtering (a run is
    // just an extra integer bound, not a second view layer). Detection matches the
    // regexp against each record's WHOLE first decoded line (not just the message).
    struct Run
    {
        int     startRecord = 0;                        // ordinal of the run's first record
        qint64  startOffset = 0;                        // that record's byte offset (interval start)
        qint64  startTimestamp = Record::kNoTimestamp;  // for labelling + persist re-resolve
        QString firstLine;                              // the matched line, for the run label
        bool    isPreamble = false;                     // records before the first marker
    };

    // Configure the run-start matcher (whole-line match, invariant #8 via the
    // Decoder), re-detect runs over the current index, and select the last run.
    // An empty pattern disables run splitting (the whole file is one view again).
    void setRunStart(const QString &pattern, bool regex, Qt::CaseSensitivity cs);

    // Rebuild the run list from the current index using the configured matcher.
    // Call after indexing finishes and after a rescan (the index just changed).
    // Preserves the current selection ordinal (clamped) — or re-points it at the new
    // last run while following one; the caller then picks a selection policy
    // (selectLastRun / selectRunByStart).
    void detectRuns();

    // Incrementally fold newly-appended records [oldRecordCount, size) into the run
    // list during live tail. Appending a new run-start marker makes the previously
    // last run's end become finite automatically (the next marker's offset), so a
    // watched last run freezes at the boundary and the new run appears in the list
    // (the "stay on current run" behaviour). Returns true when the run list changed.
    //
    // It deliberately does NOT move a follow-the-last-run selection, even though that
    // selection is exactly the one that wants to move: the live append is mid-flight
    // here, and the frozen boundary above is what keeps the rows already in the view
    // from mixing with the new run's. The caller retargets afterwards, with
    // retargetLastRun(), which is a whole re-apply and not an append.
    bool updateRunsAfterAppend(int oldRecordCount);

    // Select which run restricts the view: an index into runs(), or -1 for "all
    // runs" (no restriction). Recomputes the cached view interval. The caller
    // re-applies via the model-reset path (applyFilters wrapped in a model reset).
    //
    // PICKING THE RUN THAT IS LAST ARMS THE FOLLOW MODE and anything else clears it,
    // "All runs" included (SPEC.md §3a) — so this is a synonym for selectLastRun() at
    // index == lastRunIndex(), deliberately, that being the one gesture the Runs pane
    // offers for it now that the list has no entry of its own.
    void selectRun(int index);

    // Follow the LAST run: what a log opens on, what a restored session with no run
    // named comes back to, and what selectRun(lastRunIndex()) does (SPEC.md §3a).
    // It is STICKY, so when a new run is appended the selection moves to it rather than
    // staying pinned to the run that was last when it was chosen. With no runs at all
    // (no pattern, or a pattern that has matched nothing yet) it is the whole file,
    // which is what a file with no runs has always shown.
    void selectLastRun();
    bool followingLastRun() const { return m_followLastRun; }
    int  lastRunIndex() const { return m_runs.isEmpty() ? -1 : int(m_runs.size()) - 1; }

    // Move a follow-the-last-run selection onto the run that is last NOW. Returns true
    // when the selection actually moved, which is the caller's cue to re-apply the view
    // (the previous run's rows are still in it). False — the ordinary answer on every
    // tick that appends no run — leaves everything alone.
    bool retargetLastRun();

    // Re-resolve a persisted selection to an ordinal by start offset, then timestamp,
    // else fall back to the last run (offsets/ordinals shift across sessions).
    void selectRunByStart(qint64 startOffset, qint64 startTimestamp);

    // The baseline instant for TimeDisplay::RunSeconds — "seconds since this
    // record's run started" (SPEC.md §4) — for the record at source ordinal
    // `sourceRow`. Three behaviours worth knowing:
    //
    //  * With no run-start pattern configured the whole file counts as ONE run, so
    //    the baseline is the file's first record and the mode always works.
    //  * A run whose own first record is unparsed (a banner line that does not match
    //    the record pattern carries kNoTimestamp) falls FORWARD to the first
    //    timestamped record inside that run, so the first *logged* record reads
    //    0.000 rather than a garbage delta. This is why Run::startTimestamp, which
    //    is already stored, is not sufficient on its own.
    //  * kNoTimestamp comes back only when the run holds no timestamped record at
    //    all — in which case the caller's own record has none either and never asks.
    //
    // On the PAINT path (once per rendered Date cell), so it is O(log runs) with a
    // one-entry hint and a per-run memo — never a scan.
    qint64 runBaseTimestamp(int sourceRow) const;

    const QVector<Run> &runs() const { return m_runs; }
    int  selectedRun() const { return m_selectedRun; }
    // Records in run i: derived so the last run's count tracks live appends.
    int  runRecordCount(int i) const;

    // What a run holds beyond its extent, for the Runs pane's list (SPEC.md §3a):
    // the instants its first and last TIMESTAMPED records carry, and how many FATAL,
    // ERROR and WARN records are in it — the three levels HighlighterSet::defaults()
    // colours, which is what makes the pane's counts and the log's own colours the
    // same statement rather than two.
    //
    // `lastTimestamp` is the LAST timestamped record's instant and not the largest
    // one: log4cplus appends in the order threads reach the appender, so a run's tail
    // can be a few milliseconds out of order, and "where the run ends" is a position
    // in the file rather than a maximum over it.
    //
    // Both stay kNoTimestamp for a run holding no timestamped record at all (a format
    // with no %d, or a run that is one unparsed banner line).
    struct RunStats
    {
        qint64 firstTimestamp = Record::kNoTimestamp;
        qint64 lastTimestamp  = Record::kNoTimestamp;
        int    fatal = 0;
        int    error = 0;
        int    warn  = 0;
    };

    // Memoised with a resume cursor, exactly as runBaseTimestamp() is and for the same
    // reason: RunPane::refresh() runs on every live append, so a fresh O(records) pass
    // per run per tick is a scan of the whole log on the GUI thread once a second.
    // Records only ever APPEND within a run, so the counts resume where the last call
    // gave up. Integer fields only — nothing here decodes (invariant #1).
    RunStats runStats(int i) const;

    // The same fold over the WHOLE file, which is what the pane's "All runs" row
    // reports — and what following the last run falls back to on a log where no run has been
    // detected, that row being the whole file there for exactly the same reason the
    // view is (SPEC.md §3a). Memoised on the same terms and dropped through the same
    // funnel, so it cannot outlive a rescan or a re-detect: the counts are a fold over
    // a range, which — unlike a first-instant baseline — a moved end really can change.
    RunStats fileStats() const;
    // True when a run currently narrows the view (drives subset materialization and
    // the live-append branch, exactly like FilterSet::anyActive()).
    bool viewRestricted() const { return m_viewRestricted; }
    const TextMatcher &runStartMatcher() const { return m_runStartMatcher; }

    // The full in-view predicate: the run byte-offset bound (cheapest, first) AND
    // the filter chain. Used by BOTH applyFilters() and the live-append path so run
    // restriction applies identically on initial load and on tail.
    bool acceptsInView(const Record &r) const;

    // The two halves of it, separately. inRunBound() is integer comparisons only;
    // matchesFilters() may decode.
    bool inRunBound(const Record &r) const;
    bool matchesFilters(const Record &r) const;

    // The same predicate cut the OTHER way, which is the cut filter context needs
    // (ContextEmitter.h): the stream being searched, and the search.
    //
    //   inContextStream()  the run bound AND every non-text axis — no decoding, and
    //                      the set a context record must still belong to.
    //   matchesTextAxis()  the message-text axis alone, decoding only when it is
    //                      active (invariant #4).
    //
    // Their conjunction is exactly acceptsInView(), so context at 0 changes nothing.
    bool inContextStream(const Record &r) const;
    bool matchesTextAxis(const Record &r) const;

    // The oldest ordinal in the leading (-B) window of a match at `row`: the
    // `before`-th in-stream record before it, or 0. Integer comparisons only. The
    // live path needs it to know how far back a flip of the trailing record can
    // reach — `row - before` is wrong, because `before` counts in-stream records and
    // those are not contiguous in ordinal space.
    int contextWindowStart(int row, int before) const;

    // Highlighting (M5, SPEC.md §7). The HighlighterSet is the per-file highlight
    // state (invariant #7): an ordered rule list, first-match-wins, each rule
    // supplying a background and a foreground palette reference. LogModel::data()
    // consults it for the Background/Foreground roles. Mutate highlighters() then
    // call resolveHighlighters() so the rules' portable criteria — subsystem and
    // thread NAMES, typed time bounds, the text pattern — are re-bound to the current
    // intern tables, display zone and a compiled regex (invariant #4).
    HighlighterSet &highlighters() { return m_highlighters; }
    const HighlighterSet &highlighters() const { return m_highlighters; }

    // Re-resolve every highlight rule's criteria against the current index, format
    // and display zone. Call after editing the rules, after indexing discovers more
    // subsystems or threads, and after the display zone moves (a time-range rule
    // holds wall clock). Cheap — a hash lookup per name and one regex compile per
    // text axis — and deliberately here rather than on the paint path. Leaves the
    // rule list unchanged. Rules match nothing until it has run at least once.
    void resolveHighlighters() { m_highlighters.resolve(m_index, m_format, displayZone()); }

    // --- The highlight digest (M19, SPEC.md §7, ARCHITECTURE.md §7.5.2) -------------
    //
    // A second visible subset of THIS document: for every enabled rule carrying
    // HighlightAction::Digest, the LAST record that rule matches. Ascending, deduped
    // (one record can be the newest match of two rules), and at most one row per rule —
    // which is exactly FilteredIndex::setVisible()'s contract, the same lever M15's
    // filter context pulled one level down.
    //
    // It is per-FILE and not per-view, despite what ideas/ideas.md #12 assumed: the ordinals
    // derive from per-file rules, the per-file index and the per-file run bound, so two
    // views of one log could only ever compute the same list. What is per-view is the
    // widget that renders it.
    //
    // BOUND BY THE SELECTED RUN, and deliberately NOT by the filters. The run bound
    // because a digest row from the *previous* run, presented as the newest, is the
    // error §7.2.1 already ruled out for context. The filters not, because the digest
    // answers a question about the FILE while the main view is filtered somewhere else
    // — coupling it to applyFilters() would empty the strip exactly when its premise
    // applies. The honest cost of that: a digest row may name a record the main view is
    // not showing, so the strip is for reading and copying, not for navigating.
    const FilteredIndex &digest() const { return m_digest; }

    // How far back rebuildDigest() will look, in in-bound records. A FENCE, not a
    // disclosure, and this is the number that keeps the feature usable:
    // HighlighterPane::commit() fires on every KEYSTROKE in the message-text field, so
    // an unbounded backward scan with a decode per record would hang the window once
    // per character typed into a digest rule on a large log. A rule whose newest match
    // is further back than this simply has no row — which is also honest about what the
    // strip is for.
    static constexpr int kDigestLookback = 100000;

    // Recompute the digest from scratch: one backward walk from the newest in-bound
    // record, stopping when every digest rule has been answered or the fence bites.
    // Cheap when no rule carries Digest (it clears and returns). Call after the rules
    // change, after the run selection moves, and after indexing finishes.
    //
    // A backward walk over the ALREADY-BUILT index is not an indexer pass: invariant #9
    // governs the scan that produces records, and §7.2 already permits random access in
    // data() on the paint path for the same reason.
    void rebuildDigest();

    // Fold newly appended records into the digest without rescanning. Returns true when
    // the digest actually changed and so must be republished to its model.
    //
    // `provisionalChanged` and `provisionalRow` carry the live path's re-read of the
    // trailing record. They matter even when the ordinal list does NOT change, because
    // FilteredIndex holds a 32-byte COPY of each Record: a digest row whose record grew
    // a continuation line would otherwise render at a stale height for the rest of the
    // session. And when the provisional record STOPS matching a rule it was the newest
    // match of, that rule's entry is re-found by a bounded backward scan.
    bool updateDigestAfterAppend(int firstNewRow, bool provisionalChanged, int provisionalRow);

    // resolveHighlighters() and rebuildDigest() together — what every caller that edits
    // rules actually wants. Kept as one name so a new call site cannot resolve the
    // rules and leave the digest describing the previous ones.
    void refreshHighlighting()
    {
        resolveHighlighters();
        rebuildDigest();
    }

    // Decode one record's message text through the Decoder (invariant #8, no raw
    // byte scans) — the message field when the pattern defines one, else the whole
    // record so text filtering still works on plain-text/unparsed logs (SPEC.md §6).
    // This is the message-text axis's decode; it runs last in the chain.
    QString messageText(const Record &rec) const;

    const QTimeZone &sourceZone() const { return m_sourceZone; }

    // The zone the timestamp column formats in, DERIVED from timeDisplay() and the
    // source zone (§5.1). Cached rather than computed per call because
    // LogModel::cellText reads it once per painted Date cell and
    // QTimeZone::systemTimeZone() is not free. Meaningless — and unread by the Date
    // column — in the two seconds modes, where it derives to the source zone so the
    // other consumers (run labels, filter bounds) keep showing a sane wall clock.
    const QTimeZone &displayZone() const { return m_displayZone; }
    Encoding requestedEncoding() const { return m_requestedEncoding; }
    Encoding resolvedEncoding() const { return m_decoder.resolvedEncoding(); }

    // NOTE: follow state is NOT here. Every file opens at its end following
    // (SPEC.md §3) and watching is always on, but *whether the view is pinned to the
    // newest record* is a property of a view, not of the file — two views onto one
    // log follow independently. It lives in LogView::following().

    // Re-open the file at the current path and rebuild the index from scratch with
    // the SAME compiled format, decoder, and source zone (M6 rotation/truncation:
    // the old content is gone or invalidated, so a silent full rescan replaces it —
    // SPEC.md §3, invariant #5). The pattern is NOT recompiled (invariant #3: the
    // format is already resolved). Clears the filtered subset; the caller re-applies
    // filters and re-resolves highlighters against the new intern tables. Returns
    // false only if the file cannot be reopened, leaving an empty, valid index — and
    // where it could not be reopened because it is simply NOT THERE, the document
    // enters the waiting state instead of sitting on an error nobody reads (§6.5).
    bool rescan();

    // rescan() WITHOUT the scan: reopens the source, empties the index, and stops. For
    // the caller that wants to do the reading itself on a worker thread — the reload the
    // user asks for by hand (SPEC.md §3), where the log may be large enough that scanning
    // it inline would freeze the window. Everything else about it, including what happens
    // when the log turns out not to be there, is exactly what rescan() does, because it
    // IS what rescan() does; the two share this function rather than promising to agree.
    //
    // Leaves an EMPTY index behind on success, deliberately: the asynchronous caller
    // appends into it (IndexController::onBatch), so anything left here would be one more
    // copy of the log on every reload.
    bool reopen();

    // reopen() with a NEW format: the conversion pattern or the encoding changed, so every
    // record boundary and every byte offset in the index is wrong (invariant #3, §6.1) and
    // the file must be read again from the top. Re-settles the format, the encoding and —
    // unless `sourceZone` pins one — the inferred source zone, then leaves the index EMPTY
    // for the caller's worker to fill, exactly as reopen() does.
    //
    // Deliberately not prepare(), which is for a document that does not exist yet: that
    // one resets the run-start matcher, opens Interactive (so a remote path with no live
    // spool would connect, from a settings dialog), and on an outright failure clears the
    // path — right for an open, wrong for a document already on screen in a tab. This is
    // the resume()-shaped sibling: the document keeps its path, its filters, its highlight
    // rules and its run-start pattern, and a log that has gone becomes a WAIT.
    bool reformat(IFormatProvider &provider,
                  Encoding requestedEncoding = Encoding::Auto,
                  const QTimeZone &sourceZone = QTimeZone());

    // Forget that the format was ever settled against real bytes, so the next resume()
    // settles it again from whatever arrives. For the one caller that needs it: a format
    // change made while the document is WAITING, which has no bytes to re-read now and
    // would otherwise come back wearing the format it was carrying when the log vanished.
    void unsettleFormat();

    // The zone inferred from a compiled format's date specifier (§5.1): UTC for a
    // %d pattern, the system zone otherwise. A hint the user may override.
    static QTimeZone inferSourceZone(const LogFormat &format);

private:
    // A memoised RunSeconds baseline. `ts` is the resolved instant once found;
    // `scanned` is a resume cursor so a run of leading unparsed records is walked
    // once in total rather than once per painted cell.
    struct Baseline
    {
        qint64 ts = Record::kNoTimestamp;
        int    scanned = -1;
    };

    // Recompute the cached [m_viewStart, m_viewEnd) byte interval and m_viewRestricted
    // from the current run selection. Called after any run-list or selection change.
    void recomputeViewBounds();
    // Derive m_displayZone from m_timeDisplay and m_sourceZone (§5.1). Call after
    // either changes.
    void recomputeDisplayZone();
    // Drop every per-run memo — the RunSeconds baselines AND the run statistics.
    // Call whenever the run partition or the timestamps themselves change under it.
    void invalidateRunMemos() const;
    // Run statistics, memoised on the same terms (see runStats()). `scanned` is the
    // next record to examine; the stats are the fold of [from, scanned).
    struct RunStatsMemo
    {
        RunStats stats;
        int      scanned = -1;
    };
    // Fold the FATAL/ERROR/WARN counts and the span of [from, end) into `memo`,
    // resuming from its cursor. Shared by runStats() and fileStats() so the two cannot
    // disagree about what a count is — the "All runs" row is meant to be the sum of the
    // rows under it, and two folds are two chances to answer otherwise.
    void foldStats(RunStatsMemo &memo, int from, int end) const;
    // First timestamped record in [from, end), resuming from b's cursor.
    qint64 resolveBaseline(Baseline &b, int from, int end) const;
    // The whole first decoded physical line of a record (the run-start match target).
    // Mirrors the first-line decode in messageText() but returns the full line, not
    // the message tail; byte-range decode only (invariant #8).
    QString recordFirstLine(const Record &rec) const;

    // Open the source for m_path and settle the encoding + format from its first
    // 64 KB. Shared by prepare() and resume() so the two cannot drift about what
    // "settled" means. Leaves m_source null and returns false if the open failed.
    bool openAndSettleFormat(IFormatProvider &provider, OpenPolicy policy, QString *error);
    // Drop the index, runs and filtered subset, leaving a valid empty index.
    void clearIndex();

    // Publish m_digestLast as the digest FilteredIndex (sorted, deduped). Returns
    // true when it published, and skips the work when the ordinals are unchanged —
    // which is what stops a quiet tick from jolting the strip. `force` republishes
    // anyway, for the one case where the ordinals are right and the copied Records
    // behind them are not (a digest row that grew a continuation line).
    bool publishDigest(bool force = false);
    // Back to an ACTIVE, empty digest — never FilteredIndex::clear(), which would make
    // it the identity view over the whole index. See the definition.
    void clearDigest();
    // The newest record at or before `fromRow` that rule `ruleIndex` matches, or -1.
    // Fenced by kDigestLookback like the full scan. Used when the trailing record
    // stops matching a rule it was the newest match of.
    int findLastMatchBefore(int ruleIndex, int fromRow) const;

    QString                    m_path;
    QString                    m_lastError;
    QString                    m_waitReason;
    WaitCause                  m_waitWhenAbsent = WaitCause::NotYet;
    QString                    m_staleReason;
    bool                       m_waiting = false;
    bool                       m_stale = false;
    bool                       m_formatSettled = false;
    // Whether the source zone was PINNED by the caller rather than inferred from the
    // format. A document that opened into waiting inferred it from an empty format,
    // which is a guess about a log nobody has seen yet; resume() must re-infer once a
    // real format exists — but must not overwrite a zone the user chose (§5.1).
    bool                       m_sourceZonePinned = false;
    std::unique_ptr<LogSource> m_source;
    // Every file this LOCAL log rotated out of, when it has a rotation scheme (SPEC.md §3,
    // ChainedLogSource.h). Held here and not by the source, because every reopen — a format,
    // encoding or zone change among them — replaces the source and must keep the history;
    // only File ▸ Reload (resetRotationHistory()) starts it over.
    std::shared_ptr<RotationHistory> m_rotationHistory;
    // openLogSource(), wrapped in a ChainedLogSource where this is a local log with a
    // rotation scheme. Every source this Document opens goes through here.
    std::unique_ptr<LogSource> openSource(OpenPolicy policy, QString *error);
    LogFormat                  m_format;
    Decoder                    m_decoder;
    RecordIndex                m_index;
    FilterSet                  m_filters;
    FilteredIndex              m_filtered;
    int                        m_contextBefore = 0;
    int                        m_contextAfter = 0;
    HighlighterSet             m_highlighters;
    // The digest subset, and per rule the source ordinal of its newest match (-1 for
    // none). m_digestLast is what makes an append O(rules) rather than O(n): the
    // backward scan runs once, and afterwards each new record can only push an entry
    // forward. Sized to m_highlighters.rules by rebuildDigest().
    FilteredIndex              m_digest;
    QVector<qint32>            m_digestLast;
    QTimeZone                  m_sourceZone;
    QTimeZone                  m_displayZone;   // derived; see recomputeDisplayZone()
    TimeDisplay                m_timeDisplay = TimeDisplay::AsWritten;
    DateStyle                  m_dateStyle = DateStyle::AsInFile;
    CompileError               m_formatError;
    Encoding                   m_requestedEncoding = Encoding::Auto;

    // Run selection state. m_runs holds start markers (ascending by offset); the
    // selected run's byte interval is cached in m_viewStart/m_viewEnd.
    QVector<Run> m_runs;
    int          m_selectedRun = -1;   // index into m_runs, or -1 == all runs
    // Following the newest run (SPEC.md §3a) is a MODE and not a third value of m_selectedRun: the
    // selection has to name a concrete run for every bound, baseline and label below,
    // so what is sticky is the rule that re-points it. Default true — what a log opens
    // on, and what selectRun(lastRunIndex()) arms. A document with no runs follows
    // nothing and shows the file.
    bool         m_followLastRun = true;
    TextMatcher  m_runStartMatcher;
    bool         m_runStartActive = false;
    bool         m_viewRestricted = false;
    qint64       m_viewStart = std::numeric_limits<qint64>::min();
    qint64       m_viewEnd   = std::numeric_limits<qint64>::max();

    // RunSeconds baselines, memoised because runBaseTimestamp() is on the paint
    // path. Mutable because resolving one is a pure derivation of the existing index
    // behind a const accessor. Single-threaded by construction: IndexController
    // delivers worker batches into index() over a queued connection on the GUI
    // thread, so nothing here can race a paint.
    mutable QVector<Baseline> m_runBase;    // parallel to m_runs
    mutable Baseline          m_fileBase;   // the no-run-pattern whole-file baseline
    mutable int               m_runHint = -1;

    mutable QVector<RunStatsMemo> m_runStats;  // parallel to m_runs
    mutable RunStatsMemo          m_fileStats; // the whole-file fold, for "All runs"
};

} // namespace loftail
