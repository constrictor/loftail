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

#include <QByteArray>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTcpServer>
#include <QTcpSocket>

#include <functional>

#include "ConfigFileIO.h"
#include "Document.h"
#include "LiveController.h"
#include "LogModel.h"
#include "LogSource.h"
#include "ManualFormatProvider.h"
#include "PathTrouble.h"
#include "RemoteLocation.h"
#include "RotationFetchOptions.h"
#include "ExecSizeProbe.h"
#include "SshExecCommands.h"
#include "SshFetcher.h"

// std::thread and not QThread: ARCHITECTURE.md §13.1 — a QThread join goes through a
// QWaitCondition, which breaks TSan's happens-before chain at the unannotated system Qt.
#include <chrono>
#include <limits>
#include <thread>
#include "SourceSpool.h"
#include "SshPrompter.h"
#include "SshSession.h"
#include "SshSessionCache.h"
#include "SshWorkerPool.h"

#include "FakeSecretStore.h"

using namespace loftail;

// M11 — the ONLY test that touches a real SSH server, and the only place the libssh2
// code is exercised at all. Everything above the transport is covered without a
// network by tst_spooledsource and tst_remotetail; what cannot be faked is here:
// the handshake, host-key verification, agent/key authentication, and whether a real
// sftp-server's FSTAT follows the handle (which is what stands in for an inode when
// detecting a rotation).
//
// IT IS SKIPPED unless LOFTAIL_TEST_SSH_URL names a writable remote path, e.g.
//
//   LOFTAIL_TEST_SSH_URL=ssh://me@host/tmp/loftail-test.log ./build/tests/tst_sshlive
//
// packaging/test-ssh/run-ssh-tests.sh is what supplies one without a spare machine: three
// containerised sshd servers — stock, no sftp-server, and busybox with no `stat` — run
// identically on a dev box and in the `ssh-live` CI job, since which cases are reachable
// at all is decided by what the server offers. A SKIP is a zero exit status, so that
// harness names the functions that must have PASSED per server; do not add a case here
// that only the author's machine can reach without teaching it which server reaches it.
//
// The file is created and overwritten by the test, so point it somewhere disposable.
// Authentication must be non-interactive (agent or key): there is no prompter here,
// so a password-only host skips rather than hangs.
class TestSshLive : public QObject
{
    Q_OBJECT

private:
    QString m_url;
    QString m_remotePath;
    QByteArray m_realHome;
    RemoteLocation m_location;

    // Runs a command on the remote host over the system ssh client. Used only to SET
    // UP the fixture — the code under test is loftail's own libssh2 path.
    bool remoteShell(const QString &command)
    {
        QStringList args;
        args << QStringLiteral("-o") << QStringLiteral("BatchMode=yes");
        if (m_location.port != RemoteLocation::kDefaultPort)
            args << QStringLiteral("-p") << QString::number(m_location.port);
        args << (m_location.user.isEmpty() ? m_location.host
                                           : m_location.user + u'@' + m_location.host);
        args << command;

        QProcess ssh;
        ssh.start(QStringLiteral("ssh"), args);
        if (!ssh.waitForFinished(30000))
            return false;
        return ssh.exitStatus() == QProcess::NormalExit && ssh.exitCode() == 0;
    }

    // Same, but hands back what the command printed. The exec-fallback case needs the
    // OUTPUT of the very commands the transport builds, not just their exit status.
    QByteArray remoteShellOutput(const QString &command)
    {
        QStringList args;
        args << QStringLiteral("-o") << QStringLiteral("BatchMode=yes");
        if (m_location.port != RemoteLocation::kDefaultPort)
            args << QStringLiteral("-p") << QString::number(m_location.port);
        args << (m_location.user.isEmpty() ? m_location.host
                                           : m_location.user + u'@' + m_location.host);
        args << command;

        QProcess ssh;
        ssh.start(QStringLiteral("ssh"), args);
        if (!ssh.waitForFinished(30000))
            return {};
        return ssh.readAllStandardOutput();
    }

    bool writeRemote(const QByteArray &content)
    {
        return remoteShell(QStringLiteral("cat > %1").arg(m_remotePath), content);
    }

    bool remoteShell(const QString &command, const QByteArray &stdinData)
    {
        QStringList args;
        args << QStringLiteral("-o") << QStringLiteral("BatchMode=yes");
        if (m_location.port != RemoteLocation::kDefaultPort)
            args << QStringLiteral("-p") << QString::number(m_location.port);
        args << (m_location.user.isEmpty() ? m_location.host
                                           : m_location.user + u'@' + m_location.host);
        args << command;

        QProcess ssh;
        ssh.start(QStringLiteral("ssh"), args);
        if (!ssh.waitForStarted(15000))
            return false;
        ssh.write(stdinData);
        ssh.closeWriteChannel();
        if (!ssh.waitForFinished(30000))
            return false;
        return ssh.exitStatus() == QProcess::NormalExit && ssh.exitCode() == 0;
    }

    // THE OWNER'S HALF OF THE RESUME HANDSHAKE, as tst_waiting and tst_waitingremote do
    // it and as MainWindow does: core has no pattern to build a provider from, so this
    // is where one comes from (invariant #3). WITHOUT IT A WAITING DOCUMENT WAITS FOR
    // EVER, which is what these cases did the first time a real server ran them — the
    // fetcher connected, primed and published Live with the right remote size, and
    // loftail's own log said "looked ready but resuming it declined" three hundred times
    // over, because nothing was listening. This file is M11 and the handshake is M13;
    // before it there was no waiting state to hand back from.
    static void wireResume(LiveController &live, Document &doc, LogModel &model,
                           const QString &pattern)
    {
        QObject::connect(&live, &LiveController::resumeRequested, &live,
                         [&doc, &model, pattern] {
                             ManualFormatProvider provider(pattern);
                             model.beginFilterReset();
                             doc.resume(provider);
                             model.endFilterReset();
                         });
    }

    // Wait until `predicate` holds or the timeout expires — the fetcher polls on its
    // own thread, so a remote change arrives after a delay, not instantly.
    // Longer than kSshWorkerConnectTimeoutMs (20 s), for the waits that are waiting on a
    // FETCH: a connect that goes wrong takes the whole budget to say so, and a wait that
    // expires first reports "Connecting…" — which says nothing about what went wrong.
    static constexpr int kFetchWaitMs = 30000;

    static bool waitFor(const std::function<bool()> &predicate, int timeoutMs = 15000)
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            if (predicate())
                return true;
            QTest::qWait(200);
        }
        return predicate();
    }

    // The same two, against an ARBITRARY location rather than m_location. Only the
    // exec-stream case needs them: the server that refuses SFTP is a second machine (or
    // the same one with `Subsystem sftp` commented out), so it has a URL of its own and
    // the fixture has to be written over there rather than here.
    static QStringList sshArgsFor(const RemoteLocation &where, const QString &command)
    {
        QStringList args;
        args << QStringLiteral("-o") << QStringLiteral("BatchMode=yes");
        if (where.port != RemoteLocation::kDefaultPort)
            args << QStringLiteral("-p") << QString::number(where.port);
        args << (where.user.isEmpty() ? where.host : where.user + u'@' + where.host);
        args << command;
        return args;
    }

    // Put `content` at `where.path` over the system ssh client. Used to SET UP the
    // fixture — the code under test is loftail's own libssh2 exec path.
    // remoteShell() for a host OTHER than the one under test, which the shaped-server
    // cases each need: three of them talk to a server the main URL does not name.
    static bool remoteShellAt(const RemoteLocation &where, const QString &command)
    {
        QProcess ssh;
        ssh.start(QStringLiteral("ssh"), sshArgsFor(where, command));
        if (!ssh.waitForFinished(120000))
            return false;
        return ssh.exitStatus() == QProcess::NormalExit && ssh.exitCode() == 0;
    }

    static bool writeRemoteAt(const RemoteLocation &where, const QByteArray &content,
                              bool append = false)
    {
        QProcess ssh;
        ssh.start(QStringLiteral("ssh"),
                  sshArgsFor(where, QStringLiteral("cat %1 %2")
                                        .arg(QString::fromLatin1(append ? ">>" : ">"),
                                             shellQuote(where.path))));
        if (!ssh.waitForStarted(15000))
            return false;
        ssh.write(content);
        ssh.closeWriteChannel();
        if (!ssh.waitForFinished(60000))
            return false;
        return ssh.exitStatus() == QProcess::NormalExit && ssh.exitCode() == 0;
    }


// A PROMPTER THAT ANSWERS FROM A SCRIPT AND RECORDS WHAT IT WAS ASKED.
//
// The two questions a first connect asks — "do you trust this host key?" and "what is
// the password?" — are the whole of what the user sees on it, and nothing in the tree
// had ever driven either against a real server: every other case here passes nullptr,
// which is what an unattended retry does. The GUI's own prompter is a dialog and cannot
// run here; this is the same interface with the dialogs replaced by a script, which is
// exactly the seam SshPrompter exists to be.
class ScriptedPrompter final : public SshPrompter
{
public:
    HostKeyChoice hostKeyAnswer = HostKeyChoice::AcceptAndRemember;
    QString       passwordAnswer;
    bool          rememberAnswer = false;
    bool          cancelPassword = false;

    int         hostKeyAsks = 0;
    HostKeyInfo lastHostKey;
    int         passwordAsks = 0;
    QString     lastPasswordTarget;
    int         acceptedCount = 0;
    QString     acceptedTarget;
    QString     acceptedPassword;
    bool        acceptedRemember = false;

    HostKeyChoice confirmHostKey(const HostKeyInfo &info) override
    {
        ++hostKeyAsks;
        lastHostKey = info;
        return hostKeyAnswer;
    }

    bool askPassword(const QString &target, const QString &, QString *password,
                     bool *remember) override
    {
        ++passwordAsks;
        lastPasswordTarget = target;
        if (cancelPassword)
            return false;
        *password = passwordAnswer;
        *remember = rememberAnswer;
        return true;
    }

    void passwordAccepted(const QString &target, const QString &password,
                          bool remember) override
    {
        ++acceptedCount;
        acceptedTarget = target;
        acceptedPassword = password;
        acceptedRemember = remember;
    }

    void progress(const QString &) override {}
};

