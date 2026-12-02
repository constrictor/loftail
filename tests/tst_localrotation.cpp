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

// A LOCAL log continued across its rotations (SPEC.md §3, ChainedLogSource.h): renamed with
// a new file, renamed with the new file late, copied and truncated, copied to a compressed
// name, and truncated with nothing to recover from — each against a real file on disk, a real
// Document and a real LiveController, ticked by hand.
//
// A binary of its own rather than cases in tst_tail: tst_tail passing UNALTERED is the
// evidence that a log with no rotation scheme behaves exactly as it always has.

#include <QtTest>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include "Document.h"
#include "LiveController.h"
#include "LogModel.h"
#include "LogSource.h"
#include "RotationFetchOptions.h"

#if defined(LOFTAIL_HAVE_ARCHIVE)
#include "ArchiveFixtures.h"
#endif

using namespace loftail;

class TestLocalRotation : public QObject
{
    Q_OBJECT

private:
    static constexpr auto kPattern = "%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n";
    QTemporaryDir m_dir;
    int           m_case = 0;

    static QByteArray rec(int sec, const QByteArray &msg)
    {
        return "2026-07-21 00:00:" + QByteArray::number(sec).rightJustified(2, '0')
            + ",000 [t0] INFO  logger.a - " + msg + '\n';
    }

    static bool write(const QString &path, const QByteArray &bytes,
                      QIODevice::OpenMode mode = QIODevice::WriteOnly | QIODevice::Truncate)
    {
        QFile f(path);
        if (!f.open(mode))
            return false;
        return f.write(bytes) == bytes.size() && f.flush();
    }

    QString freshLog()
    {
        const QString dir = m_dir.filePath(QStringLiteral("case-%1").arg(++m_case));
        QDir().mkpath(dir);
        return dir + QStringLiteral("/app.log");
    }

    // Tick until `done`, the way the watch does — but by hand, so nothing about the case
    // depends on a filesystem watcher firing.
    template <typename F>
    static bool tickUntil(LiveController &live, F done, int ms = 10000)
    {
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < ms) {
            live.checkNow();
            if (done())
                return true;
            QTest::qWait(50);
        }
        return done();
    }

    static QString messageOf(const Document &doc, LogModel &model, int row)
    {
        Q_UNUSED(doc);
        const int msgCol = model.columnCount() - 1;
        return model.data(model.index(row, msgCol), Qt::DisplayRole).toString();
    }

    // Whether this process still holds `path` open — the question invariant #5 asks of a
    // rotated-out file. Read off /proc, which names a deleted file "(deleted)".
    static bool processHolds(const QString &path)
    {
        const QDir fds(QStringLiteral("/proc/self/fd"));
        if (!fds.exists())
            return false;
        const QString canonical = QFileInfo(path).absoluteFilePath();
        for (const QString &fd : fds.entryList(QDir::NoDotAndDotDot | QDir::AllEntries | QDir::System)) {
            const QString target = QFile::symLinkTarget(fds.filePath(fd));
            if (target.startsWith(canonical))
                return true;
        }
        return false;
    }

