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

#include "SshSession.h"

#include "DiagnosticLog.h"

#include "ExecSizeProbe.h"
#include "ExecTransport.h"
#include "SshPrompter.h"
#include "SecretStore.h"
#include "SocketDetach.h"
#include "SshExecCommands.h"
#include "SshSessionHealth.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QHostInfo>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QThread>

#include <libssh2.h>
#include <libssh2_sftp.h>

#include <cstring>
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
    Q_DECLARE_TR_FUNCTIONS(loftail::SshSession)
};

// What a file operation says when it is handed a Need::ExecOnly session (SshSession.h).
// Translated like everything else that can reach a status bar, although in a tree without
// bugs nobody ever sees it: it is cheaper to phrase it for a person than to decide it can
// never escape, and every one of these failures travels the same way an ordinary
// transport error does.
QString execOnlyRefusal()
{
    return Tr::tr("This connection was opened only to run a command, so it cannot read "
                  "or write files.");
}
} // namespace

// The numbers SshSessionHealth.h mirrors are libssh2's own. This is the only translation
// unit in the tree that can see the real header, so it is the only one that can check the
// mirror — and it does, so that a drift is a compile error here rather than a
// misclassification nobody notices on a machine nobody can reproduce.
//
// A CONSTANT THE FLOOR HAS NEVER HEARD OF IS GUARDED, AND ONLY THE ASSERT IS. libssh2's
// error list is append-only — a number is assigned once and never reused — so the header
// the build happens to see decides which names exist, not which numbers are right. The
// reference toolchain (Ubuntu 24.04, libssh2 1.11.0) stops at -51 and this box's 1.11.1
// carries -52 upward, so an unguarded assert on a newer name is a compile error on the
// only platform that gates. The MIRROR keeps the value regardless, because the classifier
// must go on answering it: the soname is libssh2.so.1 for both releases, so a binary built
// against 1.11.0 can be handed 1.11.1 at run time and be told -52 by it. Dropping the
// value to match the oldest header is what must not be done — it would read a MAC failure,
// the one thing after which the packet stream provably cannot be resynchronised, as a
// request that merely failed on a healthy link.
static_assert(SshError::kNone == LIBSSH2_ERROR_NONE, "libssh2 error code mirror drifted");
static_assert(SshError::kSocketNone == LIBSSH2_ERROR_SOCKET_NONE, "mirror drifted");
static_assert(SshError::kBannerRecv == LIBSSH2_ERROR_BANNER_RECV, "mirror drifted");
static_assert(SshError::kBannerSend == LIBSSH2_ERROR_BANNER_SEND, "mirror drifted");
static_assert(SshError::kInvalidMac == LIBSSH2_ERROR_INVALID_MAC, "mirror drifted");
static_assert(SshError::kKexFailure == LIBSSH2_ERROR_KEX_FAILURE, "mirror drifted");
static_assert(SshError::kAlloc == LIBSSH2_ERROR_ALLOC, "mirror drifted");
static_assert(SshError::kSocketSend == LIBSSH2_ERROR_SOCKET_SEND, "mirror drifted");
static_assert(SshError::kKeyExchangeFailure == LIBSSH2_ERROR_KEY_EXCHANGE_FAILURE,
              "mirror drifted");
static_assert(SshError::kTimeout == LIBSSH2_ERROR_TIMEOUT, "mirror drifted");
static_assert(SshError::kDecrypt == LIBSSH2_ERROR_DECRYPT, "mirror drifted");
static_assert(SshError::kSocketDisconnect == LIBSSH2_ERROR_SOCKET_DISCONNECT,
              "mirror drifted");
static_assert(SshError::kProto == LIBSSH2_ERROR_PROTO, "mirror drifted");
static_assert(SshError::kAuthenticationFailed == LIBSSH2_ERROR_AUTHENTICATION_FAILED,
              "mirror drifted");
static_assert(SshError::kChannelFailure == LIBSSH2_ERROR_CHANNEL_FAILURE, "mirror drifted");
static_assert(SshError::kChannelRequestDenied == LIBSSH2_ERROR_CHANNEL_REQUEST_DENIED,
              "mirror drifted");
static_assert(SshError::kChannelClosed == LIBSSH2_ERROR_CHANNEL_CLOSED, "mirror drifted");
static_assert(SshError::kChannelEofSent == LIBSSH2_ERROR_CHANNEL_EOF_SENT, "mirror drifted");
static_assert(SshError::kZlib == LIBSSH2_ERROR_ZLIB, "mirror drifted");
static_assert(SshError::kSocketTimeout == LIBSSH2_ERROR_SOCKET_TIMEOUT, "mirror drifted");
static_assert(SshError::kSftpProtocol == LIBSSH2_ERROR_SFTP_PROTOCOL, "mirror drifted");
static_assert(SshError::kRequestDenied == LIBSSH2_ERROR_REQUEST_DENIED, "mirror drifted");
static_assert(SshError::kEagain == LIBSSH2_ERROR_EAGAIN, "mirror drifted");
static_assert(SshError::kBadUse == LIBSSH2_ERROR_BAD_USE, "mirror drifted");
static_assert(SshError::kCompress == LIBSSH2_ERROR_COMPRESS, "mirror drifted");
static_assert(SshError::kSocketRecv == LIBSSH2_ERROR_SOCKET_RECV, "mirror drifted");
static_assert(SshError::kEncrypt == LIBSSH2_ERROR_ENCRYPT, "mirror drifted");
static_assert(SshError::kBadSocket == LIBSSH2_ERROR_BAD_SOCKET, "mirror drifted");
#ifdef LIBSSH2_ERROR_MAC_FAILURE // 1.11.1 and up; see the note above.
static_assert(SshError::kMacFailure == LIBSSH2_ERROR_MAC_FAILURE, "mirror drifted");
#endif

namespace {

// libssh2 wants global init exactly once per process.
void ensureLibraryInit()
{
    static std::once_flag once;
    std::call_once(once, [] {
        if (libssh2_init(0) == 0)
            qAddPostRoutine([] { libssh2_exit(); });
    });
}

QString knownHostsPath()
{
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    if (home.isEmpty())
        return {};
    return home + QStringLiteral("/.ssh/known_hosts");
}

// The OpenSSH spelling of a fingerprint: "SHA256:" + unpadded base64. Shown to the
// user so it can be compared against what `ssh-keygen -lf` prints on the server.
QString sha256Fingerprint(LIBSSH2_SESSION *session)
{
    const char *hash = libssh2_hostkey_hash(session, LIBSSH2_HOSTKEY_HASH_SHA256);
    if (!hash)
        return {};
    const QByteArray raw(hash, 32);
    QByteArray b64 = raw.toBase64();
    while (b64.endsWith('='))
        b64.chop(1);
    return QStringLiteral("SHA256:") + QString::fromLatin1(b64);
}

QString keyTypeName(int type)
{
    switch (type) {
    case LIBSSH2_HOSTKEY_TYPE_RSA:     return QStringLiteral("ssh-rsa");
    case LIBSSH2_HOSTKEY_TYPE_DSS:     return QStringLiteral("ssh-dss");
#ifdef LIBSSH2_HOSTKEY_TYPE_ECDSA_256
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256: return QStringLiteral("ecdsa-sha2-nistp256");
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384: return QStringLiteral("ecdsa-sha2-nistp384");
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521: return QStringLiteral("ecdsa-sha2-nistp521");
#endif
#ifdef LIBSSH2_HOSTKEY_TYPE_ED25519
    case LIBSSH2_HOSTKEY_TYPE_ED25519: return QStringLiteral("ssh-ed25519");
#endif
    default: return QStringLiteral("unknown");
    }
}

// The known-host typemask for a raw key obtained from a plain (unhashed) host name.
int knownHostTypeMask(int keyType)
{
    int mask = LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW;
    switch (keyType) {
    case LIBSSH2_HOSTKEY_TYPE_RSA: mask |= LIBSSH2_KNOWNHOST_KEY_SSHRSA; break;
    case LIBSSH2_HOSTKEY_TYPE_DSS: mask |= LIBSSH2_KNOWNHOST_KEY_SSHDSS; break;
#ifdef LIBSSH2_KNOWNHOST_KEY_ECDSA_256
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256: mask |= LIBSSH2_KNOWNHOST_KEY_ECDSA_256; break;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384: mask |= LIBSSH2_KNOWNHOST_KEY_ECDSA_384; break;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521: mask |= LIBSSH2_KNOWNHOST_KEY_ECDSA_521; break;
#endif
#ifdef LIBSSH2_KNOWNHOST_KEY_ED25519
    case LIBSSH2_HOSTKEY_TYPE_ED25519: mask |= LIBSSH2_KNOWNHOST_KEY_ED25519; break;
#endif
    default: break;
    }
    return mask;
}

QString sessionError(LIBSSH2_SESSION *session, const QString &context)
{
    if (!session)
        return context;
    char *message = nullptr;
    int length = 0;
    libssh2_session_last_error(session, &message, &length, 0);
    if (!message || length <= 0)
        return context;
    return QStringLiteral("%1: %2").arg(context, QString::fromUtf8(message, length));
}

// Answers a keyboard-interactive challenge from the password we already hold. libssh2
// hands the callback no context but the session abstract, so the password is parked
// there for the duration of the call and cleared immediately afterwards.
void kbdIntCallback(const char *, int, const char *, int, int numPrompts,
                    const LIBSSH2_USERAUTH_KBDINT_PROMPT *,
                    LIBSSH2_USERAUTH_KBDINT_RESPONSE *responses, void **abstract)
{
    const auto *password = abstract ? static_cast<QByteArray *>(*abstract) : nullptr;
    for (int i = 0; i < numPrompts; ++i) {
        // Only the first prompt gets the password; anything further (a second factor)
        // is answered empty, which fails cleanly rather than resending the secret.
        if (i == 0 && password) {
            responses[i].text = strdup(password->constData());
            responses[i].length = static_cast<unsigned int>(password->size());
        } else {
            responses[i].text = nullptr;
            responses[i].length = 0;
        }
    }
}

} // namespace

namespace {
// How long connectTo() waits for the TCP connection before checking whether anyone
// still wants it. Short enough that closing a tab on a host that is down feels
// instant; long enough that a healthy connect never sees more than one iteration.
constexpr int kConnectSliceMs = 250;
} // namespace

struct SshSession::Impl
{
    QTcpSocket        socket;   // resolves, connects, times out — then hands the fd over

    // OURS, not Qt's (SocketDetach.h). GUARDED, alone among these members, because
    // abort() reaches it from another thread while this one is inside libssh2 — and the
    // race that guard prevents is not a crash but something worse: teardown() closing
    // the descriptor between abort() reading it and shutting it down would aim a
    // shutdown at whatever the operating system had since handed that number to.
    std::mutex        fdMutex;
    qintptr           fd = -1;

    // Consulted while connecting so that a long connect can be given up on. Set before
    // connectTo() and read only by the connecting thread.
    std::function<bool()> abandonCheck;

    LIBSSH2_SESSION  *session = nullptr;
    LIBSSH2_SFTP     *sftp = nullptr;
    LIBSSH2_SFTP_HANDLE *file = nullptr;

    // Where libssh2's own read cursor on `file` stands, or kFilePosUnknown for "no idea,
    // so seek first". SshFetcher::fetchForward() reads STRICTLY FORWARD — every offset is
    // the previous one plus what the previous call returned — so the seek readAt() used to
    // issue before every read was not merely redundant: libssh2_sftp_seek64() FLUSHES the
    // handle's read-ahead buffer and throws away the outstanding read requests with it, so
    // a seek per chunk restarted the request pipeline cold and paid a round trip that the
    // read-ahead exists to hide. Skipping it when the cursor is already there is the whole
    // of the saving; nothing else about the read path moves — and it is what lets the chunk
    // itself be large, libssh2's read-ahead being a multiple of the length asked for and a
    // seek being exactly what threw that read-ahead away (SshFetcher.h, kSshFetchChunkBytes).
    //
    // THE DANGEROUS DIRECTION IS THE OTHER ONE, and it is why this is not a plain member
    // assigned wherever `file` is. A position that outlives the handle it described makes
    // readAt() skip a seek it needed, and the bytes then land in the spool at an offset
    // naming different bytes — silent corruption of a file the indexer is walking by
    // offset, which is far worse than the round trip being saved and which nothing
    // downstream could notice. So the position is invalidated WITH the handle, by the one
    // function that assigns it (adoptFile below), and every open, close, teardown and
    // rotation goes through that function rather than touching `file` directly.
    static constexpr qint64 kFilePosUnknown = -1;
    qint64 filePos = kFilePosUnknown;
    RemoteLocation    location;

    // What the key exchange settled on for compression, latched at the handshake rather
    // than asked of libssh2 on demand: the strings belong to the session, so reading them
    // after teardown() would be a use-after-free, and the answer cannot change for the
    // life of a connection anyway (§6.3).
    QString           compressIn;
    QString           compressOut;

    // Set by connectTo() once the transport is up and the host key is about to be judged —
    // the first point a prompter can be asked anything. Deliberately NOT cleared by
    // teardown(), which every failure path calls: the answer is about the attempt that just
    // failed and is read after it (reachedServer()).
    bool              reachedServer = false;

