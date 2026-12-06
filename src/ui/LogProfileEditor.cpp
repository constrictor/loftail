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

#include "LogProfileEditor.h"

#include "FormatEditor.h"
#include "RotationScheme.h"
#include "Fonts.h"
#include "SectionBox.h"
#include "SerialProfileStore.h"
#include "UiColors.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QSignalBlocker>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QVBoxLayout>

namespace loftail {

namespace {
// Each combo row carries its enum value in item data rather than relying on the row
// index, so a value added to either enum cannot silently re-point every stored node
// one row along — the trap the priority combo records.
void addTimeDisplayItems(QComboBox *c)
{
    c->addItem(QObject::tr("As written in the file"), int(TimeDisplay::AsWritten));
    c->addItem(QObject::tr("Local time"), int(TimeDisplay::LocalTime));
    c->addItem(QObject::tr("UTC"), int(TimeDisplay::Utc));
    c->addItem(QObject::tr("Seconds since the epoch"), int(TimeDisplay::EpochSeconds));
    c->addItem(QObject::tr("Seconds from run start"), int(TimeDisplay::RunSeconds));
    c->addItem(QObject::tr("Seconds since the previous record"),
               int(TimeDisplay::SincePrevious));
}

void addDateStyleItems(QComboBox *c)
{
    c->addItem(QObject::tr("As written in the file"), int(DateStyle::AsInFile));
    c->addItem(QObject::tr("System locale"), int(DateStyle::Locale));
}

void addWrapItems(QComboBox *c)
{
    c->addItem(QObject::tr("Off"), int(WrapMode::Off));
    c->addItem(QObject::tr("Selected record only"), int(WrapMode::SelectedRecordOnly));
    c->addItem(QObject::tr("Always on"), int(WrapMode::AlwaysOn));
}

void selectData(QComboBox *c, int value)
{
    const int row = c->findData(value);
    c->setCurrentIndex(row >= 0 ? row : 0);
}

// The same for a combo whose data is a NAME rather than an enumerator. Falls back to row 0,
// which for the serial preset combo is the built-in defaults — the value an unconfigured log
// inherits, so a name with nothing behind it reads as "not configured" rather than as nothing.
void selectData(QComboBox *c, const QString &value)
{
    const int row = c->findData(value);
    c->setCurrentIndex(row >= 0 ? row : 0);
}
} // namespace

LogProfileEditor::LogProfileEditor(QWidget *parent)
    : QWidget(parent)
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);

    m_format = new FormatEditor(this);
    m_format->setObjectName(QStringLiteral("formatEditor")); // findChild, for tests
    root->addWidget(m_format, 1);

    auto *runBox = new SectionBox(tr("Run splitting"), this);
    runBox->setObjectName(QStringLiteral("profileRunGroup")); // findChild, for tests
    runBox->setFlat(true);
    runBox->setTitleDivider(true);
    auto *runForm = new QFormLayout(runBox);

    m_runStart = new QLineEdit(runBox);
    m_runStart->setObjectName(QStringLiteral("profileRunStartPattern")); // findChild, for tests
    m_runStart->setPlaceholderText(tr("Leave empty for no run splitting"));
    // Not "starts at" (which reads as an offset or a time, with no object) and not
    // "starts with": the pattern is matched against the WHOLE line, anywhere in it, so
    // the line that begins a run typically starts with a timestamp instead. The line is
    // the thing that matches. The Runs pane has no field of its own and opens this one.
    runForm->addRow(tr("New run at lines matching:"), m_runStart);

    auto *flags = new QHBoxLayout;
    m_runRegex = new QCheckBox(tr("Regular expression"), runBox);
    m_runRegex->setObjectName(QStringLiteral("profileRunStartRegex")); // findChild, for tests
    m_runCase = new QCheckBox(tr("Case sensitive"), runBox);
    m_runCase->setObjectName(QStringLiteral("profileRunStartCase")); // findChild, for tests
    flags->addWidget(m_runRegex);
    flags->addWidget(m_runCase);
    flags->addStretch();
    runForm->addRow(QString(), flags);
    root->addWidget(runBox);

    auto *viewBox = new SectionBox(tr("Display"), this);
    viewBox->setObjectName(QStringLiteral("profileDisplayGroup")); // findChild, for tests
    viewBox->setFlat(true);
    viewBox->setTitleDivider(true);
    auto *viewForm = new QFormLayout(viewBox);

    m_timeDisplay = new QComboBox(viewBox);
    m_timeDisplay->setObjectName(QStringLiteral("profileTimeDisplay")); // findChild, for tests
    addTimeDisplayItems(m_timeDisplay);
    viewForm->addRow(tr("Timestamps:"), m_timeDisplay);

    m_dateStyle = new QComboBox(viewBox);
    m_dateStyle->setObjectName(QStringLiteral("profileDateStyle")); // findChild, for tests
    addDateStyleItems(m_dateStyle);
    m_dateStyle->setToolTip(tr("The format a date is shown in when timestamps are shown "
                               "as written, in local time or in UTC: the log file's own, "
                               "or this computer's regional format."));
    viewForm->addRow(tr("Dates:"), m_dateStyle);
    // A seconds mode shows a number rather than a date, so the format has nothing to act
    // on there — greyed, as the header menu's two entries are, and still saved as set.
    const auto syncDateStyle = [this]() {
        const auto mode = static_cast<TimeDisplay>(m_timeDisplay->currentData().toInt());
        m_dateStyle->setEnabled(mode == TimeDisplay::AsWritten
                                || mode == TimeDisplay::LocalTime
                                || mode == TimeDisplay::Utc);
    };
    connect(m_timeDisplay, &QComboBox::currentIndexChanged, this, syncDateStyle);
    syncDateStyle();

    m_wrap = new QComboBox(viewBox);
    m_wrap->setObjectName(QStringLiteral("profileWrapMode")); // findChild, for tests
    addWrapItems(m_wrap);
    // Say what it IS, because it is the one setting here that a view can then override:
    // the node seeds a new view and the view owns its mode from then on (invariant #7).
    m_wrap->setToolTip(tr("The line wrapping a newly opened view of this log starts in. "
                          "View ▸ Line Wrap still changes the view in front of you."));
    viewForm->addRow(tr("Line wrap:"), m_wrap);
    root->addWidget(viewBox);

    // Where the log's config file is (SPEC.md §4). Its own section rather than a row in
    // one of the three above, because it is not a property of the log's FORMAT, not part
    // of run splitting and not a display choice: it names a different file entirely.
    auto *configBox = new SectionBox(tr("Configuration file"), this);
    configBox->setObjectName(QStringLiteral("profileConfigGroup")); // findChild, for tests
    configBox->setFlat(true);
    configBox->setTitleDivider(true);
    auto *configForm = new QFormLayout(configBox);

    m_configPath = new QLineEdit(configBox);
    m_configPath->setObjectName(QStringLiteral("profileConfigPath")); // findChild, for tests
    m_configPath->setPlaceholderText(tr("Leave empty to be asked for one"));
    // Say what a RELATIVE path is relative to, because that is the whole reason this
    // setting is worth having above the per-log level and it is not guessable: one
    // pattern node saying `../conf/log4cplus.properties` resolves against each matching
    // log's own directory, so it names a different file for each of them.
    m_configPath->setToolTip(tr("The file that says which subsystems this application "
                                "logs at which priority. A relative path is resolved "
                                "against the log's own directory, so one entry here can "
                                "serve every log a pattern matches. The config file is "
                                "always on the same machine as the log."));
    configForm->addRow(tr("Path:"), m_configPath);
    root->addWidget(configBox);

    // The script that restarts the application writing this log (SPEC.md §4). Its own
    // section for the reason the config path has one, and more so: this is not a property
    // of the log's format, not run splitting and not a display choice — it names an
    // ACTION on another program.
    auto *restartBox = new SectionBox(tr("Restart script"), this);
    restartBox->setObjectName(QStringLiteral("profileRestartGroup")); // findChild, for tests
    restartBox->setFlat(true);
    restartBox->setTitleDivider(true);
    auto *restartLayout = new QVBoxLayout(restartBox);

    m_restartScript = new QPlainTextEdit(restartBox);
    m_restartScript->setObjectName(QStringLiteral("profileRestartScript")); // findChild
    // A QPlainTextEdit, not a QTextEdit: rich text would let a pasted script arrive with
    // formatting and, worse, with smart quotes — which a shell reads as ordinary
    // characters and then cannot find a command called `“systemctl”`.
    m_restartScript->setFont(monospaceFont()); // it is code
    // Tab must LEAVE the field. In a dialog the alternative is a control the keyboard
    // cannot get out of, and a tab is not something a shell script needs to contain.
    m_restartScript->setTabChangesFocus(true);
    m_restartScript->setPlaceholderText(tr("Leave empty for no restart script"));
    ensureReadablePlaceholder(m_restartScript);
    // FIXED, and modest. The dialog's right-hand panel has no scroll area of its own and
    // the format editor above already takes the stretch, so a field that grew with its
    // content would push the format preview off the bottom of the dialog.
    m_restartScript->setFixedHeight(6 * m_restartScript->fontMetrics().lineSpacing()
                                    + 2 * m_restartScript->frameWidth() + 8);
    m_restartScript->setToolTip(
        tr("A shell script that restarts the application writing this log. It is run as a "
           "whole by your default shell — on the remote machine for an ssh:// log, and on "
           "the machine holding the container for an archived one.\n\n"
           "It is given LOGFILE, this log's path on the machine the script runs on; and "
           "for an archived log ARCHIVE and MEMBER, the container's path and the log's "
           "path inside it. Write them $LOGFILE, and %LOGFILE% on Windows.\n\n"
           "A script that leaves a program running in the background should redirect its "
           "output — mycmd >/dev/null 2>&1 & — or loftail goes on waiting for it."));
    restartLayout->addWidget(m_restartScript);
    root->addWidget(restartBox);

    // Which serial preset a log on a device is read with (SPEC.md §3). Its own section for the
    // reason the two above have one, and it is a NAME rather than the settings themselves: the
    // whole point of a preset is that it is not bound to a device, so one `serial://*` pattern
    // can say "every board of ours is a Linux box" while one device's row overrides it.
    auto *serialBox = new SectionBox(tr("Serial settings"), this);
    serialBox->setObjectName(QStringLiteral("profileSerialGroup")); // findChild, for tests
    serialBox->setFlat(true);
    serialBox->setTitleDivider(true);
    auto *serialForm = new QFormLayout(serialBox);

    m_serialProfile = new QComboBox(serialBox);
    m_serialProfile->setObjectName(QStringLiteral("profileSerialPreset")); // findChild
    m_serialProfile->setEditable(false);
    m_serialProfile->setToolTip(tr("How to talk to a device over its serial console: the line "
                                   "settings, the login sequence, the commands to run after "
                                   "signing in, and what a reboot looks like. A preset is not "
                                   "bound to a device, so one entry here can serve every "
                                   "serial log a pattern matches."));
    serialForm->addRow(tr("Preset:"), m_serialProfile);
    root->addWidget(serialBox);
    refreshSerialPresets();

    // What the log is called once rotated out (SPEC.md §3, §4). EDITABLE, because the
    // presets are the common schemes and not all of them: what is typed is a name
    // template, and the note under it says what that template finds or why it is
    // refused. Each preset row's TEXT is its template — what is stored, and what the
    // user edits from — and its prose name is the row's tooltip, so choosing a preset
    // and then adjusting it is one gesture rather than two.
    auto *rotationBox = new SectionBox(tr("Rotation"), this);
    rotationBox->setObjectName(QStringLiteral("profileRotationGroup")); // findChild
    rotationBox->setFlat(true);
    rotationBox->setTitleDivider(true);
    auto *rotationForm = new QFormLayout(rotationBox);
    m_rotation = new QComboBox(rotationBox);
    m_rotation->setObjectName(QStringLiteral("profileRotation")); // findChild
    m_rotation->setEditable(true);
    m_rotation->setInsertPolicy(QComboBox::NoInsert);
    m_rotation->addItem(tr("None"), QString());
    m_rotation->setItemData(0, tr("A rotation clears the log and reads the new file from the top."),
                            Qt::ToolTipRole);
    for (const RotationScheme::Preset &preset : RotationScheme::presets()) {
        m_rotation->addItem(preset.templ, preset.templ);
        m_rotation->setItemData(m_rotation->count() - 1, preset.label, Qt::ToolTipRole);
    }
    m_rotation->setToolTip(
        tr("What this log is called once it has been rotated out, so that a rotation "
           "while it is open keeps the old records and continues with the new file.\n\n"
           "{name} is the log's file name, {stem} and {ext} the parts either side of its "
           "last dot, and %Y %m %d %H %M %S a date. A compressed copy (.gz, .bz2, .xz, "
           ".zst) is found as well. A folder may be named too: ../archive/{name}.1"));
    rotationForm->addRow(tr("Rotated file:"), m_rotation);
    m_rotationNote = new QLabel(rotationBox);
    m_rotationNote->setObjectName(QStringLiteral("profileRotationNote")); // findChild
    m_rotationNote->setWordWrap(true);
    m_rotationNote->setForegroundRole(QPalette::PlaceholderText);
    rotationForm->addRow(QString(), m_rotationNote);
    root->addWidget(rotationBox);
    connect(m_rotation, &QComboBox::editTextChanged, this, &LogProfileEditor::updateRotationNote);
    updateRotationNote();
}

