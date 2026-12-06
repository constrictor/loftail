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

// A log CONTINUED across a rotation by a spooled fetcher (SPEC.md §3, ARCHITECTURE.md §6.3),
// end to end below the window: the telnet console fetcher, a real telnet server with a real
// /bin/sh behind it, and a real file rotated under the open log by rename, by copy-and-truncate,
// to a compressed name, and past where it was read to. The console is the transport a test can
// drive with no container — its far-file operations go through the same RotationRecovery the
// SSH fetcher's do, which tst_sshlive drives against real servers.
//
// What each case asserts is the SPOOL — the bytes the reader indexes — and the marks published
// beside it, never a status string: a continued rotation is the old file's bytes, then what the
// old file still had unread, then the new file's, with one mark where the new one begins.

#include <QtTest>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>

#include "FakeTelnetd.h"
#include "RemoteLocation.h"
#include "RotationFetchOptions.h"
#include "SerialFetchOptions.h"
#include "SerialProfile.h"
#include "SourceFetcher.h"
#include "SshPrompter.h"
#include "TelnetSession.h"

#if defined(LOFTAIL_HAVE_ARCHIVE)
#include "ArchiveFixtures.h"
#endif

using namespace loftail;
using namespace fake_telnetd;

class TestRotationContinued : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dir;
    int           m_case = 0;

    QString toolsDir()
    {
        const QString dir = m_dir.filePath(QStringLiteral("tools"));
        if (QFileInfo::exists(dir))
            return dir;
        QDir().mkpath(dir);
        for (const QString &tool : {QStringLiteral("stat"), QStringLiteral("tail"),
                                    QStringLiteral("head"), QStringLiteral("base64"),
                                    QStringLiteral("printf"), QStringLiteral("test"),
                                    QStringLiteral("ls"), QStringLiteral("wc")}) {
            for (const QString &from : {QStringLiteral("/bin/"), QStringLiteral("/usr/bin/")}) {
                if (QFileInfo::exists(from + tool)) {
                    QFile::link(from + tool, dir + u'/' + tool);
                    break;
                }
            }
        }
        QFile shim(dir + QStringLiteral("/stty"));
        if (shim.open(QIODevice::WriteOnly)) {
            shim.write("#!/bin/sh\nexit 0\n");
            shim.close();
            shim.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        }
        return dir;
    }

    // A folder of its own per case, so one case's rotated files are never another's candidates.
    QString caseDir()
    {
        const QString dir = m_dir.filePath(QStringLiteral("case-%1").arg(++m_case));
        QDir().mkpath(dir);
        return dir;
    }

    static bool write(const QString &path, const QByteArray &bytes, QIODevice::OpenMode mode)
    {
        QFile f(path);
        if (!f.open(mode))
            return false;
        return f.write(bytes) == bytes.size();
    }

    static QByteArray readAll(const QString &path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }

    static RemoteLocation locationFor(int port, const QString &logPath)
    {
        return RemoteLocation::parse(
                   QStringLiteral("telnet://root@127.0.0.1:%1%2").arg(port).arg(logPath))
            .value_or(RemoteLocation{});
    }

    static void primeOptions(const RemoteLocation &location)
    {
        SerialFetchOptions o;
        o.profile = SerialProfile::builtIn();
        o.profile.name = QStringLiteral("telnet-box");
        o.profile.promptTimeoutMs = 700;
        o.profile.attempts = 4;
        o.profile.pollMs = 200;
        setTelnetFetchOptions(location, o);
    }

    template <typename F>
    static bool waitFor(F done, int ms)
    {
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < ms) {
            if (done())
                return true;
            QTest::qWait(50);
        }
        return done();
    }

    static QString describe(const SourceFetcher &f)
    {
        const FetchStatus s = f.status();
        return QStringLiteral("state %1, generation %2, committed %3, marks %4, error \"%5\"")
            .arg(int(s.state))
            .arg(s.generation)
            .arg(s.committedSize)
            .arg(s.segments.size())
            .arg(s.error);
    }

    // A fetcher on `log`, started and caught up with `initial`.
    struct Running
    {
        std::unique_ptr<FakeTelnetd>   server;
        std::unique_ptr<SourceFetcher> fetcher;
        RemoteLocation                 location;
        quint64                        generation = 0;

        QByteArray spool() const
        {
            return readAll(fetcher->spoolPath(fetcher->status().generation));
        }
        ~Running()
        {
            if (fetcher) {
                fetcher->requestStop();
                QElapsedTimer clock;
                clock.start();
                while (!fetcher->isStopped() && clock.elapsed() < 10000)
                    QTest::qWait(20);
                fetcher.reset();
            }
            if (server)
                server->stop();
        }
    };

    std::unique_ptr<Running> startOn(const QString &log, const QByteArray &initial,
                                      const QString &rotation)
    {
        auto run = std::make_unique<Running>();
        run->server = std::make_unique<FakeTelnetd>(toolsDir(), m_dir.path());
        run->server->start();
        run->location = locationFor(run->server->port(), log);
        primeOptions(run->location);
        setRotationTemplate(run->location.toString(), rotation);
        SshCredentialCache::remember(run->location.credentialTarget(), QStringLiteral("hunter2"));

        QString error;
        run->fetcher = makeTelnetFetcher(run->location, &error);
        if (!run->fetcher) {
            qWarning("no fetcher: %s", qPrintable(error));
            return nullptr;
        }
        const QString spoolDir = m_dir.filePath(QStringLiteral("spool-%1").arg(m_case));
        QDir().mkpath(spoolDir);
        if (!run->fetcher->start(spoolDir, &error))
            return nullptr;
        SourceFetcher *f = run->fetcher.get();
        if (!waitFor([&] { return f->status().state == FetchStatus::State::Live
                                  && f->status().committedSize == initial.size(); },
                     20000)) {
            qWarning("never caught up: %s", qPrintable(describe(*f)));
            return nullptr;
        }
        run->generation = f->status().generation;
        return run;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        if (!QFileInfo::exists(QStringLiteral("/bin/sh")))
            QSKIP("no /bin/sh");
    }

    void cleanup()
    {
        TelnetSessionRegistry::instance().clear();
        clearSerialFetchOptions();
        clearRotationTemplates();
        SshCredentialCache::clear();
    }

    // THE BASELINE, and the inertness evidence in miniature: with no scheme, a rotation starts
    // the log over in a new generation holding only the new file, exactly as it always has.
    void withNoSchemeARotationStartsTheLogOver()
    {
        const QString dir = caseDir();
        const QString log = dir + QStringLiteral("/app.log");
        const QByteArray first("one\ntwo\n");
        QVERIFY(write(log, first, QIODevice::WriteOnly));
        auto run = startOn(log, first, QString());
        QVERIFY(run);

        QVERIFY(write(log, "three\n", QIODevice::Append));
        QVERIFY(QFile::rename(log, log + QStringLiteral(".1")));
        QVERIFY(write(log, "four\n", QIODevice::WriteOnly));

        SourceFetcher *f = run->fetcher.get();
        QVERIFY2(waitFor([&] { return f->status().generation > run->generation
                                      && f->status().committedSize == 5; },
                         20000),
                 qPrintable(describe(*f)));
        QCOMPARE(run->spool(), QByteArray("four\n"));
        QVERIFY(f->status().segments.isEmpty());
    }

    // RENAMED, AND WRITTEN TO JUST BEFORE IT WAS: the line that went into the old file after the
    // last poll is read back out of `app.log.1`, the new file is joined on after it, and the mark
    // sits exactly where the new file begins — all in the SAME generation, so nothing already
    // indexed moves.
    void aRenamedLogIsContinuedWithWhatItHadUnread()
    {
        const QString dir = caseDir();
        const QString log = dir + QStringLiteral("/app.log");
        const QByteArray first("one\ntwo\n");
        QVERIFY(write(log, first, QIODevice::WriteOnly));
        auto run = startOn(log, first, QStringLiteral("{name}.1"));
        QVERIFY(run);

        QVERIFY(write(log, "three\n", QIODevice::Append));
        QVERIFY(QFile::rename(log, log + QStringLiteral(".1")));
        QVERIFY(write(log, "four\n", QIODevice::WriteOnly));

        SourceFetcher *f = run->fetcher.get();
        const QByteArray want("one\ntwo\nthree\nfour\n");
        QVERIFY2(waitFor([&] { return f->status().committedSize == want.size()
                                      && !f->status().segments.isEmpty(); },
                         20000),
                 qPrintable(describe(*f)));
        QCOMPARE(f->status().generation, run->generation);
        QCOMPARE(run->spool(), want);
        const FetchStatus s = f->status();
        QCOMPARE(s.segments.size(), 1);
        QCOMPARE(s.segments.first().start, qint64(14));
        QCOMPARE(s.segments.first().kind, SegmentMark::Kind::Continued);

        // And it goes on following the NEW file, at the new file's own offsets.
        QVERIFY(write(log, "five\n", QIODevice::Append));
        QVERIFY2(waitFor([&] { return f->status().committedSize == want.size() + 5; }, 20000),
                 qPrintable(describe(*f)));
        QCOMPARE(run->spool(), want + "five\n");
        QCOMPARE(f->status().segments.size(), 1);
    }

    // COPY-AND-TRUNCATE: the path keeps its file, which shrinks, and the old bytes now exist only
    // in the copy — which is where the unread tail is found.
    void aCopiedAndTruncatedLogIsContinuedFromTheCopy()
    {
        const QString dir = caseDir();
        const QString log = dir + QStringLiteral("/app.log");
        const QByteArray first("alpha line\nbeta line\n");
        QVERIFY(write(log, first, QIODevice::WriteOnly));
        auto run = startOn(log, first, QStringLiteral("{name}.1"));
        QVERIFY(run);

        QVERIFY(write(log, "gamma line\n", QIODevice::Append));
        QVERIFY(QFile::copy(log, log + QStringLiteral(".1")));
        QVERIFY(write(log, "d\n", QIODevice::WriteOnly | QIODevice::Truncate));

        SourceFetcher *f = run->fetcher.get();
        const QByteArray want("alpha line\nbeta line\ngamma line\nd\n");
        QVERIFY2(waitFor([&] { return f->status().committedSize == want.size(); }, 20000),
                 qPrintable(describe(*f)));
        QCOMPARE(f->status().generation, run->generation);
        QCOMPARE(run->spool(), want);
        QCOMPARE(f->status().segments.size(), 1);
        QCOMPARE(f->status().segments.first().kind, SegmentMark::Kind::Continued);
    }

    // A NEW FILE ALREADY LONGER THAN THE OLD ONE WAS READ TO: no size signal fires — the file
    // grew — and only the overlap check before an append tells it is not the same file. Without
    // that check, the new file's tail is spliced onto the old file's bytes at the old offset.
    void aRotationTheSizeMissedIsCaughtByTheOverlap()
    {
        const QString dir = caseDir();
        const QString log = dir + QStringLiteral("/app.log");
        const QByteArray first("short\n");
        QVERIFY(write(log, first, QIODevice::WriteOnly));
        auto run = startOn(log, first, QStringLiteral("{name}.1"));
        QVERIFY(run);

        QVERIFY(QFile::rename(log, log + QStringLiteral(".1")));
        const QByteArray fresh("a much longer first line of the new file\n");
        QVERIFY(write(log, fresh, QIODevice::WriteOnly));

        SourceFetcher *f = run->fetcher.get();
        const QByteArray want = first + fresh;
        QVERIFY2(waitFor([&] { return !f->status().segments.isEmpty()
                                      && f->status().committedSize == want.size(); },
                         20000),
                 qPrintable(describe(*f)));
        QCOMPARE(run->spool(), want);
        QCOMPARE(f->status().segments.first().start, qint64(first.size()));
    }

    // NOTHING VERIFIES — the rotated file went somewhere the scheme does not name — so the join
    // is a GAP. The history is kept all the same: everything the spool holds is still what the
    // log said.
    void aRotatedFileThatCannotBeFoundLeavesAGapAndKeepsTheHistory()
    {
        const QString dir = caseDir();
        const QString log = dir + QStringLiteral("/app.log");
        const QByteArray first("kept\n");
        QVERIFY(write(log, first, QIODevice::WriteOnly));
        auto run = startOn(log, first, QStringLiteral("{name}.1"));
        QVERIFY(run);

        QVERIFY(QFile::rename(log, log + QStringLiteral(".elsewhere")));
        QVERIFY(write(log, "n\n", QIODevice::WriteOnly));

        SourceFetcher *f = run->fetcher.get();
        QVERIFY2(waitFor([&] { return !f->status().segments.isEmpty()
                                      && f->status().committedSize == 7; },
                         20000),
                 qPrintable(describe(*f)));
        QCOMPARE(f->status().generation, run->generation);
        QCOMPARE(run->spool(), QByteArray("kept\nn\n"));
        QCOMPARE(f->status().segments.first().kind, SegmentMark::Kind::Gap);
    }

