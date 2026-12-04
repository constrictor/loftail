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

#include "JumpToTimeDialog.h"

#include "TimeTerms.h"

#include <QDateTimeEdit>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>


namespace loftail {

namespace {
// What the editor's digits are counted in, said in words, because the editor alone
// cannot say it: "2.5" is seconds since the epoch in one mode and since the run started
// in another, and a date reads the same in every zone.
QString termsSentence(const JumpToTimeDialog::Terms &t)
{
    switch (t.mode) {
    case TimeDisplay::EpochSeconds:
        return JumpToTimeDialog::tr("Seconds since the epoch, as the time column shows them.");
    case TimeDisplay::RunSeconds:
        return JumpToTimeDialog::tr("Seconds from the start of the selected run, as the "
                                    "time column shows them.");
    case TimeDisplay::Utc:
        return JumpToTimeDialog::tr("A date and time in UTC, as the time column shows them.");
    case TimeDisplay::LocalTime:
        return JumpToTimeDialog::tr("A date and time in this computer's time zone, as the "
                                    "time column shows them.");
    case TimeDisplay::AsWritten:
    case TimeDisplay::SincePrevious:
        break;
    }
    // As written, and the gap column — which has no instant of its own to type, so it
    // asks in the log's own clock (TimeTerms::rendersSeconds()).
    return JumpToTimeDialog::tr("A date and time as the log writes them.");
}
} // namespace

JumpToTimeDialog::JumpToTimeDialog(const Terms &terms, qint64 initialMs, QWidget *parent)
    : QDialog(parent)
    , m_terms(terms)
{
    setObjectName(QStringLiteral("jumpToTimeDialog"));
    setWindowTitle(tr("Go to Time"));

    auto *root = new QVBoxLayout(this);
    auto *prompt = new QLabel(tr("Go to the first record at or after:"), this);
    root->addWidget(prompt);

    if (TimeTerms::rendersSeconds(terms.mode)) {
        m_seconds = new QDoubleSpinBox(this);
        m_seconds->setObjectName(QStringLiteral("jumpSecondsEdit"));
        m_seconds->setDecimals(terms.hasMillis ? 3 : 0);
        // A count of seconds has no natural bound in either direction: epoch seconds
        // are ten digits, and a time before a run's start is negative.
        m_seconds->setRange(-1e12, 1e12);
        m_seconds->setValue(TimeTerms::secondsOf(initialMs, terms.baseMs));
        m_seconds->setSuffix(tr(" s"));
        root->addWidget(m_seconds);
        prompt->setBuddy(m_seconds);
    } else {
        m_time = new QDateTimeEdit(this);
        m_time->setObjectName(QStringLiteral("jumpTimeEdit"));
        // Qt date codes, never translated (CLAUDE.md, ARCHITECTURE.md §9.1).
        m_time->setDisplayFormat(terms.hasMillis
                                     ? QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")
                                     : QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        m_time->setCalendarPopup(true);
        m_time->setDateTime(TimeTerms::wallClockOf(initialMs, terms.zone));
        root->addWidget(m_time);
        prompt->setBuddy(m_time);
    }

    auto *note = new QLabel(termsSentence(terms), this);
    note->setWordWrap(true);
    note->setForegroundRole(QPalette::PlaceholderText);
    root->addWidget(note);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("Go"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    root->addWidget(buttons);

    // The editor holds the focus with its digits selected, so typing replaces them.
    if (m_seconds) {
        m_seconds->setFocus();
        m_seconds->selectAll();
    } else {
        m_time->setFocus();
    }
}

qint64 JumpToTimeDialog::instant() const
{
    if (m_seconds)
        return TimeTerms::instantOfSeconds(m_seconds->value(), m_terms.baseMs);
    return TimeTerms::instantOfWallClock(m_time->dateTime(), m_terms.zone);
}

std::optional<qint64> JumpToTimeDialog::ask(const Terms &terms, qint64 initialMs,
                                            QWidget *parent)
{
    JumpToTimeDialog dlg(terms, initialMs, parent);
    if (dlg.exec() != QDialog::Accepted)
        return std::nullopt;
    return dlg.instant();
}

} // namespace loftail