void LogProfileEditor::updateRotationNote()
{
    const QString text = m_rotation->currentText().trimmed();
    if (text.isEmpty() || text == m_rotation->itemText(0)) {
        m_rotationNote->setText(
            tr("A rotation clears the log and reads the new file from the top."));
        return;
    }
    QString why;
    const std::optional<RotationScheme> scheme = RotationScheme::parse(text, &why);
    if (!scheme) {
        m_rotationNote->setText(tr("Not usable: %1").arg(why));
        return;
    }
    const QString example = QStringLiteral("/logs/app.log");
    const QString where = scheme->isExact()
        ? scheme->exactPathFor(example).mid(QStringLiteral("/logs/").size())
        : tr("the newest file in %1 named like %2")
              .arg(scheme->directoryFor(example) == QLatin1String("/logs")
                       ? tr("the log's folder")
                       : scheme->directoryFor(example), text);
    m_rotationNote->setText(
        tr("A rotation keeps the old records and continues below them. For app.log, the "
           "rotated file is %1, or a compressed copy of it.").arg(where));
}

void LogProfileEditor::refreshSerialPresets()
{
    // REBUILT RATHER THAN CACHED, because the presets live in their own file that the Serial
    // Settings dialog rewrites — and this combo is on screen at the same time. Read once here
    // and the list goes stale the moment somebody adds a preset.
    const QString chosen = m_serialProfile->currentData().toString();
    const QSignalBlocker block(m_serialProfile);
    m_serialProfile->clear();
    // The first entry is the DEFAULTS and carries an empty name, which is what an unconfigured
    // log inherits — "none" would read as "do not open a serial log", which it does not mean.
    m_serialProfile->addItem(tr("Built-in defaults (115200 8N1)"), QString());
    const SerialProfileStore store(SerialProfileStore::defaultDir());
    for (const SerialProfile &preset : store.presets())
        m_serialProfile->addItem(preset.name, preset.name);
    selectData(m_serialProfile, chosen);
}