    bool              fstatTracks = false;
    SshSession::Mode  mode = SshSession::Mode::Sftp;
    // The shell-command transport: the size ladder, the three-way "no rung answered"
    // discrimination, the `test` classification and every sentence those produce
    // (ExecTransport.h). EXTRACTED RATHER THAN COPIED, because M27's serial transport reads
    // a log the same way and a second hand-written copy of that ladder is a second chance
    // to get its three-way answer wrong.
    //
    // A std::optional because it is constructed from `location`, which connectTo() sets —
    // and reset() on every connect, so a reconnect to a rotated-away file settles its
    // rungs afresh rather than inheriting the previous generation's.
    std::optional<ExecTransport> exec;

    // Mode::Exec's answer to `file`/`filePos` above: the channel a `tail -c +N` is
    // currently streaming out of, and the byte offset it stands at.
    //
    // WHY THERE IS A STREAM AT ALL. Every exec-mode read used to be a whole command —
    // channel open, `tail -c +N | head -c L`, drain, close, free — and SshFetcher walks a
    // log a chunk at a time, so catching up on a 100 MB log was hundreds of remote process
    // spawns and hundreds of round-trip sequences to read a file one `cat` would hand
    // over in a single pass. Those reads are STRICTLY FORWARD (fetchForward(): each offset
    // is the previous one plus exactly what the previous call returned), so one `tail`
    // started at the first offset already holds every byte the pass will ask for, in the
    // order it will ask for them. execRead() serves out of it while the offsets line up.
    //
    // THE DANGEROUS DIRECTION IS THE SAME ONE `filePos` RECORDS, and worse here, because
    // what survives is not a number but a file. A stream is `tail` on a path the server
    // resolved ONCE, at spawn; a rotation gives that path to a different inode while the
    // stream goes on delivering the old one's bytes. Serving those to a caller that thinks
    // it is reading the new generation splices one file's bytes onto another's spool, at
    // offsets an indexer is walking, with nothing downstream able to notice. So the stream
    // is invalidated WITH the state it describes: it is written only by adoptReadStream()
    // below, and closeFile() and teardown() go through it — which covers every open, every
    // rotation reopen, every close and every reconnect, since SshFetcher answers a rotation
    // with closeFile() + openFile() and openFile()'s exec branch opens with closeFile().
    // The sentinel is "no stream, so start one", which is what a forgotten drop would have
    // to produce to be safe, and is what it does produce.
    //
    // A STREAM MEANS TWO CHANNELS OPEN AT ONCE, which this transport never had before:
    // the poll's `stat` runs on its own channel while the stream sits idle. That is what
    // SSH multiplexing is for and needs nothing said to libssh2 — packets for the stream
    // arrive while runCommand() drains the stat's channel and are QUEUED against the
    // stream rather than lost, which is precisely what makes the next execRead() correct.
    // What bounds the queue is the channel's receive window, which is adjusted only as
    // this side reads, so an idle stream costs a window of memory here and a `tail`
    // blocked in write() over there — and nothing more, because the far end stops when
    // the window is full.
    //
    // THAT BLOCKED `tail` IS WHY THE STREAM CARRIES ITS PROCESS ID (bugs.md 61). Closing a
    // channel does not end the process behind it on every server: OpenSSH closes the pipe
    // and the `tail` dies of SIGPIPE, but Dropbear — the sshd of most embedded images, and
    // so of most of the servers this transport exists for — will not close a session
    // channel until its process has exited, and a `tail` blocked writing into a window
    // nobody will read again never exits. A stream given up on mid-file was therefore a
    // remote process sleeping for the life of the connection, one per stall probe. The
    // command prints its shell's PID first and `exec`s the `tail` into that same process
    // (streamReadCommand()), so adoptReadStream() can end it by name.
    //
    // `readStreamPos` and `readStreamPid` are meaningless while `readStream` is null and
    // are never read then.
    LIBSSH2_CHANNEL  *readStream = nullptr;
    qint64            readStreamPos = 0;
    qint64            readStreamPid = 0;

    // Connected with Need::ExecOnly: signed in, and then STOPPED — no SFTP init, no shell
    // probe, no size ladder (SshSession.h). Such a session can run a command and nothing
    // else, and this flag is what says so out loud.
    //
    // IT IS NOT AN OPTIMISATION FLAG, IT IS A REFUSAL FLAG. `mode` is set to Exec for such
    // a session, which keeps every branch in this file away from the null `d->sftp` — but
    // it also lands the file operations on the *shell* path, where no ExecTransport was
    // ever built and no rung was ever settled. Every one of them would then fail in a way the
    // caller cannot tell from an ordinary answer: readAt() returns 0, which is end of
    // file; openFile() runs a ladder over tools nobody probed for and reports the log as
    // missing; readFileAt()/writeFileAt() would actually SUCCEED, over `cat`, on a server
    // whose SFTP is perfectly good — which is the worst of the four, being a silent change
    // of transport rather than a failure. So they ask notForExecOnly() first.
    bool              execOnly = false;

    // Whether the transport underneath is still usable (SshSessionHealth.h, bugs.md 30).
    // MUTABLE because every operation on this class is entitled to record what libssh2
    // just told it, including the const ones — a `stat` that failed because the link died
    // is exactly the observation isConnected() has to be able to make.
    mutable SessionHealth health;

    ~Impl() { teardown(); }

    // Wire the shell transport to this session. Its two seams are the only things it needs
    // from libssh2, and both stay HERE because they are channel mechanics rather than
    // decisions: how a command is run, and how a long read is kept open across calls.
    //
    // THE READ SEAM IS execRead() AND NEVER SshSession::readAt(), which gates on the
    // transport's own file flag — false while the ladder is still settling, so a seam
    // routed through the public method would read zero bytes, reject every rung and
    // disable the fallback entirely, silently and only on the servers it exists for.
    // ExecTransport keeps that callable private, which is what turns this comment into a
    // fact about scope.
    void buildExecTransport()
    {
        exec.emplace(
            location.path, location.host,
            [this](const QString &command, QByteArray *out) {
                int exitCode = 0;
                return runCommand(command, out, &exitCode);
            },
            // ONE-SHOT AND NEVER THE STREAM: the ladder's proof read is a single byte at the
            // end of the file, which no sequential pass follows, so a stream started for it
            // would only be given up on again — and giving a stream up is the expensive,
            // server-dependent thing (bugs.md 61). A bounded command ends on its own.
            [this](qint64 offset, qint64 length) {
                QByteArray buffer;
                buffer.resize(int(length));
                return execReadOnce(offset, buffer.data(), length, nullptr);
            });
    }

    // Record what a libssh2 call just answered, so that isConnected() can stop testing a
    // pointer and start testing the link (bugs.md 30). LATCHES ONLY — nothing here frees,
    // closes or tears anything down, because the thread inside libssh2 owns the session
    // and every one of these may be reached from it (see SshSessionHealth.h).
    //
    // Two spellings because libssh2 reports in two ways: the channel and SFTP read/write
    // calls RETURN the negative error code, while everything that answers with a null
    // pointer or a plain non-zero leaves it in the session for last_errno() to fetch.
    //
    // Prefer the RETURNED code wherever there is one. libssh2 does not clear last_errno
    // on success, so the session's copy is only trustworthy immediately after a call that
    // actually failed — which is every noteSessionError() site here, each of them inside
    // the failure branch of the call that set it. Calling it anywhere else reads whatever
    // went wrong last, possibly minutes ago, and condemns a live session for it.
    void noteError(int code) const { health.noteError(code); }
    void noteSessionError() const
    {
        if (session)
            health.noteError(libssh2_session_last_errno(session));
    }

    // The other direction: this call got a whole answer back, so the link is there. Said
    // only where a round trip COMPLETED — not merely where a call did not report a
    // transport code, which a dead link produces all day. See SshSessionHealth.h for why
    // the latch has to be clearable at all: it is set from calls that can latch without
    // failing, and an unclearable flag then fires arbitrarily later on an unrelated and
    // perfectly benign failure.
    void noteAlive() const { health.markAlive(); }

    // The guard every file operation owes an ExecOnly session, written once so that the
    // six of them cannot come to disagree about what such a session is allowed to do.
    // `what` is the operation's own name for the diagnostic log — untranslated, like
    // every other name in there (DiagnosticLog.h).
    //
    // It is LOUD on purpose. Reaching one of those operations on an ExecOnly session is a
    // programming error and not a state a user can produce, so the point of the log line
    // is that the next person to add a caller to withSshSession() and give it the wrong
    // Need sees the reason rather than an empty file or a phantom end of file.
    bool notForExecOnly(const char *what) const
    {
        if (!execOnly)
            return false;
        diagLog("ssh", QStringLiteral("%1: %2 asked of a session connected to run a "
                                      "command only — refused")
                           .arg(location.target(), QString::fromLatin1(what)));
        return true;
    }

    // Run `command` on the server and collect its stdout. Blocking, bounded by the
    // session timeout like everything else here. Returns false when the channel could
    // not be opened or the command could not be started; a command that RAN and failed
    // returns true with whatever it printed, because "stat said nothing" and "stat
    // could not be launched" want different handling upstream.
    bool runCommand(const QString &command, QByteArray *stdOut, int *exitCode) const;

    // The same, with BYTES ON STDIN — which is the whole of the exec transport's write
    // path: `cat > 'path'` takes what it is given and puts it in the file. Separate
    // from runCommand() rather than an optional argument, because the write half has to
    // handle short writes and send EOF, and mixing that into the read path would put
    // channel-write bookkeeping on every `stat`.
    bool runCommandWithInput(const QString &command, const QByteArray &stdIn, int *exitCode,
                             QString *error) const;

    // Run `command` and stream BOTH streams back as they arrive, keeping them apart.
    //
    // Its own function rather than a flag on runCommand(), because it differs from that
    // one in three ways at once and each of them would be wrong there: stderr is KEPT
    // (there it is noise; here it is half the answer), the session runs NON-BLOCKING for
    // the duration (so that a script writing only to stderr is neither invisible nor able
    // to wedge the channel by filling its window), and the session timeout is SUSPENDED
    // (a restart that takes a minute is not a dropped link).
    bool runScriptStreaming(const QString &command,
                            const std::function<void(const QByteArray &, bool)> &onChunk,
                            int *exitCode, QString *error) const;

    // The ONE place `file` is written, closing whatever was there. A handle and the
    // position libssh2 holds on it are a single fact; splitting them across two statements
    // is exactly how a stale position survives a reopen (see filePos above), so a new
    // handle cannot be adopted without its position going back to "unknown" in the same
    // breath. Passing nullptr is how the handle is dropped.
    void adoptFile(LIBSSH2_SFTP_HANDLE *handle)
    {
        if (file && file != handle)
            libssh2_sftp_close(file);
        file = handle;
        filePos = kFilePosUnknown;
    }

    // The ONE place `readStream` is written, closing whatever was there. adoptFile()'s
    // twin, and for the identical reason: the channel and the offset it stands at are a
    // single fact, so a new stream cannot be adopted without its offset going with it and
    // an old one cannot be dropped without its offset being forgotten. Passing nullptr is
    // how the stream is dropped.
    //
    // CLOSING THE CHANNEL DOES NOT END THE REMOTE `tail`, and this function used to say it
    // did (bugs.md 61). The streaming command carries no `head -c`, so a stream given up
    // on mid-file has a `tail` on the far end blocked writing into a channel window nobody
    // will read again. OpenSSH answers our CHANNEL_CLOSE by closing the process's pipe,
    // and the `tail` dies of SIGPIPE. DROPBEAR DOES NOT: it keeps a session channel open
    // until the process behind it has exited, so the `tail` slept for the life of the
    // connection — and Dropbear with no sftp-server is the commonest shape of the very
    // server this transport exists for. So the process is ENDED BY NAME first, with a
    // `kill` of the PID the stream announced (streamReadCommand()), and only then is the
    // channel closed, waited for and freed — all three, in that order, exactly as
    // runCommand() ends, a bare free() leaving the ordering to whichever libssh2 is
    // installed.
    //
    // The kill is skipped where it can say nothing, which is three cases:
    //   * the stream reached EOF — `tail` has exited, so its PID may already be somebody
    //     else's. (The one remaining window is a `tail` finishing its last write into the
    //     window between this check and the kill, with the PID reused in those
    //     milliseconds; it cannot finish otherwise, since nothing here is reading.)
    //   * the session's health latch says the link is gone — a command cannot run, and
    //     the daemon that held the process went with the connection anyway;
    //   * `StreamEnd::LetGo`, which teardown() passes: the connection is about to end,
    //     which ends every process under it, and teardown runs on threads somebody is
    //     waiting on (cutLoose(), the shutdown drain), where a round trip is pure cost.
    //
    // Passing nullptr is how the stream is dropped.
    enum class StreamEnd { Kill, LetGo };
    void adoptReadStream(LIBSSH2_CHANNEL *channel, qint64 startOffset, qint64 pid = 0,
                         StreamEnd end = StreamEnd::Kill)
    {
        if (readStream && readStream != channel) {
            if (end == StreamEnd::Kill && readStreamPid > 0 && !health.dead()
                && !libssh2_channel_eof(readStream)) {
                int exitCode = 0;
                runCommand(killCommand(readStreamPid), nullptr, &exitCode);
            }
            libssh2_channel_close(readStream);
            libssh2_channel_wait_closed(readStream);
            libssh2_channel_free(readStream);
        }
        readStream = channel;
        readStreamPos = startOffset;
        readStreamPid = pid;
    }

