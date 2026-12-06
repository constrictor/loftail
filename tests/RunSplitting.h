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

#include "PreferencesDialog.h"

#include <QApplication>
#include <QLineEdit>
#include <QPushButton>
#include <QTimer>
#include <QWidget>
#include <QtTest>

namespace loftail {

// SPLIT THE ACTIVE LOG INTO RUNS THE WAY A USER DOES: the Runs pane's button, which
// opens Preferences on the run-start pattern of the log in front, then the field, then
// OK. The pane used to carry an editor of its own and the window-level suites typed into
// it; the pattern lives in Preferences alone now (SPEC.md §3a), so this is the route.
//
// The button runs the dialog modally, so what fills it in has to be a timer that fires
// INSIDE that nested loop. Any OTHER modal is rejected and reported rather than left up,
// because a dialog nobody answers is a test that hangs instead of failing.
//
// `focusWasInTheField` reports whether the dialog opened with the keyboard in the run-start
// field — the button's whole promise beyond opening Preferences at all.
struct RunSplittingResult
{
    bool sawDialog = false;
    bool focusWasInTheField = false;
    QString otherModal; // class name of anything else that came up
};

inline RunSplittingResult setRunStartThroughPreferences(QWidget &window, const QString &pattern,
                                                        bool accept = true)
{
    RunSplittingResult result;
    auto *button = window.findChild<QPushButton *>(QStringLiteral("runPreferences"));
    if (!button)
        return result;

    QTimer timer;
    timer.setInterval(10);
    QObject::connect(&timer, &QTimer::timeout, [&]() {
        QWidget *modal = QApplication::activeModalWidget();
        if (!modal)
            return;
        timer.stop();
        auto *dlg = qobject_cast<PreferencesDialog *>(modal);
        if (!dlg) {
            result.otherModal = QString::fromLatin1(modal->metaObject()->className());
            modal->close();
            return;
        }
        result.sawDialog = true;
        auto *field = dlg->findChild<QLineEdit *>(QStringLiteral("profileRunStartPattern"));
        result.focusWasInTheField = field && dlg->focusWidget() == field;
        if (field && accept)
            field->setText(pattern);
        if (accept)
            dlg->accept();
        else
            dlg->reject();
    });
    timer.start();
    button->click();
    timer.stop();
    return result;
}

} // namespace loftail