#if defined(LOFTAIL_HAVE_ARCHIVE)
    // COMPRESSED BEFORE IT WAS LOOKED AT — logrotate's `compress` without `delaycompress` — and
    // expanded HERE, never on the device, to find the unread tail.
    void aRotatedFileThatWasCompressedIsExpandedHere()
    {
        const QString dir = caseDir();
        const QString log = dir + QStringLiteral("/app.log");
        const QByteArray first("before the rotation\n");
        QVERIFY(write(log, first, QIODevice::WriteOnly));
        auto run = startOn(log, first, QStringLiteral("{name}.1"));
        QVERIFY(run);

        const QByteArray whole = first + "written last\n";
        QVERIFY(write(log + QStringLiteral(".1.gz"), fixtures::gzipBytes(whole),
                      QIODevice::WriteOnly));
        QVERIFY(QFile::remove(log));
        QVERIFY(write(log, "after\n", QIODevice::WriteOnly));

        SourceFetcher *f = run->fetcher.get();
        const QByteArray want = whole + "after\n";
        QVERIFY2(waitFor([&] { return f->status().committedSize == want.size(); }, 20000),
                 qPrintable(describe(*f)));
        QCOMPARE(run->spool(), want);
        QCOMPARE(f->status().segments.size(), 1);
        QCOMPARE(f->status().segments.first().kind, SegmentMark::Kind::Continued);
    }