// A HOME NOTHING HAS EVER CONNECTED FROM, which is the only way to reach the first-ever
// connect: loftail reads known_hosts and the default key files through
// QStandardPaths::HomeLocation, i.e. $HOME, so pointing that at an empty directory makes
// this run the first one as far as the transport is concerned. It is also what keeps a
// case that ACCEPTS a host key from writing into the developer's real ~/.ssh.
//
// `withIdentity` copies the client key in, because the host-key question and the
// password question are separate cases and only the second one wants the ladder to run
// out of keys.
static bool useFreshHome(QTemporaryDir *scratch, bool withIdentity)
{
    if (!scratch->isValid())
        return false;
    const QString ssh = scratch->path() + QStringLiteral("/.ssh");
    if (!QDir().mkpath(ssh))
        return false;
    QFile::setPermissions(ssh, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    if (withIdentity) {
        const QString from = QDir::homePath() + QStringLiteral("/.ssh/");
        for (const QString &name : {QStringLiteral("id_ed25519"),
                                    QStringLiteral("id_ed25519.pub")}) {
            if (QFile::exists(from + name) && !QFile::copy(from + name, ssh + u'/' + name))
                return false;
        }
        QFile::setPermissions(ssh + QStringLiteral("/id_ed25519"),
                              QFile::ReadOwner | QFile::WriteOwner);
    }
    qputenv("HOME", QFile::encodeName(scratch->path()));
    return true;
}

private slots:
    void initTestCase();
    void cleanup();
    void connectsAndReadsTheRemoteFile();
    void followsAppendsFromTheRealServer();
    void detectsRealRotation();
    void aRotationIsContinuedWithWhatTheOldFileHadUnread();
    void reportsAnUnreachableHostClearly();

    // THE FIRST-EVER CONNECT (§6.3, §6.3.2). Everything else in this file connects with
    // a null prompter to a host already in known_hosts, which is the second connect and
    // every connect after it — so the two questions a person is actually asked had no
    // coverage at all, on the one gesture where they are both asked at once. Reported as
    // "loftail says socket operation timed out instead of confirming the ssh key and
    // asking for a password"; the socket half is guarded by tst_socketdetach and
    // tst_sshconnect, and this is the half above it.
    void aFirstConnectAsksAboutTheHostKeyAndRemembersIt();
    void aRejectedHostKeySendsNoCredential();
    void aFirstConnectAsksForThePasswordWhenNoKeyAnswers();
    // The open's one permission to ask, carried past attempts that never reached a server.
    // A session restored while the machine was off used to spend it on the refused connect,
    // so when the machine came up the retry was unattended and latched "needs a password
    // and there is no way to ask for one here" for the life of the tab.
    void aLogOpenedWhileItsHostWasDownStillAsksForThePasswordWhenItComesUp();
    // WHY a remote log cannot be read — absent, absent along with its folder, there
    // and unreadable, or a folder. The transport used to fold the first three into
    // one sentence and print a bare status number for the rest, and no fake can
    // reach any of it: what is being tested is what a real sftp-server answers.
    void aMissingRemoteLogSaysItIsMissingRatherThanUnreadable();
    void theExecFallbackTellsMissingFromDenied();
    void theExecFallbackReadsTheSameBytes();
    void theExecFallbackSizesWithoutStat();

    // The exec transport's streaming read (§6.3.1). GATED TWICE, like tst_keychainlive:
    // it needs a server that genuinely refuses SFTP, because nothing a client can do makes
    // libssh2_sftp_init() fail against one that does not. See the function for how to get
    // one. Everything above execRead() is identical either way, so what this pins is the
    // one thing that is not — the stream's own state machine.
    void theExecStreamServesAForwardWalkFromOneChannel();

    // bugs.md 61: a stream given up on mid-file must leave NO `tail` behind on the far end,
    // and giving it up must not cost the session timeout. Against the exec host, whatever
    // sshd it runs — but it exists for Dropbear, which does not end a session channel's
    // process when the client closes the channel, and the harness runs it there.
    void anAbandonedStreamLeavesNoTailBehind();

    // The seek elision in SshSession::readAt(). Only a real server executes any of it —
    // the subject is libssh2's own read cursor, so there is nothing to fake.
    void sequentialReadsLandWhereTheyAskedWithNoSeekBetweenThem();
    void aConfigFileIsReadAndWrittenWholeOverSftp();
    void writingAConfigKeepsItsPermissions();
    void aConfigProbeSeesAChangeMadeOnTheFarEnd();
    void theExecFallbackWritesTheSameBytes();

    // M23 — the restart script over a real link. The only place SshSession::runScript()
    // is executed at all: CI has no server, so everything above it is compiled and never
    // run until somebody sets LOFTAIL_TEST_SSH_URL.
    void aRestartScriptRunsOnTheFarEndAndKeepsItsStderr();
    void aRestartScriptOutlivesTheConnectTimeout();
    void abortingARemoteScriptReturnsAtOnce();
    void aRestartScriptRunsOnAnExecOnlyConnect();

    // The per-host transfer-compression option (§6.3). THE ONLY EXECUTION of
    // LIBSSH2_FLAG_COMPRESS: what compression a key exchange settles on is decided by the
    // server and by how this libssh2 was built, so there is nothing a fake could answer.
    void compressionIsNegotiatedWhenTheHostAsksForItAndNotOtherwise();

    // THE THREE FAULTS FOUND BY RUNNING THIS AGAINST CONTAINERS THAT ARE NOT THE
    // AUTHOR'S BOX (§6.3.1, §6.5, §6.8). Each needs a server shaped a particular way and
    // each was silent on every server the harness had before; run-ssh-tests.sh starts
    // the three that reach them.
    //
    // (1) A key-only host that reboots. sshd answers before ~/.ssh/authorized_keys can be
    // read, so the key that worked a minute ago is refused for a few seconds — and
    // authenticate() classified that as Refused, which ReconnectGrace does not cover, so
    // SshFetcher latched on the FIRST attempt and the tab was dead for the session. The
    // identical outage on a host that also offers passwords recovered by itself, so the
    // harder a server was configured the worse loftail behaved. It is the very case
    // SshRetryPolicy.h names first.
    void aKeyOnlyHostThatRefusesTheKeyIsWorthRetryingRatherThanRefused();

    // (2) A log past the `wc` ceiling on a server with no `stat` and no `ls`. settle()
    // answers None, which used to mean "missing, or the account cannot read it" — so the
    // tab waited for ever on a file that was present, readable and growing, named in a
    // sentence saying it was neither.
    void aLogTooBigForTheOnlySizeRungIsRefusedRatherThanCalledMissing();

    // (3) A config write that runs out of room. Every negative return from
    // libssh2_sftp_write() was reported as the connection dropping, so a full filesystem
    // sent the user to look at their network — on the one call in the class that has
    // already truncated the file it is writing.
    void aConfigWriteThatCannotFitBlamesTheFilesystemAndNotTheLink();

    // The twenty seconds Need::ExecOnly buys, against the server it buys them from: one
    // that ACCEPTS the subsystem channel with nothing behind it. CLAUDE.md recorded this
    // as needing a machine rather than a container; `Subsystem sftp /bin/cat` is that
    // machine.
    void anExecOnlyConnectSkipsTheSftpWaitTheLogTransportPays();

    // bugs.md 30 — the only execution of the dead-session latch. The classification
    // behind it is pinned without a server (tst_sshsessionhealth); that a real libssh2
    // actually reports one of those codes when the link goes, and that an ordinary
    // missing file does not, can only be found out against a real one.
    void aDroppedLinkIsNoticedRatherThanPolledForEver();

    // The idle session cache, end to end (§6.3). DECLARED LAST on purpose: it finishes by
    // draining, which latches the process's one cache shut for good, so anything after it
    // would be testing a build with the feature turned off.
    void oneConnectionServesSeveralErrandsAndTheDrainLetsItGo();
};

void TestSshLive::initTestCase()
{
    m_url = QProcessEnvironment::systemEnvironment().value(QStringLiteral("LOFTAIL_TEST_SSH_URL"));
    if (m_url.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_URL=ssh://user@host/tmp/disposable.log to run the "
              "live SSH tests. They are never run in CI.");
    }
    const auto parsed = RemoteLocation::parse(m_url);
    QVERIFY2(parsed.has_value(), "LOFTAIL_TEST_SSH_URL is not a valid ssh:// URL");
    m_location = *parsed;
    m_remotePath = m_location.path;

    // No prompter: authentication must be non-interactive, so a wedged test cannot
    // sit forever waiting for a dialog nobody is looking at.
    setSshPrompter(nullptr);
    // Put back by cleanup(): the first-connect cases move HOME to reach a machine that
    // has never been connected to, and everything else here needs the real one — its
    // key is what every other case authenticates with.
    m_realHome = qgetenv("HOME");
    QVERIFY2(remoteShell(QStringLiteral("true")),
             "Cannot reach the test host non-interactively (agent or key auth needed)");
}

void TestSshLive::aConfigFileIsReadAndWrittenWholeOverSftp()
{
    // The config-file editor's two operations against a REAL server (SPEC.md §4). This
    // is the only place they are exercised at all: CI never runs this file, and nothing
    // in it can be faked usefully — a stub returns instantly and would satisfy the
    // contract exactly as well whether or not any of this works.
    const QString cfg = m_remotePath + QStringLiteral(".properties");
    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(cfg)));

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));

    // NOT THERE is a success with `existed` false, not a failure: the editor opens empty
    // on it and saving creates it.
    QByteArray got;
    bool existed = true;
    QVERIFY2(session.readFileAt(cfg, &got, &existed, &error), qPrintable(error));
    QVERIFY(!existed);
    QVERIFY(got.isEmpty());

    const QByteArray body = "log4cplus.rootLogger=DEBUG, STDOUT\n"
                            "log4cplus.logger.app.db=WARN\n";
    QVERIFY2(session.writeFileAt(cfg, body, &error), qPrintable(error));
    QCOMPARE(remoteShellOutput(QStringLiteral("cat %1").arg(cfg)), body);

    // And back, whole, with the existence flag now true — which is what stops the editor
    // calling a file that IS there a new one.
    got.clear();
    existed = false;
    QVERIFY2(session.readFileAt(cfg, &got, &existed, &error), qPrintable(error));
    QVERIFY(existed);
    QCOMPARE(got, body);

    // A SHORTER rewrite, because truncation is where a write that only ever appends or
    // overwrites in place would leave the old tail behind and produce a file that is
    // half of each version.
    const QByteArray shorter = "log4cplus.rootLogger=OFF\n";
    QVERIFY2(session.writeFileAt(cfg, shorter, &error), qPrintable(error));
    QCOMPARE(remoteShellOutput(QStringLiteral("cat %1").arg(cfg)), shorter);

    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(cfg)));
}

void TestSshLive::aConfigProbeSeesAChangeMadeOnTheFarEnd()
{
    // What the config editor's remote watch runs every five seconds (SPEC.md §4), against
    // a real server: ConfigTransfer::startProbe(). The decision about the page lives in
    // ConfigView and is pinned in tst_configeditor with no network; what only a server
    // can say is that a probe goes out through the whole libssh2 path, answers with what
    // is on the far end NOW, and answers exactly once — probeFinished() and never the
    // read's own signals, whose one call site deletes the transfer on them.
    const QString cfg = m_remotePath + QStringLiteral(".probe");
    QVERIFY(remoteShell(QStringLiteral("printf 'a=1\n' > %1").arg(shellQuote(cfg))));
    RemoteLocation where = m_location;
    where.path = cfg;
    const QString address = where.toString();

    const auto probe = [&address](ConfigReadResult *out) {
        ConfigTransfer transfer;
        int answers = 0;
        bool readSignal = false;
        QObject::connect(&transfer, &ConfigTransfer::probeFinished,
                         [&](const ConfigReadResult &r) {
                             *out = r;
                             ++answers;
                         });
        QObject::connect(&transfer, &ConfigTransfer::readFinished,
                         [&](const ConfigReadResult &) { readSignal = true; });
        QObject::connect(&transfer, &ConfigTransfer::readRetryScheduled,
                         [&](const QString &, qint64) { readSignal = true; });
        transfer.startProbe(address);
        const bool answered = waitFor([&answers] { return answers > 0; }, kFetchWaitMs);
        return answered && answers == 1 && !readSignal;
    };

    ConfigReadResult first;
    QVERIFY(probe(&first));
    QVERIFY2(first.ok, qPrintable(first.error));
    QVERIFY(first.existed);
    QCOMPARE(first.bytes, QByteArray("a=1\n"));

    // Changed behind loftail's back — by another client, the case the watch is for.
    QVERIFY(remoteShell(QStringLiteral("printf 'a=2\nb=3\n' > %1").arg(shellQuote(cfg))));
    ConfigReadResult second;
    QVERIFY(probe(&second));
    QVERIFY2(second.ok, qPrintable(second.error));
    QCOMPARE(second.bytes, QByteArray("a=2\nb=3\n"));

    // And deleted: a success saying it is not there, which is what the page turns into
    // "was deleted" rather than a reload into nothing.
    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(shellQuote(cfg))));
    ConfigReadResult third;
    QVERIFY(probe(&third));
    QVERIFY2(third.ok, qPrintable(third.error));
    QVERIFY(!third.existed);

    // The probes went through the idle cache and left their connection in it, which is
    // the point in production (a warm session every five seconds) and a leak into the next
    // case here: oneConnectionServesSeveralErrandsAndTheDrainLetsItGo counts that cache
    // from zero. EMPTIED rather than closed — close() latches for the process, which is
    // that case's to do — by a checkout whose clock is past every deadline, since the
    // checkout's own sweep is the one public way an entry leaves without a latch.
    sshSessionCache().checkOut(QStringLiteral("nobody@nowhere:22"),
                               SshSessionRole::Transport,
                               std::numeric_limits<qint64>::max() / 2);
    QCOMPARE(sshSessionCache().size(), 0);
}

void TestSshLive::writingAConfigKeepsItsPermissions()
{
    // THE CLAIM THAT ONLY A REAL SERVER CAN SETTLE, and the one with the worst failure:
    // a config that was readable only by its owner must not come back world-readable
    // because a log viewer saved it. Nothing on screen would say that it had happened,
    // and the file in question is the one that decides what an application logs.
    //
    // The write is in place — the existing inode truncated, never replaced — which is
    // what preserves the mode, and the owner and group a rename could not.
    const QString cfg = m_remotePath + QStringLiteral(".perm");
    QVERIFY(remoteShell(QStringLiteral("printf 'a=1\n' > %1 && chmod 600 %1").arg(cfg)));
    const QByteArray before =
        remoteShellOutput(QStringLiteral("ls -l %1 | cut -c1-10").arg(cfg)).trimmed();
    QCOMPARE(before, QByteArray("-rw-------"));

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));
    QVERIFY2(session.writeFileAt(cfg, "a=2\n", &error), qPrintable(error));

    QCOMPARE(remoteShellOutput(QStringLiteral("cat %1").arg(cfg)), QByteArray("a=2\n"));
    const QByteArray after =
        remoteShellOutput(QStringLiteral("ls -l %1 | cut -c1-10").arg(cfg)).trimmed();
    QCOMPARE(after, before);

    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(cfg)));
}