    void teardown()
    {
        // FIRST, and before the session is freed: a channel belongs to a session, and
        // freeing the session out from under one is a use-after-free in libssh2 rather
        // than a leak. Same argument as the descriptor going last, from the other end.
        adoptReadStream(nullptr, 0, 0, StreamEnd::LetGo);
        adoptFile(nullptr);
        if (sftp) {
            libssh2_sftp_shutdown(sftp);
            sftp = nullptr;
        }
        if (session) {
            libssh2_session_disconnect(session, "loftail closing");
            libssh2_session_free(session);
            session = nullptr;
        }
        // The descriptor goes LAST: libssh2_session_disconnect above writes a farewell
        // packet, and it needs a socket to write it to.
        {
            std::scoped_lock lock(fdMutex);
            closeDetachedSocket(fd);
            fd = -1;
        }
        if (socket.state() != QAbstractSocket::UnconnectedState)
            socket.disconnectFromHost();
    }

    // Host-key verification, before a single credential is sent.
    bool verifyHostKey(SshPrompter *prompter, QString *error, SshSession::Failure *failure);
    // Read `length` bytes at `offset` by running a command. Mode::Exec's readAt() for a
    // read that is part of a forward pass: served out of a stream that outlives the call.
    qint64 execRead(qint64 offset, char *buffer, qint64 length, QString *error);
    // The same for a read NOTHING FOLLOWS — a head probe, a proof read. One bounded
    // command that ends on its own, leaving the stream exactly where it stood.
    qint64 execReadOnce(qint64 offset, char *buffer, qint64 length, QString *error);
    bool authenticate(SshPrompter *prompter, QString *error, SshSession::Failure *failure);
    bool tryAgent() const;
    bool tryDefaultKeys() const;
    bool tryPassword(const QByteArray &password) const;
};

bool SshSession::Impl::runCommand(const QString &command, QByteArray *stdOut, int *exitCode) const
{
    if (!session)
        return false;

    LIBSSH2_CHANNEL *channel = libssh2_channel_open_session(session);
    if (!channel) {
        // A channel that will not open is usually the LINK being gone rather than the
        // server saying no, and this is the call the whole exec transport goes through —
        // every stat, every read, every size probe — so it is where a dropped connection
        // is first noticed on that side.
        noteSessionError();
        return false;
    }

    const QByteArray line = command.toUtf8();
    if (libssh2_channel_exec(channel, line.constData()) != 0) {
        noteSessionError();
        libssh2_channel_free(channel);
        return false;
    }

    // Drain stdout to EOF. stderr is drained too and DISCARDED: a server that prints a
    // warning there must not wedge the channel by filling its window, but its complaint
    // is not the answer we asked for — a command that failed is recognised by what it
    // did not print on stdout, and by its exit status.
    QByteArray out;
    char buffer[8192];
    forever {
        const ssize_t n = libssh2_channel_read(channel, buffer, sizeof(buffer));
        if (n > 0) {
            out.append(buffer, int(n));
            continue;
        }
        ssize_t err = 0;
        do {
            err = libssh2_channel_read_stderr(channel, buffer, sizeof(buffer));
        } while (err > 0);
        if (n == 0 && libssh2_channel_eof(channel))
            break;
        if (n < 0) {
            // Timeout or transport error; whatever arrived is what we have. WHICH of the
            // two it was decides whether this session has a future, so the code is
            // recorded before it is thrown away — libssh2 returns it here rather than
            // leaving it in the session.
            //
            // This one latches even though the caller is about to be told `true`, unlike
            // readAt()'s partial read, and the difference is that whether the partial
            // output is an ANSWER is not knowable here — it is knowable one level up,
            // where statPath() clears the latch the moment a rung parses (noteAlive()).
            // So a drain cut short by a blip costs at most the rest of this poll, and only
            // matters if the next poll's stat fails too, by which time the session
            // probably has died.
            noteError(int(n));
            break;
        }
    }

    libssh2_channel_close(channel);
    libssh2_channel_wait_closed(channel);
    if (exitCode)
        *exitCode = libssh2_channel_get_exit_status(channel);
    libssh2_channel_free(channel);

    if (stdOut)
        *stdOut = out;
    return true;
}

namespace {
// How long the script loop sleeps when neither stream has anything yet.
//
// This is a POLL, which the rest of this file deliberately is not — the price of running
// non-blocking so that stdout and stderr can be watched at once. 50 ms is imperceptible
// beside a service restart and costs nothing next to the process being started on the
// far end.
constexpr int kScriptPollMs = 50;
} // namespace

bool SshSession::Impl::runScriptStreaming(
    const QString &command, const std::function<void(const QByteArray &, bool)> &onChunk,
    int *exitCode, QString *error) const
{
    const auto fail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };

    if (!session)
        return fail(Tr::tr("Not connected."));

    LIBSSH2_CHANNEL *channel = libssh2_channel_open_session(session);
    if (!channel) {
        noteSessionError();
        return fail(sessionError(session, Tr::tr("Opening a command channel failed")));
    }

    const QByteArray line = command.toUtf8();
    if (libssh2_channel_exec(channel, line.constData()) != 0) {
        noteSessionError();
        const QString why = sessionError(session, Tr::tr("Starting the command failed"));
        libssh2_channel_free(channel);
        return fail(why);
    }

    // SUSPEND THE TIMEOUT, and remember what it was. connectTo() leaves it at the connect
    // budget, so without this every restart script that outlives twenty seconds — which
    // is most of the interesting ones — would be reported as a dropped link rather than
    // as a script still running. Restored before the close below, which DOES want a bound.
    const long savedTimeout = libssh2_session_get_timeout(session);
    libssh2_session_set_timeout(session, 0);
    libssh2_session_set_blocking(session, 0);

    char buffer[8192];
    QString transportError;
    forever {
        bool moved = false;
        bool wouldBlock = false;
        bool broken = false;

        const ssize_t out = libssh2_channel_read(channel, buffer, sizeof(buffer));
        if (out > 0) {
            if (onChunk)
                onChunk(QByteArray(buffer, int(out)), false);
            moved = true;
        } else if (out == LIBSSH2_ERROR_EAGAIN) {
            wouldBlock = true;
        } else if (out < 0) {
            broken = true;
        }

        // BOTH STREAMS EVERY PASS, never stderr-only-when-stdout-is-quiet. A restart
        // script that says nothing on stdout and complains on stderr is the ordinary
        // failure, and reading stderr only after stdout has ended would hold every byte
        // of it back until the script finished — and, once its window filled, would stop
        // the far end writing at all.
        const ssize_t err = libssh2_channel_read_stderr(channel, buffer, sizeof(buffer));
        if (err > 0) {
            if (onChunk)
                onChunk(QByteArray(buffer, int(err)), true);
            moved = true;
        } else if (err == LIBSSH2_ERROR_EAGAIN) {
            wouldBlock = true;
        } else if (err < 0) {
            broken = true;
        }

        if (broken) {
            // The ordinary way out of an ABORTED run: abort() shuts the descriptor, so
            // the next read fails. Whatever arrived before that is what the reader keeps.
            // Either way the session is finished — an abort shuts the socket for good —
            // so the code is recorded rather than only rendered into a sentence.
            if (out < 0 && out != LIBSSH2_ERROR_EAGAIN)
                noteError(int(out));
            if (err < 0 && err != LIBSSH2_ERROR_EAGAIN)
                noteError(int(err));
            transportError = sessionError(session, Tr::tr("The command was interrupted"));
            break;
        }
        if (moved)
            continue;
        if (!wouldBlock)
            break; // both streams at EOF: the command has finished writing
        QThread::msleep(kScriptPollMs);
    }

    // Back to blocking, and BOUNDED again, for the orderly close. The exit status is only
    // published once the channel is closed, and a close with no timeout on a socket that
    // abort() has just shut down is exactly the hang this whole layer exists to avoid.
    libssh2_session_set_timeout(session, savedTimeout > 0 ? savedTimeout : 20000);
    libssh2_session_set_blocking(session, 1);
    libssh2_channel_close(channel);
    libssh2_channel_wait_closed(channel);
    if (exitCode)
        *exitCode = libssh2_channel_get_exit_status(channel);
    libssh2_channel_free(channel);

    if (!transportError.isEmpty())
        return fail(transportError);
    return true;
}

bool SshSession::Impl::runCommandWithInput(const QString &command, const QByteArray &stdIn,
                                           int *exitCode, QString *error) const
{
    const auto fail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };
    if (!session)
        return fail(Tr::tr("Not connected."));

    LIBSSH2_CHANNEL *channel = libssh2_channel_open_session(session);
    if (!channel) {
        noteSessionError();
        return fail(Tr::tr("The server would not open a channel to write with."));
    }

    const QByteArray line = command.toUtf8();
    if (libssh2_channel_exec(channel, line.constData()) != 0) {
        noteSessionError();
        libssh2_channel_free(channel);
        return fail(Tr::tr("The server would not run the command to write the file."));
    }

    // SHORT WRITES ARE THE NORMAL CASE, not an error: libssh2 writes as much as the
    // channel's window allows and returns how much that was. Treating the first return
    // as the whole thing silently truncates every file bigger than one window.
    qint64 written = 0;
    bool ok = true;
    while (written < stdIn.size()) {
        const ssize_t n = libssh2_channel_write(channel, stdIn.constData() + written,
                                                size_t(stdIn.size() - written));
        if (n < 0) {
            noteError(int(n));
            ok = false;
            break;
        }
        if (n == 0) {
            // No progress and no error: the peer is gone or the session has timed out.
            // Spinning here would hang the worker for ever.
            //
            // Deliberately NOT noted as a transport failure: libssh2 set no code for
            // this, so last_errno() here would answer with whatever failed last — see
            // noteSessionError(). The write is reported as failed on its own, which is
            // what this path is for.
            ok = false;
            break;
        }
        written += qint64(n);
    }

    // EOF FIRST, then close. `cat` only finishes when its stdin ends, so a channel
    // closed without an EOF leaves the far end waiting and the exit status meaningless.
    libssh2_channel_send_eof(channel);
    libssh2_channel_wait_eof(channel);

    // Drain whatever it said so the window cannot fill and wedge the close.
    char sink[1024];
    while (libssh2_channel_read(channel, sink, sizeof(sink)) > 0) { }
    while (libssh2_channel_read_stderr(channel, sink, sizeof(sink)) > 0) { }

    libssh2_channel_close(channel);
    libssh2_channel_wait_closed(channel);
    const int code = libssh2_channel_get_exit_status(channel);
    libssh2_channel_free(channel);

    if (exitCode)
        *exitCode = code;
    if (!ok)
        return fail(Tr::tr("The connection dropped while writing the file."));
    return true;
}

qint64 SshSession::Impl::execRead(qint64 offset, char *buffer, qint64 length, QString *error)
{
    if (length <= 0)
        return 0;

    const auto refuse = [&]() -> qint64 {
        if (error) {
            *error = Tr::tr("Reading %1 from %2 failed: the server would not run a "
                            "command.")
                         .arg(location.path, location.host);
        }
        return -1;
    };

    if (!session)
        return refuse();

    // Serve from the stream when it stands exactly where the caller is asking, and start
    // a new one otherwise. THE COMPARISON IS EQUALITY AND NOT `>=`: a stream can only hand
    // back the next byte it has, so there is no forward skipping to be had, and a caller
    // that jumped forward would be given the bytes at the stream's position while
    // believing they came from the offset it named — the same splice a stale position
    // makes, from the other direction. Every mismatch — a rotation, a reopen, the paced
    // 4 KB head probe at the base offset, the size ladder's proof read at the last byte —
    // costs one command, which is what every read used to cost.
    if (!readStream || offset != readStreamPos) {
        adoptReadStream(nullptr, 0);

        LIBSSH2_CHANNEL *channel = libssh2_channel_open_session(session);
        if (!channel) {
            // Same reading as runCommand()'s: a channel that will not open is usually the
            // link being gone rather than the server saying no.
            noteSessionError();
            return refuse();
        }
        const QByteArray line = streamReadCommand(location.path, offset).toUtf8();
        if (libssh2_channel_exec(channel, line.constData()) != 0) {
            noteSessionError();
            libssh2_channel_free(channel);
            return refuse();
        }
        // THE FIRST LINE IS THE PROCESS ID, and it is taken off before a single byte is
        // served: everything after it is the file. Read a byte at a time, because a larger
        // read would take file bytes with it, and bounded, because a far end that prints
        // something else first is not running the command this was built to understand.
        // Such a stream is REFUSED rather than read anyway — its bytes would land in the
        // spool shifted by whatever it printed, and a stream that cannot be ended by name
        // is the leak this exists to prevent (bugs.md 61).
        QByteArray pidText;
        bool sawNewline = false;
        while (pidText.size() <= 20) {
            char c = 0;
            const ssize_t n = libssh2_channel_read(channel, &c, 1);
            if (n == 1) {
                if (c == '\n') {
                    sawNewline = true;
                    break;
                }
                pidText.append(c);
                continue;
            }
            if (n == 0 && !libssh2_channel_eof(channel))
                continue;
            if (n < 0)
                noteError(int(n));
            break;
        }
        bool pidOk = false;
        const qint64 pid = pidText.toLongLong(&pidOk);
        if (!sawNewline || !pidOk || pid <= 0) {
            libssh2_channel_close(channel);
            libssh2_channel_wait_closed(channel);
            libssh2_channel_free(channel);
            if (error) {
                *error = Tr::tr("Reading %1 from %2 failed: the server's shell did not run "
                                "the read command as expected.")
                             .arg(location.path, location.host);
            }
            return -1;
        }
        adoptReadStream(channel, offset, pid);
    }

    qint64 total = 0;
    char sink[4096];
    while (total < length) {
        const ssize_t n =
            libssh2_channel_read(readStream, buffer + total, size_t(length - total));
        if (n > 0) {
            total += n;
            readStreamPos += n;
            continue;
        }

        // stderr is drained and DISCARDED, runCommand()'s rule and for its reason: a
        // server that prints a warning there must not be able to wedge the channel by
        // filling its window, and its complaint is not the answer we asked for. It matters
        // more on a stream than on a one-shot command, because a wedged channel here stops
        // a whole catch-up pass rather than one fetch window.
        ssize_t err = 0;
        do {
            err = libssh2_channel_read_stderr(readStream, sink, sizeof(sink));
        } while (err > 0);

        if (n == 0) {
            if (!libssh2_channel_eof(readStream))
                continue; // nothing yet, and the far end has not finished
            // END OF THE STREAM, WHICH IS NOT THE END OF THE LOG. `tail` without `-f`
            // stops at the file's EOF as it stood when it got there, so this is the
            // ordinary answer at the end of a catch-up pass and again on every poll of a
            // log that is not growing. The stream is DROPPED rather than remembered as
            // exhausted: a log that stops growing and then grows again must resume, and a
            // stream kept at its own end would answer 0 for ever — the tab would go quiet
            // with the link perfectly healthy and nothing anywhere to say why. Dropping it
            // means the next read, at this offset or any other, runs a fresh `tail`.
            adoptReadStream(nullptr, 0);
            break;
        }

        // n < 0. LATCH ONLY WHERE NOTHING ARRIVED, which is readAt()'s rule rather than
        // runCommand()'s, and the difference is that here it is knowable: a partial read
        // is handed back as a positive count and SshFetcher::fetchForward() treats it as an
        // ordinary short read — it writes the bytes, advances and asks again — so
        // condemning the session on a call its caller counted as a success would surface
        // arbitrarily later, on some unrelated stat failure. If the link really has gone,
        // the next call gets the same code with nothing read and latches then.
        if (total == 0)
            noteError(int(n));
        // And the stream goes, whatever came back. A failed read is the one moment the
        // channel's position stops being something that can be reasoned about from here —
        // an error inside the transport need not have advanced it by what was handed back
        // — so the next call starts a `tail` at an offset the caller names rather than
        // trusting a number this one cannot vouch for.
        adoptReadStream(nullptr, 0);
        if (total > 0)
            break;
        if (error) {
            *error = sessionError(session, Tr::tr("Reading %1 from %2 failed")
                                               .arg(location.path, location.host));
        }
        return -1;
    }

    // A short read is not an error: it is EOF, which is the ordinary answer while
    // tailing a log that has not grown since the size was taken.
    return total;
}

