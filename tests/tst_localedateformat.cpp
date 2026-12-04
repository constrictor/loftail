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

// DateStyle::Locale's format string (LocaleDateFormat.h). Pure string work over a QLocale,
// so every case names its locale outright and nothing here depends on the machine's.

#include <QtTest>

#include <QDateTime>
#include <QLocale>
#include <QRegularExpression>
#include <QTimeZone>

#include "LocaleDateFormat.h"

using namespace loftail;

class TestLocaleDateFormat : public QObject
{
    Q_OBJECT
private slots:
    void everyLocaleFormatRoundTripsToTheSameInstant_data();
    void everyLocaleFormatRoundTripsToTheSameInstant();
    void aZoneTokenLeavesNoBlankBehindWhereverItSits();
    void quotedLiteralsAreNeverReadAsTokens();
    void aTwoDigitYearIsWidenedAndTheOrderKept();
    void theFractionTakesTheLocalesOwnSeparator();
};

namespace {

// The unquoted field letters of a Qt date-time format, with every quoted literal taken out
// — what the assertions below ask about, since a `t` inside 'text' is not a zone token.
QString unquoted(const QString &fmt)
{
    static const QRegularExpression quoted(QStringLiteral("'(?:[^']|'')*'"));
    QString s = fmt;
    s.remove(quoted);
    return s;
}

} // namespace

void TestLocaleDateFormat::everyLocaleFormatRoundTripsToTheSameInstant_data()
{
    QTest::addColumn<QString>("locale");
    QTest::addColumn<bool>("withMillis");
    for (const char *name : { "en_US", "en_GB", "de_DE", "uk_UA", "ja_JP", "fr_CA",
                              "zh_CN", "ar_EG", "C" }) {
        QTest::addRow("%s", name) << QString::fromLatin1(name) << false;
        QTest::addRow("%s ms", name) << QString::fromLatin1(name) << true;
    }
}

// The property the column depends on: what is drawn names exactly the instant stored, to
// the millisecond where the file has them and to the second where it does not — year
// included, which is what the widening of `yy` is for (`05.07.26` reads back as 1926).
void TestLocaleDateFormat::everyLocaleFormatRoundTripsToTheSameInstant()
{
    QFETCH(QString, locale);
    QFETCH(bool, withMillis);
    const QLocale loc(locale);
    const QString fmt = localeDateTimeFormat(loc, withMillis);
    const QString fields = unquoted(fmt);

    QVERIFY2(!fields.contains(u't'), qPrintable(fmt));      // no zone name per row
    QVERIFY2(fields.contains(QLatin1String("ss")), qPrintable(fmt));
    QCOMPARE(fields.contains(QLatin1String("zzz")), withMillis);
    QCOMPARE(fmt, fmt.trimmed());

    const QDateTime at(QDate(2026, 7, 5), QTime(14, 3, 5, withMillis ? 123 : 0),
                       QTimeZone::utc());
    const QString shown = loc.toString(at, fmt);
    QDateTime back = loc.toDateTime(shown, fmt);
    QVERIFY2(back.isValid(), qPrintable(fmt + QLatin1String(" -> ") + shown));
    back.setTimeZone(QTimeZone::utc());
    QCOMPARE(back, at);
}

void TestLocaleDateFormat::aZoneTokenLeavesNoBlankBehindWhereverItSits()
{
    // en_US closes on its zone (`h:mm:ss AP t`), zh_CN opens on it (`t HH:mm:ss`).
    // How en_US spells the rest is CLDR's and moves with the Qt build: 6.4 writes
    // `h:mm:ss AP`, 6.8 writes `h:mm:ss<U+202F>Ap` (a narrow no-break space and the
    // locale's own AM/PM case). So the case asserts the property — the zone and the blank
    // that set it apart are gone, the AM/PM marker is not — never one CLDR's spelling.
    const QString us = localeDateTimeFormat(QLocale(QStringLiteral("en_US")), false);
    QVERIFY2(!us.endsWith(u't'), qPrintable(us));
    QCOMPARE(us, us.trimmed()); // trimmed() counts U+202F as a blank
    QVERIFY2(us.endsWith(QLatin1String("ap"), Qt::CaseInsensitive), qPrintable(us));
    const QString cn = localeDateTimeFormat(QLocale(QStringLiteral("zh_CN")), false);
    QVERIFY2(!cn.contains(QLatin1String("  ")), qPrintable(cn));
    QVERIFY2(cn.endsWith(QLatin1String("HH:mm:ss")), qPrintable(cn));
}

void TestLocaleDateFormat::quotedLiteralsAreNeverReadAsTokens()
{
    // fr_CA spells its units out as quoted literals — `HH 'h' mm 'min' ss 's' t` — so the
    // fraction must land after the SECONDS field, before the quoted 's', and the `t` in
    // nothing quoted may be taken for a zone.
    const QString fmt = localeDateTimeFormat(QLocale(QStringLiteral("fr_CA")), true);
    QVERIFY2(fmt.contains(QLatin1String("'min'")), qPrintable(fmt));
    QVERIFY2(fmt.endsWith(QLatin1String("ss','zzz 's'")), qPrintable(fmt));
}

void TestLocaleDateFormat::aTwoDigitYearIsWidenedAndTheOrderKept()
{
    const QLocale us(QStringLiteral("en_US"));
    QCOMPARE(us.dateFormat(QLocale::ShortFormat), QStringLiteral("M/d/yy")); // the premise
    const QString fmt = localeDateTimeFormat(us, false);
    QVERIFY2(fmt.startsWith(QLatin1String("M/d/yyyy ")), qPrintable(fmt));
}

void TestLocaleDateFormat::theFractionTakesTheLocalesOwnSeparator()
{
    const QDateTime at(QDate(2026, 7, 5), QTime(14, 3, 5, 123), QTimeZone::utc());
    const QLocale de(QStringLiteral("de_DE"));
    QCOMPARE(de.toString(at, localeDateTimeFormat(de, true)),
             QStringLiteral("05.07.2026 14:03:05,123"));
    const QLocale gb(QStringLiteral("en_GB"));
    QCOMPARE(gb.toString(at, localeDateTimeFormat(gb, true)),
             QStringLiteral("05/07/2026 14:03:05.123"));
}

QTEST_GUILESS_MAIN(TestLocaleDateFormat)
#include "tst_localedateformat.moc"