void TestSshLive::theExecFallbackWritesTheSameBytes()
{
    // The other transport, driven directly — a server offering SFTP will never choose
    // the fallback on its own. The exec write is `cat > 'path'`, whose in-place truncate
    // gives the same permission guarantee the SFTP path gets explicitly.
    const QString cfg = m_remotePath + QStringLiteral(".exec");
    QVERIFY(remoteShell(QStringLiteral("printf 'old=1\n' > %1 && chmod 640 %1").arg(cfg)));

    SshSession exec;
    QString error;
    QVERIFY2(exec.connectTo(m_location, nullptr, 20000, &error, nullptr), qPrintable(error));
    if (exec.mode() != SshSession::Mode::Exec) {
        // The transport is chosen by probing, so it cannot be asked for. Run this against
        // a server whose sshd has no `Subsystem sftp` line to exercise it.
        QSKIP("this server offers SFTP, so the exec fallback is not in use");
    }

    const QByteArray body = "log4cplus.rootLogger=INFO\n";
    QVERIFY2(exec.writeFileAt(cfg, body, &error), qPrintable(error));
    QCOMPARE(remoteShellOutput(QStringLiteral("cat %1").arg(cfg)), body);
    QCOMPARE(remoteShellOutput(QStringLiteral("ls -l %1 | cut -c1-10").arg(cfg)).trimmed(),
             QByteArray("-rw-r-----"));

    QByteArray got;
    bool existed = false;
    QVERIFY2(exec.readFileAt(cfg, &got, &existed, &error), qPrintable(error));
    QVERIFY(existed);
    QCOMPARE(got, body);

    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(cfg)));
}

// A URL naming a server shaped for one of the cases that need one, or an empty string.
// Each is gated on its own, exactly as theExecStreamServesAForwardWalkFromOneChannel()
// is on LOFTAIL_TEST_SSH_EXEC_URL and for the same reason: no client gesture can make
// an ordinary server behave that way, so what is needed is a different server.
static QString shapedUrl(const char *name, RemoteLocation *out)
{
    const QString url = QProcessEnvironment::systemEnvironment().value(
        QString::fromLatin1(name));
    if (url.isEmpty())
        return QString();
    const auto parsed = RemoteLocation::parse(url);
    if (!parsed)
        return QString();
    *out = *parsed;
    return url;
}

namespace {
// Connect to `where` with `path` substituted, and ask the one question. A session
// classifies the path IT connected for, so each answer needs its own session — which is
// also how the transport itself reaches this, once per failing poll.
RemotePathReport classifyAt(const RemoteLocation &base, const QString &path, QString *error,
                            SshSession::Mode *mode = nullptr)
{
    RemoteLocation where = base;
    where.path = path;
    SshSession session;
    if (!session.connectTo(where, nullptr, 30000, error, nullptr))
        return {};
    if (mode)
        *mode = session.mode();
    // The open has to be attempted first on the SFTP path, exactly as the transport does
    // it: classifyPath() is what the FAILURE branch asks, and asking it of a session that
    // never tried to open anything would be testing a call nobody makes.
    QString ignored;
    session.openFile(&ignored);
    return session.classifyPath();
}
} // namespace

void TestSshLive::aMissingRemoteLogSaysItIsMissingRatherThanUnreadable()
{
    // THE REPORTED DEFECT, against a real sftp-server. "Cannot read X on H — it is
    // missing, or the account cannot read it" was said about every one of these, and a
    // bare "(2)" about the rest; the reader acts on that sentence and nothing on screen
    // corrects it.
    const QString dir = m_remotePath + QStringLiteral(".dir");
    QVERIFY(remoteShell(QStringLiteral("rm -rf %1 && mkdir -p %1").arg(dir)));

    QString error;
    SshSession::Mode mode = SshSession::Mode::Sftp;

    // Not there, but its folder is.
    const RemotePathReport gone =
        classifyAt(m_location, dir + QStringLiteral("/gone.log"), &error, &mode);
    QVERIFY2(gone.known, qPrintable(error));
    if (mode != SshSession::Mode::Sftp)
        QSKIP("this server does not offer SFTP; the exec half is its own case");
    QCOMPARE(gone.presence, LogPresence::Absent);

    // Not there, and neither is the folder — the mistyped-directory case, which the old
    // sentence sent the reader to look inside a tree that does not exist about.
    const RemotePathReport noFolder =
        classifyAt(m_location, dir + QStringLiteral("/nosuch/deeper/app.log"), &error);
    QVERIFY2(noFolder.known, qPrintable(error));
    QCOMPARE(noFolder.presence, LogPresence::NoDirectory);

    // A DIRECTORY IS STAT-ABLE AND UNOPENABLE, which is exactly the pair that used to
    // come back as a bare status number.
    const RemotePathReport folder = classifyAt(m_location, dir, &error);
    QVERIFY2(folder.known, qPrintable(error));
    QCOMPARE(folder.presence, LogPresence::NotAFile);

    // There, and the account cannot read it. Root reads everything, so on a container
    // running as root the distinction is unobservable — tst_waiting's own rule.
    const QString shut = dir + QStringLiteral("/shut.log");
    QVERIFY(remoteShell(QStringLiteral("printf x > %1 && chmod 000 %1").arg(shut)));
    if (remoteShellOutput(QStringLiteral("cat %1 2>/dev/null; echo done").arg(shut))
            .trimmed()
        == QByteArray("xdone")) {
        // Signed in as somebody who can read a mode-000 file. SAID OUT LOUD rather than
        // passed over: this is the half of the case that separates the two sentences, so
        // a run that silently skipped it would look like a run that proved it.
        qWarning("running as a user who can read a mode-000 file: the permission half of "
                 "this case did not run");
    } else {
        const RemotePathReport denied = classifyAt(m_location, shut, &error);
        QVERIFY2(denied.known, qPrintable(error));
        QCOMPARE(denied.presence, LogPresence::Unreadable);
        // AND THE SENTENCE SEPARATES THEM, which is the whole point: an absence must not
        // describe itself as something that cannot be read.
        const QString absentText = remotePathTroubleText(gone, dir + QStringLiteral("/gone.log"),
                                                         m_location.host);
        const QString deniedText = remotePathTroubleText(denied, shut, m_location.host);
        QVERIFY2(absentText != deniedText, qPrintable(absentText));
        QVERIFY2(!absentText.contains(QStringLiteral("read")), qPrintable(absentText));
    }

    QVERIFY(remoteShell(QStringLiteral("chmod 700 %1 && rm -rf %1").arg(dir)));
}

void TestSshLive::theExecFallbackTellsMissingFromDenied()
{
    // The same four questions on the transport that had NO WAY TO ASK THEM. Gated on
    // LOFTAIL_TEST_SSH_EXEC_URL for theExecStreamServesAForwardWalkFromOneChannel()'s
    // reason: nothing a client can do makes libssh2_sftp_init() fail against a server
    // that has a working sftp-server, so this needs one that does not.
    RemoteLocation where;
    const QString url = shapedUrl("LOFTAIL_TEST_SSH_EXEC_URL", &where);
    if (url.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_EXEC_URL=ssh://user@host/tmp/disposable.log, where the "
              "host's sshd has NO working sftp-server, to exercise the exec transport's "
              "classification. Nothing else reaches it.");
    }

    const QString dir = where.path + QStringLiteral(".dir");
    QVERIFY(remoteShellAt(where, QStringLiteral("rm -rf %1 && mkdir -p %1")
                                     .arg(shellQuote(dir))));

    QString error;
    SshSession::Mode mode = SshSession::Mode::Sftp;
    const RemotePathReport gone =
        classifyAt(where, dir + QStringLiteral("/gone.log"), &error, &mode);
    // WITHOUT THIS THE REST PROVES NOTHING: a host that turned out to speak SFTP would
    // run every assertion below through the other branch and pass.
    QCOMPARE(mode, SshSession::Mode::Exec);
    QVERIFY2(gone.known, qPrintable(error));
    QCOMPARE(gone.presence, LogPresence::Absent);

    const RemotePathReport noFolder =
        classifyAt(where, dir + QStringLiteral("/nosuch/deeper/app.log"), &error);
    QVERIFY2(noFolder.known, qPrintable(error));
    QCOMPARE(noFolder.presence, LogPresence::NoDirectory);

    const RemotePathReport folder = classifyAt(where, dir, &error);
    QVERIFY2(folder.known, qPrintable(error));
    QCOMPARE(folder.presence, LogPresence::NotAFile);

    // There, and the account cannot read it — the half this case is named for, and the
    // one the folded sentence made unsayable. Unobservable as root, and said out loud
    // rather than passed over when it is.
    const QString shut = dir + QStringLiteral("/shut.log");
    QVERIFY(remoteShellAt(where, QStringLiteral("printf x > %1 && chmod 000 %1")
                                     .arg(shellQuote(shut))));
    if (remoteShellAt(where, QStringLiteral("test -r %1").arg(shellQuote(shut)))) {
        qWarning("running as a user who can read a mode-000 file: the permission half of "
                 "this case did not run");
    } else {
        const RemotePathReport denied = classifyAt(where, shut, &error);
        QVERIFY2(denied.known, qPrintable(error));
        QCOMPARE(denied.presence, LogPresence::Unreadable);
        QVERIFY(remotePathTroubleText(denied, shut, where.host)
                != remotePathTroubleText(gone, shut, where.host));
    }

    remoteShellAt(where, QStringLiteral("chmod -R 700 %1; rm -rf %1").arg(shellQuote(dir)));
}

void TestSshLive::theExecFallbackReadsTheSameBytes()
{
    // The exec transport against a REAL server (ARCHITECTURE.md §6.3.1). Everything
    // above SshSession is identical either way, so the claim worth checking here is the
    // narrow one: driven directly, the exec mode's five operations return what the SFTP
    // mode's do. Reached by talking to SshSession itself, since a server that offers
    // SFTP will never choose the fallback on its own.
    const QByteArray content =
        "2026-07-21 00:00:01,000 [t0] INFO  logger.a - exec channel line one\n"
        "2026-07-21 00:00:02,000 [t1] WARN  logger.b - exec channel line two\n";
    QVERIFY(writeRemote(content));

    SshSession sftp;
    QString error;
    QVERIFY2(sftp.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));
    QCOMPARE(sftp.mode(), SshSession::Mode::Sftp);
    QVERIFY2(sftp.openFile(&error), qPrintable(error));
    const SshSession::Attrs viaSftp = sftp.statPath();
    QVERIFY(viaSftp.valid);
    QCOMPARE(viaSftp.size, qint64(content.size()));

    QByteArray sftpBytes(content.size(), '\0');
    QCOMPARE(sftp.readAt(0, sftpBytes.data(), sftpBytes.size(), &error), qint64(content.size()));
    QCOMPARE(sftpBytes, content);
    sftp.close();

    // Now the same file through the fallback. execShell() runs the very commands the
    // transport builds, so this also proves they work on THIS server's stat and tail
    // rather than only on the author's.
    const ExecAttrs viaExec = parseStatOutput(remoteShellOutput(statCommand(m_remotePath)));
    QVERIFY2(viaExec.ok, "this server's stat matched neither the GNU nor the BSD form");
    QCOMPARE(viaExec.size, viaSftp.size);
    // mtime granularity is seconds on both sides, so they must agree exactly.
    QCOMPARE(viaExec.mtime, viaSftp.mtime);

    // Reads at an offset, which is the property SCP could not have provided.
    QCOMPARE(remoteShellOutput(readCommand(m_remotePath, 0, 20)), content.left(20));
    QCOMPARE(remoteShellOutput(readCommand(m_remotePath, 20, 30)), content.mid(20, 30));
    QCOMPARE(remoteShellOutput(readCommand(m_remotePath, content.size(), 10)), QByteArray());

    // And the probe agrees this server could host the fallback at all.
    const ExecTools tools = parseProbeOutput(remoteShellOutput(probeCommand()));
    QVERIFY2(tools.ok, "this server has no tail and head for the fallback to use");
    QVERIFY2(tools.anySizeTool(), "this server offers nothing to measure the log with");
}

void TestSshLive::theExecFallbackSizesWithoutStat()
{
    // The rungs below `stat`, against a REAL server (M16, §6.3.1). Nothing in CI has an
    // `ls` other than this machine's, and the column layout is the one thing about this
    // transport that varies by userland — so a real remote `ls` is worth the round trip
    // even though the server under test almost certainly does have `stat`.
    const QByteArray content =
        "2026-07-21 00:00:01,000 [t0] INFO  logger.a - measured without stat\n";
    QVERIFY(writeRemote(content));

    SshSession sftp;
    QString error;
    QVERIFY2(sftp.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));
    QVERIFY2(sftp.openFile(&error), qPrintable(error));
    const SshSession::Attrs viaSftp = sftp.statPath();
    QVERIFY(viaSftp.valid);
    sftp.close();

    const ExecTools tools = parseProbeOutput(remoteShellOutput(probeCommand()));
    if (tools.hasLs) {
        const ExecAttrs viaLs =
            parseLsSizeOutput(remoteShellOutput(lsSizeCommand(m_remotePath)));
        QVERIFY2(viaLs.ok, "this server's ls -lnLd printed a shape the parser rejects");
        QCOMPARE(viaLs.size, viaSftp.size);
        // No epoch here, which is what puts SshFetcher on the stalled-size rotation rule.
        QCOMPARE(viaLs.mtime, kUnknownMtime);
    }
    if (tools.hasWc) {
        const ExecAttrs viaWc =
            parseWcSizeOutput(remoteShellOutput(wcSizeCommand(m_remotePath)));
        QVERIFY(viaWc.ok);
        QCOMPARE(viaWc.size, viaSftp.size);
        QCOMPARE(viaWc.mtime, kUnknownMtime);
    }
}

