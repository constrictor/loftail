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

#include "TimeDisplay.h"

#include <QDialog>
#include <QTimeZone>

#include <optional>

QT_BEGIN_NAMESPACE
class QDateTimeEdit;
class QDoubleSpinBox;
QT_END_NAMESPACE

namespace loftail {

// Edit ▸ Go to Time… (SPEC.md §5): asks for one time, in the terms the timestamp column
// is showing, and answers with the instant it names (UTC epoch ms, invariant #10).
//
// It holds VALUES and does no I/O and no searching — CopyHighlightersDialog's split:
// the window owns the log, the scan and the landing; this owns one question. Which
// editor it shows is TimeTerms::rendersSeconds()'s answer, the same one the time
// axis of the Filters pane gives, so a typed time means the same instant in both.
class JumpToTimeDialog : public QDialog
{
    Q_OBJECT

public:
    struct Terms
    {
        QTimeZone   zone = QTimeZone::utc(); // Document::displayZone()
        TimeDisplay mode = TimeDisplay::AsWritten;
        qint64      baseMs = 0;              // TimeTerms::secondsBaseMs()
        bool        hasMillis = false;       // the format's %d carries milliseconds
    };

    JumpToTimeDialog(const Terms &terms, qint64 initialMs, QWidget *parent = nullptr);

    // The instant the editor names right now.
    qint64 instant() const;

    // The whole gesture: ask, and answer with the instant, or nothing on Cancel.
    static std::optional<qint64> ask(const Terms &terms, qint64 initialMs, QWidget *parent);

private:
    Terms           m_terms;
    QDateTimeEdit  *m_time = nullptr;    // the wall-clock modes, SincePrevious included
    QDoubleSpinBox *m_seconds = nullptr; // EpochSeconds and RunSeconds
};

} // namespace loftail