qint64 SshSession::Impl::execReadOnce(qint64 offset, char *buffer, qint64 length,
                                     QString *error)
{
    if (length <= 0)
        return 0;
    // readCommand(), the bounded pipeline the stream replaced for forward passes: `head`
    // stops after `length` bytes and the `tail` behind it dies of SIGPIPE INSIDE THE
    // REMOTE PIPELINE — which needs nothing from the daemon, and that is the point.
    // runCommand() then drains the channel to its EOF and closes it, so nothing outlives
    // the call on any server. The stream, if there is one, is not touched: a head probe
    // between two polls of a growing log leaves the next forward read served out of it.
    QByteArray out;
    int exitCode = 0;
    if (!session || !runCommand(readCommand(location.path, offset, length), &out, &exitCode)) {
        if (error) {
            *error = Tr::tr("Reading %1 from %2 failed: the server would not run a "
                            "command.")
                         .arg(location.path, location.host);
        }
        return -1;
    }
    const qint64 got = qMin<qint64>(out.size(), length);
    memcpy(buffer, out.constData(), size_t(got));
    return got;
}

bool SshSession::Impl::verifyHostKey(SshPrompter *prompter, QString *error,
                                    SshSession::Failure *failure)
{
    // Default for every exit below that does not say otherwise: a host-key problem is
    // a refusal, and refusals are not retried.
    *failure = SshSession::Failure::Refused;
    size_t keyLength = 0;
    int keyType = 0;
    const char *key = libssh2_session_hostkey(session, &keyLength, &keyType);
    if (!key) {
        *error = Tr::tr("%1 offered no host key.").arg(location.host);
        return false;
    }

    LIBSSH2_KNOWNHOSTS *hosts = libssh2_knownhost_init(session);
    if (!hosts) {
        *error = Tr::tr("Cannot read known hosts.");
        return false;
    }
    const QString knownHosts = knownHostsPath();
    if (!knownHosts.isEmpty()) {
        libssh2_knownhost_readfile(hosts, QFile::encodeName(knownHosts).constData(),
                                   LIBSSH2_KNOWNHOST_FILE_OPENSSH);
    }

    const QByteArray host = location.host.toUtf8();
    struct libssh2_knownhost *known = nullptr;
    const int check = libssh2_knownhost_checkp(hosts, host.constData(), location.port,
                                               key, keyLength,
                                               knownHostTypeMask(keyType), &known);

    if (check == LIBSSH2_KNOWNHOST_CHECK_MATCH) {
        libssh2_knownhost_free(hosts);
        diagLog("ssh", QStringLiteral("host key %1: matches known_hosts (%2)")
                           .arg(location.target(), keyTypeName(keyType)));
        return true;
    }

    SshPrompter::HostKeyInfo info;
    info.host = location.host;
    info.port = location.port;
    info.keyType = keyTypeName(keyType);
    info.fingerprintSha256 = sha256Fingerprint(session);
    info.mismatch = (check == LIBSSH2_KNOWNHOST_CHECK_MISMATCH);

    // The fingerprint is public by definition — it is what a user is asked to compare
    // against the server's own — so recording it is safe, and it is exactly what somebody
    // reading this file after a refusal needs in order to check it by hand.
    diagLog("ssh", QStringLiteral("host key %1: %2 (%3 %4)")
                       .arg(location.target(),
                            QString::fromLatin1(info.mismatch ? "MISMATCH against known_hosts"
                                                              : "not in known_hosts"),
                            keyTypeName(keyType),
                            info.fingerprintSha256));

    if (info.mismatch) {
        // A DIFFERENT key is on record for this host. That is the man-in-the-middle
        // signature, and there is no "accept anyway" here — offering one would be the
        // single most dangerous convenience in the application. Tell the prompter so
        // it can explain, but refuse regardless of what it answers.
        if (prompter)
            prompter->confirmHostKey(info);
        libssh2_knownhost_free(hosts);
        *error = Tr::tr(
            "The host key for %1 has CHANGED since it was recorded (%2). This may be a "
            "server rebuild, or it may be an interception. loftail will not connect. "
            "Verify the key, then remove the stale entry from ~/.ssh/known_hosts.")
                     .arg(location.host, info.fingerprintSha256);
        return false;
    }

    if (!prompter) {
        // An unattended retry cannot accept a key on the user's behalf, and must never
        // be made to — this is the one decision that has to be a person's (§6.5).
        *failure = SshSession::Failure::NeedsPerson;
        libssh2_knownhost_free(hosts);
        *error = Tr::tr(
            "%1 is not in ~/.ssh/known_hosts and there is no way to ask about it here. "
            "Connect once with ssh to record its key, then reopen.")
                     .arg(location.host);
        return false;
    }

    const SshPrompter::HostKeyChoice choice = prompter->confirmHostKey(info);
    if (choice == SshPrompter::HostKeyChoice::Reject) {
        libssh2_knownhost_free(hosts);
        *error = Tr::tr("Host key for %1 was not accepted.").arg(location.host);
        return false;
    }

    if (choice == SshPrompter::HostKeyChoice::AcceptAndRemember && !knownHosts.isEmpty()) {
        libssh2_knownhost_addc(hosts, host.constData(), nullptr, key, keyLength, nullptr, 0,
                               knownHostTypeMask(keyType), nullptr);
        // Append the ONE new line rather than rewriting the file: writefile() emits
        // only what libssh2 managed to parse, so it can silently drop comments,
        // markers and entry types it did not understand — someone else's file.
        char line[4096];
        size_t written = 0;
        if (known == nullptr) {
            struct libssh2_knownhost *added = nullptr;
            libssh2_knownhost_checkp(hosts, host.constData(), location.port, key, keyLength,
                                     knownHostTypeMask(keyType), &added);
            known = added;
        }
        if (known
            && libssh2_knownhost_writeline(hosts, known, line, sizeof(line), &written,
                                           LIBSSH2_KNOWNHOST_FILE_OPENSSH) == 0
            && written > 0) {
            QDir().mkpath(QFileInfo(knownHosts).absolutePath());
            QFile out(knownHosts);
            if (out.open(QIODevice::Append | QIODevice::WriteOnly)) {
                out.write(line, static_cast<qint64>(written));
                out.close();
                out.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
            }
        }
    }

    libssh2_knownhost_free(hosts);
    return true;
}

bool SshSession::Impl::tryAgent() const
{
    LIBSSH2_AGENT *agent = libssh2_agent_init(session);
    if (!agent)
        return false;

    bool ok = false;
    if (libssh2_agent_connect(agent) == 0 && libssh2_agent_list_identities(agent) == 0) {
        const QByteArray user = location.user.toUtf8();
        struct libssh2_agent_publickey *identity = nullptr;
        struct libssh2_agent_publickey *previous = nullptr;
        while (libssh2_agent_get_identity(agent, &identity, previous) == 0) {
            if (libssh2_agent_userauth(agent, user.constData(), identity) == 0) {
                ok = true;
                break;
            }
            previous = identity;
        }
        libssh2_agent_disconnect(agent);
    }
    libssh2_agent_free(agent);
    return ok;
}

bool SshSession::Impl::tryDefaultKeys() const
{
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    if (home.isEmpty())
        return false;

    // The same files, in the same order, that OpenSSH would try by default. No
    // passphrase is supplied: a passphrase-protected key belongs in the agent, and
    // prompting for one here would be a second, differently-shaped password dialog.
    static const char *const names[] = {"id_ed25519", "id_ecdsa", "id_rsa"};
    const QByteArray user = location.user.toUtf8();
    // This is an auth LADDER, not a predicate — each step talks to the server and the
    // one that succeeds has already authenticated the session. std::ranges::any_of over
    // a side-effecting ten-line lambda would read as a question about the file names.
    // NOLINTNEXTLINE(readability-use-anyofallof)
    for (const char *name : names) {
        const QString priv = home + QStringLiteral("/.ssh/") + QLatin1String(name);
        if (!QFile::exists(priv))
            continue;
        const QString pub = priv + QStringLiteral(".pub");
        const QByteArray privPath = QFile::encodeName(priv);
        const QByteArray pubPath = QFile::encodeName(pub);
        if (libssh2_userauth_publickey_fromfile(
                session, user.constData(), QFile::exists(pub) ? pubPath.constData() : nullptr,
                privPath.constData(), "")
            == 0) {
            return true;
        }
    }
    return false;
}

bool SshSession::Impl::tryPassword(const QByteArray &password) const
{
    const QByteArray user = location.user.toUtf8();
    if (libssh2_userauth_password(session, user.constData(), password.constData()) == 0)
        return true;

    // Plenty of servers offer only keyboard-interactive, where a password is just the
    // answer to the first challenge. Park it on the session abstract for the callback.
    QByteArray scratch = password;
    void **abstract = libssh2_session_abstract(session);
    void *previous = abstract ? *abstract : nullptr;
    if (abstract)
        *abstract = &scratch;
    const int rc = libssh2_userauth_keyboard_interactive(session, user.constData(),
                                                         &kbdIntCallback);
    if (abstract)
        *abstract = previous;
    scratch.fill('\0');
    return rc == 0;
}