void TestSshLive::theExecStreamServesAForwardWalkFromOneChannel()
{
    // WHAT THIS IS FOR. Mode::Exec used to run a whole command per read — channel open,
    // `tail -c +N | head -c L`, drain, close, free — and SshFetcher::fetchForward() walks a
    // log a chunk at a time, so a 100 MB catch-up was hundreds of remote process spawns.
    // It now keeps one `tail -c +N` streaming and reads out of it while the caller's
    // offsets line up (Impl::readStream). Three things about that state machine can only
    // be found out against a real server, and all three are silent when wrong:
    //
    //   * a forward walk must come out of ONE channel and hand back the file's own bytes
    //     in order — a stream serving the wrong offset shifts a log rather than failing;
    //   * a backwards jump must tear the stream down and start a new one — a stream that
    //     answered from where it stood would give the head of the file to a caller that
    //     asked for the middle, which is how one generation's bytes reach another's spool;
    //   * EOF must DROP the stream — `tail` without `-f` stops at the file's end as it
    //     stood when it got there, so a stream remembered as exhausted answers 0 for ever
    //     and a log that grows again is never read, with the link perfectly healthy.
    //
    // GATED TWICE, and the second gate is unavoidable: this branch is reached only when
    // libssh2_sftp_init() fails, and nothing a client can do makes it fail against a
    // server that has a working sftp-server. So it needs one that does not. Point
    // LOFTAIL_TEST_SSH_EXEC_URL at a disposable path on a host whose sshd has no
    // `Subsystem sftp` line (commenting it out and reloading sshd on a throwaway VM is the
    // cheapest way), e.g.
    //
    //   LOFTAIL_TEST_SSH_EXEC_URL=ssh://me@nosftp/tmp/loftail-exec.log
    //
    // With it unset this skips, which is the honest state: what runs with no such server
    // is the command text through a real /bin/sh (tst_sshexec) and nothing else.
    const QString url =
        QProcessEnvironment::systemEnvironment().value(QStringLiteral("LOFTAIL_TEST_SSH_EXEC_URL"));
    if (url.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_EXEC_URL=ssh://user@host/tmp/disposable.log, where the "
              "host's sshd has NO working sftp-server, to exercise the exec transport's "
              "streaming read. Nothing else reaches it.");
    }
    const auto parsed = RemoteLocation::parse(url);
    QVERIFY2(parsed.has_value(), "LOFTAIL_TEST_SSH_EXEC_URL is not a valid ssh:// URL");
    const RemoteLocation where = *parsed;

    // Big enough that the walk below takes several reads and comfortably more than one
    // fetch window, which is the size at which the old command-per-read behaviour and this
    // one stop being indistinguishable — derived from kSshFetchChunkBytes rather than
    // written down, since a copied tuning number stops meaning "more than one chunk" the
    // moment the chunk moves. Every line names its own ordinal, so a stream that hands
    // back the wrong region is a mismatch and not a plausible-looking block of log.
    const qint64 span = kSshFetchChunkBytes + 64 * 1024;
    QByteArray content;
    content.reserve(qsizetype(span));
    for (int i = 0; content.size() < span; ++i) {
        content += "2026-07-21 00:00:01,000 [t0] INFO  logger.a - exec stream line "
            + QByteArray::number(i).rightJustified(8, '0') + "\n";
    }
    QVERIFY2(writeRemoteAt(where, content), "could not write the fixture on the exec host");

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(where, nullptr, 30000, &error), qPrintable(error));
    // WITHOUT THIS THE REST PROVES NOTHING. A host that turned out to speak SFTP after all
    // would run every assertion below through readAt()'s SFTP branch and pass, while the
    // code this case exists for was never entered.
    QCOMPARE(session.mode(), SshSession::Mode::Exec);
    QVERIFY2(session.openFile(&error), qPrintable(error));

    const SshSession::Attrs attrs = session.statPath();
    QVERIFY(attrs.valid);
    QCOMPARE(attrs.size, qint64(content.size()));

    qint64 lastRead = 0;
    const auto readChunk = [&](qint64 off, qint64 len) {
        QByteArray buffer(int(len), '\0');
        lastRead = session.readAt(off, buffer.data(), len, &error);
        if (lastRead < 0)
            return QByteArray();
        buffer.resize(int(lastRead));
        return buffer;
    };

    // (1) THE FORWARD WALK, which is fetchForward()'s own shape: every offset is the
    // previous one plus exactly what came back. All of it out of one channel — there is no
    // counter to assert on from out here, so what is asserted is the consequence, that the
    // bytes are the file's and in order, plus the wall clock, which is the only place the
    // saving shows. Hundreds of spawns against one is orders of magnitude, so the bound
    // is deliberately loose: the claim is that a process per chunk is not happening, and a
    // regression fails it by minutes.
    QElapsedTimer walk;
    walk.start();
    QByteArray gathered;
    qint64 offset = 0;
    while (offset < content.size()) {
        const QByteArray chunk = readChunk(offset, 64 * 1024);
        QVERIFY2(!chunk.isEmpty(), qPrintable(error));
        gathered += chunk;
        offset += chunk.size();
    }
    QCOMPARE(gathered, content);
    QVERIFY2(walk.elapsed() < 60000,
             "the forward walk took long enough to suggest a command per chunk");

    // (2) THE BACKWARDS JUMP. Nothing about the stream can serve it, so it must be torn
    // down and a fresh `tail` started at the offset actually asked for. A stream that
    // answered from where it stood would hand back the END of the file here and every
    // assertion about sizes would still pass.
    QCOMPARE(readChunk(0, 4096), content.left(4096));
    // And straight on from there, which is the stream being reused again after the restart.
    QCOMPARE(readChunk(4096, 4096), content.mid(4096, 4096));
    // A jump into the middle, then forward from it.
    QCOMPARE(readChunk(500000, 1000), content.mid(500000, 1000));
    QCOMPARE(readChunk(501000, 1000), content.mid(501000, 1000));

    // (3) THE RESUMED TAIL. Read at the end: `tail` has nothing to give and exits, which
    // is EOF and not an error — 0 bytes, no message, the ordinary answer on every poll of
    // a log that is not growing.
    QCOMPARE(readChunk(content.size(), 8192), QByteArray());
    QCOMPARE(lastRead, qint64(0));
    // Now the log grows. THE ONE THAT MATTERS: the read that follows is at the very offset
    // the exhausted stream stood at, so a stream kept instead of dropped would answer 0
    // again — for ever, since nothing else ever revisits it — and the tab would go quiet
    // with the machine reachable and the file growing.
    const QByteArray extra =
        "2026-07-21 00:00:09,000 [t9] WARN  logger.b - appended after end of stream\n";
    QVERIFY2(writeRemoteAt(where, extra, /*append=*/true), "could not append on the exec host");
    QCOMPARE(readChunk(content.size(), extra.size()), extra);
    // Twice over, because the first resume could be luck: a second stall and a second
    // append have to behave the same way.
    QCOMPARE(readChunk(content.size() + extra.size(), 8192), QByteArray());
    QCOMPARE(lastRead, qint64(0));
    QVERIFY2(writeRemoteAt(where, extra, /*append=*/true), "could not append again");
    QCOMPARE(readChunk(content.size() + extra.size(), extra.size()), extra);

    session.close();
}

namespace {
// How many processes on the far end are a `tail` reading `path` — counted off /proc
// rather than through `ps`, whose options and column layout differ between procps and
// busybox and which is exactly the kind of tool a stripped-down image leaves out. A
// command line is matched on its START, so the shell running this count, whose own
// command line names `tail` and the path too, never counts itself.
QString tailCountCommand(const QString &path)
{
    return QStringLiteral(
               "n=0; for c in /proc/[0-9]*/cmdline; do "
               "a=$( { tr '\\000' ' ' < \"$c\"; } 2>/dev/null) || continue; "
               "case \"$a\" in \"tail \"*%1*) n=$((n+1));; esac; done; echo $n")
        .arg(path);
}
} // namespace

void TestSshLive::anAbandonedStreamLeavesNoTailBehind()
{
    // WHAT THIS IS FOR (bugs.md 61). The exec transport keeps one `tail -c +N` streaming
    // and drops it when a read asks for an offset it cannot serve. Dropping it used to be
    // a channel close and nothing else, on the stated belief that the server would close
    // the process's pipe and `tail` would die of SIGPIPE. OpenSSH does. DROPBEAR DOES NOT:
    // it will not close a session channel until the process behind it has exited, and a
    // `tail` blocked writing into a full channel window never exits. So every abandoned
    // stream was a remote process sleeping for the life of the connection — one per stall
    // probe, every thirty seconds, on an idle log — and every abandonment waited out the
    // whole session timeout in libssh2_channel_wait_closed() first.
    //
    // ASSERTED WHILE THE SESSION IS STILL OPEN, which is the whole of the claim: when the
    // connection ends the daemon goes and takes its children with it, so counting after
    // close() would pass against the bug.
    RemoteLocation where;
    const QString url = shapedUrl("LOFTAIL_TEST_SSH_EXEC_URL", &where);
    if (url.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_EXEC_URL=ssh://user@host/tmp/disposable.log, where the "
              "host's sshd has NO working sftp-server, to exercise the exec transport's "
              "streaming read. Nothing else reaches it.");
    }
    // A path of its own, so that a count is about this case's streams and no other's.
    where.path += QStringLiteral(".abandon");

    // FAR bigger than what a stream can park on the far end: libssh2's channel window
    // (2 MB by default) plus a pipe buffer. Smaller, and an abandoned `tail` simply
    // finishes writing into the slack and exits — on any server — so the case would pass
    // against the bug. Derived from the fetch chunk rather than written down.
    const qint64 span = 8 * kSshFetchChunkBytes;
    QByteArray content;
    content.reserve(qsizetype(span));
    for (int i = 0; content.size() < span; ++i) {
        content += "2026-07-21 00:00:01,000 [t0] INFO  logger.a - abandoned stream line "
            + QByteArray::number(i).rightJustified(8, '0') + "\n";
    }
    QVERIFY2(writeRemoteAt(where, content), "could not write the fixture on the exec host");

    const auto tailsLeft = [&] {
        QProcess ssh;
        ssh.start(QStringLiteral("ssh"), sshArgsFor(where, tailCountCommand(where.path)));
        if (!ssh.waitForFinished(30000))
            return -1;
        bool ok = false;
        const int n = ssh.readAllStandardOutput().trimmed().toInt(&ok);
        return ok ? n : -1;
    };
    QCOMPARE(tailsLeft(), 0);

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(where, nullptr, 30000, &error), qPrintable(error));
    QCOMPARE(session.mode(), SshSession::Mode::Exec);
    QVERIFY2(session.openFile(&error), qPrintable(error));

    const auto readAt = [&](qint64 off, qint64 len,
                            SshSession::ReadPattern pattern = SshSession::ReadPattern::Sequential) {
        QByteArray buffer(int(len), '\0');
        const qint64 got = session.readAt(off, buffer.data(), len, &error, pattern);
        buffer.resize(int(qMax<qint64>(0, got)));
        return buffer;
    };

    // THE SHAPE THAT LEAKED: SshFetcher's stall probe reads the head of the log, then the
    // next read is somewhere else. With the probe served out of a stream, that stream was
    // `tail -c +1` over a file far longer than the window, and the jump abandoned it.
    // Timed, because a wait_closed() that waits for a process that never exits is the
    // session timeout (30 s here) on every abandonment, and that stall is the other half
    // of the defect.
    QElapsedTimer clock;
    clock.start();
    QCOMPARE(readAt(0, 4096), content.left(4096));
    QCOMPARE(readAt(3 * kSshFetchChunkBytes, 4096),
             content.mid(int(3 * kSshFetchChunkBytes), 4096));
    // A STREAM ABANDONED MID-PASS, which no routing of isolated reads can avoid: a
    // rotation, a reopen or a tab closed during a catch-up all leave one behind. The read
    // above may have started one; this jump gives it up wherever it stood.
    QCOMPARE(readAt(kSshFetchChunkBytes, 4096), content.mid(int(kSshFetchChunkBytes), 4096));
    QCOMPARE(readAt(5 * kSshFetchChunkBytes, 4096),
             content.mid(int(5 * kSshFetchChunkBytes), 4096));
    QVERIFY2(clock.elapsed() < 10000,
             qPrintable(QStringLiteral("four reads took %1 ms — an abandoned stream is "
                                       "waiting out the session timeout")
                            .arg(clock.elapsed())));

    // At most the ONE stream the last read may have left standing, which is the design:
    // an idle stream costs one blocked remote process per open log. Not two, not four.
    const int standing = tailsLeft();
    QVERIFY2(standing >= 0, "could not count processes on the exec host");
    QVERIFY2(standing <= 1,
             qPrintable(QStringLiteral("%1 `tail` processes are still running on the far "
                                       "end with the session open — abandoned streams are "
                                       "not being ended")
                            .arg(standing)));

    // AN ISOLATED READ — the fetcher's stall probe, which is what actually leaked — runs
    // a bounded command that ends by itself and leaves the standing stream alone: no new
    // process, and the stream still serves the very next forward read.
    QCOMPARE(readAt(0, 4096, SshSession::ReadPattern::Isolated), content.left(4096));
    QCOMPARE(readAt(content.size() - 10, 4096, SshSession::ReadPattern::Isolated),
             content.right(10));
    QCOMPARE(tailsLeft(), standing);
    QCOMPARE(readAt(5 * kSshFetchChunkBytes + 4096, 4096),
             content.mid(int(5 * kSshFetchChunkBytes + 4096), 4096));

    // And closing the file ends that one too, with the connection still up.
    clock.restart();
    session.closeFile();
    QVERIFY2(clock.elapsed() < 10000, "closing the file waited out the session timeout");
    QVERIFY2(waitFor([&] { return tailsLeft() == 0; }, 10000),
             "closing the file left its stream's `tail` running on the far end");
    QVERIFY(session.isConnected());

    session.close();
    remoteShellAt(where, QStringLiteral("rm -f %1").arg(shellQuote(where.path)));
}