private slots:
    void initTestCase() { QVERIFY(m_dir.isValid()); }
    void cleanup() { clearRotationTemplates(); }

    // THE BASELINE: with no scheme, a rename rotation rescans and keeps only the new file.
    void withNoSchemeARotationIsTheRescanItAlwaysWas()
    {
        const QString path = freshLog();
        QVERIFY(write(path, rec(1, "old one") + rec(2, "old two")));
        Document doc;
        QVERIFY(doc.open(path, QString::fromLatin1(kPattern), Encoding::Utf8, QTimeZone::utc()));
        LogModel model(&doc);
        LiveController live(&doc, &model);
        live.start();
        QCOMPARE(model.rowCount(), 2);
        QVERIFY(!doc.hasRotationHistory());

        int rescans = 0;
        connect(&live, &LiveController::rescanned, &live, [&] { ++rescans; });
        QVERIFY(QFile::rename(path, path + QStringLiteral(".1")));
        QVERIFY(write(path, rec(3, "new")));
        QVERIFY(tickUntil(live, [&] { return rescans > 0; }));
        QCOMPARE(model.rowCount(), 1);
    }

    // RENAMED, with a line written to the old file after the last look: it is read through
    // the handle loftail still holds, the new file is joined on with a mark, nothing is
    // rescanned — and the old file is LET GO, which invariant #5 needs of a file logrotate is
    // about to delete.
    void aRenamedLogKeepsItsRecordsAndLetsTheOldFileGo()
    {
        const QString path = freshLog();
        setRotationTemplate(path, QStringLiteral("{name}.1"));
        const QByteArray first = rec(1, "old one") + rec(2, "old two");
        QVERIFY(write(path, first));
        Document doc;
        QVERIFY(doc.open(path, QString::fromLatin1(kPattern), Encoding::Utf8, QTimeZone::utc()));
        LogModel model(&doc);
        LiveController live(&doc, &model);
        live.start();
        QCOMPARE(model.rowCount(), 2);

        int rescans = 0;
        int continued = 0;
        connect(&live, &LiveController::rescanned, &live, [&] { ++rescans; });
        connect(&live, &LiveController::rotationContinued, &live, [&] { ++continued; });

        const QByteArray unread = rec(3, "written last");
        QVERIFY(write(path, unread, QIODevice::Append));
        QVERIFY(QFile::rename(path, path + QStringLiteral(".1")));
        QVERIFY(write(path, rec(4, "new one")));

        QVERIFY2(tickUntil(live, [&] { return continued > 0 && model.rowCount() == 4; }),
                 qPrintable(QStringLiteral("rows %1 continued %2").arg(model.rowCount())
                                .arg(continued)));
        QCOMPARE(rescans, 0);
        QCOMPARE(messageOf(doc, model, 2), QStringLiteral("written last"));
        QCOMPARE(messageOf(doc, model, 3), QStringLiteral("new one"));
        const SegmentMarks marks = doc.source()->segments();
        QCOMPARE(marks.size(), 1);
        QCOMPARE(marks.first().start, qint64(first.size() + unread.size()));
        QCOMPARE(marks.first().kind, SegmentMark::Kind::Continued);
        QVERIFY2(!processHolds(path + QStringLiteral(".1")),
                 "the rotated-out file is still held open");

        // And the NEW file is followed at its own offsets.
        QVERIFY(write(path, rec(5, "new two"), QIODevice::Append));
        QVERIFY(tickUntil(live, [&] { return model.rowCount() == 5; }));
        QCOMPARE(messageOf(doc, model, 4), QStringLiteral("new two"));
    }

    // RENAMED AND NOT RECREATED FOR LONGER THAN THE VANISH GRACE — `nocreate`, a writer that
    // opens the new file only when it next logs. The tab must not empty in the meantime.
    void aLateNewFileIsWaitedForWithoutEmptyingTheTab()
    {
        const QString path = freshLog();
        setRotationTemplate(path, QStringLiteral("{name}.1"));
        QVERIFY(write(path, rec(1, "kept")));
        Document doc;
        QVERIFY(doc.open(path, QString::fromLatin1(kPattern), Encoding::Utf8, QTimeZone::utc()));
        LogModel model(&doc);
        LiveController live(&doc, &model);
        live.setVanishGrace(300);
        live.start();

        QVERIFY(QFile::rename(path, path + QStringLiteral(".1")));
        // Past the grace and past the quiet wait, with nothing at the path.
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < 3000) {
            live.checkNow();
            QVERIFY(!doc.isWaiting());
            QCOMPARE(model.rowCount(), 1);
            QTest::qWait(100);
        }
        QVERIFY(write(path, rec(2, "arrived late")));
        QVERIFY(tickUntil(live, [&] { return model.rowCount() == 2; }));
        QCOMPARE(doc.source()->segments().size(), 1);
    }

    // COPIED AND TRUNCATED: the file loftail holds lost every byte it had, which are read back
    // out of the copy and verified before they are believed.
    void aCopiedAndTruncatedLogIsBackedByItsCopy()
    {
        const QString path = freshLog();
        setRotationTemplate(path, QStringLiteral("{name}.1"));
        QVERIFY(write(path, rec(1, "alpha") + rec(2, "beta")));
        Document doc;
        QVERIFY(doc.open(path, QString::fromLatin1(kPattern), Encoding::Utf8, QTimeZone::utc()));
        LogModel model(&doc);
        LiveController live(&doc, &model);
        live.start();
        int rescans = 0;
        connect(&live, &LiveController::rescanned, &live, [&] { ++rescans; });

        QVERIFY(write(path, rec(3, "gamma"), QIODevice::Append));
        QVERIFY(QFile::copy(path, path + QStringLiteral(".1")));
        QVERIFY(write(path, rec(4, "d")));

        QVERIFY2(tickUntil(live, [&] { return model.rowCount() == 4
                                              && !doc.source()->segments().isEmpty(); }),
                 qPrintable(QString::number(model.rowCount())));
        QCOMPARE(rescans, 0);
        QCOMPARE(messageOf(doc, model, 0), QStringLiteral("alpha"));
        QCOMPARE(messageOf(doc, model, 2), QStringLiteral("gamma"));
        QCOMPARE(messageOf(doc, model, 3), QStringLiteral("d"));
    }

    // Declared in every build and SKIPPED without libarchive, never compiled out:
    // tests/GUARDS.md names it, and guards_index fails a built binary that does not
    // report a case the index names.
    void aCompressedCopyIsExpandedToBackTheLog()
    {
#if !defined(LOFTAIL_HAVE_ARCHIVE)
        QSKIP("libarchive is not built in, so a compressed rotated copy cannot be expanded");
#else
        const QString path = freshLog();
        setRotationTemplate(path, QStringLiteral("{name}.1"));
        const QByteArray first = rec(1, "alpha");
        QVERIFY(write(path, first));
        Document doc;
        QVERIFY(doc.open(path, QString::fromLatin1(kPattern), Encoding::Utf8, QTimeZone::utc()));
        LogModel model(&doc);
        LiveController live(&doc, &model);
        live.start();

        const QByteArray whole = first + rec(2, "beta");
        QVERIFY(write(path + QStringLiteral(".1.gz"), fixtures::gzipBytes(whole)));
        QVERIFY(write(path, rec(3, "c")));
        QVERIFY(tickUntil(live, [&] { return model.rowCount() == 3; }));
        QCOMPARE(messageOf(doc, model, 1), QStringLiteral("beta"));
        QCOMPARE(doc.source()->segments().size(), 1);
#endif
    }

    // NOTHING TO RECOVER FROM: the truncation is reported as one and rescanned — but of the
    // history and the new file, so an EARLIER rotation survives it, with a gap where this
    // segment was.
    void anUnrecoverableTruncationRescansAndKeepsEarlierRotations()
    {
        const QString path = freshLog();
        setRotationTemplate(path, QStringLiteral("{name}.1"));
        QVERIFY(write(path, rec(1, "first file")));
        Document doc;
        QVERIFY(doc.open(path, QString::fromLatin1(kPattern), Encoding::Utf8, QTimeZone::utc()));
        LogModel model(&doc);
        LiveController live(&doc, &model);
        live.start();
        live.setVanishGrace(10000);
        connect(&live, &LiveController::resumeRequested, &live, [&] { doc.rescan(); });

        QVERIFY(QFile::rename(path, path + QStringLiteral(".1")));
        QVERIFY(write(path, rec(2, "second file") + rec(3, "second file more")));
        QVERIFY(tickUntil(live, [&] { return model.rowCount() == 3; }));
        QVERIFY(QFile::remove(path + QStringLiteral(".1")));

        QVector<ReloadCause> causes;
        connect(&live, &LiveController::reloaded, &live, [&](ReloadCause c) { causes.append(c); });
        QVERIFY(write(path, rec(4, "x")));
        QVERIFY2(tickUntil(live, [&] { return !causes.isEmpty() && model.rowCount() == 2; }),
                 qPrintable(QString::number(model.rowCount())));
        QVERIFY(causes.first() == ReloadCause::Truncated);
        QCOMPARE(messageOf(doc, model, 0), QStringLiteral("first file"));
        QCOMPARE(messageOf(doc, model, 1), QStringLiteral("x"));
        const SegmentMarks marks = doc.source()->segments();
        QCOMPARE(marks.size(), 2);
        QCOMPARE(marks.last().kind, SegmentMark::Kind::Gap);
    }

    // A RE-READ KEEPS THE HISTORY — a format, encoding or zone change replaces the source and
    // must not drop what rotated out — and the reset Reload asks for drops it.
    void aRereadKeepsTheHistoryAndAResetDropsIt()
    {
        const QString path = freshLog();
        setRotationTemplate(path, QStringLiteral("{name}.1"));
        QVERIFY(write(path, rec(1, "old")));
        Document doc;
        QVERIFY(doc.open(path, QString::fromLatin1(kPattern), Encoding::Utf8, QTimeZone::utc()));
        LogModel model(&doc);
        LiveController live(&doc, &model);
        live.start();
        QVERIFY(QFile::rename(path, path + QStringLiteral(".1")));
        QVERIFY(write(path, rec(2, "new")));
        QVERIFY(tickUntil(live, [&] { return model.rowCount() == 2; }));

        QVERIFY(doc.rescan());
        QCOMPARE(doc.index().records.size(), 2);
        QCOMPARE(doc.source()->segments().size(), 1);

        doc.resetRotationHistory();
        QVERIFY(doc.rescan());
        QCOMPARE(doc.index().records.size(), 1);
        QVERIFY(doc.source()->segments().isEmpty());
    }
};

int main(int argc, char *argv[])
{
    // The history lives in the spool cache, which must be this run's and not the user's.
    QTemporaryDir cacheHome;
    qputenv("XDG_CACHE_HOME", cacheHome.path().toUtf8());
    QCoreApplication app(argc, argv);
    TestLocalRotation tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "tst_localrotation.moc"
