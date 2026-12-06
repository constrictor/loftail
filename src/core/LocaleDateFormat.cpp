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

#include "LocaleDateFormat.h"

#include <QList>

namespace loftail {

namespace {

// One piece of a Qt date-time format: a run of one letter (a field token such as `ss`),
// a quoted literal (kept with its quotes), or one other character.
struct Piece
{
    enum Kind { Letters, Quoted, Other } kind;
    QString text;
};

QList<Piece> tokenize(const QString &fmt)
{
    QList<Piece> out;
    for (qsizetype i = 0; i < fmt.size();) {
        const QChar c = fmt.at(i);
        if (c == u'\'') {
            // A quoted literal runs to the next unpaired quote; '' inside it is an
            // escaped quote, and '' on its own is a literal quote character.
            qsizetype j = i + 1;
            while (j < fmt.size()) {
                if (fmt.at(j) == u'\'') {
                    if (j + 1 < fmt.size() && fmt.at(j + 1) == u'\'') {
                        j += 2;
                        continue;
                    }
                    break;
                }
                ++j;
            }
            const qsizetype end = qMin(j + 1, fmt.size());
            out.append({ Piece::Quoted, fmt.mid(i, end - i) });
            i = end;
        } else if (c.isLetter() && c.unicode() < 128) {
            qsizetype j = i + 1;
            while (j < fmt.size() && fmt.at(j) == c)
                ++j;
            out.append({ Piece::Letters, fmt.mid(i, j - i) });
            i = j;
        } else {
            out.append({ Piece::Other, QString(c) });
            ++i;
        }
    }
    return out;
}

bool isBlank(const Piece &p)
{
    return p.kind == Piece::Other && p.text.at(0).isSpace();
}

QString join(const QList<Piece> &pieces)
{
    QString out;
    for (const Piece &p : pieces)
        out += p.text;
    return out;
}

// The time half: zone tokens out with the blanks that set them apart, then the fraction
// after the last seconds run.
QString timeFormat(const QLocale &locale, bool withMillis)
{
    QList<Piece> pieces = tokenize(locale.timeFormat(QLocale::LongFormat));

    for (qsizetype i = 0; i < pieces.size();) {
        const Piece &p = pieces.at(i);
        if (p.kind != Piece::Letters || p.text.at(0) != u't') {
            ++i;
            continue;
        }
        pieces.removeAt(i);
        // The blanks before it, or — where it opened the format — the ones after it.
        qsizetype from = i;
        while (from > 0 && isBlank(pieces.at(from - 1)))
            --from;
        if (from < i) {
            pieces.remove(from, i - from);
            i = from;
        } else {
            while (i < pieces.size() && isBlank(pieces.at(i)))
                pieces.removeAt(i);
        }
    }
    // Blanks left at either end by a zone token in a position the loop did not reach.
    while (!pieces.isEmpty() && isBlank(pieces.constFirst()))
        pieces.removeFirst();
    while (!pieces.isEmpty() && isBlank(pieces.constLast()))
        pieces.removeLast();

    if (withMillis) {
        bool hasFraction = false;
        qsizetype lastSeconds = -1;
        for (qsizetype i = 0; i < pieces.size(); ++i) {
            const Piece &p = pieces.at(i);
            if (p.kind != Piece::Letters)
                continue;
            if (p.text.at(0) == u'z')
                hasFraction = true;
            else if (p.text.at(0) == u's')
                lastSeconds = i;
        }
        if (!hasFraction && lastSeconds >= 0) {
            // The separator is the locale's own, QUOTED: a decimal comma is a literal to
            // the format parser either way, but quoting keeps a separator that happened
            // to be a letter from being read as a field.
            QString sep = locale.decimalPoint();
            sep.replace(u'\'', QStringLiteral("''"));
            pieces.insert(lastSeconds + 1, { Piece::Quoted, u'\'' + sep + u'\'' });
            pieces.insert(lastSeconds + 2, { Piece::Letters, QStringLiteral("zzz") });
        }
    }
    return join(pieces);
}

// The date half: the locale's short date with a two-digit year widened to four. A short
// format is the one that reads at a glance in a column (the long one spells the weekday
// and the month out), but many locales' short year is `yy` — and a log outlives a
// century boundary far more easily than a calendar does: `05.07.26` is 1926 to
// QLocale::toDateTime, and ambiguous to a reader of an archive. Field ORDER and
// separators stay the locale's, which is the part a reader actually reads by.
QString dateFormat(const QLocale &locale)
{
    QList<Piece> pieces = tokenize(locale.dateFormat(QLocale::ShortFormat));
    for (Piece &p : pieces)
        if (p.kind == Piece::Letters && p.text == QLatin1String("yy"))
            p.text = QStringLiteral("yyyy");
    return join(pieces);
}

} // namespace

QString localeDateTimeFormat(const QLocale &locale, bool withMillis)
{
    return dateFormat(locale) + u' ' + timeFormat(locale, withMillis);
}

} // namespace loftail