void TestSshLive::sequentialReadsLandWhereTheyAskedWithNoSeekBetweenThem()
{
    // readAt() issues libssh2_sftp_seek64() only when libssh2's cursor is not already at
    // the offset asked for. That is a performance decision — a seek flushes the handle's
    // read-ahead and drops its outstanding requests, so seeking per chunk restarted the
    // pipeline cold on the strictly forward reads SshFetcher::fetchForward() makes — and
    // the saving is not observable from out here. What IS observable, and what this pins,
    // is the risk the decision takes on: a tracked position that outlives the handle it
    // described makes a read skip a seek it needed, so bytes from one place are written
    // into the spool at the offset of another, silently, under an indexer walking that
    // spool by offset. There is no fake worth writing for this, the whole subject being
    // libssh2's cursor, so it lives here with the rest of what needs a real sftp-server.
    QByteArray content;
    for (int i = 0; content.size() < 40000; ++i) {
        content += "2026-07-21 00:00:01,000 [t0] INFO  logger.a - chunked read line "
            + QByteArray::number(i).rightJustified(6, '0') + "\n";
    }
    QVERIFY(writeRemote(content));

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));
    QCOMPARE(session.mode(), SshSession::Mode::Sftp);
    QVERIFY2(session.openFile(&error), qPrintable(error));

    const auto readChunk = [&](qint64 off, qint64 len) {
        QByteArray buffer(int(len), '\0');
        const qint64 n = session.readAt(off, buffer.data(), len, &error);
        if (n < 0)
            return QByteArray();
        buffer.resize(int(n));
        return buffer;
    };

    // The path the elision is for: every offset is the previous one plus what came back,
    // so no seek is issued after the first.
    QByteArray gathered;
    qint64 offset = 0;
    while (offset < content.size()) {
        const QByteArray chunk = readChunk(offset, 4096);
        QVERIFY2(!chunk.isEmpty(), qPrintable(error));
        gathered += chunk;
        offset += chunk.size();
    }
    QCOMPARE(gathered, content);

    // And the path it is not: offsets that jump about, each of which must still seek.
    QCOMPARE(readChunk(content.size() - 100, 100), content.right(100));
    QCOMPARE(readChunk(0, 512), content.left(512));
    QCOMPARE(readChunk(12345, 777), content.mid(12345, 777));
    // Straight on from where that landed, which is the elided case again.
    QCOMPARE(readChunk(12345 + 777, 777), content.mid(12345 + 777, 777));

    // THE ONE THAT MATTERS. Read forward, then take a fresh handle — which is what a
    // rotation does — and ask for the same offset again. A position that survived the
    // reopen would skip the seek and hand back the head of the file while claiming to be
    // 4096 bytes in, which is exactly how the wrong bytes reach the spool.
    QCOMPARE(readChunk(0, 4096), content.left(4096));
    QVERIFY2(session.openFile(&error), qPrintable(error));
    QCOMPARE(readChunk(4096, 4096), content.mid(4096, 4096));

    // The same claim through closeFile(), the other route by which a handle goes away.
    QCOMPARE(readChunk(8192, 4096), content.mid(8192, 4096));
    session.closeFile();
    QVERIFY2(session.openFile(&error), qPrintable(error));
    QCOMPARE(readChunk(12288, 4096), content.mid(12288, 4096));

    session.close();
}

void TestSshLive::cleanup()
{
    SourceSpoolRegistry::instance().clear();
    // Both process globals a first-connect case moves. The credential cache in
    // particular is what makes "asked once per host per session" true in production, so
    // a case that leaves a password in it silently answers the next case's question.
    if (!m_realHome.isEmpty())
        qputenv("HOME", m_realHome);
    SshCredentialCache::clear();
    setSecretStore(nullptr);
}

void TestSshLive::aFirstConnectAsksAboutTheHostKeyAndRemembersIt()
{
    // A HOST THIS MACHINE HAS NEVER SEEN. Before any credential is sent, the transport
    // must ask about the key — and what it asks with has to be the thing a person can
    // check against `ssh-keygen -lf` on the server, which is why the fingerprint's
    // spelling is asserted rather than just its presence.
    QTemporaryDir scratch;
    QVERIFY(useFreshHome(&scratch, true));

    ScriptedPrompter prompter;
    prompter.hostKeyAnswer = SshPrompter::HostKeyChoice::AcceptAndRemember;

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, &prompter, 20000, &error), qPrintable(error));

    QCOMPARE(prompter.hostKeyAsks, 1);
    QCOMPARE(prompter.lastHostKey.host, m_location.host);
    QCOMPARE(prompter.lastHostKey.port, m_location.port);
    QVERIFY(!prompter.lastHostKey.mismatch);
    QVERIFY(!prompter.lastHostKey.keyType.isEmpty());
    QVERIFY2(prompter.lastHostKey.fingerprintSha256.startsWith(QStringLiteral("SHA256:")),
             qPrintable(prompter.lastHostKey.fingerprintSha256));
    session.close();

    // "Remember" means the file OpenSSH would have written, in the home the transport
    // was told about — which is also the assertion that it wrote nowhere else.
    const QString knownHosts = scratch.path() + QStringLiteral("/.ssh/known_hosts");
    QVERIFY2(QFile::exists(knownHosts), "AcceptAndRemember wrote no known_hosts");
    QFile file(knownHosts);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray written = file.readAll();
    QVERIFY(written.contains(m_location.host.toUtf8()));

    // And the second connect is silent, which is the whole point of having remembered:
    // a prompter asked again here would be one asked on every open for ever.
    ScriptedPrompter again;
    SshSession second;
    QVERIFY2(second.connectTo(m_location, &again, 20000, &error), qPrintable(error));
    QCOMPARE(again.hostKeyAsks, 0);
}

void TestSshLive::aRejectedHostKeySendsNoCredential()
{
    // The refusal, which is the reason the question is asked before authentication and
    // not after: a password must never reach a server whose key was not accepted.
    QTemporaryDir scratch;
    QVERIFY(useFreshHome(&scratch, true));

    ScriptedPrompter prompter;
    prompter.hostKeyAnswer = SshPrompter::HostKeyChoice::Reject;

    SshSession session;
    QString error;
    SshSession::Failure failure = SshSession::Failure::None;
    QVERIFY(!session.connectTo(m_location, &prompter, 20000, &error, &failure));
    QCOMPARE(prompter.hostKeyAsks, 1);
    QCOMPARE(prompter.passwordAsks, 0);
    QVERIFY(!error.isEmpty());
    // Nothing was remembered about a host that was refused.
    QVERIFY(!QFile::exists(scratch.path() + QStringLiteral("/.ssh/known_hosts")));
}

void TestSshLive::aFirstConnectAsksForThePasswordWhenNoKeyAnswers()
{
    // THE OTHER HALF OF THE FIRST CONNECT, and the rung nothing else in the tree
    // executes: every other case here authenticates with a key, and the unattended path
    // bails with NeedsPerson before it can ever be reached (§6.5). What a fake cannot
    // stand in for is the server — whether libssh2's password rung, or the
    // keyboard-interactive one it falls through to, is what this sshd actually accepts.
    //
    // GATED on the harness having given the account a password: the reference server is
    // key-only, since a password method offered to a run with no prompter is somewhere
    // for a wedged test to hang rather than a clear refusal.
    const QString password = QProcessEnvironment::systemEnvironment().value(
        QStringLiteral("LOFTAIL_TEST_SSH_PASSWORD"));
    if (password.isEmpty())
        QSKIP("Set LOFTAIL_TEST_SSH_PASSWORD to the account's password to run this. "
              "packaging/test-ssh/run-ssh-tests.sh does it for the stock server.");

    // No identity in it, so the agent and key rungs find nothing and the ladder reaches
    // the prompter — which is what a machine somebody has just been given access to
    // looks like.
    QTemporaryDir scratch;
    QVERIFY(useFreshHome(&scratch, false));
    SshCredentialCache::clear();

    // A keychain read sits between the key files and the prompt, and on a developer's
    // box it can raise an unlock dialog for a credential nothing has stored. Answering
    // it here keeps this case about the server.
    FakeSecretStore store;
    store.setAvailable(false);
    setSecretStore(&store);

    ScriptedPrompter prompter;
    prompter.hostKeyAnswer = SshPrompter::HostKeyChoice::AcceptOnce;
    prompter.passwordAnswer = password;
    prompter.rememberAnswer = true;

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, &prompter, 20000, &error), qPrintable(error));

    QCOMPARE(prompter.hostKeyAsks, 1);
    QCOMPARE(prompter.passwordAsks, 1);
    QCOMPARE(prompter.lastPasswordTarget, m_location.target());

    // Told once, and only after the server said yes — the prompter decides where a
    // remembered password goes, so this call is the whole of that seam (SshPrompter.h).
    QCOMPARE(prompter.acceptedCount, 1);
    QCOMPARE(prompter.acceptedTarget, m_location.target());
    QCOMPARE(prompter.acceptedPassword, password);
    QCOMPARE(prompter.acceptedRemember, true);

    // AcceptOnce remembered nothing, which is the difference between the two answers.
    QVERIFY(!QFile::exists(scratch.path() + QStringLiteral("/.ssh/known_hosts")));

    // And the password is not asked for twice on one host in one session, which is what
    // makes opening a second log there silent.
    ScriptedPrompter again;
    again.hostKeyAnswer = SshPrompter::HostKeyChoice::AcceptOnce;
    SshSession second;
    QVERIFY2(second.connectTo(m_location, &again, 20000, &error), qPrintable(error));
    QCOMPARE(again.passwordAsks, 0);
}

