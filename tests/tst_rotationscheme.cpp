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

#include "RotationScheme.h"

using namespace loftail;

// What a rotated-out log is called, as the Rotation setting spells it (SPEC.md §4). Pure
// string work: no file is touched, so every answer here is the same on every platform.
class TestRotationScheme : public QObject
{
    Q_OBJECT

private slots:
    void anEmptyTemplateIsNone();
    void everyPresetParses();
    void aNumberedTemplateIsExactAndNeedsNoListing();
    void stemAndExtSplitAtTheLastDot();
    void aFolderInTheTemplateIsResolvedAgainstTheLogsOwn();
    void aDatedTemplateFindsItsCandidatesNewestFirst();
    void aCompressedCandidateFollowsThePlainOneOfTheSameDate();
    void theLogItselfIsNeverACandidate();
    void compositeCodesMeanWhatTheyExpandTo();
    void badTemplatesAreRefusedWithAReason_data();
    void badTemplatesAreRefusedWithAReason();
};

void TestRotationScheme::anEmptyTemplateIsNone()
{
    const auto s = RotationScheme::parse(QStringLiteral("   "));
    QVERIFY(s.has_value());
    QVERIFY(s->isNone());
    QVERIFY(s->exactPathFor(QStringLiteral("/var/log/app.log")).isEmpty());
}

void TestRotationScheme::everyPresetParses()
{
    const QList<RotationScheme::Preset> presets = RotationScheme::presets();
    QVERIFY(presets.size() >= 5);
    for (const RotationScheme::Preset &p : presets) {
        QString why;
        const auto s = RotationScheme::parse(p.templ, &why);
        QVERIFY2(s.has_value(), qPrintable(p.templ + QStringLiteral(": ") + why));
        QVERIFY(!s->isNone());
        // A preset's label is prose and must never be what is stored.
        QVERIFY(p.label != p.templ);
    }
}

void TestRotationScheme::aNumberedTemplateIsExactAndNeedsNoListing()
{
    const auto s = RotationScheme::parse(QStringLiteral("{name}.1"));
    QVERIFY(s && s->isExact());
    QCOMPARE(s->exactPathFor(QStringLiteral("/var/log/app.log")), QStringLiteral("/var/log/app.log.1"));
    QCOMPARE(s->directoryFor(QStringLiteral("/var/log/app.log")), QStringLiteral("/var/log"));
    // A log with no folder in its spelling (a far end's relative path) stays relative.
    QCOMPARE(s->exactPathFor(QStringLiteral("app.log")), QStringLiteral("./app.log.1"));
}

void TestRotationScheme::stemAndExtSplitAtTheLastDot()
{
    const auto s = RotationScheme::parse(QStringLiteral("{stem}.old{ext}"));
    QVERIFY(s && s->isExact());
    QCOMPARE(s->exactPathFor(QStringLiteral("/l/app.audit.log")), QStringLiteral("/l/app.audit.old.log"));
    // No dot: the stem is the whole name and the extension is empty.
    QCOMPARE(s->exactPathFor(QStringLiteral("/l/messages")), QStringLiteral("/l/messages.old"));
}

// logrotate's `olddir`: the rotated file lives in another folder, named relative to the
// log's own unless the template starts at the root.
void TestRotationScheme::aFolderInTheTemplateIsResolvedAgainstTheLogsOwn()
{
    const auto rel = RotationScheme::parse(QStringLiteral("../archive/{name}.1"));
    QVERIFY(rel);
    QCOMPARE(rel->exactPathFor(QStringLiteral("/srv/app/logs/app.log")),
             QStringLiteral("/srv/app/archive/app.log.1"));
    const auto abs = RotationScheme::parse(QStringLiteral("/var/old/{name}-%Y%m%d"));
    QVERIFY(abs && !abs->isExact());
    QCOMPARE(abs->directoryFor(QStringLiteral("/srv/app/logs/app.log")), QStringLiteral("/var/old"));
}

