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

#include "ConsoleFetcher.h"

#include "DiagnosticLog.h"
#include "ExecTransport.h"
#include "RetryCountdown.h"
#include "RotationContinuation.h"
#include "SecretStore.h"
#include "SshExecCommands.h"
#include "SshPrompter.h"
#include "SshRetryPolicy.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QThread>

#include <condition_variable>
#include <mutex>
#include <utility>

namespace loftail {
namespace {

struct Tr
{
    Q_DECLARE_TR_FUNCTIONS(loftail::ConsoleFetcher)
};

// The slow cadence, shared with the network transport so two tabs on one machine do not count
// down to different instants.
constexpr int kSlowPollMs = 5000;

class ConsoleFetcher final : public SourceFetcher
{
public:
    ConsoleFetcher(RemoteLocation location, ConsoleFetcherBinding binding)
        : m_location(std::move(location)), m_binding(std::move(binding)) {}

    ~ConsoleFetcher() override
    {
        // WAITED FOR AND THEN RESET, SshFetcher's own shape and not merely its style: destroying
        // a QThread that is still running warns and may take the process with it. The wait costs
        // nothing, because the registry's reaper has already polled isStopped() before letting
        // this destructor run — it is here for the case where something destroys a fetcher
        // directly, which is exactly when the warning would be a crash.
        requestStop();
        if (m_worker) {
            m_worker->wait();
            m_worker.reset();
        }
        // ONLY NOW is the device handle released, and the order is the point: the port is what
        // the next open of this device needs back, and handing it over while a read is still in
        // flight is what would make a reopen race the wind-down (spoolDirName()'s own problem).
        m_device.reset();
    }

    bool start(const QString &spoolDir, QString *error) override
    {
        Q_UNUSED(error);   // nothing here can fail any more (M17): the tab goes up, then asks
        m_spoolDir = spoolDir;
        m_device = m_binding.acquire(m_location);
        // Decided on the thread that would be ASKED, exactly as SshFetcher decides it: a
        // permission, never a pointer (PromptRelay.h).
        m_wantsPrompter = sshPrompter() != nullptr;
        setState(FetchStatus::State::Connecting);
        m_worker = std::make_unique<Worker>(this);
        m_worker->start();
        return true;
    }

    void requestStop() override
    {
        {
            const std::scoped_lock lock(m_mutex);
            if (m_stopping)
                return;
            m_stopping = true;
        }
        m_wake.notify_all();
        if (m_device)
            m_device->abort();   // latched, never acted on: the thread inside the port owns it
        setState(FetchStatus::State::Disconnected);
    }

    bool isStopped() const override
    {
        return !m_worker || m_worker->isFinished();
    }

    FetchStatus status() const override
    {
        const std::scoped_lock lock(m_mutex);
        return m_status;
    }

    QString spoolPath(quint64 generation) const override
    {
        return m_spoolDir + QStringLiteral("/gen-%1.log").arg(generation);
    }

    void pokeNow() override
    {
        {
            const std::scoped_lock lock(m_mutex);
            // Clearing the latch is the whole of what File ▸ Reconnect does, and it grants the
            // next attempt a prompter: the reader is here now, which is what makes asking them
            // something reasonable where an unattended retry must not.
            m_refused = false;
            m_wantsPrompter = sshPrompter() != nullptr;
        }
        m_wake.notify_all();
    }

    // File ▸ Reload on a log continued across rotations starts it fresh (SPEC.md §3).
    void requestFreshGeneration() override
    {
        {
            const std::scoped_lock lock(m_mutex);
            m_freshRequested = true;
        }
        m_wake.notify_all();
    }

private:
    class Worker : public QThread
    {
    public:
        explicit Worker(ConsoleFetcher *owner) : m_owner(owner) {}
        void run() override { m_owner->tailLoop(); }

    private:
        ConsoleFetcher *m_owner;
    };

    void tailLoop();
    void pollOnce();
    bool establish();
    bool beginGeneration(qint64 size);
    bool fetchForward(qint64 from, qint64 to);
    bool restartGeneration();
    bool takeFreshRequest();
    bool overlapMatches(const FetchStatus &held, qint64 consumed);
    void beginPendingRotation();
    bool advancePendingRotation();
    void setState(FetchStatus::State state);
    void setError(const QString &message);
    void setWaiting(const QString &message);
    bool stopping() const
    {
        const std::scoped_lock lock(m_mutex);
        return m_stopping;
    }