void TestSshLive::aLogOpenedWhileItsHostWasDownStillAsksForThePasswordWhenItComesUp()
{
    // Gated exactly as the case above, and for its reason: the ladder has to run out of
    // keys and reach the prompter, which needs an account with a password.
    const QString password = QProcessEnvironment::systemEnvironment().value(
        QStringLiteral("LOFTAIL_TEST_SSH_PASSWORD"));
    if (password.isEmpty())
        QSKIP("Set LOFTAIL_TEST_SSH_PASSWORD to the account's password to run this. "
              "packaging/test-ssh/run-ssh-tests.sh does it for the stock server.");

    // Written while the home is still the real one: writeRemote() signs in with its key.
    QVERIFY(writeRemote("2026-07-21 00:00:01,000 [t0] INFO  logger.a - up again\n"));

    QTemporaryDir scratch;
    QVERIFY(useFreshHome(&scratch, false));
    SshCredentialCache::clear();
    FakeSecretStore store;
    store.setAvailable(false);
    setSecretStore(&store);

    // A PORT THAT IS DOWN NOW AND UP LATER, standing in for a machine that is switched off
    // when the session is restored and switched on afterwards. Bound and released, so the
    // first attempt is refused at once; then a forwarder to the real server is put on it.
    quint16 port = 0;
    {
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost));
        port = probe.serverPort();
    }
    RemoteLocation down = m_location;
    down.host = QStringLiteral("127.0.0.1");
    down.port = port;

    ScriptedPrompter prompter;
    prompter.hostKeyAnswer = SshPrompter::HostKeyChoice::AcceptOnce;
    prompter.passwordAnswer = password;
    // start() decides whether the open may ask from whether a prompter is installed —
    // which it is here, as it is under a window.
    setSshPrompter(&prompter);

    QString error;
    auto fetcher = makeSshFetcher(down, &error);
    QVERIFY2(fetcher, qPrintable(error));
    QTemporaryDir spoolDir;
    QVERIFY(spoolDir.isValid());
    QVERIFY2(fetcher->start(spoolDir.path(), &error), qPrintable(error));

    // The first attempt finds nothing listening, and nobody was asked anything.
    QTRY_VERIFY_WITH_TIMEOUT(fetcher->status().retryAtMs > 0, 15000);
    QCOMPARE(prompter.hostKeyAsks, 0);
    QCOMPARE(prompter.passwordAsks, 0);

    // The machine comes up.
    QTcpServer forwarder;
    QList<QTcpSocket *> pipes;
    QObject::connect(&forwarder, &QTcpServer::newConnection, &forwarder, [&]() {
        while (QTcpSocket *in = forwarder.nextPendingConnection()) {
            auto *out = new QTcpSocket(&forwarder);
            pipes << in << out;
            QObject::connect(in, &QTcpSocket::readyRead, out,
                             [in, out]() { out->write(in->readAll()); });
            QObject::connect(out, &QTcpSocket::readyRead, in,
                             [in, out]() { in->write(out->readAll()); });
            QObject::connect(in, &QTcpSocket::disconnected, out,
                             &QTcpSocket::disconnectFromHost);
            QObject::connect(out, &QTcpSocket::disconnected, in,
                             &QTcpSocket::disconnectFromHost);
            // Bytes the client sent before the far side was up wait in `in` until then.
            QObject::connect(out, &QTcpSocket::connected, in,
                             [in, out]() { out->write(in->readAll()); });
            out->connectToHost(m_location.host, quint16(m_location.port));
        }
    });
    QVERIFY(forwarder.listen(QHostAddress::LocalHost, port));

    // THE ASSERTION: the next attempt reaches the server and, the open never having been
    // shown a password question, may still ask one — so it asks, signs in and goes live,
    // where it used to latch "needs a password and there is no way to ask for one here".
    QTRY_VERIFY2_WITH_TIMEOUT(fetcher->status().state == FetchStatus::State::Live,
                              qPrintable(fetcher->status().error), 30000);
    QCOMPARE(prompter.passwordAsks, 1);
    QCOMPARE(prompter.acceptedCount, 1);

    fetcher->requestStop();
    setSshPrompter(nullptr);
}

void TestSshLive::connectsAndReadsTheRemoteFile()
{
    const QByteArray content = "2026-07-21 00:00:01,000 [t0] INFO  logger.a - hello over ssh\n";
    QVERIFY(writeRemote(content));

    Document doc;
    QVERIFY2(doc.open(m_url, QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                      Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));

    // THE OPEN DOES NOT WAIT FOR THE FAR END (M17). start() publishes Connecting, spawns
    // the worker and returns, so the spool is empty on the line after it and the record
    // arrives on a later tick — which is the whole point of the milestone, a window that
    // comes up rather than one frozen per log for the length of a connect. This case
    // asserted the count right here, correctly, until M17 three milestones later; that
    // it went on saying so is what having no server to run it against costs.
    LogModel model(&doc);
    LiveController live(&doc, &model);
    wireResume(live, doc, model, QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"));
    live.start();
    QVERIFY2(waitFor([&] {
                 live.checkNow();
                 return model.rowCount() == 1;
             },
                      kFetchWaitMs),
             qPrintable(QStringLiteral("the record never arrived — %1")
                            .arg(doc.waitReason().isEmpty() ? doc.lastError() : doc.waitReason())));

    QCOMPARE(doc.index().records.size(), 1);
    QCOMPARE(doc.messageText(doc.index().records.at(0)), QStringLiteral("hello over ssh"));
    // The spool is a local file, so random access survives the round trip.
    QVERIFY(doc.source()->isRandomAccess());
}

void TestSshLive::followsAppendsFromTheRealServer()
{
    QVERIFY(writeRemote("2026-07-21 00:00:01,000 [t0] INFO  logger.a - first\n"));

    Document doc;
    QVERIFY(doc.open(m_url, QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                     Encoding::Utf8, QTimeZone::utc()));
    LogModel model(&doc);
    LiveController live(&doc, &model);
    wireResume(live, doc, model, QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"));
    live.start();
    // The first record arrives on a tick, not on the open — see the note in
    // connectsAndReadsTheRemoteFile(). Everything below this line is what the case is
    // actually about, and it needs the fetch to have landed before it starts.
    QVERIFY2(waitFor([&] {
                 live.checkNow();
                 return model.rowCount() == 1;
             },
                      kFetchWaitMs),
             qPrintable(QStringLiteral("the first record never arrived — %1")
                            .arg(doc.waitReason().isEmpty() ? doc.lastError() : doc.waitReason())));

    // The bytes go over STDIN, exactly as writeRemote() puts the first record there, and
    // not through `printf '%s' '…\n'`: POSIX printf expands escapes in the FORMAT and
    // copies a %s argument verbatim, so that spelling appended a literal backslash-n and
    // the record's message came back as "second\\n". A fixture that writes something
    // other than what it says is worse than no fixture, and nothing had ever run it.
    QVERIFY(remoteShell(QStringLiteral("cat >> %1").arg(m_remotePath),
                        "2026-07-21 00:00:02,000 [t1] WARN  logger.b - second\n"));

    // The fetcher notices on its own schedule; checkNow() then ingests what landed.
    QVERIFY2(waitFor([&] {
                 live.checkNow();
                 return model.rowCount() == 2;
             }),
             "the appended record never arrived");
    QCOMPARE(doc.messageText(doc.index().records.at(1)), QStringLiteral("second"));
}

void TestSshLive::detectsRealRotation()
{
    QVERIFY(writeRemote("2026-07-21 00:00:01,000 [t0] INFO  logger.old - before\n"));

    Document doc;
    QVERIFY(doc.open(m_url, QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"),
                     Encoding::Utf8, QTimeZone::utc()));
    LogModel model(&doc);
    LiveController live(&doc, &model);
    wireResume(live, doc, model, QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n"));
    live.start();
    // The first record arrives on a tick, not on the open — see the note in
    // connectsAndReadsTheRemoteFile(). Everything below this line is what the case is
    // actually about, and it needs the fetch to have landed before it starts.
    QVERIFY2(waitFor([&] {
                 live.checkNow();
                 return model.rowCount() == 1;
             },
                      kFetchWaitMs),
             qPrintable(QStringLiteral("the first record never arrived — %1")
                            .arg(doc.waitReason().isEmpty() ? doc.lastError() : doc.waitReason())));

    int rescans = 0;
    connect(&live, &LiveController::rescanned, &live, [&] { ++rescans; });

    // A real logrotate: rename away, then create a new file at the same path. This is
    // the case the fstat-vs-stat comparison exists for, and the one no fake can prove.
    QVERIFY(remoteShell(QStringLiteral("mv %1 %1.1").arg(m_remotePath)));
    QVERIFY(writeRemote("2026-07-21 00:00:05,000 [t9] ERROR logger.new - after rotate\n"));

    QVERIFY2(waitFor([&] {
                 live.checkNow();
                 return rescans > 0 && model.rowCount() == 1
                     && doc.index().loggers.names().contains(QStringLiteral("logger.new"));
             }),
             "the rotation was never detected");

    remoteShell(QStringLiteral("rm -f %1.1").arg(m_remotePath));
}

// A ROTATION CONTINUED rather than re-read (SPEC.md §3), against a real server: the line
// written to the log just before it was renamed is read back — through the still-open handle
// over SFTP, through the rotated name over the exec fallback — and the new file is joined on
// below it, in the same generation, with nothing already indexed re-read. Named for every run,
// because the two transports reach the old file by entirely different routes.
void TestSshLive::aRotationIsContinuedWithWhatTheOldFileHadUnread()
{
    const QString pattern = QStringLiteral("%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n");
    QVERIFY(writeRemote("2026-07-21 00:00:01,000 [t0] INFO  logger.old - before\n"));
    setRotationTemplate(m_url, QStringLiteral("{name}.1"));

    Document doc;
    QVERIFY(doc.open(m_url, pattern, Encoding::Utf8, QTimeZone::utc()));
    LogModel model(&doc);
    LiveController live(&doc, &model);
    wireResume(live, doc, model, pattern);
    live.start();
    QVERIFY2(waitFor([&] {
                 live.checkNow();
                 return model.rowCount() == 1;
             },
                      kFetchWaitMs),
             "the first record never arrived");

    int rescans = 0;
    int continued = 0;
    connect(&live, &LiveController::rescanned, &live, [&] { ++rescans; });
    connect(&live, &LiveController::rotationContinued, &live, [&] { ++continued; });

    // Written and rotated away in ONE remote command, so no poll can land between the two:
    // the middle line exists only in the old file by the time loftail looks.
    QVERIFY(remoteShell(QStringLiteral(
        "printf '%s\\n' '2026-07-21 00:00:02,000 [t0] WARN  logger.old - unread' >> %1 && "
        "mv %1 %1.1 && "
        "printf '%s\\n' '2026-07-21 00:00:05,000 [t9] ERROR logger.new - after' > %1")
                                .arg(m_remotePath)));

    const bool joined = waitFor([&] {
        live.checkNow();
        return continued > 0 && model.rowCount() == 3;
    }, kFetchWaitMs);
    remoteShell(QStringLiteral("rm -f %1.1").arg(m_remotePath));
    clearRotationTemplates();
    QVERIFY2(joined, qPrintable(QStringLiteral("rows %1, continued %2, rescans %3")
                                    .arg(model.rowCount()).arg(continued).arg(rescans)));
    QCOMPARE(rescans, 0);
    QCOMPARE(doc.source()->segments().size(), 1);
    QCOMPARE(doc.source()->segments().first().kind, SegmentMark::Kind::Continued);
    QVERIFY(doc.index().loggers.names().contains(QStringLiteral("logger.new")));
}

void TestSshLive::reportsAnUnreachableHostClearly()
{
    // A TRANSPORT REFUSAL KEEPS ITS TAB (M17): after that milestone only what can be
    // decided with NO I/O still fails an open, and "nothing is listening on port 1" is
    // not that — a tab that appears and vanishes is worse than one that explains itself.
    // So the open SUCCEEDS, into a waiting document, and what has to name something a
    // person can act on is the WAIT REASON rather than lastError(). The claim has not
    // moved; where the sentence lives has.
    Document doc;
    QVERIFY2(doc.open(QStringLiteral("ssh://nobody@127.0.0.1:1/tmp/nothing.log"),
                      QStringLiteral("%m%n"), Encoding::Utf8, QTimeZone::utc()),
             qPrintable(doc.lastError()));
    QVERIFY(doc.isWaiting());

    LogModel model(&doc);
    LiveController live(&doc, &model);
    // Wired here too, although nothing may resume: a wait that survives a WORKING
    // handshake is the claim, not a wait that survives nobody listening.
    wireResume(live, doc, model, QStringLiteral("%m%n"));
    live.start();
    // REPUBLISHED, not merely announced: the tab is up before the far end answers, so the
    // wait begins on "Connecting…" and the refusal lands on a later tick.
    QVERIFY2(waitFor([&] {
                 live.checkNow();
                 return doc.waitReason().contains(QStringLiteral("127.0.0.1"));
             }),
             qPrintable(QStringLiteral("the refusal never named the host — %1")
                            .arg(doc.waitReason())));
    QCOMPARE(model.rowCount(), 0);
}

void TestSshLive::aRestartScriptRunsOnTheFarEndAndKeepsItsStderr()
{
    // THE ONLY EXECUTION of the streaming channel loop. It differs from runCommand() in
    // three ways at once — stderr kept, session non-blocking, timeout suspended — and
    // none of the three can be faked usefully: a stub returns instantly and satisfies the
    // contract exactly as well whether or not any of it works.
    const QString marker = m_remotePath + QStringLiteral(".restart-ran");
    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(marker)));

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));

    const QList<QPair<QString, QString>> vars = {
        {QStringLiteral("LOGFILE"), m_remotePath},
        {QStringLiteral("MEMBER"), QStringLiteral("var/log/app.log")},
    };
    const QString script = QStringLiteral(
        "printf 'out:%s' \"$LOGFILE\"\n"
        "printf 'err:%s' \"$MEMBER\" >&2\n"
        "touch %1\n"
        "exit 5\n").arg(marker);

    QByteArray out, err;
    int code = -1;
    const bool ran = session.runScript(
        restartScriptCommand(script, vars),
        [&out, &err](const QByteArray &bytes, bool isStdErr) {
            (isStdErr ? err : out).append(bytes);
        },
        &code, &error);
    QVERIFY2(ran, qPrintable(error));

    // The two streams stay apart — which is what the dialog's success rule is built on —
    // and the script's own exit status survives the brace group and the redirect.
    QCOMPARE(out, ("out:" + m_remotePath).toUtf8());
    QCOMPARE(err, QByteArray("err:var/log/app.log"));
    QCOMPARE(code, 5);
    QCOMPARE(remoteShellOutput(QStringLiteral("test -e %1 && printf yes").arg(marker)),
             QByteArray("yes"));

    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(marker)));
}