bool SshSession::Impl::authenticate(SshPrompter *prompter, QString *error,
                                    SshSession::Failure *failure)
{
    *failure = SshSession::Failure::Refused;
    // No user in the URL and no ~/.ssh/config parsing yet: fall back to the local
    // account name, which is what ssh does absent a User directive. Through
    // RemoteLocation::effectiveUser() rather than derived here, because target() below
    // has to answer the same thing — it is the key this connect's password is filed
    // under, and everything that primes or looks that password up asks the UNCONNECTED
    // location for it (RemoteLocation.h).
    location.user = location.effectiveUser();
    const QByteArray user = location.user.toUtf8();
    // credentialTarget() and not target(): the same thing for every address a person types,
    // and the TYPE's key for a device found by discovery (RemoteLocation.h), whose concrete
    // address is whatever it was handed this time.
    const QString target = location.credentialTarget();

    // What the server will even consider. Calling this also completes the "none"
    // auth exchange, which some servers answer by granting access outright.
    const char *methods = libssh2_userauth_list(session, user.constData(),
                                                static_cast<unsigned int>(user.size()));
    if (!methods && libssh2_userauth_authenticated(session))
        return true;
    const QString available = methods ? QString::fromUtf8(methods) : QString();
    // The auth ladder, rung by rung. This is the single most useful thing in the
    // diagnostic log for a connect that "just does not work": which methods the server
    // was willing to consider, and how far down the ladder loftail got before it ran out
    // of things to try. The METHOD NAMES are the server's own and safe to record; what is
    // never recorded, here or anywhere below, is any secret that satisfies one.
    diagLog("ssh", QStringLiteral("auth %1: server offers %2")
                       .arg(target, available.isEmpty() ? QStringLiteral("(nothing)")
                                                        : available));

    if (available.contains(QLatin1String("publickey"))) {
        if (prompter)
            prompter->progress(Tr::tr("Trying SSH agent for %1…").arg(target));
        if (tryAgent()) {
            diagLog("ssh", QStringLiteral("auth %1: accepted by SSH agent").arg(target));
            return true;
        }
        if (tryDefaultKeys()) {
            diagLog("ssh", QStringLiteral("auth %1: accepted by a key file").arg(target));
            return true;
        }
        diagLog("ssh", QStringLiteral("auth %1: no agent identity or key file accepted")
                           .arg(target));
    }

    const bool passwordOffered = available.contains(QLatin1String("password"))
        || available.contains(QLatin1String("keyboard-interactive"));
    if (!passwordOffered) {
        // NEEDS A PERSON WHERE THE SERVER OFFERS publickey, AND Refused ONLY WHERE IT
        // OFFERS NOTHING LOFTAIL CAN DO. The two read alike from here — neither attempt
        // signed in — and the difference is whether anything about the far end could
        // change without the address changing.
        //
        // A key-only host (`PasswordAuthentication no`, which is the hardened default and
        // therefore the common one) that is COMING UP passes through exactly this state:
        // sshd answers before /home is mounted and before ~/.ssh/authorized_keys can be
        // read, so the key loftail signed in with a minute ago is refused for a few
        // seconds. Classifying that as Refused is what made SshFetcher::reconnect() latch
        // on the first attempt and kill the tab for the life of the session — the very
        // case ReconnectGrace was written for (SshRetryPolicy.h), which never fired on it
        // because the grace is gated on NeedsPerson. The same outage on a host that also
        // offers passwords recovered on its own, so the harder a server was configured the
        // worse loftail behaved.
        //
        // Refused stays for a server offering no method that could EVER work here — no
        // publickey, no password, no keyboard-interactive — which is a standing fact about
        // the server rather than a moment in its boot, and which retrying cannot mend. The
        // safety of the wider reading is ReconnectGrace's own: it is bounded, and it is
        // gated on having signed in to this host before, so a tab that has never connected
        // still pays one attempt and stops.
        *failure = available.contains(QLatin1String("publickey"))
            ? SshSession::Failure::NeedsPerson
            : SshSession::Failure::Refused;
        *error = Tr::tr(
            "Could not authenticate to %1 with an SSH agent or key, and the server "
            "offers no password method (it allows: %2).")
                     .arg(target, available.isEmpty() ? Tr::tr("nothing") : available);
        return false;
    }

    // A password already accepted for this host this session — the reason opening a
    // second file on one host, or restoring a whole session, asks only once.
    if (SshCredentialCache::has(target)) {
        QByteArray cached = SshCredentialCache::password(target).toUtf8();
        const bool ok = tryPassword(cached);
        cached.fill('\0');
        if (ok) {
            diagLog("ssh", QStringLiteral("auth %1: accepted by the password already "
                                          "given this session").arg(target));
            return true;
        }
        diagLog("ssh", QStringLiteral("auth %1: the password given earlier this session "
                                      "is no longer accepted").arg(target));
        SshCredentialCache::forget(target); // stale; fall through and ask again
    }

    if (!prompter) {
        // Reached by an unattended retry with nothing usable cached. Retrying on a
        // timer would ask the same question forever; the caller surfaces this and waits
        // for the user to reconnect, which does have a prompter (§6.5).
        *failure = SshSession::Failure::NeedsPerson;
        *error = Tr::tr("%1 needs a password and there is no way to ask for one here.")
                     .arg(target);
        diagLog("ssh", QStringLiteral("auth %1: needs a password and this attempt is "
                                      "unattended").arg(target));
        return false;
    }

    // A password this machine's keychain is holding for this host (M14, §6.3.2).
    //
    // AFTER the agent and the key files above, so a host that signs in with a key never
    // causes a keychain read at all — which on KDE or macOS can mean an unlock dialog for
    // a credential that was not needed.
    //
    // AFTER the null-prompter bail just above, which is the whole threading rule: a
    // keychain read is non-interactive under CredRead but CAN raise a dialog on a locked
    // KWallet or for a macOS item whose ACL does not list loftail. A dialog on the fetcher
    // thread for a log opened hours ago is precisely what reconnect() forbids (§6.3,
    // §6.5), so the existing "is there anybody to ask" test guards this too.
    QString stored;
    if (secretStore()->read(sshSecretKey(target), &stored) == SecretStore::Result::Ok) {
        QByteArray raw = stored.toUtf8();
        const bool ok = tryPassword(raw);
        raw.fill('\0');
        if (ok) {
            SshCredentialCache::remember(target, stored);
            stored.fill(QChar(u'\0'));
            diagLog("ssh", QStringLiteral("auth %1: accepted by the stored password")
                               .arg(target));
            return true;
        }
        stored.fill(QChar(u'\0'));
        diagLog("ssh", QStringLiteral("auth %1: the stored password was rejected and has "
                                      "been forgotten").arg(target));
        // Erased, exactly as SshCredentialCache::forget() erases a stale cache entry, and
        // for a sharper reason than tidiness: sshd counts failed attempts against
        // MaxAuthTries (6 by default) and this chain already spends an agent identity,
        // several key files and up to three prompts. A stored password the server rejects
        // would burn one of those on every future connect, forever.
        forgetSshPassword(target);
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        QString password;
        bool remember = false;
        if (!prompter->askPassword(target, Tr::tr("Password:"), &password, &remember)) {
            *error = Tr::tr("Cancelled while authenticating to %1.").arg(target);
            return false;
        }
        QByteArray raw = password.toUtf8();
        const bool ok = tryPassword(raw);
        raw.fill('\0');
        if (ok) {
            diagLog("ssh", QStringLiteral("auth %1: accepted by a typed password "
                                          "(attempt %2)").arg(target).arg(attempt + 1));
            SshCredentialCache::remember(target, password);
            // Only now, with the server's yes in hand — and the prompter decides where it
            // goes, because it drew the checkbox that named the destination.
            prompter->passwordAccepted(target, password, remember);
            password.fill(QChar(u'\0'));
            return true;
        }
        password.fill(QChar(u'\0'));
    }

    diagLog("ssh", QStringLiteral("auth %1: all three typed passwords rejected")
                       .arg(target));
    *error = Tr::tr("Authentication to %1 failed.").arg(target);
    return false;
}

// --- SshSession ------------------------------------------------------------

SshSession::SshSession() : d(std::make_unique<Impl>())
{
    ensureLibraryInit();
}

SshSession::~SshSession() = default;

bool SshSession::isConnected() const
{
    // An exec session never has an SFTP handle, so "connected" has to mean the session
    // rather than the subsystem. Getting this wrong would make the reconnect loop treat
    // a perfectly healthy exec session as a dropped link, forever.
    //
    // THE POINTERS ARE NOT ENOUGH, and for six milestones they were all this asked: they
    // are cleared only by teardown(), whose every caller is a failed connect or an
    // explicit close, so once a connect had succeeded this answered true for the life of
    // the object however dead the link. SshFetcher::pollOnce()'s "the connection dropped,
    // let go of it so the next turn re-establishes it" branch was therefore unreachable,
    // and a tab whose machine went away polled a corpse for ever (bugs.md 30). The latch
    // is what asks the transport instead; it is set by whichever thread was inside the
    // failing libssh2 call and frees nothing (SshSessionHealth.h).
    return d->session != nullptr && !d->health.dead()
        && (d->mode == Mode::Exec || d->sftp != nullptr);
}

bool SshSession::hasFile() const
{
    if (d->mode == Mode::Exec)
        return d->exec && d->exec->hasFile();
    return d->file != nullptr;
}

bool SshSession::fstatTracksHandle() const
{
    return d->fstatTracks;
}

void SshSession::setAbandonCheck(std::function<bool()> check)
{
    d->abandonCheck = std::move(check);
}

void SshSession::abort()
{
    // Everything this deliberately does not do is the point: no teardown, no free, no
    // touching the session. The thread inside libssh2 owns all of that and will do it
    // when its call returns — which is what this is for, and all it is for.
    std::scoped_lock lock(d->fdMutex);
    shutdownDetachedSocket(d->fd);
}

