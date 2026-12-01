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

#include "SshFetcher.h"

#include "DiagnosticLog.h"
#include "PathTrouble.h"
#include "PromptRelay.h"
#include "RetryCountdown.h"
#include "RotationContinuation.h"
#include "SshPrompter.h"
#include "SshRetryPolicy.h"
#include "SshSession.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QThread>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace loftail {

namespace {
// Translation context for this file. Nothing in core is a QObject, so there is no
// inherited tr() — and these strings are user-facing all the same: they travel up to
// the status bar through Document::lastError() and LiveController::sourceStatusChanged.
// Q_DECLARE_TR_FUNCTIONS is what lets lupdate file them under a name that means
// something rather than under the file they happen to sit in.
struct Tr
{
    Q_DECLARE_TR_FUNCTIONS(loftail::SshFetcher)
};
} // namespace


namespace {

// Read size per SFTP round trip, and the depth of libssh2's request pipeline with it.
// It is kSshFetchChunkBytes in SshFetcher.h, where the whole of the reasoning is: how
// libssh2 turns the length asked for here into bytes in flight, where the ceiling on
// that is, and why the granularity of committedSize still bounds it from the other side.
//
// Fetched synchronously in start(), before the Document takes its 64 KB format sample
// (Document::prepare) — so autodetection and the format preview see real bytes rather
// than an empty file. The rest streams in on the fetcher thread. SEPARATE FROM THE CHUNK
// AND SMALLER THAN IT: this one is about how soon the first records are on screen, so it
// wants to be the least that settles a format and an encoding, and the chunk is about
// throughput over a whole catch-up. fetchForward() asks for the span it is given, so
// raising the chunk cannot silently enlarge the prime.
constexpr qint64 kPrimeBytes = 128LL * 1024;

// Compared against the spool's head when a server's FSTAT cannot be trusted to follow
// the handle. Only ever read on suspicion, never on the ordinary poll path.
constexpr qint64 kHeadProbeBytes = 4096;

// Ceiling on an UNATTENDED reconnect's own timeout (M13). This used to be the worst case
// for closing a tab on a host that is down, because stop() joined the worker; nothing
// joins it now (SourceSpool.h, retire()). The value survives its original reason on a
// better one: a background retry has nothing to lose by giving up early — the next
// attempt is seconds away — and every second it spends is a second the unreachable host
// is not being left alone. Do not delete this along with the reason it was written for.
constexpr int kRetryTimeoutMs = 5000;

// How often the head compare may run when a STALLED SIZE is the only rotation signal
// there is — a server with no `stat`, and therefore no mtime (M16, §6.3.1). Paced by the
// clock rather than by the poll because a stalled size is also exactly what an idle log
// looks like, and an idle log must not cost a read per second forever.
constexpr qint64 kStallProbeMs = 30000;

// The `wc` rung reads the whole file to answer, so a log measured that way is polled far
// more slowly than one that can be stat'd, and abandoned outright once it is large. Both
// numbers are about the SERVER: observing a log must not disturb the machine producing
// it (invariant #5), and a note in the status bar is not a substitute for not doing it.
constexpr int    kWcMinPollMs = 15000;
constexpr qint64 kWcAbandonBytes = 64LL * 1024 * 1024;

} // namespace

// ---------------------------------------------------------------------------

// Follows one remote file over SFTP, appending forward into a local spool.
//
// THREADING. start() runs on the thread that opened the document: it connects (which
// is the one place a person may be asked anything), primes enough bytes for a format
// sample, and only then hands the session to a worker thread that does the tailing.
// That is a handoff, not sharing — a LIBSSH2_SESSION is touched by exactly one thread
// at a time, and the GUI never blocks again after the open.
class SshFetcher final : public SourceFetcher
{
public:
    SshFetcher(RemoteLocation location, SshFetchOptions options, EndpointSource endpoint = {})
        : m_location(std::move(location)), m_options(options), m_endpoint(std::move(endpoint))
    {
    }

    // The one place a worker is joined, and it is not a wait: the reaper destroys a
    // retired fetcher only once isStopped() reads true, so this returns at once.
    ~SshFetcher() override
    {
        requestStop();
        if (m_worker) {
            m_worker->wait();
            m_worker.reset();
        }
        // Only now is the session ours again: the worker was the last user of it.
        resetSession();
    }

    bool start(const QString &spoolDir, QString *error) override;
    void requestStop() override;

    bool isStopped() const override
    {
        // isFinished() is safe from any thread, and m_worker itself is written only by
        // start() — before any other thread can hold this fetcher — and cleared only by
        // the destructor, which the reaper reaches only once this has read true.
        return !m_worker || m_worker->isFinished();
    }

    FetchStatus status() const override
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_status;
    }

    QString spoolPath(quint64 generation) const override
    {
        if (m_spoolDir.isEmpty())
            return {};
        return m_spoolDir + QStringLiteral("/gen-%1.log").arg(generation);
    }

    void pokeNow() override
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_poked = true;
        // An explicit ask is the one thing that clears a refusal: the user has been
        // told why loftail stopped trying and has decided to try again anyway.
        m_reconnectRefused = false;
        // …and the one thing that grants the next attempt a prompter. Without this,
        // File ▸ Reconnect could never clear the commonest refusal there is: the retry
        // it triggered ran unattended, found nobody to ask for the password, reported
        // NeedsPerson again and re-latched. §6.5 has always said this action "does have
        // a prompter"; until now nothing gave it one.
        m_wantsPrompter = true;
        m_permissionCarried = false;
        m_wake.notify_all();
    }

    // File ▸ Reload on a log continued across rotations STARTS FRESH: a new generation from
    // the file as it is now, every older rotation dropped (SPEC.md §3). Taken by the worker
    // at its next poll, or by the next connect if the link is down.
    void requestFreshGeneration() override
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_freshRequested = true;
        m_poked = true;
        m_wake.notify_all();
    }

