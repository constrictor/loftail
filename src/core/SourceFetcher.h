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

#include <QString>
#include <QtGlobal>

namespace loftail {

// What a fetcher publishes about the stream it is filling a spool with. Snapshot by
// value: the GUI thread reads this on every watch tick and must never block on it.
struct FetchStatus
{
    enum class State {
        Idle,         // constructed, start() not called
        Connecting,   // establishing the session / opening the input
        Priming,      // connected, doing the initial bulk fetch into the spool
        Live,         // following the input for more bytes
        Error,        // last operation failed; `error` says how. Retried with backoff
        Disconnected, // stopped, deliberately

        // The input is NOT THERE — the host is down, or the path does not exist (yet).
        // Retried with the same backoff Error uses, and it is the ordinary way out of
        // this state: a log that has not been written yet starts here and goes Live the
        // moment it appears (SPEC.md §3, §6.5).
        //
        // Distinct from Error, and the distinction is user-visible: Error is trouble
        // with a source that EXISTS and reads as a failure; Waiting is a source that
        // does not exist and reads as "not yet". Both retry, but only one is a fault.
        // `error` carries the explanation either way, and still never a credential.
        Waiting,

        // Every byte has been delivered and committed, and there will never be another.
        // PUBLISHED LAST, after the final committedSize — the same ordering rule
        // `generation` follows, and for the same reason: a reader that observes
        // Complete is thereby guaranteed to observe the final size. Get this backwards
        // and the watch stops one chunk short, silently losing the last records.
        //
        // Only reachable where loftail PRODUCED the bytes from a fixed input, i.e. an
        // archive member expanded into its spool. A remote file can always grow, so
        // SshFetcher never publishes this and must not be made to: guessing that a log
        // is finished is exactly what invariant #5 forbids.
        Complete,
    };

    State   state = State::Idle;

    // Bumped every time the source file is replaced or truncated. A generation is a
    // NEW spool file, never a rewrite of the current one — the index worker may be
    // mmapping the current one, and record offsets index it (ARCHITECTURE.md §6.3).
    quint64 generation = 0;

    // Bytes durably written to the CURRENT generation's spool file. Published only
    // AFTER the write lands, so a reader clamping to it can never see a torn chunk.
    qint64  committedSize = 0;

    // The source offset that the CURRENT FILE's first spool byte corresponds to — spool
    // offset `segmentSpoolStart`. Non-zero when the user asked to start from the tail of a
    // very large log rather than fetch it whole; always 0 for a file continued after a
    // rotation, which is read from its start.
    qint64  baseOffset = 0;

    // CONTINUOUS ROTATION (LogSegment.h, ARCHITECTURE.md §6.3). Where in this generation's
    // spool the file being followed NOW begins: 0 until a rotation is continued, and then
    // the committed size at the moment the new file was joined on. So the far file's offset
    // of the next byte to fetch is `baseOffset + committedSize - segmentSpoolStart`, and
    // with no rotation continued that is exactly the `baseOffset + committedSize` it always
    // was — which is what keeps a log with no rotation scheme byte-for-byte unchanged.
    qint64  segmentSpoolStart = 0;

    // One mark per continued rotation, append-only for the life of a generation. Each is
    // published UNDER THE SAME LOCK AS, AND BEFORE, the first committedSize that includes a
    // byte of the new file — the ordering rule `generation` and Complete follow, and for the
    // same reason: a reader that sees those bytes is thereby guaranteed to see their mark,
    // so the Indexer never folds the new file's first line into the old file's last record.
    SegmentMarks segments;

    // How big the finished spool is expected to be, as of the last stat — for the
    // status bar, so a long prime can show how far along it is. 0 when unknown, which
    // is the ordinary case for a decompressed stream: a gzip member does not announce
    // its expanded length. Not used for any correctness decision.
    qint64  totalSize = 0;

    // User-facing failure text for State::Error. NEVER contains a credential.
    QString error;

