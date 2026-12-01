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
#include "RotationRecovery.h"

namespace loftail {

namespace {

// How many candidates a dated template tries before giving up. The newest verifies
// unless two rotations happened between one poll and the next, which is a gap anyway.
constexpr int kMaxCandidates = 8;

struct RotationRecovery
{
    Q_DECLARE_TR_FUNCTIONS(RotationRecovery)
};

} // namespace

RecoveryResult recoverRotatedTail(const RotationScheme &scheme, const RecoveryRequest &request,
                                  FarFileOps &ops, const Expander &expand)
{
    RecoveryResult result;
    if (scheme.isNone()) {
        result.detail = RotationRecovery::tr("no rotation scheme is set");
        return result;
    }
    if (request.consumed <= 0) {
        result.outcome = RecoveryResult::Outcome::NothingSeen;
        result.detail = RotationRecovery::tr("nothing of the old file had been read");
        return result;
    }

    // The witness can never be longer than what was read, and must not be empty.
    const QByteArray witness = request.witness.right(qMin<qint64>(request.witness.size(),
                                                                  request.consumed));
    const qint64 w = witness.size();
    if (w <= 0) {
        result.detail = RotationRecovery::tr("there is nothing to recognise the old file by");
        return result;
    }

    QStringList candidates;
    if (scheme.isExact()) {
        const QString plain = scheme.exactPathFor(request.logPath);
        candidates.append(plain);
        for (const QString &suffix : RotationScheme::compressedSuffixes())
            candidates.append(plain + suffix);
    } else {
        const QString dir = scheme.directoryFor(request.logPath);
        const std::optional<QStringList> entries = ops.listDir(dir);
        if (!entries) {
            result.detail = RotationRecovery::tr("the folder %1 could not be listed").arg(dir);
            return result;
        }
        candidates = scheme.candidatesFor(request.logPath, *entries);
        if (candidates.size() > kMaxCandidates)
            candidates = candidates.mid(0, kMaxCandidates);
    }

    bool sawUnexpandable = false;
    bool sawTooLarge = false;
    bool sawOther = false; // a readable candidate that was not the old file
    for (const QString &path : candidates) {
        QByteArray tail; // the candidate from consumed - w
        if (RotationScheme::isCompressedName(path)) {
            if (!expand) {
                // Only worth saying if the file is actually there.
                if (ops.readRange(path, 0, 1).has_value())
                    sawUnexpandable = true;
                continue;
            }
            const std::optional<QByteArray> packed =
                ops.readWhole(path, request.consumed + request.maxBytes);
            if (!packed)
                continue;
            QString why;
            const std::optional<QByteArray> plain =
                expand(*packed, request.consumed + request.maxBytes + 1, &why);
            if (!plain) {
                sawUnexpandable = true;
                continue;
            }
            if (plain->size() < request.consumed)
                continue;
            tail = plain->mid(request.consumed - w);
        } else {
            const std::optional<QByteArray> read =
                ops.readRange(path, request.consumed - w, w + request.maxBytes + 1);
            if (!read)
                continue;
            tail = *read;
        }
        if (tail.size() < w || QByteArrayView(tail).first(w) != QByteArrayView(witness)) {
            sawOther = true;
            continue; // not the file loftail was reading
        }
        const qint64 rest = tail.size() - w;
        if (rest > request.maxBytes) {
            sawTooLarge = true;
            result.source = path;
            continue;
        }
        result.outcome = RecoveryResult::Outcome::Recovered;
        result.missedNewer = sawOther;
        result.remainder = tail.mid(w);
        result.source = path;
        result.detail = RotationRecovery::tr("recovered %1 bytes from %2").arg(result.remainder.size()).arg(path);
        return result;
    }

    if (sawTooLarge) {
        result.outcome = RecoveryResult::Outcome::TooLarge;
        result.detail = RotationRecovery::tr("%1 holds more unread data than will be read").arg(result.source);
    } else if (sawUnexpandable) {
        result.outcome = RecoveryResult::Outcome::CannotExpand;
        result.detail = RotationRecovery::tr("the rotated file is compressed and could not be expanded here");
    } else {
        result.detail = candidates.isEmpty()
            ? RotationRecovery::tr("no file matching the rotation scheme was found")
            : RotationRecovery::tr("no file matching the rotation scheme holds what was being read");
    }
    return result;
}

} // namespace loftail