private:
    class Worker : public QThread
    {
    public:
        explicit Worker(SshFetcher *owner) : m_owner(owner) {}
        void run() override { m_owner->tailLoop(); }

    private:
        SshFetcher *m_owner;
    };

    void tailLoop();
    void pollOnce();
    bool establish(bool mayPrompt, bool patient, QString *error, SshSession::Failure *failure,
                   bool *reachedServer);
    void reconnect();
    bool fetchForward(qint64 fromRemoteOffset, qint64 toRemoteOffset);
    void publishHeldCommits();
    bool beginGeneration(qint64 remoteSize);
    bool remoteHeadDiffersFromSpool();
    bool stallProbeDue();
    bool restartGeneration();
    bool takeFreshRequest();
    bool overlapMatches(const FetchStatus &held, qint64 consumed, SshSession::ReadPattern pattern);
    enum class PendingStep { Waiting, Joined, Failed };
    PendingStep advancePendingRotation();
    void beginPendingRotation(bool viaHandle);
    void setError(const QString &message);
    void setWaiting(const QString &message);
    void setState(FetchStatus::State state);
    void logStateChange(FetchStatus::State state, const QString &message);

    bool stopping() const
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_stopping;
    }

    // Make the live session reachable by abort(), or stop making it so. Called only from
    // the thread that OWNS the session, and always with the withdrawal happening before
    // the object goes away — which is what makes requestStop()'s abort safe to issue from
    // the GUI thread at any moment: under m_mutex, m_abortable is either a live session
    // or null, never a dangling one.
    void publishSession(SshSession *session)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_abortable = session;
    }

    void resetSession()
    {
        publishSession(nullptr);
        m_session.reset();
    }

    RemoteLocation  m_location;
    SshFetchOptions m_options;
    // Where to connect, asked before every connect, and whether that is still the device,
    // asked every poll — when set (EndpointResolver.h). Unset for every address a person
    // types, which then connects to m_location exactly as before and never asks again.
    EndpointSource  m_endpoint;
    // The far end the live session reached. WORKER-ONLY, like m_session: m_location is the
    // one the GUI thread reads, which is why a resolved endpoint never goes there.
    RemoteLocation  m_connectedTo;
    QString         m_spoolDir;

    std::unique_ptr<SshSession> m_session; // the worker's, from the moment it starts
    std::unique_ptr<Worker>     m_worker;
    // The same session as m_session when there is one, but guarded — the one handle
    // another thread may touch, and only to call abort(). See publishSession().
    SshSession                 *m_abortable = nullptr;

    mutable std::mutex      m_mutex;
    std::condition_variable m_wake;
    FetchStatus    m_status;
    bool           m_stopping = false;
    bool           m_poked = false;
    // Latched when a reconnect was REFUSED rather than merely unsuccessful — a changed
    // host key, rejected credentials, or a password needed with nobody to ask. The loop
    // then stops attempting reconnects and only waits, because retrying gets the same
    // answer forever. pokeNow() (File ▸ Reconnect, which does have a prompter) clears
    // it, so the user can always ask again; nothing else can.
    bool           m_reconnectRefused = false;
    // Permission for the NEXT attempt to ask a person something. Set by start() (the
    // user's own open) and by pokeNow() (File ▸ Reconnect), consumed by reconnect().
    bool           m_wantsPrompter = false;
    // True while m_wantsPrompter is a permission CARRIED OVER from an attempt that never
    // reached a server (reconnect()). Such an attempt may still ask, but it is no longer the
    // one a person is watching, so it is as impatient as any other retry — otherwise a host
    // that is down would be retried on the full connect timeout for as long as it stays down.
    bool           m_permissionCarried = false;

    // Fetcher-thread only, so no lock: whether an unattended attempt that suddenly needs
    // a person is still worth repeating, and the clock it is measured on. A reboot is the
    // case this exists for — see SshRetryPolicy.h, which is where the whole of the
    // reasoning lives.
    ReconnectGrace m_grace;
    QElapsedTimer  m_sinceStart;

    // Fetcher-thread only: true while the prime is running, so fetchForward() records
    // what it has written without publishing it. m_heldCommit is the pending figure and
    // is written under m_mutex like the rest of the status it belongs to.
    bool   m_holdBackCommits = false;
    qint64 m_heldCommit = 0;

    // Fetcher-thread only, so no lock: the last stat, used by the rotation fallback.
    qint64 m_lastMtime = kUnknownMtime;
    qint64 m_lastSize = 0;
    // Fetcher-thread only. Left INVALID so the first stall probes at once; restarted only
    // when a compare actually runs, and deliberately not reset when the log grows — a
    // bursty log alternates growing and stalling, and resetting on growth would fire the
    // compare on every other poll, which is the whole thing this exists to prevent.
    QElapsedTimer m_stallProbe;

    // Under m_mutex: File ▸ Reload asked for a fresh generation (requestFreshGeneration()).
    bool m_freshRequested = false;

    // Fetcher-thread only: a rotation being CONTINUED rather than started over (SPEC.md §3,
    // ARCHITECTURE.md §6.3). The old file is read until it has been quiet for
    // kRotationQuiesceMs — through the handle while one still tracks it, else once, through
    // the name the rotation scheme says it was given — and only then is the new file joined
    // on, with a mark at the join.
    struct PendingRotation
    {
        bool active = false;
        bool viaHandle = false;  // the SFTP handle still reads the renamed old file
        bool skipQuiet = false;  // a reconnect: the outage was the wait
        bool recovered = false;  // the old file is done with; only the join is left
        bool clean = true;       // nothing between the two files is missing
        QElapsedTimer quiet;     // since the old file last grew
    };
    PendingRotation m_pending;
};

namespace {

// The far file's offset of the next byte to fetch. With no rotation continued,
// segmentSpoolStart is 0 and this is the `baseOffset + committedSize` it always was.
qint64 consumedOf(const FetchStatus &s)
{
    return s.baseOffset + s.committedSize - s.segmentSpoolStart;
}

// The far end's files, as RotationRecovery asks for them — on the session the fetcher
// already holds, so finding a rotated file costs no connect.
class SshFarFileOps : public FarFileOps
{
public:
    explicit SshFarFileOps(SshSession &session) : m_session(session) {}

    std::optional<QStringList> listDir(const QString &dir) override
    {
        QStringList names;
        bool existed = false;
        if (!m_session.listDir(dir, &names, &existed, nullptr) || !existed)
            return std::nullopt;
        return names;
    }

    std::optional<QByteArray> readRange(const QString &path, qint64 offset, qint64 length) override
    {
        QByteArray out;
        bool existed = false;
        if (!m_session.readRangeAt(path, offset, length, &out, &existed, nullptr) || !existed)
            return std::nullopt;
        return out;
    }

    std::optional<QByteArray> readWhole(const QString &path, qint64 cap) override
    {
        auto out = readRange(path, 0, cap + 1);
        if (out && out->size() > cap)
            return std::nullopt;
        return out;
    }

private:
    SshSession &m_session;
};

} // namespace

