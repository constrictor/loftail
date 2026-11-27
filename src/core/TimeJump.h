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

#include <QtGlobal>

namespace loftail {

class RecordIndex;

// Go to Time (SPEC.md §5): the first row IN VIEW ORDER whose timestamp is at or after
// `targetMs`, or -1 when no row is. `view` is the table's own geometry
// (LogModel::viewGeometry()), so a filter and the run bound are already applied and a
// record filtered out is simply not a candidate.
//
// A LINEAR SCAN, DELIBERATELY NOT A BINARY SEARCH. File order is not time order —
// log4cplus appends in the order threads reach the appender, which is why the gap
// column can go negative (SPEC.md §4) — and a binary search over a sequence that is
// not monotone lands somewhere wrong with nothing on screen to say so. The scan reads
// the 32-byte records already in memory and compares integers (invariants #1, #4):
// nothing is decoded, and it runs once per gesture rather than per paint. A row whose
// date did not parse (Record::kNoTimestamp) is never an answer.
int firstViewRowAtOrAfter(const RecordIndex &view, qint64 targetMs);

// The last row in view order carrying a timestamp, or -1 when none does — where a
// target past the end lands, and the "is there any time at all here" question.
int lastTimestampedViewRow(const RecordIndex &view);

} // namespace loftail
