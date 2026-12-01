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

#include "LogSegment.h"

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QtGlobal>

QT_BEGIN_NAMESPACE
class QFileSystemWatcher;
class QTimer;
QT_END_NAMESPACE

namespace loftail {

class Document;
// WaitCause is Document's, and beginWaiting() carries one through to it. Forward-
// declared with its underlying type rather than including Document.h: this header is
// moc'd and included widely, and the enum is all that is wanted from it.
enum class WaitCause;
class LogModel;

// What made the bytes we had indexed stop being the bytes in the file (SPEC.md §3).
// At namespace scope rather than nested in LiveController, following WaitCause
// (Document.h), so MainWindow can forward-declare it: the window header knows this
// class only by name and must not gain a core include for one enum's sake.
//
// TWO shapes, not three, and SPEC.md §3 is what settles the vocabulary: "Rewriting a
// log in place counts as replacing it". So a `cp new.log app.log` is Replaced, whether
// the new content is shorter, longer or exactly the same length.
//
// Derived by checkNow() from the finer facts it already has, NEVER read off the
// source's wasTruncated(), which is a catch-all: MappedLogSource::refreshSize() latches
// it for a shrink, for an identity change AND for an in-place rewrite the HeadWitness
// caught, where neither the size nor the inode moved. Classifying on that flag would
// announce "was truncated" about a file that GREW, which is precisely what
// tst_tail::overwriteInPlaceTriggersRescan builds on purpose.
enum class ReloadCause {
    Replaced,  // a different file is at the path, or the one there was rewritten
    Truncated, // this same file shrank under us — the only honest truncation
    Retry,     // a previous rescan could not open the log; NOT something to announce
};

// M6 — the watch mechanism (SPEC.md §3, invariant #5). QFileSystemWatcher alone is
// unreliable: it misses updates on many network mounts and drops a path when the
// file is rotated out from under it. So the watch is BELT-AND-BRACES — a filesystem
// watcher (on the file AND its directory, to catch a rename/replace) PLUS a
// low-frequency size-poll timer as a fallback. Both funnel into a single
// maybeChanged() signal; the controller re-checks size/identity and decides what
// happened. UI-free (QtCore only) so the whole thing is testable without a window,
// and the controller can also be driven synchronously (checkNow()) for determinism.
//
// M11: a remote path is POLL-ONLY — there is no local path to watch, and the poll
// costs a local stat of the spool rather than a network round trip (§6.3).
class LiveWatcher : public QObject
{
    Q_OBJECT

public:
    explicit LiveWatcher(QObject *parent = nullptr);
    ~LiveWatcher() override;

    // (Re)watch `path` and its containing directory, and start the poll timer.
    void watch(const QString &path);
    void stop();

    // The size-poll fallback cadence. Small enough to feel live on a network mount
    // the watcher cannot signal, large enough to be negligible on a local file the
    // watcher already covers. Default 750 ms.
    void setPollInterval(int ms);

signals:
    // The file may have changed (watcher fired, or a poll tick elapsed). The
    // controller re-stats to learn whether it grew, shrank, or was replaced.
    void maybeChanged();

private:
    void ensureWatched(); // (re)add the file path after a rotation dropped it

    QFileSystemWatcher *m_fsw = nullptr;
    QTimer             *m_poll = nullptr;
    QString             m_path;
    QString             m_dir;
};

// M6 — live ingestion (SPEC.md §3). Owns a LiveWatcher and, on each change, either
//   * ingests the appended tail — continuing the single forward pass from the last
//     confirmed record boundary (invariant #9), holding the trailing record as
//     provisional so a record that grows with continuation lines resolves correctly
//     (invariant #2), extending the block prefix sums in place (invariant #1), and
//     feeding appended records through the ACTIVE filters/highlighters unchanged; or
//   * silently rescans on a rotation or truncation (size shrink or file-identity
//     change), with no user notice; or
//   * clears the document to the WAITING state when the log is no longer there at all,
//     and resumes it when it comes back (M13, §6.5). Waiting is where a log that has
//     never existed starts, so the same tick serves "not written yet" and "just
//     deleted" — there is no separate machinery for the two, and no mode either way.
// It manipulates the LogModel with begin/endInsert/Remove and dataChanged, exactly
// as IndexController does for the initial scan. Runs entirely on the GUI thread; the
// initial off-thread IndexController scan must have finished before start() (they
// must not mutate the index concurrently).
class LiveController : public QObject
{
    Q_OBJECT

public:
    LiveController(Document *document, LogModel *model, QObject *parent = nullptr);
    ~LiveController() override;

    // Begin watching + polling. Seeds the size/identity baseline from the source as
    // it stands after the initial scan, so the first check ingests anything that
    // arrived while that scan ran.
    void start();
    void stop();

    void setPollInterval(int ms);

    // The model showing the DIGEST subset of this document (M19), or nullptr when the
    // owner has none. Held so the digest's wholesale ordinal remap can be bracketed by
    // a model reset BEFORE the mutation, exactly as doRescan() brackets the main model,
    // rather than being reset after the fact. Non-owning; must outlive this controller.
    void setDigestModel(LogModel *model) { m_digestModel = model; }