bool SshSession::connectTo(const RemoteLocation &location, SshPrompter *prompter, int timeoutMs,
                           QString *error, Failure *failure, Need need, Compression compression)
{
    QString scratch;
    QString &err = error ? *error : scratch;
    Failure ignored = Failure::None;
    Failure &kind = failure ? *failure : ignored;
    // Everything up to the host key is the host not answering, which fixes itself.
    kind = Failure::Unreachable;

    d->teardown();
    d->reachedServer = false;
    d->location = location;

    if (prompter)
        prompter->progress(Tr::tr("Connecting to %1…").arg(location.host));

    // In slices rather than one wait of `timeoutMs`, so that giving up on this connect
    // costs a quarter of a second rather than the whole timeout. A host that is simply
    // not answering is the dominant case of a slow open and the one that used to make
    // closing its tab take twenty seconds.
    //
    // NOT waitForConnected(), and the comment that stood here said the opposite: Qt does
    // NOT keep connecting through a SocketTimeoutError — the expiry resets the socket
    // layer and the attempt is over, so every later slice returned false at once and the
    // loop busy-spun out the whole 20 s before reporting "Socket operation timed out"
    // about a host that answers ssh in 40 ms. Anything slower than one slice, which a
    // cold name lookup can be by itself, could never connect at all: the first remote
    // open on a host that is not on the local network was simply unreachable, whichever
    // credentials it would have asked for (SocketDetach.h).
    //
    // BEFORE the detach below, and that ordering is not negotiable: this runs Qt's own
    // machinery on this socket, which is exactly what must stop happening once SSH bytes
    // start moving (SocketDetach.h).
    d->socket.connectToHost(location.host, static_cast<quint16>(location.port));
    QString connectFailure;
    switch (awaitSocketConnected(d->socket, timeoutMs, kConnectSliceMs, d->abandonCheck,
                                 &connectFailure)) {
    case SocketWait::Connected:
        break;
    case SocketWait::Failed:
        err = Tr::tr("Cannot reach %1:%2 — %3")
                  .arg(location.host).arg(location.port).arg(connectFailure);
        d->teardown();
        return false;
    case SocketWait::TimedOut:
        // Phrased here rather than taken off the socket, which has no error to report:
        // the attempt is still in flight and it is loftail that is giving up on it.
        err = Tr::tr("Cannot reach %1:%2 — the connection timed out.")
                  .arg(location.host).arg(location.port);
        d->teardown();
        return false;
    case SocketWait::Abandoned:
        err = Tr::tr("Cancelled while connecting to %1.").arg(location.host);
        d->teardown();
        return false;
    }

    if (d->abandonCheck && d->abandonCheck()) {
        err = Tr::tr("Cancelled while connecting to %1.").arg(location.host);
        d->teardown();
        return false;
    }

    // Connected — now take the socket off Qt before a single SSH byte moves, because
    // from here on libssh2 must be its only reader (detachFromQt).
    {
        std::scoped_lock lock(d->fdMutex);
        d->fd = detachSocketFromQt(d->socket);
    }
    if (d->fd < 0) {
        err = Tr::tr("Cannot take over the connection to %1.").arg(location.host);
        d->teardown();
        return false;
    }

    d->session = libssh2_session_init();
    if (!d->session) {
        err = Tr::tr("Cannot start an SSH session.");
        d->teardown();
        return false;
    }
    libssh2_session_set_blocking(d->session, 1);
    // Bounds every subsequent call, so a wedged server cannot hang the caller
    // indefinitely — this runs on the thread that opened the document.
    libssh2_session_set_timeout(d->session, timeoutMs);

    // BEFORE THE HANDSHAKE AND NOWHERE ELSE. Compression is agreed by the key exchange,
    // so this flag is only read while the client's method list is being built; set after
    // the handshake it is accepted and ignored, which is why the choice is a connectTo()
    // argument rather than a setter somebody could call too late (SshSession.h).
    //
    // What it puts on the wire is `zlib,zlib@openssh.com,none`. `none` LAST and always
    // present is what makes this safe to offer at all: a server running `Compression no`,
    // and a libssh2 built with no zlib (which then offers nothing but `none` from this
    // end), both settle on it by ordinary negotiation instead of failing the KEX. The
    // delayed variant is in libssh2 1.11 (src/comp.c, comp_method_zlib_openssh, held off
    // until LIBSSH2_STATE_AUTHENTICATED by transport.c), which is what a stock modern
    // sshd offers — it advertises `none,zlib@openssh.com` and nothing else.
    if (compression == Compression::Zlib)
        libssh2_session_flag(d->session, LIBSSH2_FLAG_COMPRESS, 1);

    if (libssh2_session_handshake(d->session, static_cast<libssh2_socket_t>(d->fd))) {
        err = sessionError(d->session, Tr::tr("SSH handshake with %1 failed")
                                           .arg(location.host));
        d->teardown();
        return false;
    }

    // Latch what the KEX actually settled on, and say so once per connect. The three
    // reasons a ticked box buys nothing — the server refuses compression, this libssh2 has
    // no zlib, the option never reached here — are indistinguishable from outside, and
    // this line is the only thing that tells them apart (SshSession.h).
    const auto negotiated = [&](int method) {
        const char *name = libssh2_session_methods(d->session, method);
        return name ? QString::fromUtf8(name) : QString();
    };
    d->compressIn = negotiated(LIBSSH2_METHOD_COMP_SC);
    d->compressOut = negotiated(LIBSSH2_METHOD_COMP_CS);
    diagLog("ssh", QStringLiteral("compression %1: %2 — negotiated in=%3 out=%4")
                       .arg(location.target(),
                            compression == Compression::Zlib
                                ? QStringLiteral("asked for zlib")
                                : QStringLiteral("not asked for"),
                            d->compressIn.isEmpty() ? QStringLiteral("?") : d->compressIn,
                            d->compressOut.isEmpty() ? QStringLiteral("?") : d->compressOut));

    // Everything above is the network; everything from here is the server asking who we are
    // and whether we trust it, which is where a person may be asked something.
    d->reachedServer = true;
    if (!d->verifyHostKey(prompter, &err, &kind)) {
        d->teardown();
        return false;
    }

    if (prompter)
        prompter->progress(Tr::tr("Authenticating to %1…").arg(location.host));
    if (!d->authenticate(prompter, &err, &kind)) {
        d->teardown();
        return false;
    }

    // Settled HERE and not in teardown(), beside `mode` and for the same reason: this
    // object can be connected more than once, teardown() frees handles rather than
    // resetting descriptions, and a flag carried over from a previous connect would
    // describe the wrong one.
    d->execOnly = (need == Need::ExecOnly);
    if (d->execOnly) {
        // SIGNED IN, AND THAT IS THE WHOLE ERRAND. An exec channel needs the session and
        // nothing else — runScript() is documented as the one operation on this class with
        // no mode branch — so asking for SFTP here buys nothing and can cost twenty
        // seconds: a server that accepts the subsystem channel with no `sftp-server`
        // behind it makes libssh2 wait out `timeoutMs` for a version packet that is never
        // coming, and only then does the probe below rescue it. That wait, once per
        // gesture, is what File ▸ Restart App used to spend before anything happened at
        // all (§6.9). On a server that does answer SFTP the saving is smaller and still
        // real: a channel open and a version exchange nobody wanted.
        //
        // Mode::Exec, deliberately, although this server was never asked and may well do
        // SFTP: every `mode == Mode::Exec` branch in this file routes away from `d->sftp`,
        // which is null here and must stay unreachable, so the binary spelling is what
        // makes the state safe rather than merely unused. What it does NOT make safe is
        // the shell path those branches lead to — `exec` is nullopt, because no probe ran
        // and buildExecTransport() is only reached from the branch above — and that is
        // `execOnly`'s job: the six file
        // operations refuse by name instead of failing silently (Impl::notForExecOnly).
        d->mode = Mode::Exec;
        // No handle exists, here or ever on this session, so the inode substitute is
        // unavailable exactly as it is for a genuine exec transport.
        d->fstatTracks = false;
        // The link demonstrably works: the handshake, the host key and the whole auth
        // ladder just completed over it. Same clear, same reason, as the two branches
        // below — an unclearable latch left over from a probe inside authenticate() would
        // hand back a session isConnected() calls dead.
        d->health.markAlive();
        kind = Failure::None;
        return true;
    }

    d->mode = Mode::Sftp;
    d->sftp = libssh2_sftp_init(d->session);
    if (!d->sftp) {
        // Signed in, and then no SFTP. There are two shapes of that and THE ERROR CODE
        // DOES NOT TELL THEM APART, which is worth spelling out because the obvious
        // reading of the code is wrong:
        //
        //  - the server answers the subsystem request with a refusal — sshd with no
        //    `Subsystem sftp` line, or an account confined to a shell that cannot start
        //    one. libssh2 reports a channel failure, promptly.
        //  - the server ACCEPTS the channel and then nothing on the far end ever speaks
        //    SFTP, because the `sftp-server` binary the config names is not installed.
        //    Common on embedded systems, where the sshd config is generic and the
        //    filesystem is not. libssh2 has nothing to report: it waits for the version
        //    packet that is never coming and gives up with a plain TIMEOUT, "Timed out
        //    waiting on socket", after a perfectly successful login.
        //
        // Both mean the same thing to us — this server will not do SFTP, and will not
        // start doing it in five minutes' time — so neither is classified from the code.
        // ASK INSTEAD: if a command runs on this session, the session is healthy and it
        // is SFTP that is missing, whatever the code said. Fall back to reading the log
        // with ordinary shell commands over a plain exec channel (§6.3.1).
        const int code = libssh2_session_last_errno(d->session);
        const bool timedOut = (code == LIBSSH2_ERROR_TIMEOUT
                               || code == LIBSSH2_ERROR_SOCKET_TIMEOUT);

        // A session that has just gone silent for the whole timeout gets a shorter leash
        // for the probe: it has already cost the user that wait once, connecting blocks
        // the thread that opened the document, and a box that will answer a one-line
        // command answers it in a round trip rather than in twenty seconds.
        if (timedOut)
            libssh2_session_set_timeout(d->session, qMax(2000, timeoutMs / 4));
        QByteArray probe;
        int exitCode = -1;
        const bool ran = d->runCommand(probeCommand(), &probe, &exitCode);
        libssh2_session_set_timeout(d->session, timeoutMs);

        // Read on the LAST non-empty line, for the reason parseStatOutput() is: a login
        // banner on stdout is common, and on the small images this fallback exists for it
        // is close to universal.
        const ExecTools tools = parseProbeOutput(probe);
        if (ran && tools.ok && tools.anySizeTool()) {
            // WHICH of the two shapes of "no SFTP" this was is not knowable from the
            // error code (see above), but the code and whether a command ran are both
            // worth recording: together they are what distinguishes a stripped-down image
            // from an sshd that refuses the subsystem outright.
            diagLog("ssh", QStringLiteral("%1: no SFTP (libssh2 code %2%3) — falling back "
                                          "to shell commands")
                               .arg(location.target())
                               .arg(code)
                               .arg(QString::fromLatin1(timedOut ? ", timed out" : "")));
            d->mode = Mode::Exec;
            d->buildExecTransport();
            d->exec->setTools(tools);
            // No handle exists in this mode, so the inode substitute is unavailable and
            // SshFetcher's weaker mtime/head-compare rotation check is what applies.
            d->fstatTracks = false;
            // AND THE HEALTH LATCH IS CLEARED, which is not tidying: the probe above will
            // usually have run through a TIMEOUT — the whole shape this fallback exists
            // for — and a timeout is terminal (SshSessionHealth.h). Leaving it latched
            // would hand back an exec session isConnected() calls dead, on exactly the
            // servers this branch was written for. A command has just run on it; it is
            // alive, whatever the SFTP subsystem said.
            d->health.markAlive();
            kind = Failure::None;
            return true;
        }

        // Neither subsystem nor command got us a transport. `ran` is asked FIRST and the
        // error code second, for the same reason the probe outranked the code above: a
        // command that ran is direct evidence the session is alive, and it beats an
        // earlier timeout that only ever said something about the SFTP subsystem.
        if (ran && tools.ok) {
            // The shell is fine and it can READ the log — what it cannot do is MEASURE
            // it, and the transport needs both. Said separately from the case below
            // because the remedy is different and much smaller: any one of three
            // utilities is enough, and one of them is on practically every system.
            kind = Failure::Refused;
            err = Tr::tr(
                      "%1 does not offer SFTP, and its shell can read the log but "
                      "cannot measure it: none of `stat`, `ls` or `wc` is on the "
                      "account's PATH. Any one of the three is enough.")
                      .arg(location.host);
        } else if (ran) {
            // A command RAN and did not print the marker: there is a shell, it is the
            // two utilities that are missing. Worth saying separately — it is the usual
            // answer from a stripped-down embedded image, and it names something the
            // user can actually go and install.
            kind = Failure::Refused;
            err = Tr::tr(
                      "%1 does not offer SFTP, and its shell has no `tail` and `head`, "
                      "which is the only other way loftail can read a remote log. "
                      "sshd needs a `Subsystem sftp` line pointing at an sftp-server "
                      "that is actually installed, or the account needs those two "
                      "commands on its PATH.")
                      .arg(location.host);
        } else if (timedOut) {
            // Nothing ran and nothing replied: the link itself went quiet, which is the
            // one case here that comes back on its own and is therefore worth retrying.
            kind = Failure::Unreachable;
            err = Tr::tr("%1 signed in and then stopped answering: neither SFTP "
                                 "nor a shell command replied before the timeout.")
                      .arg(location.host);
        } else {
            kind = Failure::Refused;
            err = Tr::tr(
                      "%1 signed in but offers neither SFTP nor a shell that can run "
                      "`tail` and `head`, which are the two ways loftail can read a "
                      "remote log. sshd needs a `Subsystem sftp` line, or the account "
                      "needs to be able to run commands.")
                      .arg(location.host);
        }
        d->teardown();
        return false;
    }
    // A connect that got all the way in is the one thing that clears the latch on a live
    // session — see the exec branch above, which is where it matters.
    d->health.markAlive();
    kind = Failure::None;
    return true;
}

bool SshSession::reachedServer() const
{
    return d->reachedServer;
}

SshSession::Mode SshSession::mode() const
{
    return d->mode;
}

SizeSource SshSession::sizeSource() const
{
    return d->exec ? d->exec->sizeSource() : SizeSource::None;
}

SshSession::CompressionMethods SshSession::negotiatedCompression() const
{
    return {d->compressIn, d->compressOut};
}

void SshSession::close()
{
    d->teardown();
}

namespace {
// An SFTP status with its name where there is one, for the sentence that quotes what the
// server said (PathTrouble.h). NOT a classification — the codes loftail acts on are
// tested by name at the call sites — just the difference between "the server said: 4
// (failure)" and "the server said: 4", on the one path where loftail has nothing of its
// own to add.
//
// Only the codes RFC 4254's SFTP v3 defines, which is what every server this transport
// meets speaks. Anything past them is printed as a bare number rather than guessed at.
QString sftpStatusText(unsigned long code)
{
    const char *name = nullptr;
    switch (code) {
    case LIBSSH2_FX_EOF:                   name = "end of file"; break;
    case LIBSSH2_FX_NO_SUCH_FILE:          name = "no such file"; break;
    case LIBSSH2_FX_PERMISSION_DENIED:     name = "permission denied"; break;
    case LIBSSH2_FX_FAILURE:               name = "failure"; break;
    case LIBSSH2_FX_BAD_MESSAGE:           name = "bad message"; break;
    case LIBSSH2_FX_NO_CONNECTION:         name = "no connection"; break;
    case LIBSSH2_FX_CONNECTION_LOST:       name = "connection lost"; break;
    case LIBSSH2_FX_OP_UNSUPPORTED:        name = "operation unsupported"; break;
    default:                               break;
    }
    if (!name)
        return Tr::tr("SFTP status %1").arg(code);
    // The NAME is the server's protocol vocabulary, not prose, so it is not translated —
    // SshExecCommands' rule for the same kind of string. What surrounds it is.
    return Tr::tr("SFTP status %1 (%2)").arg(code).arg(QLatin1String(name));
}
} // namespace

bool SshSession::openFile(QString *error, Failure *failure)
{
    Failure ignored = Failure::None;
    Failure &kind = failure ? *failure : ignored;

    // An ExecOnly session settled no transport and probed for no tools, so the ladder
    // below would run against an empty ExecTools and report the log as unmeasurable —
    // which upstream reads as "not there" and waits for, for ever (SshSession.h).
    if (d->notForExecOnly("openFile")) {
        kind = Failure::Refused;
        if (error)
            *error = execOnlyRefusal();
        return false;
    }

    if (d->mode == Mode::Exec) {
        // Nothing to open: every read runs its own command. "Opening" therefore means
        // settling on a way to measure this file and confirming it answers — which is the
        // same question the SFTP branch answers by opening a handle. THE WHOLE OF THAT
        // JUDGEMENT IS ExecTransport'S (ExecTransport.h): the ladder, its three-way answer
        // to "no rung settled", and the sentence each one produces. What is left here is
        // the mapping into this class's own Failure vocabulary, which is the one thing the
        // serial transport spells differently.
        if (!d->exec) {
            kind = Failure::Refused;
            if (error)
                *error = execOnlyRefusal();
            return false;
        }
        ExecTransport::Trouble trouble = ExecTransport::Trouble::None;
        if (d->exec->openFile(&trouble, error)) {
            d->fstatTracks = false; // no handle exists to compare against the path
            return true;
        }
        switch (trouble) {
        case ExecTransport::Trouble::LinkGone:
            kind = Failure::Unreachable;
            break;
        case ExecTransport::Trouble::Refused:
            kind = Failure::Refused;
            break;
        case ExecTransport::Trouble::NoSuchFile:
        case ExecTransport::Trouble::None:
            kind = Failure::NoSuchFile;
            break;
        }
        return false;
    }

    if (!d->sftp) {
        kind = Failure::Unreachable;
        if (error)
            *error = Tr::tr("Not connected.");
        return false;
    }
    closeFile();

    const QByteArray path = d->location.path.toUtf8();
    // Through adoptFile(), never `d->file = …`: a fresh handle starts at byte 0 and knows
    // nothing of where the previous one had got to, and this is the reopen a rotation takes.
    d->adoptFile(libssh2_sftp_open_ex(d->sftp, path.constData(),
                                      static_cast<unsigned int>(path.size()), LIBSSH2_FXF_READ,
                                      0, LIBSSH2_SFTP_OPENFILE));
    if (!d->file) {
        // The SESSION's code, not the file's: a server refusing a path answers
        // LIBSSH2_ERROR_SFTP_PROTOCOL, which is not terminal, so a missing log leaves the
        // link alone — while a link that died between the connect and here is caught.
        d->noteSessionError();
        const unsigned long sftpError = libssh2_sftp_last_error(d->sftp);
        // "Not there" and "not readable by me" are both things that change on their own
        // — a log gets written, a permission gets fixed — and both are what a LOCAL
        // path answers "unavailable" to, so they wait for the same reason (§6.5).
        // Anything else is the server saying something we did not ask about.
        // The code was already read here and then thrown away: what reached the user was
        // the bare number. classifyPath() turns it into which of the four this is —
        // absent, absent along with its folder, unreadable, or a folder — at the cost of
        // one stat on a path already known to be unopenable.
        const RemotePathReport report = classifyPath();
        // A folder never becomes a log and a status nobody recognised will not change its
        // mind either, so both are refusals that keep their tab and say why (M17).
        // Everything else mends itself and waits, exactly as it did before.
        kind = (report.known && report.presence != LogPresence::NotAFile) ? Failure::NoSuchFile
                                                                          : Failure::Refused;
        if (error) {
            // The classification is what is REPORTED; the raw code stays the fallback for
            // a server that refused the open and then answered the stat, which says the
            // trouble was something other than the path.
            RemotePathReport reported = report;
            if (!reported.known && reported.detail.isEmpty())
                reported.detail = sftpStatusText(sftpError);
            *error = remotePathTroubleText(reported, d->location.path, d->location.host);
        }
        return false;
    }

    // Probe once whether this server's FSTAT follows the handle. On OpenSSH it does,
    // which is what substitutes for an inode when detecting a rotation; a server that
    // re-resolves the name instead needs the weaker fallback in SshFetcher.
    const Attrs byName = statPath();
    const Attrs byHandle = statHandle();
    d->fstatTracks = byName.valid && byHandle.valid && byName.size == byHandle.size;
    return true;
}