void TestSshLive::aRestartScriptOutlivesTheConnectTimeout()
{
    // connectTo() leaves libssh2's session timeout at the connect budget. Without the
    // suspension inside runScript(), any restart taking longer than that is reported as a
    // dropped link — and most interesting restarts do. Twenty-five seconds against a
    // twenty-second budget, which is the smallest gap that proves anything.
    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));

    QElapsedTimer clock;
    clock.start();
    int code = -1;
    const bool ran = session.runScript(
        restartScriptCommand(QStringLiteral("sleep 25\nprintf late\n"), {}), nullptr, &code,
        &error);
    QVERIFY2(ran, qPrintable(error));
    QCOMPARE(code, 0);
    QVERIFY2(clock.elapsed() > 20000,
             "the script did not actually outlast the connect budget");
}

void TestSshLive::abortingARemoteScriptReturnsAtOnce()
{
    // abort() shuts the socket, which is the only thing that unblocks a read inside
    // libssh2 — there is no cancel flag to poll in there. What the far end makes of the
    // resulting hangup is the far end's business, which is why SPEC.md §4 says an abort
    // means loftail stopped waiting and never that the command stopped.
    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));

    std::thread stopper([&session]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        session.abort();
    });

    QElapsedTimer clock;
    clock.start();
    int code = -1;
    session.runScript(restartScriptCommand(QStringLiteral("sleep 120\n"), {}), nullptr, &code,
                      &error);
    const qint64 elapsed = clock.elapsed();
    stopper.join();

    QVERIFY2(elapsed < 5000,
             qPrintable(QStringLiteral("abort took %1 ms").arg(elapsed)));
}

void TestSshLive::aRestartScriptRunsOnAnExecOnlyConnect()
{
    // THE ONLY EXECUTION of Need::ExecOnly. It is a connect that stops after the login —
    // no libssh2_sftp_init(), no shell probe — and the claim it has to support is that
    // runScript() still works on what comes back, because that is the whole of what
    // File ▸ Restart App does with the session.
    //
    // WHY THE PARAMETER EXISTS, which this cannot measure here and which is worth saying:
    // on a server that ACCEPTS the SFTP subsystem channel with no `sftp-server` behind it,
    // the init that has just been skipped waits out the whole connect budget — twenty
    // seconds — for a version packet that never comes, before the probe rescues it. This
    // case runs against a server that presumably answers SFTP promptly, so the saving it
    // demonstrates is only the channel open; the twenty seconds need the stripped-down
    // image the exec fallback exists for, which is the same thing
    // theExecFallbackWritesTheSameBytes() says about itself.
    const QString marker = m_remotePath + QStringLiteral(".execonly-marker");
    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(marker)));

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error, nullptr,
                               SshSession::Need::ExecOnly),
             qPrintable(error));
    QVERIFY(session.isConnected());
    // Exec, although this server was very likely never asked: the answer means "this
    // session talks over exec channels", not "this server refused SFTP" (SshSession.h).
    QCOMPARE(session.mode(), SshSession::Mode::Exec);
    // No handle was opened and none can be: an ExecOnly session settles no transport.
    QVERIFY(!session.hasFile());
    QVERIFY(!session.fstatTracksHandle());

    QByteArray out;
    int code = -1;
    const bool ran = session.runScript(
        restartScriptCommand(QStringLiteral("printf ran\ntouch '%1'\n").arg(marker), {}),
        [&out](const QByteArray &bytes, bool isStdErr) {
            if (!isStdErr)
                out.append(bytes);
        },
        &code, &error);
    QVERIFY2(ran, qPrintable(error));
    QCOMPARE(code, 0);
    QCOMPARE(out, QByteArray("ran"));
    QCOMPARE(remoteShellOutput(QStringLiteral("test -e %1 && printf yes").arg(marker)),
             QByteArray("yes"));

    // And the other half of the contract: every file operation refuses BY NAME rather
    // than answering. Each of these would otherwise fail silently — readAt() with the 0
    // that means end of file, readFileAt() by quietly reading the config with `cat` on a
    // server whose SFTP is perfectly good.
    QString why;
    QVERIFY(!session.openFile(&why));
    QVERIFY(!why.isEmpty());
    why.clear();
    QVERIFY(!session.readFileAt(m_remotePath, nullptr, nullptr, &why));
    QVERIFY(!why.isEmpty());
    why.clear();
    // A scratch path and not the log: if the guard were ever removed this case must fail
    // rather than silently overwrite the file every other case in this class reads.
    QVERIFY(!session.writeFileAt(m_remotePath + QStringLiteral(".execonly-write"),
                                 QByteArray("no"), &why));
    QVERIFY(!why.isEmpty());
    QCOMPARE(remoteShellOutput(QStringLiteral("test -e %1.execonly-write && printf yes")
                                   .arg(m_remotePath)),
             QByteArray());
    why.clear();
    char scratch[8] = {};
    QCOMPARE(session.readAt(0, scratch, sizeof(scratch), &why), qint64(-1));
    QVERIFY(!why.isEmpty());
    QVERIFY(!session.statPath().valid);
    QVERIFY(!session.statHandle().valid);
    // The log is untouched by all of that — a refusal writes nothing.
    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(marker)));
}

void TestSshLive::compressionIsNegotiatedWhenTheHostAsksForItAndNotOtherwise()
{
    // The whole point of the accessor and of the diagnostic line behind it: "I ticked the
    // box and it is not faster" has three explanations that look identical from outside —
    // the server runs `Compression no`, this libssh2 was built without zlib, or the option
    // never reached the connect — and only what came back off the wire tells them apart.
    //
    // A stock modern sshd offers `none,zlib@openssh.com`, so an asking client settles on
    // the delayed variant; one configured with `Compression no` offers `none` alone and
    // the KEX succeeds anyway, because `none` is last in our list rather than absent from
    // it. So the assertion this can always make is the NEGATIVE one — an unasked connect
    // is never compressed — plus the positive one wherever the server will play along.

    SshSession plain;
    QString error;
    QVERIFY2(plain.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));
    const SshSession::CompressionMethods none = plain.negotiatedCompression();
    QVERIFY2(!none.inbound.isEmpty(), "libssh2 reports the negotiated method after a KEX");
    // Not asked for, so it must not happen — a connect that compressed anyway would be
    // spending the observed machine's processor with nobody having agreed to it.
    QCOMPARE(none.inbound, QStringLiteral("none"));
    QCOMPARE(none.outbound, QStringLiteral("none"));
    // Latched at the handshake, so it outlives the session it describes.
    plain.close();
    QCOMPARE(plain.negotiatedCompression().inbound, QStringLiteral("none"));

    SshSession squeezed;
    QVERIFY2(squeezed.connectTo(m_location, nullptr, 20000, &error, nullptr,
                                SshSession::Need::LogTransport,
                                SshSession::compressionFor(SshSession::Purpose::Fetch, true)),
             qPrintable(error));
    const SshSession::CompressionMethods asked = squeezed.negotiatedCompression();
    QVERIFY(!asked.inbound.isEmpty());

    if (asked.inbound == QStringLiteral("none")) {
        // Not a failure of loftail's: the fallback is the feature working. Which of the
        // two reasons it is, is exactly what the diagnostic line says.
        QSKIP("This server or this libssh2 offers no compression — the KEX fell back to "
              "`none`, which is the designed behaviour. Check `Compression` in sshd_config "
              "and that libssh2 was built with zlib.");
    }

    QVERIFY2(asked.inbound.startsWith(QStringLiteral("zlib")),
             qPrintable(QStringLiteral("server->client settled on %1").arg(asked.inbound)));
    QVERIFY2(asked.outbound.startsWith(QStringLiteral("zlib")),
             qPrintable(QStringLiteral("client->server settled on %1").arg(asked.outbound)));

    // And the connection still works, which is the half that matters: `zlib@openssh.com`
    // does not start deflating until the session is authenticated (libssh2 1.11,
    // transport.c gating on LIBSSH2_STATE_AUTHENTICATED), so every byte below is read
    // through the compressor rather than around it.
    const QByteArray body = QByteArray("compressible compressible compressible\n");
    // The newline is a real one inside the shell's single quotes, exactly as the config
    // cases above write theirs.
    QVERIFY(remoteShell(QStringLiteral("printf '%1\n' > %2")
                            .arg(QString::fromLatin1(body.chopped(1)), m_remotePath)));
    QVERIFY2(squeezed.openFile(&error), qPrintable(error));
    const SshSession::Attrs attrs = squeezed.statPath();
    QVERIFY(attrs.valid);
    QCOMPARE(attrs.size, qint64(body.size()));
    QByteArray got(body.size(), '\0');
    QCOMPARE(squeezed.readAt(0, got.data(), got.size(), &error), qint64(body.size()));
    QCOMPARE(got, body);
}

void TestSshLive::aKeyOnlyHostThatRefusesTheKeyIsWorthRetryingRatherThanRefused()
{
    // A server that offers publickey and does not have this client's key. What it stands
    // for is a moment rather than a policy: a box on its way up, whose authorized_keys is
    // not readable yet. From the client the two are identical, which is exactly why the
    // classification cannot be "the key was refused, therefore give up".
    RemoteLocation where;
    const QString url = shapedUrl("LOFTAIL_TEST_SSH_BADKEY_URL", &where);
    if (url.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_BADKEY_URL=ssh://user@host/path on a KEY-ONLY server "
              "(PasswordAuthentication no) that does not have this client's key.");
    }

    SshSession session;
    QString error;
    SshSession::Failure failure = SshSession::Failure::None;
    QVERIFY2(!session.connectTo(where, nullptr, 20000, &error, &failure),
             "the server accepted the key it was supposed to refuse");

    // THE WHOLE OF THE CASE. Refused here is what killed the tab: SshFetcher::reconnect()
    // sends NeedsPerson through ReconnectGrace and everything else straight to the latch,
    // so this one enumerator decides whether a rebooting host is waited for or written
    // off. Asserted as the enumerator and not as the message, because the message is
    // tr()'d prose and this is a contract.
    QCOMPARE(failure, SshSession::Failure::NeedsPerson);
    // And the server really was key-only, or the case proves something else: a host that
    // offers a password reaches a different branch, which was NeedsPerson all along.
    QVERIFY2(error.contains(QStringLiteral("no password method")),
             qPrintable(QStringLiteral("this server is not key-only — %1").arg(error)));

    // The other half of the split, and the reason it is a split rather than a widening:
    // a server offering nothing loftail can do is a standing fact about that server, and
    // retrying it for five minutes buys nothing. There is no container for that shape, so
    // what is asserted here is only that the two answers come from one place — see
    // authenticate(), where the enumerator is chosen on `publickey` being offered.
}

void TestSshLive::aLogTooBigForTheOnlySizeRungIsRefusedRatherThanCalledMissing()
{
    RemoteLocation where;
    const QString url = shapedUrl("LOFTAIL_TEST_SSH_NOSIZE_URL", &where);
    if (url.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_NOSIZE_URL=ssh://user@host/path on a server with NO "
              "`stat` and NO `ls`, so that `wc -c` is the only size rung there is.");
    }

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(where, nullptr, 30000, &error), qPrintable(error));
    QCOMPARE(session.mode(), SshSession::Mode::Exec);

    // Under the ceiling the same server works perfectly, which is what makes the failure
    // above it a statement about the SIZE and not about the server. It also pins that the
    // rung reached is `wc` — with `stat` or `ls` present nothing below is exercised.
    const QByteArray small = "2026-07-21 00:00:01,000 [t0] INFO  logger.a - small\n";
    QVERIFY2(writeRemoteAt(where, small), "could not write the small fixture");
    QVERIFY2(session.openFile(&error), qPrintable(error));
    QCOMPARE(session.sizeSource(), SizeSource::Wc);
    session.closeFile();

    // Past it. Built on the far end rather than pushed over the wire, because the point is
    // the size and 8 MB of fixture through `cat` is a minute of the run.
    const qint64 tooBig = ExecSizeProbe::kWcSettleCeiling + (1 << 20);
    QVERIFY2(remoteShellAt(where, QStringLiteral("head -c %1 /dev/zero | tr '\\0' 'a' > %2")
                                      .arg(tooBig)
                                      .arg(shellQuote(where.path))),
             "could not grow the fixture past the ceiling");

    SshSession::Failure failure = SshSession::Failure::None;
    QVERIFY2(!session.openFile(&error, &failure), "a log past the ceiling opened anyway");
    // NOT NoSuchFile, which is the assertion the fix is. Everything Failure calls
    // retryable-unattended is WAITED for, and this is the one outcome here that gets
    // further out of reach the longer it is waited for: `wc` reads the whole file, so the
    // answer cannot be bought at any poll rate invariant #5 permits.
    QCOMPARE(failure, SshSession::Failure::Refused);
    // And the sentence names what is actually wrong. Asserted on the size rather than on
    // the wording, which is prose: what must never come back is the old claim that a file
    // sitting right there is missing.
    QVERIFY2(!error.contains(QStringLiteral("missing")),
             qPrintable(QStringLiteral("still reported as a missing file — %1").arg(error)));
    QVERIFY(error.contains(QStringLiteral("MB")));
    // And it names the remedy, exactly as SshFetcher's own 64 MB fence does — the two are
    // the same fence a step apart and a user meeting either wants the same sentence.
    QVERIFY(error.contains(QStringLiteral("stat")));

    remoteShellAt(where, QStringLiteral("rm -f %1").arg(shellQuote(where.path)));
}

