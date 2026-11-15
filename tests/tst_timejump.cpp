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

#include "Record.h"
#include "RecordIndex.h"
#include "TimeJump.h"
#include "TimeTerms.h"

using namespace loftail;

// Go to Time's two pure halves (SPEC.md §5): which row a time names, and what typed
// digits mean in each of the time column's terms. No QApplication — the scan is the part
// that has to be right on a ten-million-record log, and it is integers over an index.
class TestTimeJump : public QObject
{
    Q_OBJECT

    static RecordIndex indexOf(const QVector<qint64> &stamps)
    {
        RecordIndex idx;
        for (qint64 ts : stamps) {
            Record r{};
            r.timestamp = ts;
            r.lineCount = 1;
            idx.records.append(r);
        }
        idx.rebuildBlockSums();
        return idx;
    }

private slots:
    // File order is not time order. The answer is the first row IN VIEW ORDER whose time
    // is at or after the target, and a binary search over this sequence does not find it:
    // std::lower_bound for 250 probes row 3 (200), goes right, and answers row 4 (360),
    // where row 1 (300) comes first — and for 350 it answers row 4 again, where row 2
    // (500) does. Both expectations below fail against a lower_bound.
    void theFirstRowInViewOrderAtOrAfterTheTimeIsTheAnswerEvenOutOfOrder()
    {
        const RecordIndex idx = indexOf({100, 300, 500, 200, 360, 400});
        QCOMPARE(firstViewRowAtOrAfter(idx, 250), 1);
        QCOMPARE(firstViewRowAtOrAfter(idx, 350), 2);
        QCOMPARE(firstViewRowAtOrAfter(idx, 500), 2);
        QCOMPARE(firstViewRowAtOrAfter(idx, 300), 1);
    }

    void aRowWhoseDateDidNotParseIsNeverTheAnswer()
    {
        const RecordIndex idx = indexOf({Record::kNoTimestamp, 100, Record::kNoTimestamp, 200});
        // Even for the smallest possible target, which kNoTimestamp would otherwise equal.
        QCOMPARE(firstViewRowAtOrAfter(idx, std::numeric_limits<qint64>::min()), 1);
        QCOMPARE(firstViewRowAtOrAfter(idx, 150), 3);
        QCOMPARE(lastTimestampedViewRow(idx), 3);
        QCOMPARE(lastTimestampedViewRow(indexOf({200, Record::kNoTimestamp})), 0);
    }

    void aTimeBeforeTheStartIsTheFirstRowAndOnePastTheEndIsNone()
    {
        const RecordIndex idx = indexOf({100, 200, 300});
        QCOMPARE(firstViewRowAtOrAfter(idx, 0), 0);
        QCOMPARE(firstViewRowAtOrAfter(idx, 301), -1);
        QCOMPARE(lastTimestampedViewRow(idx), 2);
    }

    void aViewWithNoTimeAtAllHasNoAnswer()
    {
        QCOMPARE(firstViewRowAtOrAfter(indexOf({}), 0), -1);
        QCOMPARE(lastTimestampedViewRow(indexOf({})), -1);
        const RecordIndex none = indexOf({Record::kNoTimestamp, Record::kNoTimestamp});
        QCOMPARE(firstViewRowAtOrAfter(none, 0), -1);
        QCOMPARE(lastTimestampedViewRow(none), -1);
    }

    // The gap column reads as seconds and is NOT asked for in seconds: a gap is an
    // interval and a typed time is an instant.
    void onlyTheTwoInstantSecondsModesAreAskedForInSeconds()
    {
        QVERIFY(TimeTerms::rendersSeconds(TimeDisplay::EpochSeconds));
        QVERIFY(TimeTerms::rendersSeconds(TimeDisplay::RunSeconds));
        QVERIFY(!TimeTerms::rendersSeconds(TimeDisplay::SincePrevious));
        QVERIFY(!TimeTerms::rendersSeconds(TimeDisplay::AsWritten));
        QVERIFY(!TimeTerms::rendersSeconds(TimeDisplay::LocalTime));
        QVERIFY(!TimeTerms::rendersSeconds(TimeDisplay::Utc));
    }

    void secondsAndWallClockBothRoundTripToTheSameInstant()
    {
        const qint64 at = 1784631601234; // 2026-07-21, with milliseconds
        for (const qint64 base : {qint64(0), qint64(1784631000000)}) {
            QCOMPARE(TimeTerms::instantOfSeconds(TimeTerms::secondsOf(at, base), base), at);
        }
        for (const QTimeZone &zone : {QTimeZone::utc(), QTimeZone(QByteArray("Europe/Kyiv")),
                                      QTimeZone(QByteArray("America/New_York"))}) {
            if (!zone.isValid())
                continue;
            const QDateTime digits = TimeTerms::wallClockOf(at, zone);
            QCOMPARE(TimeTerms::instantOfWallClock(digits, zone), at);
        }
        // And the digits ARE the zone's wall clock: 16:00:01 in UTC is 19:00:01 in Kyiv
        // in July. A zone-carrying value handed to an editor would show the machine's.
        const QTimeZone kyiv(QByteArray("Europe/Kyiv"));
        if (kyiv.isValid())
            QCOMPARE(TimeTerms::wallClockOf(1784649601000, kyiv).time(), QTime(19, 0, 1));
    }
};

QTEST_APPLESS_MAIN(TestTimeJump)
#include "tst_timejump.moc"
