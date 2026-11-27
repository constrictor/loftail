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

#include "TimeDisplay.h"

#include <QDateTime>
#include <QTimeZone>
#include <QtGlobal>

namespace loftail {

class Document;

// What a typed time MEANS: the terms the timestamp column is showing (SPEC.md §4, §6).
// A time a person types — a filter bound, a jump target — is asked for in whatever
// terms the column reads in, and these are the conversions between those terms and an
// instant (UTC epoch ms, invariant #10). They were AxisEditor's own until Go to Time
// needed the same answers; they live here so that two surfaces asking the user for a
// time cannot come to read the same digits as two different instants.
//
// Pure, QtCore only. A caller that must survive the document's mode moving under it
// (AxisEditor, which re-renders exactly when the two disagree) captures the three
// values itself and passes them in rather than asking the Document each time.
namespace TimeTerms {

// Whether the editor for this mode is a count of seconds rather than a date and time.
// TimeDisplay::SincePrevious is DELIBERATELY not one of them although its column reads
// as seconds: those seconds are an interval between two rows, and a typed time is one
// instant — there is no baseline that would turn a typed "2.5" into one. So a gap
// column keeps the wall-clock editors.
bool rendersSeconds(TimeDisplay mode);

// The instant the seconds count from: 0 for epoch seconds, the SELECTED run's baseline
// for RunSeconds (the first run's with "All runs" showing, which is what the topmost
// row counts from), and 0 for every wall-clock mode, which never asks.
qint64 secondsBaseMs(const Document &doc);

double secondsOf(qint64 utcMs, qint64 baseMs);
qint64 instantOfSeconds(double seconds, qint64 baseMs);

// `utcMs` rendered as display-zone WALL CLOCK with the zone then dropped — which is
// what a QDateTimeEdit has to be handed: it converts whatever it is given to its own
// spec, so a zoned value would shift the digits by the machine's own offset on any
// machine whose zone is not the display zone, the normal case for another host's log.
QDateTime wallClockOf(qint64 utcMs, const QTimeZone &zone);

// The inverse: zone-less digits read in `zone`.
qint64 instantOfWallClock(const QDateTime &wallClock, const QTimeZone &zone);

} // namespace TimeTerms
} // namespace loftail
