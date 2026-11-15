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

#include "TimeTerms.h"

#include "Document.h"
#include "Record.h"

namespace loftail::TimeTerms {

bool rendersSeconds(TimeDisplay mode)
{
    return mode == TimeDisplay::EpochSeconds || mode == TimeDisplay::RunSeconds;
}

qint64 secondsBaseMs(const Document &doc)
{
    if (doc.timeDisplay() != TimeDisplay::RunSeconds)
        return 0; // epoch seconds, and the wall-clock modes, which never ask
    // "Seconds from run start" is per-RECORD in the column — each record counts from
    // its own run — and a typed time cannot be: it has to name one instant. The
    // selected run's baseline is the one that makes the typed digits agree with what is
    // on screen, because a run selection is already what restricts the view (SPEC.md
    // §3a). With "All runs" showing, that is the first run's baseline, which is what the
    // topmost row counts from.
    const QVector<Document::Run> &runs = doc.runs();
    const int sel = doc.selectedRun();
    const int firstRecord = (sel >= 0 && sel < runs.size()) ? runs.at(sel).startRecord : 0;
    const qint64 base = doc.runBaseTimestamp(firstRecord);
    return base == Record::kNoTimestamp ? 0 : base;
}

double secondsOf(qint64 utcMs, qint64 baseMs)
{
    return double(utcMs - baseMs) / 1000.0;
}

qint64 instantOfSeconds(double seconds, qint64 baseMs)
{
    return baseMs + qRound64(seconds * 1000.0);
}

QDateTime wallClockOf(qint64 utcMs, const QTimeZone &zone)
{
    QDateTime at = QDateTime::fromMSecsSinceEpoch(utcMs, zone);
    // Detaching the zone is spelled two ways across the supported Qt range and
    // neither spelling compiles on both: QTimeZone::LocalTime arrived in 6.5, and
    // setTimeSpec() is deprecated from 6.9. The floor is 6.4 — Ubuntu 24.04's Qt,
    // ARCHITECTURE.md §1 — so the older spelling cannot simply be kept.
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    at.setTimeZone(QTimeZone::LocalTime);
#else
    at.setTimeSpec(Qt::LocalTime);
#endif
    return at;
}

qint64 instantOfWallClock(const QDateTime &wallClock, const QTimeZone &zone)
{
    QDateTime at = wallClock;
    at.setTimeZone(zone);
    return at.toMSecsSinceEpoch();
}

} // namespace loftail::TimeTerms