void TestRotationScheme::aDatedTemplateFindsItsCandidatesNewestFirst()
{
    const auto s = RotationScheme::parse(QStringLiteral("{name}.%Y-%m-%d"));
    QVERIFY(s && !s->isExact());
    const QStringList entries = {
        QStringLiteral("app.log.2026-11-30"), QStringLiteral("other.log.2026-12-02"),
        QStringLiteral("app.log.2026-12-01"), QStringLiteral("app.log.2025-12-31"),
        QStringLiteral("app.log.2026-12-1"),  // not the template's shape
        QStringLiteral("app.log"),
    };
    QCOMPARE(s->candidatesFor(QStringLiteral("/v/app.log"), entries),
             (QStringList{QStringLiteral("/v/app.log.2026-12-01"),
                          QStringLiteral("/v/app.log.2026-11-30"),
                          QStringLiteral("/v/app.log.2025-12-31")}));

    // Newest by the DATE the name spells, not by how the name sorts: a day-first
    // template sorts wrongly as text and must still come out newest first.
    const auto dmy = RotationScheme::parse(QStringLiteral("{name}.%d.%m.%Y"));
    QVERIFY(dmy);
    QCOMPARE(dmy->candidatesFor(QStringLiteral("/v/app.log"),
                                {QStringLiteral("app.log.31.01.2026"),
                                 QStringLiteral("app.log.01.12.2026")}),
             (QStringList{QStringLiteral("/v/app.log.01.12.2026"),
                          QStringLiteral("/v/app.log.31.01.2026")}));
}

void TestRotationScheme::aCompressedCandidateFollowsThePlainOneOfTheSameDate()
{
    const auto s = RotationScheme::parse(QStringLiteral("{name}-%Y%m%d"));
    QVERIFY(s);
    QCOMPARE(s->candidatesFor(QStringLiteral("/v/app.log"),
                              {QStringLiteral("app.log-20261130.gz"),
                               QStringLiteral("app.log-20261201.gz"),
                               QStringLiteral("app.log-20261201")}),
             (QStringList{QStringLiteral("/v/app.log-20261201"),
                          QStringLiteral("/v/app.log-20261201.gz"),
                          QStringLiteral("/v/app.log-20261130.gz")}));
    QVERIFY(RotationScheme::isCompressedName(QStringLiteral("/v/app.log-20261201.ZST")));
    QVERIFY(!RotationScheme::isCompressedName(QStringLiteral("/v/app.log-20261201")));
}

void TestRotationScheme::theLogItselfIsNeverACandidate()
{
    const auto s = RotationScheme::parse(QStringLiteral("{stem}%Y{ext}"));
    QVERIFY(s);
    // `app.log` would never match a four-digit year anyway; a log NAMED like a rotation
    // is the case that matters, and the open log itself must still be skipped.
    QCOMPARE(s->candidatesFor(QStringLiteral("/v/app2026.log"),
                              {QStringLiteral("app2026.log")}),
             QStringList());
}

void TestRotationScheme::compositeCodesMeanWhatTheyExpandTo()
{
    const auto f = RotationScheme::parse(QStringLiteral("{name}.%F"));
    QVERIFY(f);
    QCOMPARE(f->candidatesFor(QStringLiteral("/v/a.log"), {QStringLiteral("a.log.2026-12-01")}),
             QStringList{QStringLiteral("/v/a.log.2026-12-01")});
}

void TestRotationScheme::badTemplatesAreRefusedWithAReason_data()
{
    QTest::addColumn<QString>("templ");
    QTest::newRow("unknown placeholder") << QStringLiteral("{base}.1");
    QTest::newRow("unclosed placeholder") << QStringLiteral("{name.1");
    QTest::newRow("lone percent") << QStringLiteral("{name}.%");
    QTest::newRow("unknown code") << QStringLiteral("{name}.%Q");
    QTest::newRow("date in a folder") << QStringLiteral("%Y/{name}");
    QTest::newRow("no name after slash") << QStringLiteral("old/");
    QTest::newRow("the log itself") << QStringLiteral("{name}");
}

void TestRotationScheme::badTemplatesAreRefusedWithAReason()
{
    QFETCH(QString, templ);
    QString why;
    QVERIFY(!RotationScheme::parse(templ, &why).has_value());
    QVERIFY2(!why.isEmpty(), qPrintable(templ));
}

QTEST_APPLESS_MAIN(TestRotationScheme)
#include "tst_rotationscheme.moc"