void LogProfileEditor::setSample(const QByteArray &sample)
{
    m_format->setSample(sample);
}

void LogProfileEditor::setPreviewCaption(const QString &text)
{
    m_format->setPreviewCaption(text);
}

void LogProfileEditor::setSampleBelongsHere(bool own)
{
    m_format->setSampleBelongsHere(own);
}

void LogProfileEditor::setProfile(const LogProfile &p)
{
    // FormatEditor stashes the fields it does not own and hands them back; seeding it
    // with the whole struct is what keeps that stash correct even though the controls
    // for those fields are below rather than inside it.
    m_format->setSettings(p.format);
    m_runStart->setText(p.format.runStartPattern);
    m_runRegex->setChecked(p.format.runStartIsRegex);
    m_runCase->setChecked(p.format.runStartCaseSensitive);
    selectData(m_timeDisplay, int(p.format.timeDisplay));
    selectData(m_dateStyle, int(p.format.dateStyle));
    selectData(m_wrap, int(p.wrapMode));
    m_configPath->setText(p.configPath);
    m_restartScript->setPlainText(p.restartScript);
    refreshSerialPresets();
    // A NAME THAT IS NOT IN THE STORE IS KEPT RATHER THAN DISCARDED. The two files are
    // independently editable, so a preset renamed or a settings file copied from another machine
    // leaves a name with nothing behind it — and silently resetting the field to the defaults
    // would make that edit vanish the next time anybody opened Preferences.
    if (!p.serialProfile.isEmpty() && m_serialProfile->findData(p.serialProfile) < 0)
        m_serialProfile->addItem(tr("%1 (not configured)").arg(p.serialProfile), p.serialProfile);
    selectData(m_serialProfile, p.serialProfile);
    // A template that is not one of the presets is shown as typed, which is the whole
    // reason the combo is editable.
    const int row = m_rotation->findData(p.rotation);
    if (row >= 0)
        m_rotation->setCurrentIndex(row);
    else
        m_rotation->setEditText(p.rotation);
    updateRotationNote();
}