// Connect, open the remote file, and prime enough of it for a format sample. On success
// the session is live and the state is Live. Shared by start(), which runs on the thread
// that opened the document and may prompt, and by the worker's reconnect, which may not
// — the only difference between the two is the prompter, which is why this takes one.
bool SshFetcher::establish(bool mayPrompt, bool patient, QString *error,
                           SshSession::Failure *failure, bool *reachedServer)
{
    *reachedServer = false;
    // An unattended retry is IMPATIENT where the first attempt is patient. A person
    // watching a connect they asked for will wait; a timer retrying in the background
    // has nothing to lose by giving up early, because the next attempt is seconds away
    // and every second spent in this one is a second the host is not being left alone.
    const int timeout = patient ? m_options.timeoutMs
                                : qMin(m_options.timeoutMs, kRetryTimeoutMs);

    // A DISCOVERED DEVICE IS FOUND AGAIN BEFORE EVERY CONNECT, the first and each reconnect —
    // which is exactly when one that moved needs finding. `endpoint` is the concrete far end
    // for this attempt, and it is a LOCAL and not m_location: the GUI thread reads m_location
    // (setState()'s diagnostic line, from requestStop()), so rewriting it here would be a race
    // on a QString no test would ever catch. Not found is a WAIT, through Unreachable, which
    // reconnect() already treats as one.
    RemoteLocation endpoint = m_location;
    if (m_endpoint.resolve) {
        QString why;
        const auto found = m_endpoint.resolve([this]() { return stopping(); }, &why);
        if (!found) {
            if (error)
                *error = why;
            *failure = SshSession::Failure::Unreachable;
            if (status().state != FetchStatus::State::Waiting)
                setWaiting(why);
            return false;
        }
        endpoint = *found;
    }

    // A retry out of Waiting stays Waiting until it actually gets somewhere. Announcing
    // "Connecting…" on every attempt would flap the state several times a minute, and
    // because originVanished() reads it, the document upstream would bounce out of the
    // waiting state and straight back into it — a flickering view for a log that has
    // not moved. "Connecting" is for the first attempt, which a person is watching.
    if (status().state != FetchStatus::State::Waiting)
        setState(FetchStatus::State::Connecting);

    // THE connection-attempt line (DiagnosticLog.h). Throttled per target rather than per
    // file, because "one prompt per host" means several files on one box share a connect
    // hold and would otherwise each announce the same attempt; and because a host that is
    // down is retried every five seconds forever, which is the case the suppressed count
    // exists to report honestly rather than the case to fill the file with.
    //
    // An attempt the USER asked for is never throttled: it is one line, they are watching
    // for it, and it is the line a bug report is opened around.
    const QString attempt = QStringLiteral("connect attempt: %1 (timeout %2 ms, %3)")
                                .arg(m_location.toString())
                                .arg(timeout)
                                .arg(QString::fromLatin1(mayPrompt ? "may ask" : "unattended"));
    if (mayPrompt)
        diagLog("ssh", attempt);
    else
        diagLogEvery(60000, "ssh", m_location.target(), attempt);

    resetSession();
    // One connect at a time to this host, so that N files on it still cost ONE password
    // prompt — the property that used to fall out of every connect running on the GUI
    // thread, and that has to be arranged now that they do not (SshPrompter.h). Held
    // until this function returns, which is deliberately past authentication: the point
    // is for the waiters to find the password in the cache rather than ask for it.
    SshConnectHold hold(endpoint.target(), [this]() { return stopping(); });
    if (!hold.held()) {
        if (error)
            *error = Tr::tr("Cancelled while waiting to connect to %1.").arg(m_location.host);
        *failure = SshSession::Failure::Unreachable;
        return false;
    }

    m_session = std::make_unique<SshSession>();
    // So a connect gives up as soon as nobody wants it any more, rather than running out
    // its timeout first. Read from this thread only, which is why it can look at
    // m_stopping through the ordinary accessor.
    m_session->setAbandonCheck([this]() { return stopping(); });
    publishSession(m_session.get());

    // Every question goes through the relay, whichever thread this is on. On the
    // application thread the gate runs it inline, so an interactive open behaves exactly
    // as it did; off it, the question travels and the answer comes back.
    //
    // The relay is handed no prompter and resolves the live one per call (PromptRelay.h):
    // this fetcher's thread can outlive the window whose prompter it would otherwise have
    // cached, since a fetcher is retired rather than joined. `mayPrompt` is the
    // permission, not the pointer — a null prompter at call time refuses by itself.
    PromptRelay relay;
    SshPrompter *asker = mayPrompt ? &relay : nullptr;
    // The one connect in the process entitled to compress, and only where the host was
    // ticked for it (SshFetchOptions::compress, SshSession::compressionFor).
    if (!m_session->connectTo(endpoint, asker, timeout, error, failure,
                              SshSession::Need::LogTransport,
                              SshSession::compressionFor(SshSession::Purpose::Fetch,
                                                         m_options.compress))) {
        *reachedServer = m_session->reachedServer();
        resetSession();
        return false;
    }
    *reachedServer = true;
    m_connectedTo = endpoint;
    if (!m_session->openFile(error, failure)) {
        resetSession();
        return false;
    }

    const SshSession::Attrs attrs = m_session->statPath();
    if (!attrs.valid) {
        // Opened and then unstattable, which is odd enough to be worth asking the server
        // about rather than reporting as a bare "cannot read": one round trip, on a path
        // that has already gone wrong.
        if (error) {
            *error = remotePathTroubleText(m_session->classifyPath(), m_location.path,
                                           m_location.host);
        }
        // Connected, authenticated, opened — and then could not stat it. Whatever that
        // is, it is about the file rather than the trust, so it is worth trying again.
        *failure = SshSession::Failure::NoSuchFile;
        resetSession();
        return false;
    }
    m_lastMtime = attrs.mtime;
    m_lastSize = attrs.size;

    // A RECONNECT TO A LOG CONTINUED ACROSS ROTATIONS KEEPS ITS HISTORY (SPEC.md §3). With a
    // rotation scheme set, everything the spool holds is a record of what the log said, and
    // starting a new generation would throw it away for no better reason than the link
    // having dropped. So: the same file, still holding what was read → carry on from where
    // the spool ends; anything else → the log rotated while loftail could not see it, which
    // is continued exactly as a rotation seen live is, with no quiet wait (the outage was
    // the wait). Reload's fresh start is the one way past this.
    {
        const FetchStatus held = status();
        const bool fresh = takeFreshRequest();
        if (!fresh && held.generation > 0 && held.committedSize > 0
            && continuousRotationFor(m_location.toString())) {
            const qint64 consumed = consumedOf(held);
            if (!m_pending.active && attrs.size >= consumed
                && overlapMatches(held, consumed, SshSession::ReadPattern::Isolated)) {
                if (attrs.size > consumed && !fetchForward(consumed, attrs.size)) {
                    if (error)
                        *error = status().error;
                    *failure = SshSession::Failure::Unreachable;
                    resetSession();
                    return false;
                }
                setState(FetchStatus::State::Live);
                diagLog("ssh", QStringLiteral("reconnected: %1 — resumed at %2 in the same "
                                              "generation")
                                   .arg(m_location.toString())
                                   .arg(consumed));
                *failure = SshSession::Failure::None;
                return true;
            }
            if (!m_pending.active)
                beginPendingRotation(false);
            m_pending.viaHandle = false;
            m_pending.skipQuiet = true;
            if (advancePendingRotation() != PendingStep::Joined) {
                if (error)
                    *error = status().error;
                *failure = SshSession::Failure::Unreachable;
                resetSession();
                return false;
            }
            *failure = SshSession::Failure::None;
            return true;
        }
        if (fresh)
            m_pending = {};
    }

    setState(FetchStatus::State::Priming);
    if (!beginGeneration(attrs.size)) {
        // A spool that cannot be created is not the server's fault, but it is still a
        // failed open: carrying on would prime the new file's bytes into whatever spool
        // the last generation left, and the setState(Live) at the end of this function
        // would then erase the reason. Reported as retryable-unattended because that is
        // what a cache directory which is briefly unwritable or full actually is — a
        // refusal would latch this tab for the rest of the session (SshRetryPolicy.h).
        if (error)
            *error = status().error;
        *failure = SshSession::Failure::Unreachable;
        resetSession();
        return false;
    }

    // Enough for the format sample before anything upstream is told there are bytes, so
    // the Document does not settle its format and its encoding against a fraction of one.
    //
    // PUBLISHED ALL AT ONCE, which is the rule stated in SourceFetcher.h: the first
    // committedSize a fetcher publishes is either the whole prime or the whole stream.
    // The document leaves its waiting state at the first committed byte and settles both
    // from what it can then read, once and for good — so a per-chunk publish here would
    // hand it whatever the first SFTP read happened to return. Both libssh2 and the exec
    // fallback may return short, and Decoder::detect() over 4 KB is not always the same
    // answer as over 64 KB.
    const qint64 base = status().baseOffset;
    const qint64 primeTo = qMin(attrs.size, base + kPrimeBytes);
    m_holdBackCommits = true;
    const bool primed = primeTo <= base || fetchForward(base, primeTo);
    m_holdBackCommits = false;
    if (!primed) {
        if (error)
            *error = status().error;
        *failure = SshSession::Failure::Unreachable; // the transfer died mid-prime
        resetSession();
        return false;
    }
    publishHeldCommits();

    setState(FetchStatus::State::Live);
    // Nothing is said IN THE STATUS BAR about the exec fallback or the size rung it
    // settled on. A tail that is working is the ordinary case whatever transport carries
    // it, and a permanent line in the status bar is read once and ignored forever after.
    // The costs that are worth interrupting for are the ones that stop the tail working,
    // and those already speak for themselves as errors — the 64 MB `wc` ceiling names its
    // own remedy (§6.3.1).
    //
    // The DIAGNOSTIC log is the opposite case and gets all of it: which transport and
    // which size rung a server settled on is the first thing anybody debugging a remote
    // tail wants to know, and by the time they ask, the connect is long past.
    diagLog("ssh", QStringLiteral("connected: %1 — transport %2, size via %3, "
                                  "fstat tracks handle: %4, remote size %5")
                       .arg(m_location.toString(),
                            QString::fromLatin1(SshSession::modeName(m_session->mode())),
                            QString::fromLatin1(sizeSourceName(m_session->sizeSource())),
                            QString::fromLatin1(m_session->fstatTracksHandle() ? "yes" : "no"))
                       .arg(attrs.size));
    *failure = SshSession::Failure::None;
    return true;
}

