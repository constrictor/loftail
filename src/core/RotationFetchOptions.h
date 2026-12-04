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

#include <QString>

namespace loftail {

// THE ROTATION TEMPLATE A SPOOLED LOG IS FOLLOWED WITH, keyed by its normal address
// (SPEC.md §3, ARCHITECTURE.md §6.3). Written by the application thread — the open funnel,
// Preferences, Apply to current file — and read by a fetcher's worker thread on EVERY poll,
// which is what lets the setting be changed on an open log and take effect at its next
// rotation with no reconnect.
//
// Its own store and deliberately NOT a field of SerialFetchOptions or SshFetchOptions:
// a change to the serial options forces the console to log in again (they say how to talk
// to the device), and nothing about what a rotated file is called should cost that.
//
// Guarded by a std::mutex for SerialFetchOptions' reason: the worker reads it per poll,
// and src/core holds no QMutex (CLAUDE.md, §13.1). Values are returned BY VALUE.
void setRotationTemplate(const QString &address, const QString &templ);
QString rotationTemplate(const QString &address);
void clearRotationTemplates();

} // namespace loftail