// --- Whole-file operations at an arbitrary path (SPEC.md §4) ----------------

bool SshSession::readRangeAt(const QString &path, qint64 offset, qint64 length,
                             QByteArray *out, bool *existed, QString *error)
{
    const auto fail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };
    if (out)
        out->clear();
    if (existed)
        *existed = false;
    if (offset < 0 || length < 0)
        return fail(Tr::tr("A read outside %1 was asked for.").arg(path));

    if (d->mode == Mode::Exec) {
        // One command, and BOUNDED: `head -c` ends the far `tail` itself, so nothing is
        // left asleep on the device when this channel closes (bugs.md 61). Exit status 3
        // is the command's own "not a regular file", told apart from a read that failed.
        QByteArray body;
        int code = 0;
        if (!d->runCommand(siblingReadCommand(path, offset, length), &body, &code))
            return fail(Tr::tr("The server would not run the command to read %1.").arg(path));
        if (code == 3)
            return true;
        if (code != 0)
            return fail(Tr::tr("Cannot read %1 on %2.").arg(path, d->location.host));
        if (existed)
            *existed = true;
        if (out)
            *out = body.left(qsizetype(length));
        return true;
    }

    if (!d->sftp)
        return fail(Tr::tr("Not connected."));

    const QByteArray raw = path.toUtf8();
    LIBSSH2_SFTP_HANDLE *handle =
        libssh2_sftp_open_ex(d->sftp, raw.constData(), static_cast<unsigned int>(raw.size()),
                             LIBSSH2_FXF_READ, 0, LIBSSH2_SFTP_OPENFILE);
    if (!handle) {
        d->noteSessionError();
        const unsigned long code = libssh2_sftp_last_error(d->sftp);
        if (code == LIBSSH2_FX_NO_SUCH_FILE || code == LIBSSH2_FX_NO_SUCH_PATH)
            return true;
        return fail(Tr::tr("Cannot open %1 on %2 (%3)").arg(path, d->location.host).arg(code));
    }
    libssh2_sftp_seek64(handle, static_cast<libssh2_uint64_t>(offset));

    QByteArray body;
    char buffer[32768];
    while (body.size() < length) {
        const qint64 want = qMin<qint64>(qint64(sizeof(buffer)), length - body.size());
        const ssize_t n = libssh2_sftp_read(handle, buffer, size_t(want));
        if (n > 0) {
            body.append(buffer, qsizetype(n));
            continue;
        }
        if (n == 0)
            break;
        d->noteError(int(n));
        libssh2_sftp_close(handle);
        return fail(Tr::tr("The connection dropped while reading %1.").arg(path));
    }
    libssh2_sftp_close(handle);
    if (existed)
        *existed = true;
    if (out)
        *out = body;
    return true;
}

bool SshSession::listDir(const QString &dir, QStringList *names, bool *existed, QString *error)
{
    const auto fail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };
    if (names)
        names->clear();
    if (existed)
        *existed = false;

    if (d->mode == Mode::Exec) {
        QByteArray probe;
        int code = 0;
        if (!d->runCommand(configExistsCommand(dir), &probe, &code))
            return fail(Tr::tr("The server would not answer whether %1 is there.").arg(dir));
        bool there = false;
        if (!parseConfigExistsOutput(probe, &there))
            return fail(Tr::tr("Could not tell whether %1 is there on %2.").arg(dir, d->location.host));
        if (!there)
            return true;
        QByteArray body;
        if (!d->runCommand(listDirCommand(dir), &body, &code))
            return fail(Tr::tr("The server would not run the command to list %1.").arg(dir));
        if (code != 0)
            return fail(Tr::tr("Cannot list %1 on %2.").arg(dir, d->location.host));
        if (existed)
            *existed = true;
        if (names)
            *names = parseListDirOutput(body);
        return true;
    }

    if (!d->sftp)
        return fail(Tr::tr("Not connected."));

    const QByteArray raw = dir.toUtf8();
    LIBSSH2_SFTP_HANDLE *handle =
        libssh2_sftp_open_ex(d->sftp, raw.constData(), static_cast<unsigned int>(raw.size()),
                             0, 0, LIBSSH2_SFTP_OPENDIR);
    if (!handle) {
        d->noteSessionError();
        const unsigned long code = libssh2_sftp_last_error(d->sftp);
        if (code == LIBSSH2_FX_NO_SUCH_FILE || code == LIBSSH2_FX_NO_SUCH_PATH)
            return true;
        return fail(Tr::tr("Cannot list %1 on %2 (%3)").arg(dir, d->location.host).arg(code));
    }
    QStringList found;
    char entry[1024];
    LIBSSH2_SFTP_ATTRIBUTES attrs;
    forever {
        const int n = libssh2_sftp_readdir(handle, entry, sizeof(entry), &attrs);
        if (n > 0) {
            const QString name = QString::fromUtf8(entry, n);
            if (name != QLatin1String(".") && name != QLatin1String(".."))
                found.append(name);
            continue;
        }
        if (n == 0)
            break;
        d->noteError(n);
        libssh2_sftp_closedir(handle);
        return fail(Tr::tr("The connection dropped while listing %1.").arg(dir));
    }
    libssh2_sftp_closedir(handle);
    if (existed)
        *existed = true;
    if (names)
        *names = found;
    return true;
}

bool SshSession::readFileAt(const QString &path, QByteArray *out, bool *existed, QString *error)
{
    const auto fail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };
    if (out)
        out->clear();
    if (existed)
        *existed = false;

    // THIS ONE WOULD OTHERWISE WORK, which is why it is guarded rather than left to fail.
    // An ExecOnly session reports Mode::Exec, so without this it would fall into the shell
    // branch below and read the config with `cat` — succeeding, on a server whose SFTP is
    // perfectly good, having silently changed transport because of how the connection
    // happened to be opened. A refusal is the honest answer; the fix for a caller that
    // hits it is Need::LogTransport, not this branch.
    if (d->notForExecOnly("readFileAt"))
        return fail(execOnlyRefusal());

    if (d->mode == Mode::Exec) {
        // Existence FIRST and on its own round trip: an empty file that is there and a
        // file that is not are the same empty stdout, and which of the two it is decides
        // whether the editor says "new file" and whether saving creates something.
        QByteArray probe;
        int code = 0;
        if (!d->runCommand(configExistsCommand(path), &probe, &code))
            return fail(Tr::tr("The server would not answer whether %1 is there.").arg(path));
        bool there = false;
        if (!parseConfigExistsOutput(probe, &there)) {
            return fail(Tr::tr("Could not tell whether %1 is there on %2.")
                            .arg(path, d->location.host));
        }
        if (existed)
            *existed = there;
        if (!there)
            return true; // not there is a SUCCESS: the editor opens empty on it

        QByteArray body;
        if (!d->runCommand(configReadCommand(path), &body, &code))
            return fail(Tr::tr("The server would not run the command to read %1.").arg(path));
        if (code != 0)
            return fail(Tr::tr("Cannot read %1 on %2.").arg(path, d->location.host));
        if (out)
            *out = body;
        return true;
    }

    if (!d->sftp)
        return fail(Tr::tr("Not connected."));

    const QByteArray raw = path.toUtf8();
    LIBSSH2_SFTP_HANDLE *handle =
        libssh2_sftp_open_ex(d->sftp, raw.constData(), static_cast<unsigned int>(raw.size()),
                             LIBSSH2_FXF_READ, 0, LIBSSH2_SFTP_OPENFILE);
    if (!handle) {
        d->noteSessionError();
        const unsigned long code = libssh2_sftp_last_error(d->sftp);
        if (code == LIBSSH2_FX_NO_SUCH_FILE || code == LIBSSH2_FX_NO_SUCH_PATH)
            return true; // not there, and that is a supported answer
        // "There and shut" is a DIFFERENT sentence from "not there", and this is where
        // the two part company: a config whose mode is 000 must not be described as one
        // that has not been created yet, because saving would then overwrite it.
        if (code == LIBSSH2_FX_PERMISSION_DENIED) {
            return fail(Tr::tr("%1 on %2 is there but cannot be read.")
                            .arg(path, d->location.host));
        }
        return fail(Tr::tr("Cannot open %1 on %2 (%3)").arg(path, d->location.host).arg(code));
    }

    QByteArray body;
    char buffer[32768];
    forever {
        const ssize_t n = libssh2_sftp_read(handle, buffer, sizeof(buffer));
        if (n > 0) {
            body.append(buffer, int(n));
            continue;
        }
        if (n == 0)
            break; // end of file
        d->noteError(int(n));
        libssh2_sftp_close(handle);
        return fail(Tr::tr("The connection dropped while reading %1.").arg(path));
    }
    libssh2_sftp_close(handle);
    if (existed)
        *existed = true;
    if (out)
        *out = body;
    return true;
}