bool SshFetcher::start(const QString &spoolDir, QString *error)
{
    Q_UNUSED(error); // nothing here can fail any more; see below
    m_spoolDir = spoolDir;

    // NOTHING BLOCKING HAPPENS HERE. This runs on the thread that opened the document,
    // and it used to connect, authenticate and fetch 128 KB before returning — which is
    // why opening a remote log froze the window for as long as the far end took, and why
    // restoring a session with one showed no window at all until it was done.
    //
    // The connect is now the worker's first job. What the caller gets back immediately is
    // a legal, empty spool in State::Connecting, which notReadyYet() reads as "wait" — so
    // the tab appears at once, says what it is doing, and fills in when the bytes arrive,
    // by the same M13 machinery a log that has not been written yet uses (§6.5).
    //
    // Whether the first attempt MAY ask is decided here, on the thread that would be
    // asked — but only as a permission, never as a pointer to the prompter itself, which
    // this thread may outlive (PromptRelay.h). Every attempt after the first is
    // unattended and may not ask at all (reconnect()).
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_wantsPrompter = sshPrompter() != nullptr;
        m_status.state = FetchStatus::State::Connecting;
    }

    // Started before the worker, because the worker reads it on its very first pass and
    // QElapsedTimer::elapsed() on an unstarted timer answers nothing meaningful.
    m_sinceStart.start();
    m_worker = std::make_unique<Worker>(this);
    m_worker->start();
    return true;
}

void SshFetcher::requestStop()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_stopping)
        return;
    m_stopping = true;
    m_wake.notify_all();

    // Wakes a worker sleeping between polls; the abort below is for one that is inside
    // libssh2, where the only thing that would otherwise end the wait is the session
    // timeout. Between them there is no state in which asking this fetcher to stop
    // leaves it blocked for longer than a moment — which is what lets the registry bury
    // it without waiting and lets quitting stay quick (SourceSpool.h, retire()).
    if (m_abortable)
        m_abortable->abort();
    // Published HERE rather than when the worker actually exits, because Cancel keeps
    // the spool readable and its document on screen (SourceSpool::cancel): the state a
    // reader sees the moment it cancels should be the state it asked for, not the one
    // it gets a poll later. Nothing waits on the worker to make this true.
    m_status.state = FetchStatus::State::Disconnected;
    m_status.error.clear();
}

// One diagnostic line per STATE CHANGE, and only per change (DiagnosticLog.h). The three
// setters below all funnel here after comparing, because setState(Live) in particular is
// called on every poll that fetched anything: logging unconditionally would put one line
// per second per remote log into the file and bury the transition that mattered.
//
// Emitted OUTSIDE m_mutex — the callers release it first — so the diagnostic log's own
// lock is never taken while this fetcher's is held. Nothing needs that ordering today;
// it costs nothing to make it unable to matter.
void SshFetcher::logStateChange(FetchStatus::State state, const QString &message)
{
    QString line = m_location.toString() + QStringLiteral(": ") + fetchStateName(state);
    if (!message.isEmpty())
        line += QStringLiteral(" — ") + message;
    diagLog("ssh", line);
}

void SshFetcher::setState(FetchStatus::State state)
{
    FetchStatus::State previous;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        previous = m_status.state;
        m_status.state = state;
        // Waiting carries its explanation the same way Error does, so neither clears it.
        if (state != FetchStatus::State::Error && state != FetchStatus::State::Waiting)
            m_status.error.clear();
        // A published deadline belongs to the sleep that is about to happen, and every
        // one of these runs from INSIDE an attempt — so whatever was scheduled is being
        // carried out right now and there is nothing left to count down to. tailLoop()
        // is the only thing that sets one, immediately before it waits.
        m_status.retryAtMs = 0;
    }
    if (previous != state)
        logStateChange(state, QString());
}

void SshFetcher::setError(const QString &message)
{
    bool changed = false;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        // The MESSAGE counts as part of the state here: a host that fails a different way
        // on the next attempt has changed something worth a line, even though it was
        // already in Error.
        changed = m_status.state != FetchStatus::State::Error || m_status.error != message;
        m_status.state = FetchStatus::State::Error;
        m_status.error = message;
        m_status.retryAtMs = 0;
    }
    if (changed)
        logStateChange(FetchStatus::State::Error, message);
}

void SshFetcher::setWaiting(const QString &message)
{
    // Not an error: the host or the log is not there, and this fetcher is still trying.
    // SpooledLogSource::originVanished() reads this, which is how the document upstream
    // knows to show itself as waiting rather than as broken (§6.5).
    bool changed = false;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        changed = m_status.state != FetchStatus::State::Waiting || m_status.error != message;
        m_status.state = FetchStatus::State::Waiting;
        m_status.error = message;
        m_status.retryAtMs = 0;
    }
    if (changed)
        logStateChange(FetchStatus::State::Waiting, message);
}

