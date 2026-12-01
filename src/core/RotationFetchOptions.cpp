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
#include "RotationFetchOptions.h"

#include "RemoteLocation.h"

#include <QHash>

#include <mutex>

namespace loftail {
namespace {

std::mutex &templatesMutex()
{
    static std::mutex m;
    return m;
}

QHash<QString, QString> &templates()
{
    static QHash<QString, QString> store;
    return store;
}

// ONE SPELLING PER LOG. The window primes the address as it was opened, a fetcher asks with
// its parsed location's toString() — which spells the default port, `ssh://h/x` coming back
// as `ssh://h:22/x` — and a Document with its own normalized path, so all three go through
// the one normalizer, or a scheme set for a log is never found.
QString keyFor(const QString &address)
{
    return normalizeLogPath(address);
}

} // namespace

void setRotationTemplate(const QString &address, const QString &templ)
{
    const std::scoped_lock lock(templatesMutex());
    if (templ.trimmed().isEmpty())
        templates().remove(keyFor(address));
    else
        templates().insert(keyFor(address), templ.trimmed());
}

QString rotationTemplate(const QString &address)
{
    const std::scoped_lock lock(templatesMutex());
    return templates().value(keyFor(address));
}

void clearRotationTemplates()
{
    const std::scoped_lock lock(templatesMutex());
    templates().clear();
}

} // namespace loftail
