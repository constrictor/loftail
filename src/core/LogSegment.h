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

#include <QVector>
#include <QtGlobal>

namespace loftail {

// Where one FILE's bytes begin inside a byte space that holds several — the joined view
// a log with a rotation scheme keeps across its rotations (SPEC.md §3, ARCHITECTURE.md
// §6.2). The first file has no mark: it starts at 0, as every log does. Each rotation
// that is continued rather than rescanned appends one.
//
// THERE ARE NO LOFTAIL-AUTHORED BYTES BETWEEN TWO FILES, and this is the whole reason a
// mark exists rather than a separator line being written into the spool. A separator
// would have to be spelled in the log's encoding (invariant #8: UTF-16 makes a newline
// two bytes, in an order only the decoder knows), would have to match or deliberately
// not match recordStartRe, and would put text into the reader's log that the writer
// never wrote. A mark instead tells the Indexer to treat its offset as a FILE START:
// whatever line is open there ends, the decoder's view of a BOM is consulted afresh, and
// the next line opens a record of its own. So no Record ever spans two files.
struct SegmentMark
{
    enum class Kind : quint8 {
        // The previous file's unread tail was recovered (or there was none to recover)
        // and the new file follows it directly.
        Continued,
        // Something between the previous file and this one could not be recovered — a
        // rotated file that would not verify, a compressed one with no way to expand it,
        // two rotations between one poll and the next. What is on either side is
        // genuine; something in between is missing, and the divider says so.
        Gap,
    };

    qint64 start = 0;  // byte offset of the new file's first byte in the joined space
    qint64 whenMs = 0; // UTC epoch ms at which the rotation was noticed (invariant #10)
    Kind kind = Kind::Continued;

    bool operator==(const SegmentMark &o) const
    {
        return start == o.start && whenMs == o.whenMs && kind == o.kind;
    }
    bool operator!=(const SegmentMark &o) const { return !(*this == o); }
};

// Sorted by `start`, strictly increasing. Append-only for the life of a source.
using SegmentMarks = QVector<SegmentMark>;

} // namespace loftail