// Open a fresh spool file and publish it as the new generation. Never rewrites the
// current one: the index worker may be mmapping it, and record offsets index it.
//
// ANSWERS WHETHER IT SUCCEEDED, and every caller must act on that. A failure leaves the
// OLD generation published — its base offset, its committed size, its spool file — so a
// caller that carries on regardless fetches the new remote file's bytes onto the end of
// the previous file's spool, which the reader is still indexing by offset. It is also
// why the callers set Priming BEFORE calling this and not after: setState() clears
// m_status.error for every state that is not Error or Waiting, so a state published
// afterwards erases the reason this just gave (bugs.md 40).
bool SshFetcher::beginGeneration(qint64 remoteSize)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const quint64 next = m_status.generation + 1;
    lock.unlock();

    // Where in the remote file this generation starts. Whole file by default, so a
    // remote log opens exactly like a local one; a tail start is opt-in for a log too
    // large to copy down.
    qint64 base = 0;
    if (m_options.tailStartBytes > 0 && remoteSize > m_options.tailStartBytes)
        base = remoteSize - m_options.tailStartBytes;

    const QString path = spoolPath(next);
    QFile spool(path);
    if (!spool.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        setError(Tr::tr("Cannot write the local cache file %1.").arg(path));
        return false;
    }
    spool.close();

    lock.lock();
    m_status.baseOffset = base;
    m_status.committedSize = 0;
    // A new generation is a new spool file, so nothing continued into the old one carries
    // over: its marks name offsets in a file the reader is about to stop reading.
    m_status.segmentSpoolStart = 0;
    m_status.segments.clear();
    m_heldCommit = 0; // a new generation starts the hold's tally over too
    m_status.totalSize = remoteSize;
    m_status.generation = next; // published LAST, once its file exists and is empty
    return true;
}

bool SshFetcher::fetchForward(qint64 fromRemoteOffset, qint64 toRemoteOffset)
{
    const quint64 generation = status().generation;
    const QString path = spoolPath(generation);
    QFile spool(path);
    if (!spool.open(QIODevice::Append)) {
        setError(Tr::tr("Cannot append to the local cache file %1.").arg(path));
        return false;
    }

    // SIZED TO THE WORK, not to the chunk. A tailing log's ordinary poll fetches the few
    // kilobytes that were written since the last one, and allocating and touching a whole
    // chunk for that — once per poll, per open remote tab — is the cost that would make
    // the chunk's size a per-tab standing charge rather than something spent only while a
    // catch-up is running (SshFetcher.h). qBound and not qMin because a span of zero is
    // reachable, and a negative resize is not a thing to find out about later.
    const qint64 span = qBound(qint64(0), toRemoteOffset - fromRemoteOffset, kSshFetchChunkBytes);
    QByteArray buffer;
    buffer.resize(qsizetype(span));
    qint64 offset = fromRemoteOffset;

    while (offset < toRemoteOffset) {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_stopping)
                break;
            // A rotation started while this loop ran: abandon it, the new generation
            // owns the spool now.
            if (m_status.generation != generation)
                break;
        }

        // Against `span` and not against the chunk, which is the same number on every
        // pass — `offset` only ever advances — and says so where the buffer is, rather
        // than leaving "the ask can never exceed the allocation" to be re-derived.
        const qint64 want = qMin(span, toRemoteOffset - offset);
        QString readError;
        const qint64 got = m_session->readAt(offset, buffer.data(), want, &readError);
        if (got < 0) {
            spool.close();
            setError(readError.isEmpty()
                         ? Tr::tr("Lost the connection to %1.").arg(m_location.host)
                         : readError);
            return false;
        }
        if (got == 0)
            break; // the remote file grew no further after all

        if (spool.write(buffer.constData(), got) != got || !spool.flush()) {
            spool.close();
            setError(Tr::tr("Cannot write to the local cache file %1.").arg(path));
            return false;
        }
        offset += got;

        // Publish only AFTER the bytes are on disk. That ordering is the entire
        // synchronisation between this thread and the GUI thread: a reader clamps to
        // committedSize, so it can never observe a half-written chunk (§6.3).
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_status.generation != generation)
            break;
        m_heldCommit = m_status.segmentSpoolStart + (offset - m_status.baseOffset);
        m_status.totalSize = qMax(m_status.totalSize, m_status.segmentSpoolStart + offset);
        // Withheld during the prime, and only during it, so that the first size anyone
        // sees covers the whole format sample rather than one short read of it. See
        // establish(); publishHeldCommits() ends the hold.
        if (!m_holdBackCommits)
            m_status.committedSize = m_heldCommit;
    }

    spool.close();
    return true;
}

void SshFetcher::publishHeldCommits()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_status.committedSize = std::max(m_heldCommit, m_status.committedSize);
}

bool SshFetcher::stallProbeDue()
{
    if (m_stallProbe.isValid() && m_stallProbe.elapsed() < kStallProbeMs)
        return false;
    // start(), not restart(): restart() on a timer that was never started reports a
    // meaningless elapsed value, and this one is deliberately invalid to begin with.
    m_stallProbe.start();
    return true;
}

bool SshFetcher::remoteHeadDiffersFromSpool()
{
    const FetchStatus current = status();
    // Against the CURRENT FILE's part of the spool, which begins at segmentSpoolStart: once
    // a rotation has been continued, the spool's own head is an older file's, and comparing
    // against it would report a rotation on every paced compare for the life of the tab.
    const qint64 want = qMin(kHeadProbeBytes, current.committedSize - current.segmentSpoolStart);
    if (want <= 0)
        return false;

    QByteArray remote;
    remote.resize(want);
    QString readError;
    // ISOLATED: the next read is the fetch at the committed size, never here, so in exec
    // mode a stream started for these 4 KB would be given up on straight away — and on
    // Dropbear that left a `tail -c +1` running on the far end, one per probe, for the life
    // of the connection (bugs.md 61).
    if (m_session->readAt(current.baseOffset, remote.data(), want, &readError,
                          SshSession::ReadPattern::Isolated)
        != want)
        return false;

    const QByteArray local = spoolRange(spoolPath(current.generation), current.segmentSpoolStart,
                                        current.segmentSpoolStart + want);
    return local != remote;
}

// Start the log over in a new generation from the file now at its path — today's answer
// to a rotation, and still the whole answer for a log with no rotation scheme, which is
// why this is the old branch of pollOnce() moved here unchanged.
bool SshFetcher::restartGeneration()
{
    m_session->closeFile();
    QString openError;
    SshSession::Failure openFailure = SshSession::Failure::None;
    if (!m_session->openFile(&openError, &openFailure)) {
        // Mid-rotation the new file may not exist for a moment, and after a removal
        // it never will: both are a wait, and the next poll sorts out which. So is a
        // link that died while reopening, which an exec session can now report from
        // here — everything Failure calls retryable-unattended waits rather than
        // erroring, because an error is a claim that waiting will not help.
        if (openFailure == SshSession::Failure::NoSuchFile
            || openFailure == SshSession::Failure::Unreachable)
            setWaiting(openError);
        else
            setError(openError);
        return false;
    }
    const SshSession::Attrs fresh = m_session->statPath();
    // The assignment above recorded the size of the file we have just rotated AWAY
    // from. Under the stalled-size rule that would read as a stall on the next poll
    // and spend a head compare answering a question nobody asked.
    if (fresh.valid)
        m_lastSize = fresh.size;
    // BOTH CALLS ARE GUARDED, and the order of the first two lines is the reason
    // the guard has to be here rather than after them: setState() clears
    // m_status.error for every state that is not Error or Waiting, so a Priming
    // published after a failed beginGeneration() erases the message it just set —
    // after which fetchForward() appends the new remote file's bytes onto the old
    // generation's spool, which the reader is still indexing by offset.
    if (!beginGeneration(fresh.valid ? fresh.size : 0))
        return false;
    setState(FetchStatus::State::Priming);
    const FetchStatus started = status();
    if (fresh.valid && fresh.size > started.baseOffset) {
        // Live ONLY IF THE RE-FETCH WORKED, exactly as the append branch below has
        // always done it. Publishing it regardless clears an error the fetch has
        // just set — a spool write that failed, or readAt() reporting the link gone
        // — and leaves a healthy status carrying no message: sourceStatusText() is
        // empty for Live, so nothing reaches the status bar or the placeholder,
        // notReadyYet() reads it as an ordinary empty remote log, and tailLoop()
        // takes the fast poll instead of the 5 s error pacing (bugs.md 40).
        if (!fetchForward(started.baseOffset, fresh.size))
            return false;
    }
    setState(FetchStatus::State::Live);
    return true;
}