#endif

    // RELOAD STARTS FRESH: a new generation from the file as it is now, every rotation dropped.
    void aFreshStartDropsEveryRotation()
    {
        const QString dir = caseDir();
        const QString log = dir + QStringLiteral("/app.log");
        const QByteArray first("one\n");
        QVERIFY(write(log, first, QIODevice::WriteOnly));
        auto run = startOn(log, first, QStringLiteral("{name}.1"));
        QVERIFY(run);

        // A different SIZE from the old file: a console compares no heads, so a same-size
        // replacement is noticed only once it grows (SPEC.md §3), which is not this case's subject.
        QVERIFY(QFile::rename(log, log + QStringLiteral(".1")));
        QVERIFY(write(log, "second\n", QIODevice::WriteOnly));
        SourceFetcher *f = run->fetcher.get();
        QVERIFY2(waitFor([&] { return !f->status().segments.isEmpty()
                                      && f->status().committedSize == 11; },
                         20000),
                 qPrintable(describe(*f)));

        f->requestFreshGeneration();
        QVERIFY2(waitFor([&] { return f->status().generation > run->generation
                                      && f->status().committedSize == 7; },
                         20000),
                 qPrintable(describe(*f)));
        QCOMPARE(run->spool(), QByteArray("second\n"));
        QVERIFY(f->status().segments.isEmpty());
        QCOMPARE(f->status().segmentSpoolStart, qint64(0));
    }
};

QTEST_MAIN(TestRotationContinued)
#include "tst_rotationcontinued.moc"