    // When the next attempt is due, on fetchMonotonicMs()'s clock — 0 for "nothing is
    // scheduled", which covers every healthy state, an attempt that is running right
    // now, and a fetcher that has given up until File ▸ Reconnect. It exists so the
    // reader can be told how long they are waiting for (SPEC.md §3): a tab that says
    // "Cannot reach host — Connection refused" and then sits there is indistinguishable
    // from one that has stopped trying, and the two are the cases a reader most needs
    // told apart.
    //
    // A DEADLINE and not a remaining duration, because the value is read on the GUI's
    // own tick and any duration published from the worker is stale by an unknown amount
    // by the time it is rendered. Published only where the wait is worth a number: the
    // fetcher sets it for its slow (Error/Waiting) cadence and never for the ordinary
    // one-second poll of a healthy tail, and ArchiveFetcher's hundred-millisecond await
    // sets it at all — a countdown that reads "(0)" forever says less than no countdown.
    //
    // The clock and the one formatter that renders this are in RetryCountdown.h, shared
    // with the config editor's own retry so the two cannot word one sentence differently.
    qint64  retryAtMs = 0;
};

// The state's name for the diagnostic log, NOT for the user (DiagnosticLog.h). It is
// deliberately not translated and deliberately not routed through any of the status-bar
// wording: this is the token somebody greps a bug report for, so it has to mean one thing
// in every build and every locale.
inline const char *fetchStateName(FetchStatus::State state)
{
    switch (state) {
    case FetchStatus::State::Idle:         return "idle";
    case FetchStatus::State::Connecting:   return "connecting";
    case FetchStatus::State::Priming:      return "priming";
    case FetchStatus::State::Live:         return "live";
    case FetchStatus::State::Error:        return "error";
    case FetchStatus::State::Disconnected: return "disconnected";
    case FetchStatus::State::Waiting:      return "waiting";
    case FetchStatus::State::Complete:     return "complete";
    }
    return "?";
}

// Fills a local spool file forward from somewhere else, and keeps following it.
//
// This is the seam that keeps *how a log is obtained* out of the rest of the
// application: the spool, the source, the live controller and the whole UI bind to
// this interface, so they are all exercised by a fake in tests with no network and no
// third-party library linked (tests/FakeFetcher.h). SshFetcher, which reads a remote
// file over SFTP, is one implementation.
//
// THREADING. An implementation owns whatever thread it needs, and status() must be
// safe to call from another thread at any time — it is polled from the GUI thread.
// Only ever reads its input, and only ever forward (invariant #9); it writes nothing
// but its own spool.
class SourceFetcher
{
public:
    virtual ~SourceFetcher() = default;

    // Begin filling `spoolDir`, and return.
    //
    // NON-BLOCKING, and that is the contract (M17, ARCHITECTURE.md §6.3.3). This runs on
    // the thread that opened the document. It used to connect, authenticate, prompt and
    // fetch 128 KB before returning — which is why opening a remote log froze the window
    // for as long as the far end took, and why restoring a session containing one showed
    // no window at all until every host had answered. All of that is the implementation's
    // own thread's work now.
    //
    // What the caller gets back is a legal, empty spool in State::Connecting.
    // SpooledLogSource::notReadyYet() reads that as "wait", so the document opens into
    // the state M13 built for a log that has not been written yet: a tab that exists,
    // says what it is doing, and fills in when the bytes arrive (§6.5).
    //
    // Returns false and fills `error` only for a refusal decided WITHOUT I/O — a spool
    // directory that cannot be created, an address naming nothing fetchable. Anything
    // that needs a round trip is published as State::Error instead, and the tab stays and
    // says why (SPEC.md §3).
    //
    // THE PRIME IS PUBLISHED ALL AT ONCE. The first committedSize an implementation
    // publishes must be either the whole format prime or the whole stream — never one
    // short read of it. The document leaves its waiting state at the first committed byte
    // and settles both its format and its encoding from what it can then read, once and
    // for good (Document::resume is a one-way door). libssh2 and libarchive are both free
    // to return less than asked, and Decoder::detect() over 4 KB is not always the same
    // answer as over 64 KB — so a per-chunk publish during the prime would settle a log's
    // format against whatever the first read happened to return. After the prime,
    // publishing per chunk is the point: that is what makes records appear as they arrive.
    virtual bool start(const QString &spoolDir, QString *error) = 0;

    // Ask this fetcher to wind up. NON-BLOCKING, and that is the contract, not an
    // optimisation: the GUI thread reaches this whenever the last tab on a log closes,
    // and a worker that is mid-connect may be twenty seconds from noticing. Joining it
    // there is a freeze — and once a worker can be waiting on the GUI thread for a
    // password (GuiCallGate.h), joining it there is a deadlock.
    //
    // Idempotent, and safe after a failed start(). The spool files stay on disk until
    // the owning SourceSpool goes away.
    virtual void requestStop() = 0;

    // Whether the wind-up has finished: this fetcher's thread has exited, so destroying
    // it will not block. POLLED, by SourceSpoolRegistry's reaper — deliberately, rather
    // than signalled, because "mutex-guarded snapshot, never a signal" is this whole
    // layer's synchronisation model (see status() below) and one queued connection here
    // would be the precedent for the next.
    //
    // True before start(), and true forever after it reads true once.
    virtual bool isStopped() const = 0;

    // A consistent snapshot. Thread-safe.
    virtual FetchStatus status() const = 0;

    // Where generation `generation`'s spool file lives. Stable for the life of the
    // fetcher, so a source can reopen it after a generation change.
    virtual QString spoolPath(quint64 generation) const = 0;

    // Ask for a poll right now instead of at the next scheduled one — the user
    // pressed Reconnect, or a test wants a deterministic step. Non-blocking.
    virtual void pokeNow() = 0;

    // Start over in a FRESH generation at the next poll — re-read the far file from its
    // start (or its tail start) into a new spool file — and drop the files a continued
    // rotation had joined on. File ▸ Reload's meaning for a log whose rotations are
    // continued (SPEC.md §3). Non-blocking; wakes the worker. Default: nothing to drop,
    // because a fetcher that never continues a rotation has only the file it is reading.
    virtual void requestFreshGeneration() {}
};

} // namespace loftail