    RemoteLocation                 m_location;
    QString                        m_spoolDir;
    ConsoleFetcherBinding          m_binding;
    std::shared_ptr<ConsoleSession> m_device;
    std::unique_ptr<ExecTransport> m_exec;
    std::unique_ptr<Worker>        m_worker;
    SerialFetchOptions             m_options;
    // The far end the device session was signed in at, for the "has it moved?" question.
    // WORKER-ONLY: m_location is the one the GUI thread reads.
    RemoteLocation                 m_connectedTo;
    bool                           m_signInAtOnce = false;   // worker-only, like the above
    ReconnectGrace                 m_grace;

    mutable std::mutex      m_mutex;
    std::condition_variable m_wake;
    FetchStatus             m_status;
    bool                    m_stopping = false;
    bool                    m_refused = false;
    bool                    m_wantsPrompter = false;
    qint64                  m_lastSize = 0;
    qint64                  m_lastMtime = kUnknownMtime;
    bool                    m_freshRequested = false;   // under m_mutex

    // Worker-only: a rotation being CONTINUED (SshFetcher's PendingRotation, less the handle —
    // a console has none, so the old file is always found again by its rotated name).
    struct PendingRotation
    {
        bool active = false;
        bool skipQuiet = false;
        bool recovered = false;
        bool clean = true;
        QElapsedTimer quiet;
    };
    PendingRotation         m_pending;
};

// The far file's offset of the next byte to fetch (SourceFetcher.h, segmentSpoolStart).
qint64 consumedOf(const FetchStatus &s)
{
    return s.baseOffset + s.committedSize - s.segmentSpoolStart;
}

// The device's files, as RotationRecovery asks for them, over the session already signed in.
// Existence is its own question, because `tail` on a file that is not there and on one that
// is empty print the same nothing; and a read is CHUNKED at the line's own chunk size, since
// one command asking a serial console for megabytes would outlast every deadline it has.
class ConsoleFarFileOps : public FarFileOps
{
public:
    explicit ConsoleFarFileOps(ConsoleSession &device) : m_device(device) {}

    std::optional<QStringList> listDir(const QString &dir) override
    {
        if (!exists(dir))
            return std::nullopt;
        QByteArray out;
        if (!m_device.run(listDirCommand(dir), &out))
            return std::nullopt;
        return parseListDirOutput(out);
    }

    std::optional<QByteArray> readRange(const QString &path, qint64 offset, qint64 length) override
    {
        if (!exists(path))
            return std::nullopt;
        QByteArray out;
        const qint64 chunk = qMax<qint64>(1, m_device.chunkBytes());
        QByteArray buffer;
        while (out.size() < length) {
            const qint64 want = qMin(chunk, length - out.size());
            buffer.resize(qsizetype(want));
            const qint64 got = m_device.readBytes(path, offset + out.size(), buffer.data(), want);
            if (got < 0)
                return std::nullopt;
            if (got == 0)
                break;
            out.append(buffer.constData(), qsizetype(got));
            if (got < want)
                break;
        }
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
    bool exists(const QString &path)
    {
        QByteArray probe;
        bool there = false;
        return m_device.run(configExistsCommand(path), &probe)
            && parseConfigExistsOutput(probe, &there) && there;
    }

    ConsoleSession &m_device;
};

void ConsoleFetcher::setState(FetchStatus::State state)
{
    const std::scoped_lock lock(m_mutex);
    if (m_status.state == state)
        return;
    m_status.state = state;
    // Cleared for every state that is not Error or Waiting, and the retry deadline with it: a
    // published deadline belongs to the sleep that is about to happen and to no other.
    if (state != FetchStatus::State::Error && state != FetchStatus::State::Waiting)
        m_status.error.clear();
    m_status.retryAtMs = 0;
    diagLog(m_binding.area, QStringLiteral("%1: %2").arg(m_location.toString(),
                                                  QString::fromLatin1(fetchStateName(state))));
}

void ConsoleFetcher::setError(const QString &message)
{
    const std::scoped_lock lock(m_mutex);
    m_status.state = FetchStatus::State::Error;
    m_status.error = message;
    m_status.retryAtMs = 0;
}

void ConsoleFetcher::setWaiting(const QString &message)
{
    // NOT AN ERROR: the device or the log is not there, and this fetcher is still trying.
    // SpooledLogSource::originVanished() reads exactly this state.
    const std::scoped_lock lock(m_mutex);
    m_status.state = FetchStatus::State::Waiting;
    m_status.error = message;
    m_status.retryAtMs = 0;
}

bool ConsoleFetcher::beginGeneration(qint64 size)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const quint64 next = m_status.generation + 1;
    lock.unlock();

