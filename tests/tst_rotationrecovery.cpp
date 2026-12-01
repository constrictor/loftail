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

#include "RotationRecovery.h"

#if defined(LOFTAIL_HAVE_ARCHIVE)
#include "ArchiveFixtures.h"
#endif

using namespace loftail;

namespace {

// A far end made of a hash: what each path holds, and what each folder lists. Every
// transport's FarFileOps answers exactly these three questions, so the decision above
// them — which file to read and whether to believe it — is tested once, here.
class FakeOps final : public FarFileOps
{
public:
    QHash<QString, QByteArray> files;
    QHash<QString, QStringList> dirs;
    int wholeReads = 0;

    std::optional<QStringList> listDir(const QString &dir) override
    {
        if (!dirs.contains(dir))
            return std::nullopt;
        return dirs.value(dir);
    }
    std::optional<QByteArray> readRange(const QString &path, qint64 offset, qint64 length) override
    {
        if (!files.contains(path))
            return std::nullopt;
        return files.value(path).mid(offset, length);
    }
    std::optional<QByteArray> readWhole(const QString &path, qint64 cap) override
    {
        ++wholeReads;
        if (!files.contains(path) || files.value(path).size() > cap)
            return std::nullopt;
        return files.value(path);
    }
};

QByteArray lines(int from, int to)
{
    QByteArray out;
    for (int i = from; i < to; ++i)
        out += "2026-12-01 10:00:" + QByteArray::number(i).rightJustified(2, '0')
               + " [main] INFO a - line " + QByteArray::number(i) + "\n";
    return out;
}

RecoveryRequest requestFor(const QByteArray &held, const QString &logPath = QStringLiteral("/v/app.log"))
{
    RecoveryRequest r;
    r.logPath = logPath;
    r.consumed = held.size();
    r.witness = held.right(RecoveryRequest::kWitnessBytes);
    return r;
}

RotationScheme scheme(const char *t)
{
    return *RotationScheme::parse(QString::fromUtf8(t));
}

} // namespace

class TestRotationRecovery : public QObject
{
    Q_OBJECT

private slots:
    void theRotatedFilesUnreadTailIsRecovered();
    void aFileThatDoesNotHoldWhatWasReadIsNotBelieved();
    void aFileThatWasNeverReadHasNothingToRecover();
    void aRotatedFileReadToItsEndRecoversNothingAndIsStillClean();
    void aDatedSchemeListsTheFolderAndTriesNewestFirst();
    void aRotationMissedInBetweenIsAGapEvenWhenAnOlderFileVerifies();
    void aRemainderPastTheCapIsAGapNotARead();
    void aCompressedRotatedFileIsExpandedHere();
    void anUnreadableFolderIsAGapAndSaysWhich();
};

void TestRotationRecovery::theRotatedFilesUnreadTailIsRecovered()
{
    const QByteArray held = lines(0, 200); // far more than the witness
    const QByteArray unread = lines(200, 210);
    FakeOps ops;
    ops.files.insert(QStringLiteral("/v/app.log.1"), held + unread);
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.1"), requestFor(held), ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::Recovered);
    QVERIFY(r.isClean());
    QCOMPARE(r.remainder, unread);
    QCOMPARE(r.source, QStringLiteral("/v/app.log.1"));
    // An exact template is found by name: nothing was listed and nothing read whole.
    QCOMPARE(ops.wholeReads, 0);
}

// The overlap witness is the END of what was read, not the file's head: two rotations of
// one log commonly share a banner, and a file that starts identically but holds
// different records past the banner is not the old file.
void TestRotationRecovery::aFileThatDoesNotHoldWhatWasReadIsNotBelieved()
{
    const QByteArray banner = "=== app 1.2 starting ===\n";
    const QByteArray held = banner + lines(0, 20);
    FakeOps ops;
    ops.files.insert(QStringLiteral("/v/app.log.1"), banner + lines(50, 80));
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.1"), requestFor(held), ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::NotFound);
    QVERIFY(!r.isClean());
    QVERIFY(r.remainder.isEmpty());
}

void TestRotationRecovery::aFileThatWasNeverReadHasNothingToRecover()
{
    FakeOps ops;
    ops.files.insert(QStringLiteral("/v/app.log.1"), lines(0, 5));
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.1"), requestFor({}), ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::NothingSeen);
    QVERIFY(r.isClean());
    QVERIFY(r.remainder.isEmpty());
}