bool SshFetcher::takeFreshRequest()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const bool fresh = m_freshRequested;
    m_freshRequested = false;
    return fresh;
}

// Whether the far file still holds, just before `consumed`, the bytes the spool ends with.
// A failed READ is not evidence of a rotation — the fetch that follows reports the link —
// so only a read that came back and disagreed answers false.
bool SshFetcher::overlapMatches(const FetchStatus &held, qint64 consumed,
                                SshSession::ReadPattern pattern)
{
    const qint64 k = qMin(kRotationOverlapBytes, held.committedSize - held.segmentSpoolStart);
    if (k <= 0 || consumed < k)
        return true;
    QByteArray remote(qsizetype(k), '\0');
    qint64 got = 0;
    while (got < k) {
        QString readError;
        const qint64 n = m_session->readAt(consumed - k + got, remote.data() + got, k - got,
                                           &readError, pattern);
        if (n < 0)
            return true;
        if (n == 0)
            break;
        got += n;
    }
    if (got < k)
        return false; // the file no longer reaches where it was read to
    return remote == spoolRange(spoolPath(held.generation), held.committedSize - k,
                                held.committedSize);
}

void SshFetcher::beginPendingRotation(bool viaHandle)
{
    m_pending = {};
    m_pending.active = true;
    m_pending.viaHandle = viaHandle;
    m_pending.quiet.start();
    diagLog("ssh", QStringLiteral("rotation of %1 will be continued — old file read %2")
                       .arg(m_location.toString(),
                            QString::fromLatin1(viaHandle ? "through the open handle"
                                                          : "by its rotated name")));
}

SshFetcher::PendingStep SshFetcher::advancePendingRotation()
{
    const auto scheme = continuousRotationFor(m_location.toString());
    const auto lostLink = [this]() {
        resetSession();
        setWaiting(Tr::tr("Lost the connection to %1 — reconnecting…").arg(m_location.host));
        return PendingStep::Failed;
    };

    if (!m_pending.recovered) {
        FetchStatus held = status();
        const qint64 consumed = consumedOf(held);
        if (m_pending.viaHandle) {
            // DRAINED THROUGH THE HANDLE, which still names the renamed file: whatever the
            // writer adds before it reopens is read where it was written, with no name to
            // guess and nothing to verify.
            const SshSession::Attrs byHandle = m_session->statHandle();
            if (byHandle.valid && byHandle.size > consumed) {
                if (!fetchForward(consumed, byHandle.size))
                    return m_session->isConnected() ? PendingStep::Failed : lostLink();
                m_pending.quiet.start();
                return PendingStep::Waiting;
            }
            if (byHandle.valid && !m_pending.skipQuiet
                && m_pending.quiet.elapsed() < kRotationQuiesceMs)
                return PendingStep::Waiting;
            if (byHandle.valid) {
                m_pending.recovered = true;
                m_pending.clean = true;
            } else {
                m_pending.viaHandle = false; // the handle went: find the old file by name
            }
        }
        if (!m_pending.recovered) {
            if (!m_pending.skipQuiet && m_pending.quiet.elapsed() < kRotationQuiesceMs)
                return PendingStep::Waiting;
            held = status();
            RecoveryRequest request;
            request.logPath = m_location.path;
            request.consumed = consumedOf(held);
            request.witness = segmentWitness(spoolPath(held.generation), held.segmentSpoolStart,
                                             held.committedSize);
            SshFarFileOps ops(*m_session);
            RecoveryResult result;
            if (scheme)
                result = recoverRotatedTail(*scheme, request, ops);
            if (!m_session->isConnected())
                return lostLink();
            diagLog("ssh", describeJoin(m_location.toString(), result));
            if (!result.remainder.isEmpty()) {
                if (!appendToSpool(spoolPath(held.generation), result.remainder)) {
                    setError(Tr::tr("Cannot write to the local cache file %1.")
                                 .arg(spoolPath(held.generation)));
                    return PendingStep::Failed;
                }
                std::unique_lock<std::mutex> lock(m_mutex);
                m_status.committedSize += result.remainder.size();
                m_heldCommit = m_status.committedSize;
            }
            m_pending.recovered = true;
            m_pending.clean = result.isClean();
        }
    }

    // JOIN THE NEW FILE. The mark is published only once it has opened, and before the
    // first byte of it is committed — a reader that sees the new file's bytes is thereby
    // guaranteed to see where they begin.
    m_session->closeFile();
    QString openError;
    SshSession::Failure openFailure = SshSession::Failure::None;
    if (!m_session->openFile(&openError, &openFailure)) {
        if (!m_session->isConnected())
            return lostLink();
        if (openFailure == SshSession::Failure::NoSuchFile
            || openFailure == SshSession::Failure::Unreachable)
            setWaiting(openError);
        else
            setError(openError);
        return PendingStep::Failed;
    }
    const SshSession::Attrs fresh = m_session->statPath();
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        SegmentMark mark;
        mark.start = m_status.committedSize;
        mark.whenMs = QDateTime::currentMSecsSinceEpoch();
        mark.kind = m_pending.clean ? SegmentMark::Kind::Continued : SegmentMark::Kind::Gap;
        m_status.segments.append(mark);
        m_status.segmentSpoolStart = m_status.committedSize;
        m_status.baseOffset = 0;
        m_heldCommit = m_status.committedSize;
    }
    m_pending = {};
    m_lastMtime = fresh.valid ? fresh.mtime : kUnknownMtime;
    m_lastSize = fresh.valid ? fresh.size : 0;
    m_stallProbe.invalidate();
    if (fresh.valid && fresh.size > 0 && !fetchForward(0, fresh.size))
        return PendingStep::Failed;
    setState(FetchStatus::State::Live);
    return PendingStep::Joined;
}