QWidget *LogProfileEditor::runStartField() const
{
    return m_runStart;
}

LogProfile LogProfileEditor::profile() const
{
    LogProfile p;
    // FIRST — settings() builds a fresh struct, so everything this editor owns is
    // written over the top of it and never before.
    p.format = m_format->settings();
    p.format.runStartPattern = m_runStart->text();
    p.format.runStartIsRegex = m_runRegex->isChecked();
    p.format.runStartCaseSensitive = m_runCase->isChecked();
    p.format.timeDisplay =
        static_cast<TimeDisplay>(m_timeDisplay->currentData().toInt());
    p.format.dateStyle = static_cast<DateStyle>(m_dateStyle->currentData().toInt());
    p.wrapMode = static_cast<WrapMode>(m_wrap->currentData().toInt());
    p.configPath = m_configPath->text().trimmed();
    // TRIMMED AT THE ENDS ONLY, and the trim is load-bearing rather than tidy: a stray
    // trailing newline is a difference from what the log inherits, and a difference is
    // what gives a log a per-log record of its own — so without it, merely looking at a
    // log in Preferences would leave an entry behind saying nothing. The interior is
    // untouched, because a script's blank lines and indentation are the script's.
    p.restartScript = m_restartScript->toPlainText()
                          .replace(QLatin1String("\r\n"), QLatin1String("\n"))
                          .trimmed();
    p.serialProfile = m_serialProfile->currentData().toString();
    // currentText() and NOT currentData(): data follows a chosen row and not what was
    // typed over it. Trimmed at the ends for the restart script's reason — a stray space
    // is a difference from what the log inherits, which would leave a per-log entry
    // behind for a log the user merely looked at. Row 0's text is the word None.
    const QString rotation = m_rotation->currentText().trimmed();
    p.rotation = rotation == m_rotation->itemText(0) ? QString() : rotation;
    return p;
}

} // namespace loftail
