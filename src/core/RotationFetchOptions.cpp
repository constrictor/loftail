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

} // namespace

void setRotationTemplate(const QString &address, const QString &templ)
{
    const std::scoped_lock lock(templatesMutex());
    if (templ.trimmed().isEmpty())
        templates().remove(address);
    else
        templates().insert(address, templ.trimmed());
}

QString rotationTemplate(const QString &address)
{
    const std::scoped_lock lock(templatesMutex());
    return templates().value(address);
}

void clearRotationTemplates()
{
    const std::scoped_lock lock(templatesMutex());
    templates().clear();
}

} // namespace loftail
