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

#include <QLocale>
#include <QString>

namespace loftail {

// The Qt date-time format string DateStyle::Locale renders a wall-clock timestamp in
// (SPEC.md §4): the locale's SHORT date format with a two-digit year widened to four, a
// space, and its LONG time format with
// every zone token taken out and, when withMillis, the locale's decimal separator and
// `zzz` put straight after the seconds.
//
// Long rather than short time because a short time format drops the seconds in most
// locales and a log is read to the second. The zone tokens (`t` … `tttt`) are removed
// because the zone is already the column's MODE (TimeDisplay) and a zone name per row
// is forty columns of repetition — together with the whitespace that separated them, so
// en_US's `h:mm:ss AP t` becomes `h:mm:ss.zzz AP` and not `h:mm:ss.zzz AP `. Quoted
// literal text is kept verbatim and never mistaken for a token. Pure string work over a
// QLocale, so it is testable with no system locale configured.
QString localeDateTimeFormat(const QLocale &locale, bool withMillis);

} // namespace loftail