    // What the last ingest tick's records did to the Tab and Notify actions (M19).
    // Stashed rather than carried in a new signal: the owner reads it at the top of its
    // `ingested` handler, so no metatype and no signal-ordering question arises. Reset
    // at the start of every tick.
    struct BatchAlerts
    {
        int tabMatches = 0;    // records matching an enabled rule carrying Tab
        int notifyMatches = 0; // ... carrying Notify
    };
    const BatchAlerts &lastBatchAlerts() const { return m_lastAlerts; }

    // How long the log must be MISSING before the document is cleared to the waiting
    // state. This is hysteresis, and it is what keeps a rotation silent: `logrotate`
    // renames and then recreates, and a check landing in that gap would otherwise blank
    // the view for a tick before the new file was noticed. A real deletion is only
    // reported this much later, which nobody can perceive. Default 2000 ms; tests set
    // it to 0 to make the transition deterministic.
    void setVanishGrace(int ms) { m_vanishGraceMs = ms; }

    // Run one size/identity check now and ingest/rescan as needed. Wired to the
    // watcher's maybeChanged(); also called directly by tests for determinism.
    void checkNow();

signals:
    // Appended `newRecords` source records (>= 0; 0 when only the trailing record
    // grew in place). Lets the UI refresh discovered subsystem/thread lists + counts.
    void ingested(qint64 newRecords);
    // The file was rotated or truncated and reloaded (SPEC.md §3). Nullary and
    // deliberately undifferentiated: it fires for the reload below AND for the two
    // resume paths (a log that turned up, a log whose first bytes settled its format),
    // because what every receiver of it does is the same — the visible set was replaced
    // wholesale. Which of them it was rides `reloaded` instead, so this seam stays inert
    // and every existing receiver goes on working untouched.
    void rescanned();

    // The log was replaced or truncated behind us and re-read, and this is which
    // (SPEC.md §3). Emitted ONLY from the genuine reload — never from the two resume
    // paths, which announce themselves through the waiting state, and never for
    // ReloadCause::Retry, which runs every tick until an unreadable log becomes
    // readable. Emitted only when the re-read actually SUCCEEDED: a failed reopen must
    // not claim the log was reloaded, and stays diagnostics-only as it always has been.
    //
    // GUI thread, direct connection, like everything else in this class — so the enum
    // needs no metatype registration. Do not queue it: the tree registers a metatype in
    // exactly one place (IndexBatch), where the type genuinely crosses a thread.
    void reloaded(ReloadCause cause);

    // The log was ROTATED AND CONTINUED rather than re-read (SPEC.md §3): the source joined a
    // new file onto the old one at `mark`, and the records from both stay. Fired once per
    // mark, when the tick that ingests it sees the source's segment count grow.
    //
    // NOT A THIRD ReloadCause and never paired with rescanned(): nothing was replaced, the
    // visible set only grew, and every receiver of those two signals reads them as "the
    // records you held are gone" — which is exactly what did not happen here.
    void rotationContinued(loftail::SegmentMark mark);

    // What this source is doing, for the status bar, or empty when there is nothing to
    // report (sourceStatusText). Emitted only when the text CHANGES, so the 750 ms tick
    // costs a string compare rather than a repaint.
    void sourceStatusChanged(const QString &text);

    // The source's stream is finished and watching has stopped, permanently. Fires at
    // most once per source, after the last bytes have been ingested.
    void completed();

    // The document entered or left the waiting state (M13, §6.5). `reason` is the
    // user-facing sentence while waiting, and empty when leaving it. Watching does NOT
    // stop — waiting is precisely the state in which the watch is the only thing
    // making progress.
    //
    // ALSO EMITTED WHILE ALREADY WAITING, with `waiting` still true, whenever the
    // reason CHANGES — a spooled log opens on "Connecting…" and the worker answers
    // afterwards, so the reason is republished and not merely announced (§6.5). The
    // receiver may therefore see true twice running and must treat this as "here is
    // the current sentence", never as a transition. It is never emitted with an EMPTY
    // reason while waiting: a local wait has no source to ask and would otherwise blank
    // the placeholder it was given at the transition.
    void waitingChanged(bool waiting, const QString &reason);

    // The document went DISCONNECTED-BUT-READABLE, or came back (SPEC.md §3). A spooled
    // log whose far end goes while records of it are already indexed keeps them on
    // screen: there is no placeholder to carry the explanation any more, because there
    // is no empty view to put one in, so the surfaces that say so are a mark on the tab
    // and a strip across the top of the view — and this is what drives both.
    //
    // Emitted on the TRANSITION and again whenever the reason changes, exactly as
    // waitingChanged is and for the same reason: the transport restates itself over the
    // life of one outage. `reason` is empty when leaving.
    void staleChanged(bool stale, const QString &reason);