void SshFetcher::pollOnce()
{
    // A DEVICE THAT MOVED IS FOLLOWED NOW, not when its old link fails — which it may never
    // do, the old address answering for whatever machine has it since. The session is let go
    // exactly as a dropped link's is, so reconnect() finds the device again and opens a fresh
    // generation: the log REOPENED at the new address, with its records shown stale meanwhile.
    QString movedTo;
    if (m_endpoint.stillCurrent && !m_endpoint.stillCurrent(m_connectedTo, &movedTo)) {
        diagLog("ssh", QStringLiteral("%1 moved from %2:%3 to %4 — reconnecting")
                           .arg(m_location.toString(), m_connectedTo.host)
                           .arg(m_connectedTo.port)
                           .arg(movedTo));
        resetSession();
        setWaiting(Tr::tr("%1 moved to another address — reconnecting…")
                       .arg(m_location.displayHost()));
        // AT ONCE, not after the slow cadence a wait otherwise sleeps out: this is not a retry
        // of something that failed but a reconnect to an address the watch has just named.
        const std::scoped_lock lock(m_mutex);
        m_poked = true;
        return;
    }
    if (takeFreshRequest()) {
        m_pending = {};
        // A fresh start that could not open the file is asked again next poll, rather than
        // left to whatever the stat makes of a log whose spool still holds the old run.
        if (!restartGeneration()) {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_freshRequested = true;
        }
        return;
    }
    if (m_pending.active) {
        advancePendingRotation();
        return;
    }

    const SshSession::Attrs byName = m_session->statPath();
    if (!byName.valid) {
        if (!m_session->isConnected()) {
            // The connection dropped, not the file. Let go of the dead session so the
            // next turn of the loop re-establishes it — before M13 nothing ever did,
            // and a link that blipped stayed broken until the log was reopened.
            resetSession();
            setWaiting(Tr::tr("Lost the connection to %1 — reconnecting…")
                           .arg(m_location.host));
            return;
        }
        // Connected, and the path is not there: mid-rotation, or the log really has
        // been removed on the far end. Either way it is a WAIT — the next poll
        // resolves a rotation, and a removal is what the document upstream shows as
        // waiting (§6.5). Nothing is torn down either way.
        //
        // WHY, not "is not readable right now", which is what this said about a file that
        // was simply absent — the reported shape of this defect, and the sentence a tab
        // then repeats for as long as the outage lasts. Re-asked EVERY poll rather than
        // latched, which is what makes a folder somebody creates, or a permission
        // somebody fixes, show up on the next turn like any other change; the cost is one
        // O(1) round trip at the slow cadence, which is five seconds and up (tailLoop).
        setWaiting(remotePathTroubleText(m_session->classifyPath(), m_location.path,
                                         m_location.host));
        return;
    }

    // Measured by reading the whole file, and now large enough that doing so once every
    // kWcMinPollMs is no longer a reasonable thing to do to somebody else's machine.
    // Reported rather than quietly throttled further: the remedy is one utility away.
    if (m_session->sizeSource() == SizeSource::Wc && byName.size > kWcAbandonBytes) {
        setError(Tr::tr("%1 has grown past %2 MB, and %3 offers no way to measure it "
                        "except by reading all of it. Installing `stat` or `ls` on the "
                        "server fixes this.")
                     .arg(m_location.path)
                     .arg(kWcAbandonBytes / (1024LL * 1024))
                     .arg(m_location.host));
        return;
    }

    const FetchStatus current = status();
    const qint64 consumed = consumedOf(current);

    // What this poll's stat justifies, as a pure decision (SshExecCommands.h). It lives
    // there, ungated, because it is the only judgement this transport makes on its own and
    // a rule compiled in one configuration is a rule tested in one configuration — the
    // same argument shellQuote() and the size ladder are kept out here by.
    RemoteObservation seen;
    seen.size = byName.size;
    seen.mtime = byName.mtime;
    seen.lastSize = m_lastSize;
    seen.lastMtime = m_lastMtime;
    seen.consumed = consumed;
    seen.fstatTracksHandle = m_session->fstatTracksHandle();
    if (seen.fstatTracksHandle) {
        // Asked ONLY on the rung that can answer it: on the exec transport there is no
        // handle, and on an SFTP server whose FSTAT does not follow one the reply is a
        // fiction. A round trip either way, so it is not spent where it means nothing.
        const SshSession::Attrs byHandle = m_session->statHandle();
        seen.handleValid = byHandle.valid;
        seen.handleSize = byHandle.size;
    }
    const RotationVerdict verdict = rotationVerdict(seen);

    // The paced verdict is the one that costs a network read, and stallProbeDue() is the
    // budget: at most one small read every kStallProbeMs, shared by every reason for
    // wanting one. Without that fence a log being actively written would pay a 4 KB read
    // on every poll for the rest of its life, which is invariant #5's whole subject.
    bool rotated = verdict == RotationVerdict::Rotated;
    bool byContent = false;
    if (verdict == RotationVerdict::CompareNow
        || (verdict == RotationVerdict::ComparePaced && stallProbeDue())) {
        rotated = remoteHeadDiffersFromSpool();
        byContent = rotated;
    }

    if (rotated) {
        // Not throttled: a rotation is an event, not a repeating condition, and which
        // SIGNAL caught it is the whole diagnostic value of the line — a log that keeps
        // rotating by content compare is a log being rewritten in place, which reads
        // nothing like logrotate and is what somebody would be here to find out.
        const char *how = "handle/name size";
        if (byContent)
            how = "content compare";
        else if (byName.size < consumed)
            how = "shrink";
        diagLog("ssh", QStringLiteral("rotation detected: %1 — by %2 (size %3 → %4, "
                                      "consumed %5)")
                           .arg(m_location.toString(), QString::fromLatin1(how))
                           .arg(m_lastSize).arg(byName.size).arg(consumed));
    }

    m_lastMtime = byName.mtime;
    m_lastSize = byName.size;

    if (rotated) {
        // CONTINUED rather than started over where the log has a rotation scheme and the
        // spool holds something of the old file to continue from (SPEC.md §3).
        if (current.committedSize > 0 && continuousRotationFor(m_location.toString())) {
            beginPendingRotation(seen.handleValid && seen.handleSize != seen.size
                                 && seen.handleSize >= consumed);
            advancePendingRotation();
            return;
        }
        restartGeneration();
        return;
    }

    if (byName.size > consumed) {
        // A rotation the size and handle signals missed — the new file already past where
        // the old one was read to — would otherwise be spliced onto the old file's bytes at
        // the old file's offset, and append-only means nothing would ever heal it. So a
        // continuous fetch checks the last bytes it holds are still there before it appends.
        if (continuousRotationFor(m_location.toString())
            && !overlapMatches(current, consumed, SshSession::ReadPattern::Sequential)) {
            diagLog("ssh", QStringLiteral("rotation detected: %1 — by overlap compare")
                               .arg(m_location.toString()));
            beginPendingRotation(false);
            advancePendingRotation();
            return;
        }
        if (fetchForward(consumed, byName.size))
            setState(FetchStatus::State::Live);
        return;
    }

    // No change. Clear a previous error or wait so a blip does not stick in the status
    // bar, and so a log that reappeared stops reporting itself as missing.
    if (current.state == FetchStatus::State::Error
        || current.state == FetchStatus::State::Waiting) {
        setState(FetchStatus::State::Live);
    }
}