bool SshSession::writeFileAt(const QString &path, const QByteArray &bytes, QString *error)
{
    const auto fail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };

    // The same trap as readFileAt()'s, one direction worse: an unguarded ExecOnly write
    // would land on `cat > 'path'` and put the bytes there, so nothing would ever look
    // wrong — the transport would simply not be the one the caller was entitled to.
    if (d->notForExecOnly("writeFileAt"))
        return fail(execOnlyRefusal());

    if (d->mode == Mode::Exec) {
        // `cat > 'path'` truncates the existing inode rather than replacing it, so the
        // owner, the group and the mode all survive without anything here having to read
        // or restore them — see configWriteCommand().
        int code = 0;
        QString why;
        if (!d->runCommandWithInput(configWriteCommand(path), bytes, &code, &why))
            return fail(why);
        if (code != 0) {
            return fail(Tr::tr("%1 could not be written on %2 — the server refused it.")
                            .arg(path, d->location.host));
        }
        // VERIFY THE SIZE. This transport has no atomic replace, so a write that died
        // halfway leaves a short file; the whole point of checking is that the reader is
        // told rather than left with a truncated config that still looks saved.
        QByteArray probe;
        int sizeCode = 0;
        if (d->runCommand(wcSizeCommand(path), &probe, &sizeCode)) {
            const ExecAttrs attrs = parseWcSizeOutput(probe);
            if (attrs.ok && attrs.size != bytes.size()) {
                return fail(Tr::tr("%1 was written short on %2 — %3 bytes of %4 arrived.")
                                .arg(path, d->location.host)
                                .arg(attrs.size)
                                .arg(bytes.size()));
            }
        }
        return true;
    }

    if (!d->sftp)
        return fail(Tr::tr("Not connected."));

    const QByteArray raw = path.toUtf8();

    // What is there now, so the mode can be put back if the server applies the create
    // mode to an existing file. WRITE|TRUNC is not supposed to, but this is one round
    // trip against silently widening the permissions on somebody's configuration.
    LIBSSH2_SFTP_ATTRIBUTES before{};
    const bool existed = libssh2_sftp_stat_ex(d->sftp, raw.constData(),
                                              static_cast<unsigned int>(raw.size()),
                                              LIBSSH2_SFTP_STAT, &before)
        == 0;

    // TRUNC, NOT a temp-and-rename: the existing inode is kept, and with it the owner
    // and group a rename could not preserve. 0644 is the mode for a file being CREATED
    // and is ignored when one is already there.
    LIBSSH2_SFTP_HANDLE *handle = libssh2_sftp_open_ex(
        d->sftp, raw.constData(), static_cast<unsigned int>(raw.size()),
        LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC, 0644, LIBSSH2_SFTP_OPENFILE);
    if (!handle) {
        d->noteSessionError();
        const unsigned long code = libssh2_sftp_last_error(d->sftp);
        if (code == LIBSSH2_FX_PERMISSION_DENIED)
            return fail(Tr::tr("%1 on %2 cannot be written.").arg(path, d->location.host));
        if (code == LIBSSH2_FX_NO_SUCH_PATH || code == LIBSSH2_FX_NO_SUCH_FILE) {
            // The FILE was allowed not to exist; a missing DIRECTORY is a different
            // thing and is named rather than created, exactly as the local path does.
            return fail(Tr::tr("The directory for %1 does not exist on %2, so it cannot "
                               "be saved. Create it first, or correct the path in "
                               "File ▸ Preferences.")
                            .arg(path, d->location.host));
        }
        return fail(Tr::tr("Cannot write %1 on %2 (%3)").arg(path, d->location.host).arg(code));
    }

    qint64 written = 0;
    while (written < bytes.size()) {
        const ssize_t n = libssh2_sftp_write(handle, bytes.constData() + written,
                                             size_t(bytes.size() - written));
        if (n < 0) {
            d->noteError(int(n));
            const unsigned long fx = int(n) == SshError::kSftpProtocol
                ? libssh2_sftp_last_error(d->sftp)
                : 0UL;
            libssh2_sftp_close(handle);
            // A DROPPED LINK AND A REFUSED WRITE READ ALIKE HERE, AND ONLY ONE OF THEM IS
            // THE NETWORK. Every negative return used to be reported as the connection
            // dropping, so a full filesystem — the likeliest way a write fails, and one
            // the far end states plainly — sent the user to look at their network. It
            // matters more on this call than on any other in the class: the write
            // truncates in place (see above), so by the time this is reported the file
            // that decides what an application logs has already been destroyed, and the
            // sentence is the whole of what the user has to act on.
            //
            // The split is taken from sshErrorEndsSession(), which is already the tree's
            // one answer to "is this code about the link or about the request", rather
            // than from a list of FX codes: servers disagree about which of NO_SPACE,
            // QUOTA_EXCEEDED and the catch-all FAILURE they send for a full disk, and a
            // list would silently mis-file whichever one it had not heard of.
            if (sshErrorEndsSession(int(n))) {
                return fail(Tr::tr("The connection dropped while writing %1 — it may now "
                                   "be incomplete.")
                                .arg(path));
            }
            if (fx == LIBSSH2_FX_PERMISSION_DENIED || fx == LIBSSH2_FX_WRITE_PROTECT) {
                return fail(Tr::tr("%1 on %2 cannot be written — it may now be "
                                   "incomplete.")
                                .arg(path, d->location.host));
            }
            return fail(Tr::tr("%1 refused the write to %2 — the filesystem may be full "
                               "or over quota. The file may now be incomplete. "
                               "(SFTP status %3)")
                            .arg(d->location.host, path)
                            .arg(fx));
        }
        if (n == 0)
            break;
        written += qint64(n);
    }
    libssh2_sftp_close(handle);

    if (written != bytes.size()) {
        return fail(Tr::tr("%1 was written short on %2 — %3 bytes of %4 arrived.")
                        .arg(path, d->location.host)
                        .arg(written)
                        .arg(bytes.size()));
    }

    if (existed && (before.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS)) {
        LIBSSH2_SFTP_ATTRIBUTES restore{};
        restore.flags = LIBSSH2_SFTP_ATTR_PERMISSIONS;
        restore.permissions = before.permissions;
        // Not reported on failure: the file IS saved, and a server that refuses SETSTAT
        // is usually one that never applied the create mode either. Widening would be
        // worth shouting about; being unable to re-set what is already right is not.
        libssh2_sftp_setstat(d->sftp, raw.constData(), &restore);
    }
    return true;
}

void SshSession::closeFile()
{
    if (d->exec)
        d->exec->closeFile();
    // The exec transport's half of the same statement. This is the call SshFetcher makes
    // when it has decided the log rotated, and it is the first thing openFile()'s exec
    // branch does — so it is where a stream reading the file that USED to be at this path
    // has to stop being consulted. A stream that outlived a rotation would go on handing
    // back the old inode's bytes to a caller writing them into the new generation's spool
    // at offsets an indexer is walking, silently (see Impl::readStream).
    d->adoptReadStream(nullptr, 0);
    d->adoptFile(nullptr);
}

RemotePathReport SshSession::classifyPath() const
{
    RemotePathReport out;

    // An ExecOnly session settled no transport, so there is nothing here that could ask.
    // Refused by name, like every other operation on such a session, rather than
    // answering "not there" about a file nobody looked at.
    if (d->notForExecOnly("classifyPath"))
        return out;

    if (d->mode == Mode::Exec) {
        // ExecTransport's, along with the two-way rule that makes it correct: a command
        // that RAN and printed an answer is a fact about the file, while a channel that
        // would not open is a fact about the link, and folding them is what makes a
        // dropped link read as a missing log for ever.
        return d->exec ? d->exec->classifyPath() : out;
    }

    if (!d->sftp)
        return out;

    const QByteArray raw = d->location.path.toUtf8();
    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    const bool there = libssh2_sftp_stat_ex(d->sftp, raw.constData(),
                                            static_cast<unsigned int>(raw.size()),
                                            LIBSSH2_SFTP_STAT, &attrs)
        == 0;
    if (there) {
        out.known = true;
        // A DIRECTORY IS READABLE, so it must be caught before anything asks whether the
        // open could have succeeded: the open failed, the path is there, and the only
        // thing left that explains both is what kind of thing is at it.
        if ((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS)
            && LIBSSH2_SFTP_S_ISDIR(attrs.permissions)) {
            out.presence = LogPresence::NotAFile;
            return out;
        }
        // There, and something refused it. A stat needs only the FOLDER's permissions, so
        // a file whose own mode is against us is stat-able and unopenable, which is
        // exactly this case.
        out.presence = LogPresence::Unreadable;
        return out;
    }

    const unsigned long code = libssh2_sftp_last_error(d->sftp);
    if (code == LIBSSH2_FX_PERMISSION_DENIED) {
        // The stat itself was refused, so the FOLDER is against us and nothing can be
        // said about whether the file is there. "Cannot read it" is true either way and
        // is the sentence that sends the reader to the right place.
        out.known = true;
        out.presence = LogPresence::Unreadable;
        return out;
    }
    if (code != LIBSSH2_FX_NO_SUCH_FILE && code != LIBSSH2_FX_NO_SUCH_PATH) {
        // Something we did not ask about. Quoted rather than guessed at.
        out.detail = sftpStatusText(code);
        return out;
    }

    // Not there — and WHICH absence is one more stat, of the folder that would hold it.
    // Paid only here, on a path that is already known to be missing.
    out.known = true;
    const QString parent = remoteParentFolderOf(d->location.path);
    if (parent.isEmpty()) {
        out.presence = LogPresence::Absent;
        return out;
    }
    const QByteArray rawParent = parent.toUtf8();
    LIBSSH2_SFTP_ATTRIBUTES parentAttrs{};
    const bool folderThere = libssh2_sftp_stat_ex(d->sftp, rawParent.constData(),
                                                  static_cast<unsigned int>(rawParent.size()),
                                                  LIBSSH2_SFTP_STAT, &parentAttrs)
        == 0;
    out.presence = folderThere ? LogPresence::Absent : LogPresence::NoDirectory;
    return out;
}

SshSession::Attrs SshSession::statPath() const
{
    Attrs out;
    // An invalid Attrs is what the rung-less exec branch below would answer anyway, so
    // this changes no result — it is here to say so in the log, because "invalid by
    // accident" and "invalid because you asked the wrong session" are the same silence
    // upstream, where an invalid stat means the log is not there and is waited for.
    if (d->notForExecOnly("statPath"))
        return out;
    if (d->mode == Mode::Exec) {
        if (!d->exec)
            return out;
        // Whichever rung openFile() settled on. No re-validation here: that question was
        // answered once, and asking it again would double the cost of every poll.
        const ExecAttrs parsed = d->exec->statPath();
        // A rung that parsed is a command that ran, printed and came back — the exec
        // transport's evidence of life, and the mirror of the SFTP branch below.
        if (parsed.ok)
            d->noteAlive();
        out.valid = parsed.ok;
        out.size = parsed.size;
        out.mtime = parsed.mtime;
        return out;
    }
    if (!d->sftp)
        return out;
    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    const QByteArray path = d->location.path.toUtf8();
    if (libssh2_sftp_stat_ex(d->sftp, path.constData(), static_cast<unsigned int>(path.size()),
                             LIBSSH2_SFTP_STAT, &attrs)
        != 0) {
        // THE site the fetcher's dropped-link branch hangs off: pollOnce() asks for this
        // stat first and asks isConnected() the moment it comes back invalid, so this is
        // where a machine that has gone away is noticed, once per poll.
        d->noteSessionError();
        return out;
    }
    // And the same call is where the latch is CLEARED, which is the other half of the
    // same argument: this is the one round trip pollOnce() makes every turn, before
    // anything else, so a stat that answered is the cheapest and narrowest proof the link
    // is there — and without it a latch set by a call that did not fail (readAt() below)
    // would sit unseen until some later, unrelated stat failure fired it as a dropped
    // link. See SshSessionHealth.h.
    d->noteAlive();
    out.valid = true;
    out.size = static_cast<qint64>(attrs.filesize);
    out.mtime = static_cast<qint64>(attrs.mtime);
    return out;
}

SshSession::Attrs SshSession::statHandle() const
{
    Attrs out;
    // Mode::Exec has no handle to stat, and must not pretend otherwise: reporting the
    // path's attributes here would make the two agree by construction and silently
    // defeat the rotation check that compares them. An ExecOnly session has no handle
    // either, and is named separately for statPath()'s reason — the answer is the same,
    // the diagnostic is not.
    if (d->notForExecOnly("statHandle"))
        return out;
    if (d->mode == Mode::Exec || !d->file)
        return out;
    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    if (libssh2_sftp_fstat_ex(d->file, &attrs, 0) != 0) {
        d->noteSessionError();
        return out;
    }
    out.valid = true;
    out.size = static_cast<qint64>(attrs.filesize);
    out.mtime = static_cast<qint64>(attrs.mtime);
    return out;
}

bool SshSession::runScript(
    const QString &command,
    const std::function<void(const QByteArray &bytes, bool isStdErr)> &onChunk,
    int *exitCode, QString *error)
{
    // NO MODE BRANCH, alone among the operations on this class. An exec channel needs the
    // session and nothing else, so a server that does SFTP perfectly well runs a restart
    // script exactly the way one that refused it does — the fallback and this are two uses
    // of the same facility rather than two paths through one.
    return d->runScriptStreaming(command, onChunk, exitCode, error);
}

qint64 SshSession::readAt(qint64 offset, char *buffer, qint64 length, QString *error,
                          ReadPattern pattern)
{
    if (length <= 0)
        return 0;
    // -1 AND A REASON, never the 0 the exec branch below would answer with no file open:
    // 0 from here means end of file, so an ExecOnly session let through would look
    // to the fetcher like a log that is simply empty — the exact silence that made a
    // `head` without `-c` open an empty tab and never say why (§6.3.1).
    if (d->notForExecOnly("readAt")) {
        if (error)
            *error = execOnlyRefusal();
        return -1;
    }
    if (d->mode == Mode::Exec) {
        if (!d->exec || !d->exec->hasFile())
            return 0;
        return pattern == ReadPattern::Isolated
                   ? d->execReadOnce(offset, buffer, length, error)
                   : d->execRead(offset, buffer, length, error);
    }
    if (!d->file)
        return 0;

    // Only when libssh2 is not already standing where we want it (Impl::filePos). On the
    // ordinary path — fetchForward() asking for the next chunk after the one it just got —
    // this is skipped, and the handle's read-ahead carries across the call instead of being
    // flushed by a seek to the position it had already reached.
    if (offset != d->filePos) {
        libssh2_sftp_seek64(d->file, static_cast<libssh2_uint64_t>(offset));
        d->filePos = offset;
    }

    qint64 total = 0;
    while (total < length) {
        const ssize_t n = libssh2_sftp_read(d->file, buffer + total,
                                            static_cast<size_t>(length - total));
        if (n == 0)
            break; // EOF: the remote file has no more bytes right now
        if (n < 0) {
            // libssh2 returns the code here rather than leaving it in the session, and
            // this is the read the tail loop lives on: a link that drops mid-fetch is
            // condemned now, so the next poll reconnects instead of reporting the log as
            // unreadable for ever.
            //
            // ONLY WHEN NOTHING ARRIVED, though, which is exactly the case the return
            // below calls a failure. A partial read is handed back as a POSITIVE count and
            // SshFetcher::fetchForward() treats it as an ordinary short read — it writes
            // the bytes, advances and asks again — so latching here would condemn a
            // session on a call its caller counted as success, silently, with the
            // misdiagnosis surfacing arbitrarily later on some unrelated stat failure.
            // Nothing is lost by waiting: if the link really has gone, the very next
            // libssh2_sftp_read returns the same code with nothing read, and this branch
            // latches then.
            if (total == 0)
                d->noteError(int(n));
            // An error is the one moment libssh2's cursor stops being something that can be
            // reasoned about from here — a partial read may have advanced it, and a failure
            // inside the read-ahead machinery need not have advanced it by what was handed
            // back. So it goes back to "unknown" and the next call seeks, which costs one
            // round trip on a path that has just failed and is the only answer that cannot
            // put the following chunk in the spool at the wrong offset.
            d->filePos = Impl::kFilePosUnknown;
            if (error) {
                *error = sessionError(d->session, Tr::tr("Reading %1 from %2 failed")
                                                      .arg(d->location.path, d->location.host));
            }
            return total > 0 ? total : -1;
        }
        total += n;
        d->filePos += n;
    }
    return total;
}

} // namespace loftail