    qint64 base = 0;
    if (m_options.tailStartBytes > 0 && size > m_options.tailStartBytes)
        base = size - m_options.tailStartBytes;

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
    // A new spool file: no mark continued into the old one means anything here.
    m_status.segmentSpoolStart = 0;
    m_status.segments.clear();
    m_status.totalSize = size;
    m_status.generation = next;   // published LAST, once its file exists and is empty
    return true;
}

bool ConsoleFetcher::fetchForward(qint64 from, qint64 to)
{
    const quint64 generation = status().generation;
    const QString path = spoolPath(generation);
    QFile spool(path);
    if (!spool.open(QIODevice::Append)) {
        setError(Tr::tr("Cannot append to the local cache file %1.").arg(path));
        return false;
    }

    const qint64 chunk = m_device->chunkBytes();
    qint64 at = from;
    QByteArray buffer;
    while (at < to && !stopping()) {
        const qint64 want = qMin(chunk, to - at);
        buffer.resize(int(want));
        const qint64 got = m_device->readBytes(m_location.path, at, buffer.data(), want);
        if (got < 0) {
            setError(Tr::tr("Could not read %1 from %2.").arg(m_location.path, m_location.host));
            return false;
        }
        if (got == 0)
            break;   // nothing more to be had this turn; the next poll asks again
        if (spool.write(buffer.constData(), got) != got) {
            setError(Tr::tr("Cannot write to the local cache file %1.").arg(path));
            return false;
        }
        spool.flush();
        at += got;
        // PUBLISHED ONLY AFTER THE WRITE HAS LANDED, which is the entire synchronisation
        // between this thread and the reader: refreshSize() clamps to this, so a half-written
        // chunk is not merely unlikely to be observed, it is unobservable.
        const std::scoped_lock lock(m_mutex);
        m_status.committedSize = m_status.segmentSpoolStart + (at - m_status.baseOffset);
    }
    return true;
}

bool ConsoleFetcher::establish()
{
    m_options = m_binding.options(m_location);

    // Where to sign in this time: the address itself, or — for a discovered device — wherever
    // the resolver finds it now. A LOCAL, never m_location, which the GUI thread reads.
    RemoteLocation endpoint = m_location;
    if (m_binding.endpoint.resolve) {
        QString why;
        const auto found = m_binding.endpoint.resolve([this]() { return stopping(); }, &why);
        if (!found) {
            setWaiting(why);   // a device that is not on the network has not turned up (M13)
            return false;
        }
        endpoint = *found;
    }

    // The password, if one is remembered, comes from the same cache and the same keychain the
    // network transport uses — keyed on target(), which for a device carries the `serial:`
    // prefix so a host of the same name cannot be handed this one's credential; and on the
    // TYPE's key for a discovered device (RemoteLocation::credentialTarget()).
    //
    // THE KEYCHAIN IS ASKED ONLY ON AN ATTENDED ATTEMPT, the SSH auth ladder's rule for its
    // reason: a keychain read can raise an unlock dialog, and an unattended reconnect hours
    // after the tab was opened must not put one in front of anybody. A console has no prompt
    // of its own, so this is the only rung there is between the cache and nothing (M28).
    const QString key = endpoint.credentialTarget();
    bool attended = false;
    {
        // CONSUMED, as SshFetcher::reconnect() consumes it: the first attempt and one after
        // File ▸ Reconnect are attended, every retry in between is not.
        const std::scoped_lock lock(m_mutex);
        attended = std::exchange(m_wantsPrompter, false);
    }
    if (!SshCredentialCache::has(key) && attended && !endpoint.effectiveUser().isEmpty()) {
        QString stored;
        if (secretStore()->read(sshSecretKey(key), &stored) == SecretStore::Result::Ok
            && !stored.isEmpty()) {
            SshCredentialCache::remember(key, stored);
        }
    }
    QByteArray password;
    if (SshCredentialCache::has(key))
        password = SshCredentialCache::password(key).toUtf8();

    const ConsoleSession::Ready ready =
        m_device->ensureReady(m_location.path, m_options, endpoint, password);
    if (!ready.ok) {
        if (ready.refused) {
            // Told no, by the login or by the byte-safety ladder. A refusal that keeps its tab
            // and says why (M17) — and LATCHED, because a wrong password in a preset and a line
            // that mangles bytes are neither of them things another poll fixes.
            //
            // THE GRACE WINDOW IS WHAT MAKES THAT SAFE ON A DEVICE THAT HAS SIGNED IN BEFORE.
            // A board rebooting answers its console before its login is ready, so the first
            // refusal after an outage is a MOMENT rather than a standing fact — which is
            // exactly the distinction ReconnectGrace was written for (SshRetryPolicy.h), and
            // exactly the case a serial console meets more often than a network one.
            if (m_grace.signedInOnce() && m_grace.keepTrying(fetchMonotonicMs())) {
                setWaiting(ready.reason);
                return false;
            }
            const std::scoped_lock lock(m_mutex);
            m_refused = true;
            m_status.state = FetchStatus::State::Error;
            m_status.error = ready.reason;
            return false;
        }
        setWaiting(ready.reason);
        return false;
    }
    m_grace.signedIn();
    m_connectedTo = endpoint;

    // The log-shaped half of the transport, bound to the device's two seams. Rebuilt on every
    // establish so that a reconnect settles its rungs afresh — settling once per session would
    // let one rotated-to file the chosen rung cannot parse strand the tab in "waiting".
    m_exec = std::make_unique<ExecTransport>(
        m_location.path, m_location.host,
        [this](const QString &command, QByteArray *out) { return m_device->run(command, out); },
        [this](qint64 offset, qint64 length) {
            QByteArray buffer;
            buffer.resize(int(length));
            return m_device->readBytes(m_location.path, offset, buffer.data(), length);
        });

    ExecTools tools;
    if (!m_exec->probe(&tools)) {
        setWaiting(Tr::tr("%1 answered, but `tail` and `head` are not there — loftail cannot "
                          "read a log without them.").arg(m_location.host));
        return false;
    }

    setState(FetchStatus::State::Priming);
    ExecTransport::Trouble trouble = ExecTransport::Trouble::None;
    QString why;
    if (!m_exec->openFile(&trouble, &why)) {
        if (trouble == ExecTransport::Trouble::Refused) {
            const std::scoped_lock lock(m_mutex);
            m_refused = true;
            m_status.state = FetchStatus::State::Error;
            m_status.error = why;
        } else {
            setWaiting(why);
        }
        return false;
    }

    const ExecAttrs attrs = m_exec->statPath();
    if (!attrs.ok) {
        setWaiting(Tr::tr("%1 is not readable on %2 right now.")
                       .arg(m_location.path, m_location.host));
        return false;
    }

    m_lastSize = attrs.size;
    m_lastMtime = attrs.mtime;

    // A SIGN-IN AGAIN — after a reboot, a dropped line, a device that moved — KEEPS THE HISTORY
    // of a log continued across rotations (SshFetcher::establish()'s rule, and the case a board
    // meets more often than a server does: a reboot is the ordinary event on a console). The
    // same file still holding what was read is carried on from where the spool ends; anything
    // else rotated while loftail could not look, and is continued with no quiet wait.
    {
        const FetchStatus held = status();
        const bool fresh = takeFreshRequest();
        if (!fresh && held.generation > 0 && held.committedSize > 0
            && continuousRotationFor(m_location.toString())) {
            const qint64 consumed = consumedOf(held);
            if (!m_pending.active && attrs.size >= consumed && overlapMatches(held, consumed)) {
                if (attrs.size > consumed && !fetchForward(consumed, attrs.size))
                    return false;
                diagLog(m_binding.area, QStringLiteral("%1: signed in again — resumed at %2 in "
                                                       "the same generation")
                                            .arg(m_location.toString())
                                            .arg(consumed));
                setState(FetchStatus::State::Live);
                return true;
            }
            if (!m_pending.active)
                beginPendingRotation();
            m_pending.skipQuiet = true;
            return advancePendingRotation();
        }
        if (fresh)
            m_pending = {};
    }

    // BEGINGENERATION ANSWERS WHETHER IT WORKED AND THE CALLER ABORTS ON FALSE. A failure
    // leaves the OLD generation published, so carrying on would write this file's bytes onto
    // the end of the previous file's spool — which the reader is still indexing by offset.
    if (!beginGeneration(attrs.size))
        return false;

    if (!fetchForward(status().baseOffset, attrs.size))
        return false;

    m_lastSize = attrs.size;
    m_lastMtime = attrs.mtime;
    // Live only once bytes have landed: a Live carrying no message reads as a healthy tail
    // everywhere, which is what made a failed prime look like an ordinary empty log.
    setState(FetchStatus::State::Live);
    return true;
}

void ConsoleFetcher::pollOnce()
{
    // A REBOOT IS THE LINK, AND IT IS ASKED FIRST. The shell that was going to answer is gone,
    // so nothing else this turn means anything — and the device has already dropped the session
    // for every log on it, which is the shared-health split doing what it is for.
    if (m_device->takeReboot()) {
        diagLog(m_binding.area, QStringLiteral("%1: rebooted — signing in again")
                              .arg(m_location.toString()));
        m_exec.reset();
        setWaiting(Tr::tr("%1 restarted — signing in again").arg(m_location.host));
        return;
    }

    // NOT SIGNED IN YET, SO THERE IS NOTHING TO COMPARE: establish() reads the options fresh.
    // This used to come AFTER the comparison below, which then compared the stored options
    // against a default-constructed m_options on every turn before the first sign-in — so any
    // preset differing from the defaults read as "the settings changed", dropped the attempt,
    // and never got as far as establish(). A serial log with a custom preset waited for ever on
    // "Applying the new settings"; tst_discoveredfetcher's 200 ms poll is what found it.
    if (!m_exec) {
        establish();
        return;
    }

    // A DEVICE THAT MOVED IS FOLLOWED NOW, not when its old link fails (EndpointResolver.h).
    // The SHARED session is dropped, which is right for every log on the device: they were all
    // signed in at the address the device has left, and each finds it again at its next poll.
    QString movedTo;
    if (m_binding.endpoint.stillCurrent
        && !m_binding.endpoint.stillCurrent(m_connectedTo, &movedTo)) {
        diagLog(m_binding.area, QStringLiteral("%1 moved from %2:%3 to %4 — signing in again")
                                    .arg(m_location.toString(), m_connectedTo.host)
                                    .arg(m_connectedTo.port)
                                    .arg(movedTo));
        m_exec.reset();
        m_device->dropSession();
        setWaiting(Tr::tr("%1 moved to another address — signing in again")
                       .arg(m_location.displayHost()));
        // AT ONCE, not after the slow cadence a wait otherwise sleeps out: this is not a retry
        // of something that failed but a sign-in at an address the watch has just named.
        m_signInAtOnce = true;
        return;
    }

    // The options may have been edited while this tab was open. ensureReady() is what decides
    // whether that costs a reopened port, a fresh login or nothing (serialChangeCost()), so the
    // comparison lives there rather than here — one device, several logs, one answer.
    const SerialFetchOptions current = m_binding.options(m_location);
    if (current.profile != m_options.profile || current.tailStartBytes != m_options.tailStartBytes) {
        diagLog(m_binding.area, QStringLiteral("%1: settings changed").arg(m_location.toString()));
        m_exec.reset();
        setWaiting(Tr::tr("Applying the new settings for %1").arg(m_location.displayHost()));
        return;
    }

    if (takeFreshRequest()) {
        m_pending = {};
        if (!restartGeneration()) {
            const std::scoped_lock lock(m_mutex);
            m_freshRequested = true;
        }
        return;
    }
    if (m_pending.active) {
        advancePendingRotation();
        return;
    }

    const ExecAttrs attrs = m_exec->statPath();
    if (!attrs.ok) {
        // The stat is this transport's one round trip per turn, so it is where a device that
        // has gone away is noticed. Which of the two it is — gone, or the log gone — is what
        // classifyPath() answers, on the failure path only.
        const RemotePathReport report = m_exec->classifyPath();
        setWaiting(report.known ? m_exec->troubleText(report)
                                : Tr::tr("Lost the console on %1 — signing in again")
                                      .arg(m_location.host));
        if (!report.known) {
            m_exec.reset();
            m_device->dropSession();
        }
        return;
    }

    const FetchStatus held = status();
    const qint64 consumed = consumedOf(held);
    RemoteObservation seen;
    seen.size = attrs.size;
    seen.mtime = attrs.mtime;
    seen.lastSize = m_lastSize;
    seen.lastMtime = m_lastMtime;
    seen.consumed = consumed;
    // No handle exists on this transport, so the inode substitute is unavailable and the
    // weaker mtime comparison is what applies — the same position the exec fallback is in.
    seen.fstatTracksHandle = false;
    seen.handleValid = false;

    m_lastSize = attrs.size;
    m_lastMtime = attrs.mtime;

    switch (rotationVerdict(seen)) {
    case RotationVerdict::Rotated:
        // CONTINUED where the log has a rotation scheme and something of the old file is
        // held (SPEC.md §3); started over otherwise, which is the whole of the old answer.
        if (held.committedSize > 0 && continuousRotationFor(m_location.toString())) {
            beginPendingRotation();
            advancePendingRotation();
            return;
        }
        restartGeneration();
        return;
    case RotationVerdict::CompareNow:
    case RotationVerdict::ComparePaced:
        // A rewrite in place that grew would need the head compared, which costs a read over a
        // line moving 11 KB/s. Not done, and the cost is stated in SPEC.md rather than left to
        // be found: on a serial line such a rewrite is noticed when the size next shrinks.
        break;
    case RotationVerdict::Nothing:
        break;
    }

    if (attrs.size > consumed) {
        // Append-only is what continuous mode is, so the bytes the spool ends with are checked
        // to still be where they were before anything is added after them — the only way a
        // console notices a rotation that grew past where the old file was read to, this
        // transport comparing no heads.
        if (continuousRotationFor(m_location.toString()) && !overlapMatches(held, consumed)) {
            diagLog(m_binding.area, QStringLiteral("%1: rotated — caught by overlap compare")
                                        .arg(m_location.toString()));
            beginPendingRotation();
            advancePendingRotation();
            return;
        }
        if (fetchForward(consumed, attrs.size))
            setState(FetchStatus::State::Live);
        return;
    }
    setState(FetchStatus::State::Live);
}

// Start the log over from the file now at its path: the answer to a rotation with no scheme
// set, and Reload's fresh start with one.
bool ConsoleFetcher::restartGeneration()
{
    diagLog(m_binding.area, QStringLiteral("%1: replaced — re-reading").arg(m_location.toString()));
    setState(FetchStatus::State::Priming);
    ExecTransport::Trouble trouble = ExecTransport::Trouble::None;
    QString why;
    if (!m_exec->openFile(&trouble, &why)) {
        setWaiting(why);
        return false;
    }
    const ExecAttrs fresh = m_exec->statPath();
    if (!beginGeneration(fresh.ok ? fresh.size : 0))
        return false;
    if (fresh.ok) {
        m_lastSize = fresh.size;
        m_lastMtime = fresh.mtime;
    }
    // Live only if the fetch actually worked, exactly as the append branch: a Live carrying no
    // message reads as a healthy tail everywhere (bugs.md 40).
    if (!fetchForward(status().baseOffset, fresh.ok ? fresh.size : 0))
        return false;
    setState(FetchStatus::State::Live);
    return true;
}

bool ConsoleFetcher::takeFreshRequest()
{
    const std::scoped_lock lock(m_mutex);
    return std::exchange(m_freshRequested, false);
}

bool ConsoleFetcher::overlapMatches(const FetchStatus &held, qint64 consumed)
{
    const qint64 k = qMin(kRotationOverlapBytes, held.committedSize - held.segmentSpoolStart);
    if (k <= 0 || consumed < k)
        return true;
    QByteArray remote(qsizetype(k), '\0');
    const qint64 got = m_device->readBytes(m_location.path, consumed - k, remote.data(), k);
    if (got < 0)
        return true;   // the link, not evidence: the fetch that follows reports it
    if (got < k)
        return false;
    return remote == spoolRange(spoolPath(held.generation), held.committedSize - k,
                                held.committedSize);
}

void ConsoleFetcher::beginPendingRotation()
{
    m_pending = {};
    m_pending.active = true;
    m_pending.quiet.start();
    diagLog(m_binding.area, QStringLiteral("%1: rotated — will be continued")
                                .arg(m_location.toString()));
}

// Read the old file's unread tail by its rotated name once it has been quiet, then join the
// new file on with a mark. True once joined; false while waiting, or when it failed (which
// has then said why).
bool ConsoleFetcher::advancePendingRotation()
{
    if (!m_pending.recovered) {
        if (!m_pending.skipQuiet && m_pending.quiet.elapsed() < kRotationQuiesceMs)
            return false;
        const FetchStatus held = status();
        RecoveryRequest request;
        request.logPath = m_location.path;
        request.consumed = consumedOf(held);
        request.witness = segmentWitness(spoolPath(held.generation), held.segmentSpoolStart,
                                         held.committedSize);
        ConsoleFarFileOps ops(*m_device);
        RecoveryResult result;
        if (const auto scheme = continuousRotationFor(m_location.toString()))
            result = recoverRotatedTail(*scheme, request, ops);
        diagLog(m_binding.area, describeJoin(m_location.toString(), result));
        if (!result.remainder.isEmpty()) {
            if (!appendToSpool(spoolPath(held.generation), result.remainder)) {
                setError(Tr::tr("Cannot write to the local cache file %1.")
                             .arg(spoolPath(held.generation)));
                return false;
            }
            const std::scoped_lock lock(m_mutex);
            m_status.committedSize += result.remainder.size();
        }
        m_pending.recovered = true;
        m_pending.clean = result.isClean();
    }

    ExecTransport::Trouble trouble = ExecTransport::Trouble::None;
    QString why;
    if (!m_exec->openFile(&trouble, &why)) {
        setWaiting(why);
        return false;
    }
    const ExecAttrs fresh = m_exec->statPath();
    {
        // THE MARK BEFORE THE NEW FILE'S FIRST BYTE, under the same lock as the commit it
        // precedes — so no reader can see those bytes without seeing where they begin.
        const std::scoped_lock lock(m_mutex);
        SegmentMark mark;
        mark.start = m_status.committedSize;
        mark.whenMs = QDateTime::currentMSecsSinceEpoch();
        mark.kind = m_pending.clean ? SegmentMark::Kind::Continued : SegmentMark::Kind::Gap;
        m_status.segments.append(mark);
        m_status.segmentSpoolStart = m_status.committedSize;
        m_status.baseOffset = 0;
    }
    m_pending = {};
    m_lastSize = fresh.ok ? fresh.size : 0;
    m_lastMtime = fresh.ok ? fresh.mtime : kUnknownMtime;
    if (fresh.ok && fresh.size > 0 && !fetchForward(0, fresh.size))
        return false;
    setState(FetchStatus::State::Live);
    return true;
}

void ConsoleFetcher::tailLoop()
{
    forever {
        if (stopping())
            return;

        bool refused = false;
        {
            const std::scoped_lock lock(m_mutex);
            refused = m_refused;
        }
        if (!refused)
            pollOnce();
        if (std::exchange(m_signInAtOnce, false))
            continue;

        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_stopping)
            return;
        const bool slow = m_status.state == FetchStatus::State::Error
            || m_status.state == FetchStatus::State::Waiting;
        const int wait = slow ? qMax(m_options.profile.pollMs, kSlowPollMs)
                              : qMax(200, m_options.profile.pollMs);
        // A DEADLINE AND NEVER A REMAINING DURATION, published in exactly one statement — the
        // one immediately before the sleep it describes. Read on the GUI's own tick, so a
        // duration would be stale by an unknown amount by the time anybody saw it. And nothing
        // is published for a fetcher that has given up: a tab must not promise an attempt that
        // is not coming.
        m_status.retryAtMs = (slow && !m_refused) ? fetchMonotonicMs() + wait : 0;
        m_wake.wait_for(lock, std::chrono::milliseconds(wait));
        m_status.retryAtMs = 0;
    }
}

} // namespace

std::unique_ptr<SourceFetcher> makeConsoleFetcher(const RemoteLocation &location,
                                                  ConsoleFetcherBinding binding)
{
    return std::make_unique<ConsoleFetcher>(location, std::move(binding));
}

} // namespace loftail