// One unattended attempt to (re)establish the session, from the worker thread.
//
// NO PROMPTER, deliberately and without exception — except for the one attempt the user
// asked for. A prompt is a modal dialog, and although one can now be carried to the
// application thread from here (PromptRelay), being ABLE to ask is not permission to: a
// dialog appearing while the user is doing something else, for a log they may have opened
// hours ago, is exactly what must not happen. So an unattended retry gets the SSH agent,
// the usual key files, and any password already accepted for this host — the common case,
// and entirely automatic. Anything that genuinely needs a person says so and waits to be
// asked again (§6.3, §6.5).
//
// m_wantsPrompter is the permission, and exactly two things set it: the document's own
// opening, and the user pressing Reconnect. It is consumed here, so it can never leak
// into the retry after the one it was granted for.
void SshFetcher::reconnect()
{
    bool mayPrompt = false;
    bool patient = false;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_wantsPrompter) {
            m_wantsPrompter = false;
            mayPrompt = true;
            patient = !m_permissionCarried;
            m_permissionCarried = false;
        }
    }

    QString error;
    SshSession::Failure failure = SshSession::Failure::None;
    bool reachedServer = false;
    const bool ok = establish(mayPrompt, patient, &error, &failure, &reachedServer);

    // THE PERMISSION IS SPENT BY AN ATTEMPT THAT COULD HAVE USED IT, NOT BY THE FIRST ONE.
    // A prompter is consulted only once a server is answering — its host key, then the auth
    // ladder, whose keychain rung is gated on there being somebody to ask. An attempt that
    // never got that far (the host down, a discovered device not on the network yet) asked
    // nobody anything, so consuming the permission there left the open with no way to sign
    // in at all: a session restored while the device was off found it later, connected
    // unattended, and latched "needs a password and there is no way to ask for one here"
    // for the life of the tab — with the password one keychain read away. So it is put
    // back, for the next attempt, until one actually reaches a server. That attempt is
    // still the OPEN's (the log has never been shown), which is what the permission was
    // granted for; every attempt after it is unattended exactly as before.
    if (mayPrompt && !ok && !reachedServer) {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_stopping) {
            m_wantsPrompter = true;
            m_permissionCarried = true;
        }
    }

    if (ok) {
        // Evidence that this host's credentials work unattended, and the thing that
        // buys the grace window below on the day it stops working.
        m_grace.signedIn();
        return;
    }

    if (failure == SshSession::Failure::Unreachable
        || failure == SshSession::Failure::NoSuchFile) {
        setWaiting(error);
        return;
    }

    // A host loftail HAS signed in to that now wants a person is, for a bounded while,
    // treated as a host that is still coming back rather than as one that has changed
    // its mind — because a reboot passes through exactly this state on its way up, and
    // latching here killed the tab for good on a condition that fixes itself in seconds
    // (SshRetryPolicy.h). The retry is unattended by construction: m_wantsPrompter was
    // consumed at the top of this function, so nothing inside the window can ask.
    if (failure == SshSession::Failure::NeedsPerson
        && m_grace.keepTrying(m_sinceStart.elapsed())) {
        setWaiting(error);
        // Throttled per target for the reason establish()'s attempt line is: a host that
        // is halfway up is retried every five seconds, and this is the state, not the
        // event.
        // A throttle key OF ITS OWN, not the bare target: establish()'s attempt line
        // already buckets on that, and sharing one would let either message suppress
        // the other.
        diagLogEvery(60000, "ssh", m_location.target() + QStringLiteral("/auth-grace"),
                     QStringLiteral("%1 needs a person but signed in before — still "
                                    "retrying unattended: %2")
                         .arg(m_location.target(), error));
        return;
    }

    // Refused, or needing a person there is nobody to be. Either way the next hundred
    // attempts get the same answer, so stop making them and say why; the state stays
    // Waiting for NeedsPerson, because from the user's side the log is still coming
    // once they sign in, and Error for a genuine refusal.
    if (failure == SshSession::Failure::NeedsPerson)
        setWaiting(error);
    else
        setError(error);
    // The one state a user cannot work out from the status bar: loftail has STOPPED
    // trying, and nothing but File ▸ Reconnect will make it start again. Worth a line of
    // its own rather than leaving the last setWaiting()/setError() to imply it, because
    // the two read identically to a host that is merely still down.
    diagLog("ssh", QStringLiteral("giving up on %1 until File ▸ Reconnect — %2")
                       .arg(m_location.toString(), error));
    std::unique_lock<std::mutex> lock(m_mutex);
    m_reconnectRefused = true;
}

void SshFetcher::tailLoop()
{
    forever {
        bool refused = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_stopping)
                return;
            refused = m_reconnectRefused;
        }

        if (m_session)
            pollOnce();
        else if (!refused)
            reconnect();
        // else: loftail has been told no. Sleep until poked (File ▸ Reconnect) or
        // stopped, rather than asking a host that has already refused.

        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_stopping)
            return;
        if (!m_poked) {
            // A connection that is failing, or a log that is not there yet, backs off
            // rather than hammering the host. Waiting paces with Error because it is
            // the same network cost — the difference between them is what the user is
            // told, not how often loftail tries.
            const bool slow = m_status.state == FetchStatus::State::Error
                || m_status.state == FetchStatus::State::Waiting;
            int wait = slow ? qMax(m_options.pollMs, 5000) : m_options.pollMs;
            // A log that can only be measured by reading all of it is polled far more
            // slowly than the user asked for, and that is not a tuning decision to leave
            // to them: the default is once a second, and once a second is a whole log
            // re-read every second on the machine being observed (invariant #5).
            if (m_session && m_session->sizeSource() == SizeSource::Wc)
                wait = qMax(wait, kWcMinPollMs);
            // SAY WHEN THE NEXT ATTEMPT IS, and only where it is worth saying: the slow
            // cadence is five seconds and up, which is a number a reader can use, while
            // a healthy tail's one-second poll is not a retry at all and would put a
            // countdown on a log that is working. A fetcher that has been REFUSED sleeps
            // here too and must publish nothing — it is waiting to be poked, not to try
            // again, and a countdown there would promise an attempt that never comes.
            m_status.retryAtMs = (slow && !refused) ? fetchMonotonicMs() + wait : 0;
            m_wake.wait_for(lock, std::chrono::milliseconds(wait));
            // The wait is over however it ended — the deadline, a poke or a stop — so
            // the deadline is spent. Left standing, a poked fetcher would count down
            // through the attempt the poke asked for.
            m_status.retryAtMs = 0;
        }
        m_poked = false;
    }
}

std::unique_ptr<SourceFetcher> makeSshFetcher(const RemoteLocation &location, QString *error)
{
    Q_UNUSED(error);
    return std::make_unique<SshFetcher>(location, sshFetchOptions(location));
}

std::unique_ptr<SourceFetcher> makeSshFetcher(const RemoteLocation &location, QString *error,
                                              EndpointSource endpoint)
{
    Q_UNUSED(error);
    // The options are keyed on the ADDRESS, which is what the funnel primed them under.
    return std::make_unique<SshFetcher>(location, sshFetchOptions(location), std::move(endpoint));
}

} // namespace loftail
