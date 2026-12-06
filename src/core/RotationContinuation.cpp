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

#include "RotationContinuation.h"

#include "RotationFetchOptions.h"

#include <QFile>

namespace loftail {

std::optional<RotationScheme> continuousRotationFor(const QString &address)
{
    const QString templ = rotationTemplate(address);
    if (templ.isEmpty())
        return std::nullopt;
    auto scheme = RotationScheme::parse(templ);
    if (!scheme || scheme->isNone())
        return std::nullopt;
    return scheme;
}

QByteArray spoolRange(const QString &spoolPath, qint64 from, qint64 to)
{
    if (to <= from || from < 0)
        return {};
    QFile spool(spoolPath);
    if (!spool.open(QIODevice::ReadOnly) || !spool.seek(from))
        return {};
    return spool.read(to - from);
}

bool appendToSpool(const QString &spoolPath, const QByteArray &bytes)
{
    if (bytes.isEmpty())
        return true;
    QFile spool(spoolPath);
    if (!spool.open(QIODevice::Append))
        return false;
    const bool ok = spool.write(bytes) == bytes.size() && spool.flush();
    spool.close();
    return ok;
}

QByteArray segmentWitness(const QString &spoolPath, qint64 segmentStart, qint64 committed)
{
    const qint64 from = qMax(segmentStart, committed - RecoveryRequest::kWitnessBytes);
    return spoolRange(spoolPath, from, committed);
}

QString describeJoin(const QString &address, const RecoveryResult &result)
{
    const char *how = "not found";
    switch (result.outcome) {
    case RecoveryResult::Outcome::Recovered:
        how = result.missedNewer ? "recovered, but a newer rotation was missed" : "recovered";
        break;
    case RecoveryResult::Outcome::NothingSeen:
        how = "nothing of the old file was held";
        break;
    case RecoveryResult::Outcome::NotFound:
        how = "no rotated file verified";
        break;
    case RecoveryResult::Outcome::CannotExpand:
        how = "only a compressed rotated file, and nothing here can expand it";
        break;
    case RecoveryResult::Outcome::TooLarge:
        how = "the rotated file's remainder is past the size ceiling";
        break;
    }
    QString line = QStringLiteral("rotation continued: %1 — %2, %3 bytes")
                       .arg(address, QString::fromLatin1(how))
                       .arg(result.remainder.size());
    if (!result.source.isEmpty())
        line += QStringLiteral(" from %1").arg(result.source);
    if (!result.detail.isEmpty())
        line += QStringLiteral(" (%1)").arg(result.detail);
    return line;
}

} // namespace loftail
