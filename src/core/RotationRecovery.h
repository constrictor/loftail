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

#include "RotationScheme.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

namespace loftail {

// Reading files that are NOT the log, on whichever machine the log is on — the one
// question rotation recovery has to ask of a transport (ARCHITECTURE.md §6.2). A local
// folder, an SFTP session, an exec channel and a serial console each answer it their own
// way; the decision about WHICH file to read and whether to believe it is made once,
// above all four, in recoverRotatedTail().
class FarFileOps
{
public:
    virtual ~FarFileOps() = default;
    // The bare entry names in `dir`, or nullopt when it cannot be listed.
    virtual std::optional<QStringList> listDir(const QString &dir) = 0;
    // Bytes [offset, offset + length) of `path` — fewer where the file ends sooner —
    // or nullopt when the file is not there or cannot be read.
    virtual std::optional<QByteArray> readRange(const QString &path, qint64 offset,
                                                qint64 length) = 0;
    // The whole of `path`, refused (nullopt) past `cap` bytes. For a compressed candidate,
    // which has to be expanded from its start to reach the remainder at all.
    virtual std::optional<QByteArray> readWhole(const QString &path, qint64 cap) = 0;
};

// Expands one compressed stream (.gz/.bz2/.xz/.zst) into memory, refusing past `cap`
// bytes of OUTPUT. LOCALLY, always: expanding on the far end (`gzip -dc | tail`) would
// spend the observed machine's CPU in proportion to the whole rotated file every time,
// which invariant #5 rules out for the same reason SSH compression is off by default.
using Expander = std::function<std::optional<QByteArray>(const QByteArray &compressed,
                                                         qint64 cap, QString *why)>;

// The libarchive-backed expander, or an empty function in a build without libarchive —
// in which case a compressed rotated file becomes a gap and says why.
Expander defaultExpander();

struct RecoveryRequest
{
    // The log's path in the far end's own spelling ('/'-separated).
    QString logPath;
    // Where, in the OLD file, what loftail already holds ends.
    qint64 consumed = 0;
    // The bytes loftail holds immediately before `consumed` — the OVERLAP WITNESS. A
    // candidate is believed only if it holds exactly these bytes at exactly that place.
    // The END of what was read rather than the file's head, because a head is very often
    // a banner every rotation of the log shares, while the last few kilobytes carry
    // timestamps no other file has.
    QByteArray witness;
    // The largest remainder worth reading. Past it the rotation is a gap rather than a
    // read with no bound on the paint of a tab somebody is waiting on.
    qint64 maxBytes = kDefaultMaxBytes;

    static constexpr qint64 kWitnessBytes = 4096;
    static constexpr qint64 kDefaultMaxBytes = 256LL * 1024 * 1024;
};

struct RecoveryResult
{
    enum class Outcome {
        Recovered,    // a candidate verified; `remainder` is what the old file had past consumed
        NothingSeen,  // loftail held none of the old file, so there is nothing to verify
        NotFound,     // no candidate verified (or none exists)
        CannotExpand, // the only candidates were compressed and nothing here can expand them
        TooLarge,     // a candidate verified but its remainder is past maxBytes
    };
    Outcome outcome = Outcome::NotFound;
    QByteArray remainder;
    QString source;   // the path the remainder was read from
    QString detail;   // a sentence for the diagnostic log
    // A candidate NEWER than the one that verified was there and did not verify: the log
    // rotated more than once between two looks at it, and the files in between are not
    // read (SPEC.md §3). The remainder is still genuine; the join is still a gap.
    bool missedNewer = false;

    // Whether the join is clean — nothing between the two files is missing.
    bool isClean() const
    {
        return (outcome == Outcome::Recovered && !missedNewer) || outcome == Outcome::NothingSeen;
    }
};

// Find the file `scheme` says the log was rotated to, check it IS the file loftail was
// reading, and return what it holds past `consumed`. One read per candidate does both:
// the candidate is read from `consumed - witness.size()`, and only if those first bytes
// equal the witness is the rest believed.
RecoveryResult recoverRotatedTail(const RotationScheme &scheme, const RecoveryRequest &request,
                                  FarFileOps &ops, const Expander &expand = defaultExpander());

} // namespace loftail
