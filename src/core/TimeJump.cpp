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

#include "TimeJump.h"

#include "Record.h"
#include "RecordIndex.h"

namespace loftail {

int firstViewRowAtOrAfter(const RecordIndex &view, qint64 targetMs)
{
    const int n = view.recordCount();
    for (int r = 0; r < n; ++r) {
        const qint64 ts = view.records.at(r).timestamp;
        // kNoTimestamp is qint64's minimum, so it can never compare >= a real target —
        // but a target of the minimum itself would, and an unparsed line is no answer.
        if (ts != Record::kNoTimestamp && ts >= targetMs)
            return r;
    }
    return -1;
}

int lastTimestampedViewRow(const RecordIndex &view)
{
    for (int r = view.recordCount() - 1; r >= 0; --r) {
        if (view.records.at(r).timestamp != Record::kNoTimestamp)
            return r;
    }
    return -1;
}

} // namespace loftail
