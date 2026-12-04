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

#include "RotationRecovery.h"
#include "RotationScheme.h"

#include <QByteArray>
#include <QString>

#include <optional>

namespace loftail {

// What a SPOOLED fetcher needs to continue a log across a rotation rather than start it
// over (SPEC.md §3, ARCHITECTURE.md §6.3). The decision about which far file holds the old
// log's unread tail is RotationRecovery's; this is the part both spooled transports — SSH
// and the consoles — would otherwise each write for themselves: reading the witness back
// out of loftail's own spool, and appending what was recovered to it.

// How long the OLD file must have been quiet before it is read for the last time. Measured
// in ELAPSED time, never in polls (M13's rule for the vanish grace, and the same reason):
// a writer under logrotate's `create` goes on writing to the renamed file until it is told
// to reopen, and how many polls fit in that gap depends on the poll rate, not on the writer.
constexpr qint64 kRotationQuiesceMs = 2000;

// How many bytes before the far end of what is held a continuous fetch re-reads and checks
// before it appends anything. Append-only is what continuous mode IS, so a rotation the
// size and handle signals missed can no longer be healed by a later rescan — it would be
// the new file's bytes spliced onto the old file's at the old file's offset. 64 bytes read
// from where the next read starts anyway cost no round trip.
constexpr qint64 kRotationOverlapBytes = 64;

// The scheme `address` is continued under, or nullopt for None and for a template that
// does not parse (which Preferences has already said is refused). Read on EVERY ask rather
// than latched, so a scheme changed in Preferences reaches an open tab at its next rotation.
std::optional<RotationScheme> continuousRotationFor(const QString &address);

// Bytes [from, to) of a spool file, or fewer if it is shorter.
QByteArray spoolRange(const QString &spoolPath, qint64 from, qint64 to);

// Append `bytes` to a spool file and flush. False when either fails.
bool appendToSpool(const QString &spoolPath, const QByteArray &bytes);

// The overlap witness for the segment that begins at spool offset `segmentStart` and ends
// at `committed`: its last RecoveryRequest::kWitnessBytes, or all of it if shorter.
QByteArray segmentWitness(const QString &spoolPath, qint64 segmentStart, qint64 committed);

// One line for the diagnostic log saying how a rotation was joined.
QString describeJoin(const QString &address, const RecoveryResult &result);

} // namespace loftail
