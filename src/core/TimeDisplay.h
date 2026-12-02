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

#pragma once

#include <QString>
#include <QtGlobal>

namespace loftail {

// How the timestamp column renders (SPEC.md §4). Chosen per FILE, from the Date
// column's header context menu or from Preferences' "Timestamps:" combo, both of which
// funnel through MainWindow::applySettings. The first three kinds are what the format
// editor's old "Display time zone" combo used to be, so that combo is gone and this
// enum replaced FormatSettings::displayZone.
//
// AsWritten/LocalTime/Utc render a wall-clock date in a zone derived from the kind, in
// the format DateStyle (below) picks: the file's OWN date format
// (LogFormat::impliedDateFormat.qtFormat) by default.
// EpochSeconds/RunSeconds/SincePrevious render a plain number and involve no zone at
// all: Record::timestamp is already UTC epoch ms (invariant #10), so seconds are a
// subtraction and a divide. Document::displayZone() derives to the source zone
// for those three, where it simply goes unused by the Date column.
//
// SincePrevious is the one mode whose cell depends on ANOTHER ROW rather than on this
// record plus a partition: it is the gap to the record on the row above IN THE TABLE
// ASKING, which is what makes it compose with filters (filter to one subsystem and the
// column reads that subsystem's cadence) and what keeps it meaningful in the digest
// strip, a second view over a different subset (ARCHITECTURE.md §5.1, §7.5.1).
enum class TimeDisplay : quint8 {
    AsWritten     = 0,  // the file's own format, no conversion (the default)
    LocalTime     = 1,
    Utc           = 2,
    EpochSeconds  = 3,  // seconds since the epoch; s.mmm when the format has %q
    RunSeconds    = 4,  // seconds since this record's run started; s.mmm likewise
    SincePrevious = 5,  // seconds since the previous VISIBLE record; s.mmm likewise
};

// Round-trip through a plain string for QSettings persistence. The vocabulary
// deliberately EXTENDS the legacy ZoneChoice one rather than replacing it —
// "local" and "utc" keep their old spelling — so a store written before this
// setting existed reads correctly through the legacy-key fallback in LogSettingsStore and
// SessionStore, with no mapping table.
inline QString timeDisplayToString(TimeDisplay d)
{
    switch (d) {
    case TimeDisplay::LocalTime:    return QStringLiteral("local");
    case TimeDisplay::Utc:          return QStringLiteral("utc");
    case TimeDisplay::EpochSeconds: return QStringLiteral("epochSeconds");
    case TimeDisplay::RunSeconds:   return QStringLiteral("runSeconds");
    case TimeDisplay::SincePrevious: return QStringLiteral("sincePrevious");
    case TimeDisplay::AsWritten:    break;
    }
    return QStringLiteral("asWritten");
}

// Anything unrecognized maps to AsWritten. That covers the legacy display-zone
// spellings "default" and "offset:N", which both meant "as written" for display —
// and it is also what a binary older than a mode makes of that mode's spelling, which
// is why a new value costs no schema version: an older loftail reading a store that
// names "sincePrevious" shows the column as written rather than refusing the file.
inline TimeDisplay timeDisplayFromString(const QString &s)
{
    if (s == QLatin1String("local"))
        return TimeDisplay::LocalTime;
    if (s == QLatin1String("utc"))
        return TimeDisplay::Utc;
    if (s == QLatin1String("epochSeconds"))
        return TimeDisplay::EpochSeconds;
    if (s == QLatin1String("runSeconds"))
        return TimeDisplay::RunSeconds;
    if (s == QLatin1String("sincePrevious"))
        return TimeDisplay::SincePrevious;
    return TimeDisplay::AsWritten;
}

// Which FORMAT a wall-clock timestamp mode renders in (SPEC.md §4) — the second half of
// the column's choice, independent of TimeDisplay, and meaningless for the three seconds
// modes, which render a number rather than a date.
//
// AsInFile renders the file's own date format through QDateTime::toString(), i.e. in the
// C locale. That is deliberate and must not "improve" into QLocale: the column then reads
// exactly as the file does, English month names included, which is what a reader comparing
// the table against `grep` output needs. Locale renders the reader's own locale's date and
// time format through QLocale, month names and digits included (ARCHITECTURE.md §5.1).
// Either way it is a rendering choice and nothing else: Record::timestamp is untouched and
// no conversion is added (invariant #10).
enum class DateStyle : quint8 {
    AsInFile = 0,   // the default
    Locale   = 1,
};

inline QString dateStyleToString(DateStyle d)
{
    return d == DateStyle::Locale ? QStringLiteral("locale") : QStringLiteral("asInFile");
}

// Anything unrecognized maps to AsInFile — timeDisplayFromString's rule, and for its
// reason: a value added later costs no schema version, an older binary rendering the
// column as the file writes it rather than refusing the store.
inline DateStyle dateStyleFromString(const QString &s)
{
    return s == QLatin1String("locale") ? DateStyle::Locale : DateStyle::AsInFile;
}

} // namespace loftail