void TestRotationRecovery::aRotatedFileReadToItsEndRecoversNothingAndIsStillClean()
{
    const QByteArray held = lines(0, 30);
    FakeOps ops;
    ops.files.insert(QStringLiteral("/v/app.log.1"), held);
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.1"), requestFor(held), ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::Recovered);
    QVERIFY(r.isClean());
    QVERIFY(r.remainder.isEmpty());
}

void TestRotationRecovery::aDatedSchemeListsTheFolderAndTriesNewestFirst()
{
    const QByteArray held = lines(0, 40);
    FakeOps ops;
    ops.dirs.insert(QStringLiteral("/v"), {QStringLiteral("app.log"),
                                           QStringLiteral("app.log.2026-11-30"),
                                           QStringLiteral("app.log.2026-12-01")});
    ops.files.insert(QStringLiteral("/v/app.log.2026-11-30"), lines(90, 99));
    ops.files.insert(QStringLiteral("/v/app.log.2026-12-01"), held + lines(40, 42));
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.%Y-%m-%d"), requestFor(held), ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::Recovered);
    QVERIFY(r.isClean());
    QCOMPARE(r.source, QStringLiteral("/v/app.log.2026-12-01"));
    QCOMPARE(r.remainder, lines(40, 42));
}

// Two rotations between one look and the next: the newest rotated file is not the one
// loftail was reading, an older one is. Its remainder is genuine, but the newer file in
// between is not read, so the join must not claim to be clean.
void TestRotationRecovery::aRotationMissedInBetweenIsAGapEvenWhenAnOlderFileVerifies()
{
    const QByteArray held = lines(0, 40);
    FakeOps ops;
    ops.dirs.insert(QStringLiteral("/v"), {QStringLiteral("app.log.2026-11-30"),
                                           QStringLiteral("app.log.2026-12-01")});
    ops.files.insert(QStringLiteral("/v/app.log.2026-11-30"), held + lines(40, 41));
    ops.files.insert(QStringLiteral("/v/app.log.2026-12-01"), lines(60, 70));
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.%Y-%m-%d"), requestFor(held), ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::Recovered);
    QVERIFY(r.missedNewer);
    QVERIFY(!r.isClean());
    QCOMPARE(r.remainder, lines(40, 41));
}

void TestRotationRecovery::aRemainderPastTheCapIsAGapNotARead()
{
    const QByteArray held = lines(0, 10);
    FakeOps ops;
    ops.files.insert(QStringLiteral("/v/app.log.1"), held + lines(10, 60));
    RecoveryRequest req = requestFor(held);
    req.maxBytes = 100;
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.1"), req, ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::TooLarge);
    QVERIFY(!r.isClean());
    QVERIFY(r.remainder.isEmpty());
}

// logrotate's `compress` without `delaycompress`: the old file is already app.log.1.gz
// by the time loftail looks. It is expanded HERE, never on the far end.
void TestRotationRecovery::aCompressedRotatedFileIsExpandedHere()
{
    const QByteArray held = lines(0, 120);
    const QByteArray unread = lines(120, 125);
#if defined(LOFTAIL_HAVE_ARCHIVE)
    FakeOps ops;
    ops.files.insert(QStringLiteral("/v/app.log.1.gz"), fixtures::gzipBytes(held + unread));
    const RecoveryResult r = recoverRotatedTail(scheme("{name}.1"), requestFor(held), ops);
    QCOMPARE(r.outcome, RecoveryResult::Outcome::Recovered);
    QVERIFY(r.isClean());
    QCOMPARE(r.remainder, unread);
    QCOMPARE(r.source, QStringLiteral("/v/app.log.1.gz"));
#endif
    // With no way to expand it — the build without libarchive — it is a gap that says
    // why, and never an attempt to read compressed bytes as log text.
    FakeOps none;
    none.files.insert(QStringLiteral("/v/app.log.1.gz"), QByteArray("\x1f\x8b not really", 13));
    const RecoveryResult g = recoverRotatedTail(scheme("{name}.1"), requestFor(held), none, Expander());
    QCOMPARE(g.outcome, RecoveryResult::Outcome::CannotExpand);
    QVERIFY(!g.isClean());
    QVERIFY(g.remainder.isEmpty());
}

void TestRotationRecovery::anUnreadableFolderIsAGapAndSaysWhich()
{
    FakeOps ops;
    const RecoveryResult r =
        recoverRotatedTail(scheme("{name}-%Y%m%d"), requestFor(lines(0, 3)), ops, {});
    QCOMPARE(r.outcome, RecoveryResult::Outcome::NotFound);
    QVERIFY(r.detail.contains(QStringLiteral("/v")));
}

QTEST_APPLESS_MAIN(TestRotationRecovery)
#include "tst_rotationrecovery.moc"