    // The log a waiting document is waiting for is BACK, and the document is ready to
    // be resumed. The owner must respond by calling Document::resume() with a provider
    // built from the file's remembered pattern.
    //
    // EMITTED FROM TWO PLACES, and deliberately not two signals. The second is the first
    // bytes of a log that was open but EMPTY (settleFirstBytes): a file created before
    // its writer has logged anything is not waiting — it is right there — but nothing
    // about its format or its encoding has been judged, because there was nothing to
    // judge (Document::formatSettled). The request the owner has to answer is identical
    // in both cases and Document::resume() is the whole of it, so a second signal would
    // only be a second wire for somebody to forget to connect — and a document whose
    // owner connects one but not the other would settle its format against an empty
    // sample and keep it for the session, which is the exact fault this exists to stop.
    //
    // A signal rather than a call, because this class is UI-free core and has no
    // pattern to build a provider from — the pattern lives in the owner and must stay
    // there (invariant #3). The consequence is worth stating plainly: a document whose
    // owner never connects this stays waiting forever, by design rather than by
    // accident. Tests connect a one-line lambda; MainWindow does the full job.
    void resumeRequested();

private:
    void ingestAppended();
    // Run the highlight rules over the records this tick appended, for the three
    // actions that need to know as the record ARRIVES rather than as it is painted
    // (M19). Highlighting was entirely lazy and pull-based before this; the whole cost
    // of it for a document whose rules only colour is one anyEnabled() walk of the rule
    // list, which is the first line of the body.
    void runMatchActions(int firstNewRow, bool provisionalChanged, int provisionalRow);
    // Re-read the whole log in place. `cause` is only about what, if anything, the
    // reader is told: the re-read itself is identical for all three.
    void doRescan(ReloadCause cause);
    void syncBaseline();
    void publishSourceStatus();
    // The waiting half of checkNow(): returns true when it handled this tick.
    void checkWhileWaiting();
    // The first bytes of a log that was open with none: ask the owner to settle its
    // format and encoding against them before anything is read (§6.5). Returns FALSE
    // when answering destroyed this controller, which the owner does when the format
    // the dialog settled on is a different one; the caller must then touch nothing.
    bool settleFirstBytes();
    // `whenAbsent` is what an absence MEANS for the wait being entered, remembered on
    // the document so republishWaitReason() can re-derive the sentence as the answer
    // changes without turning "is no longer there" into "has not appeared yet".
    void beginWaiting(const QString &reason, WaitCause whenAbsent);
    // Enter or leave the stale state and announce it. beginStale() is idempotent and
    // re-announces only when the sentence has actually changed, because it is reached
    // from every tick of an outage that may last hours.
    void beginStale(const QString &reason);
    void endStale();
    // Whether a vanished origin should keep what it has already fetched rather than
    // emptying the tab. See the definition: the answer is yes only for a SPOOLED log
    // with records already indexed.
    bool canShowCachedWhileGone() const;
    // A document that is ALREADY waiting, whose reason has changed under it. Re-emits
    // waitingChanged(true, …) so the view placeholder and the tab tooltip follow the
    // status line rather than freezing on whatever was true at the transition (§6.5).
    void republishWaitReason();

    Document    *m_document;
    LogModel    *m_model;
    LogModel    *m_digestModel = nullptr;
    BatchAlerts  m_lastAlerts;
    LiveWatcher *m_watcher = nullptr;

    // THE WAIT FOR A SPOOLED LOG'S FIRST BYTES IS POLLED FAST AND BACKS OFF. A spool says
    // nothing when its prime lands — the reader polls it — so at the ordinary 750 ms
    // cadence an archived member that expands in 50 ms sat behind a blank tab for most
    // of a second before anything looked (the dead wait that, with resume()'s inline
    // scan, made a .zip open several times slower than the same file opened plainly).
    // The first look is kFirstWaitPollMs after the wait begins and each miss doubles the
    // interval until it reaches m_basePollMs, so a fast arrival is seen within about
    // twice the time it took, and a host that is down for minutes costs five extra
    // ticks in total — never a fast poll for the life of the tab. A LOCAL wait is not
    // included: its directory is watched, so its arrival is an event already.
    void armQuickWaitPoll();
    void endQuickWaitPoll();
    static constexpr int kFirstWaitPollMs = 25;
    int m_basePollMs = 750;  // what setPollInterval() asked for; LiveWatcher's default
    int m_waitPollMs = 0;    // 0 == not in the quick cadence
    qint64       m_lastSize = 0;
    // How many continued-rotation marks the source had at the last tick, so a new one is
    // announced once (rotationContinued).
    qsizetype    m_lastSegments = 0;
    bool         m_started = false;
    // How long the origin has been gone, against the grace period above. Real elapsed
    // time rather than a count of checks, because checks are not evenly spaced: the
    // filesystem watcher fires them too, and a rotation produces a burst of them at
    // exactly the moment the path is briefly empty. Counting those would shorten the
    // grace period precisely when it is needed. Invalid == the origin is present.
    QElapsedTimer m_vanishedSince;
    int           m_vanishGraceMs = 2000;
    // Latched once the source reports its stream finished. checkNow() is reachable
    // from a stray watcher tick and directly from tests, and completion is a one-time
    // event: without this it would be re-announced on every later call.
    bool         m_completed = false;
    QString      m_lastStatusText;
};

} // namespace loftail