void TestSshLive::aConfigWriteThatCannotFitBlamesTheFilesystemAndNotTheLink()
{
    // A directory on a filesystem far too small for what is about to be written. The
    // failure is the server's and the link is perfectly healthy, which is the entire
    // subject: the two used to read alike.
    const QString dir = QProcessEnvironment::systemEnvironment().value(
        QStringLiteral("LOFTAIL_TEST_SSH_FULL_DIR"));
    if (dir.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_FULL_DIR to a writable directory on a TINY filesystem "
              "on the test host (the harness mounts a 64 KB tmpfs for it).");
    }

    const QString path = dir + QStringLiteral("/loftail-full.properties");
    const QByteArray before = "log4cplus.rootLogger=INFO, STDOUT\n";
    QVERIFY(remoteShell(QStringLiteral("cat > %1").arg(shellQuote(path)), before));

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));
    // Only over SFTP: the exec path writes through a shell redirect and reports what the
    // shell says, which is a different sentence with a different owner.
    QCOMPARE(session.mode(), SshSession::Mode::Sftp);

    // Comfortably more than the filesystem holds, so the failure is certain rather than
    // dependent on what else is on it.
    const QByteArray tooMuch(4 * 1024 * 1024, 'Z');
    QVERIFY2(!session.writeFileAt(path, tooMuch, &error),
             "the write fitted — LOFTAIL_TEST_SSH_FULL_DIR is not on a tiny filesystem");

    // THE ASSERTION. "The connection dropped" is what this said for every negative return,
    // and it is the one thing the user cannot act on: the link is fine, the disk is not,
    // and the file has already been truncated in place by the time they read it.
    QVERIFY2(!error.contains(QStringLiteral("connection dropped")),
             qPrintable(QStringLiteral("a full filesystem still blames the link — %1")
                            .arg(error)));
    QVERIFY(error.contains(QStringLiteral("full")) || error.contains(QStringLiteral("quota")));

    // And the session is not condemned for it, which is the other half of "this is about
    // the request": a write the far end refused says nothing about the transport, and
    // tearing it down would cost a reconnect and a re-fetch from zero.
    QVERIFY2(session.isConnected(), "a refused write condemned a healthy session");
    // Proved rather than asserted from the flag: something else still works on it.
    QVERIFY(session.statPath().valid || !session.hasFile());

    remoteShell(QStringLiteral("rm -f %1").arg(shellQuote(path)));
}

void TestSshLive::anExecOnlyConnectSkipsTheSftpWaitTheLogTransportPays()
{
    RemoteLocation where;
    const QString url = shapedUrl("LOFTAIL_TEST_SSH_BLACKHOLE_URL", &where);
    if (url.isEmpty()) {
        QSKIP("Set LOFTAIL_TEST_SSH_BLACKHOLE_URL=ssh://user@host/path on a server whose "
              "`Subsystem sftp` line points at something that never answers.");
    }

    // A LogTransport connect pays the whole budget. libssh2 is waiting for a version
    // packet from a channel that opened and then said nothing, and it cannot tell that
    // from a slow server — which is why the fallback is chosen by PROBING and never by
    // reading the error code (§6.3.1). A short budget, so the case costs its own timeout
    // rather than the 20 s a real gesture spends.
    constexpr int kBudgetMs = 6000;
    SshSession transport;
    QString error;
    QElapsedTimer clock;
    clock.start();
    QVERIFY2(transport.connectTo(where, nullptr, kBudgetMs, &error), qPrintable(error));
    const qint64 transportMs = clock.elapsed();
    // It got there in the end, by the probe rather than by the subsystem.
    QCOMPARE(transport.mode(), SshSession::Mode::Exec);
    QVERIFY2(transportMs > kBudgetMs / 2,
             qPrintable(QStringLiteral("this server answered SFTP in %1 ms, so it is not "
                                       "a black hole and the case proves nothing")
                            .arg(transportMs)));
    transport.close();

    // And an ExecOnly connect does not, because it never asks. This is the whole of
    // Need::ExecOnly: File ▸ Restart App wanted an exec channel, and paid a full connect
    // timeout for a subsystem it was never going to use.
    SshSession errand;
    clock.restart();
    QVERIFY2(errand.connectTo(where, nullptr, kBudgetMs, &error, nullptr,
                              SshSession::Need::ExecOnly),
             qPrintable(error));
    const qint64 errandMs = clock.elapsed();
    QVERIFY2(errandMs < transportMs / 2,
             qPrintable(QStringLiteral("ExecOnly took %1 ms against LogTransport's %2 — "
                                       "the SFTP wait is being paid after all")
                            .arg(errandMs).arg(transportMs)));

    // Still a usable session, which is what makes the saving worth anything.
    int exitCode = -1;
    QByteArray said;
    QVERIFY2(errand.runScript(QStringLiteral("printf ran"),
                              [&said](const QByteArray &bytes, bool isStdErr) {
                                  if (!isStdErr)
                                      said += bytes;
                              },
                              &exitCode, &error),
             qPrintable(error));
    QCOMPARE(exitCode, 0);
    QCOMPARE(said, QByteArray("ran"));
}

void TestSshLive::aDroppedLinkIsNoticedRatherThanPolledForEver()
{
    // isConnected() used to test a POINTER, so once a connect had succeeded it answered
    // true for the life of the object — and SshFetcher::pollOnce()'s "the link dropped,
    // let go of it and reconnect" branch could never be taken. The tab reported the log
    // as unreadable once per session timeout for ever and did not recover when the host
    // came back (bugs.md 30).
    QVERIFY(writeRemote(QByteArray("one line\n")));

    SshSession session;
    QString error;
    QVERIFY2(session.connectTo(m_location, nullptr, 20000, &error), qPrintable(error));
    QVERIFY2(session.openFile(&error), qPrintable(error));
    QVERIFY(session.isConnected());
    QVERIFY(session.statPath().valid);

    // FIRST the half that must not regress: a path that is not there is the server
    // answering about a FILE, on a link that is perfectly healthy. Condemning the session
    // for it would tear a working connection down once a second on a log that has merely
    // not been created yet — the state M13 exists to wait in.
    bool existed = true;
    QVERIFY2(session.readFileAt(m_remotePath + QStringLiteral(".no-such-file"), nullptr,
                                &existed, &error),
             qPrintable(error));
    QVERIFY(!existed);
    QVERIFY2(session.isConnected(), "a missing file was taken for a dropped link");

    // Now take the link away. abort() shuts the socket and frees nothing, which is what
    // the far end going down looks like from in here — and it is the only way to stage
    // one without a machine to unplug.
    session.abort();

    // The next operation is what notices. statPath() is the one pollOnce() runs first,
    // and it is the call whose failure the fetcher answers by asking isConnected().
    QVERIFY(!session.statPath().valid);
    QVERIFY2(!session.isConnected(),
             "the session still reports itself connected after the link went away");

    // And it stays condemned. The latch IS clearable — a `stat` that answers un-says it,
    // which is what stops a flag set by a call that did not fail (a partial read that
    // timed out) firing much later on an unrelated stat failure — but clearing it needs
    // an answer out of the far end, and after this there are none. So asking again is the
    // whole of the safety argument for that clear, in one line.
    QVERIFY(!session.statPath().valid);
    QVERIFY2(!session.isConnected(),
             "a second failed stat un-said the latch instead of leaving it set");
}

// The whole of the cache, against a real server (SshSessionCache.h, §6.3).
//
// EVERYTHING BELOW IS PINNED WITHOUT A SERVER EXCEPT THE ONE THING THAT MATTERS: that an
// SshSession which has already done an errand is still good for the next one. The
// bookkeeping — the checkout, the single ownership, the deadline, the cap, the latch — is
// tst_sshsessioncache's, driven against a fake. Whether a real libssh2 session survives a
// whole-file SFTP write, then an exec channel with the timeout suspended and the session
// flipped to non-blocking and back, and then another SFTP read, cannot be faked at all: a
// fake is good for as many errands as you like by construction.
//
// The claim is stated as POINTER IDENTITY, which is the narrowest observation available —
// the second and third errands ran on the very object the first one made, so no connect,
// no key exchange, no host-key check and no authentication happened for either.
void TestSshLive::oneConnectionServesSeveralErrandsAndTheDrainLetsItGo()
{
    const QString cfg = m_remotePath + QStringLiteral(".reuse.properties");
    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(cfg)));

    RemoteLocation configLocation = m_location;
    configLocation.path = cfg;
    const QString address = configLocation.toString();

    auto shared = std::make_shared<SshWorkerShared>();
    QCOMPARE(sshSessionCache().size(), 0);

    const QByteArray body = "log4cplus.rootLogger=INFO, STDOUT\n";

    SshSession *first = nullptr;
    QString error = withSshSession(
        address, nullptr, shared, SshSession::Need::LogTransport, SshErrandRepeat::Allowed,
        [&first, &body](SshSession &session, const QString &path) {
            first = &session;
            QString why;
            if (!session.writeFileAt(path, body, &why))
                return why;
            return QString();
        });
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(first != nullptr);
    // Handed back rather than destroyed, which is what the next errand will find.
    QCOMPARE(sshSessionCache().size(), 1);

    // THE ONE-WAY BORROW. A restart wants ExecOnly; what is sitting there is a Transport
    // session, which can open an exec channel as readily — and taking it is what makes
    // "save the config, then bounce the service" cost one connect rather than two.
    SshSession *second = nullptr;
    QByteArray  said;
    int         code = -1;
    error = withSshSession(
        address, nullptr, shared, SshSession::Need::ExecOnly, SshErrandRepeat::Never,
        [&second, &said, &code](SshSession &session, const QString &) {
            second = &session;
            QString why;
            if (!session.runScript(
                    QStringLiteral("printf bounced"),
                    [&said](const QByteArray &bytes, bool isStdErr) {
                        if (!isStdErr)
                            said.append(bytes);
                    },
                    &code, &why)) {
                return why;
            }
            return QString();
        });
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(second, first);
    QCOMPARE(code, 0);
    QCOMPARE(said, QByteArray("bounced"));

    // And back to SFTP on the same session, which is the half runScript() could have
    // broken: it suspends the session timeout and flips the session to non-blocking, so a
    // restore that did not happen would show up here and nowhere else.
    SshSession *third = nullptr;
    QByteArray  got;
    bool        existed = false;
    error = withSshSession(
        address, nullptr, shared, SshSession::Need::LogTransport, SshErrandRepeat::Allowed,
        [&third, &got, &existed](SshSession &session, const QString &path) {
            third = &session;
            QString why;
            if (!session.readFileAt(path, &got, &existed, &why))
                return why;
            return QString();
        });
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(third, first);
    QVERIFY(existed);
    QCOMPARE(got, body);
    // Filed back under what it IS, not under what the ExecOnly errand asked for — or this
    // third read would have missed and connected again.
    QCOMPARE(sshSessionCache().size(), 1);

    // The shutdown rule, which is the other half nothing without a server can execute: the
    // window's drain has to leave no live socket behind, because Qt's globals go with the
    // application object and a QTcpSocket torn down after that is the SEGV SshWorkerPool.h
    // records. This latches the cache shut for the rest of the process, which is why this
    // case is the last one declared.
    drainSshWorkers();
    QVERIFY(sshSessionCache().closed());
    QCOMPARE(sshSessionCache().size(), 0);

    QVERIFY(remoteShell(QStringLiteral("rm -f %1").arg(cfg)));
}

QTEST_GUILESS_MAIN(TestSshLive)
#include "tst_sshlive.moc"
