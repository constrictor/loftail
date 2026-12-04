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

#include "FormatSettings.h"
#include "WrapMode.h"

#include <QJsonObject>

namespace loftail {

// Everything one node of the settings tree says about a log (SPEC.md §4): the format
// (pattern, encoding, source zone, timestamp display, run splitting) and the wrap mode
// a new view of it starts in.
//
// WHOLE-NODE VALUES, no per-field merging. The deepest matching node wins outright and
// the levels never mix — the rule the two-store arrangement this replaced already had,
// kept deliberately. A file node that differs from its pattern in one field therefore
// carries a complete copy of the rest; "Promote to Parent Pattern" in Preferences is what
// puts that copy back where it belongs.
//
// `wrapMode` sits BESIDE FormatSettings rather than inside it because MainWindow diffs
// FormatSettings to pick the cost of a change (rescan / reparse / repaint). A wrap
// change costs nothing and must not be mistaken for a format change.
struct LogProfile
{
    FormatSettings format;
    WrapMode       wrapMode = WrapMode::Off;

    // Where this log's CONFIG FILE is (SPEC.md §4) — the file that says which subsystems
    // the writing application logs at which priority. Relative to the log's OWN
    // directory, or absolute; either way it names a file on the same machine as the log.
    // Empty means "not configured", which is what makes the menu item ask for one.
    // ConfigLocation.h turns this plus the log's address into something openable.
    //
    // BESIDE FormatSettings for the same reason wrapMode is, and the reason is worth
    // restating because it is the whole of why this field is here and not one struct
    // deeper: MainWindow diffs FormatSettings to pick what a change COSTS (an encoding
    // rescan, a timestamp reparse, a repaint). Nothing about a config path changes how a
    // single record is read, so putting it inside would make editing the path reindex
    // the log — a wrong answer that would look like a performance bug rather than a
    // misplaced field.
    QString        configPath;

    // The script that RESTARTS the application writing this log (SPEC.md §4). Shell
    // source, run as a whole in the default shell of whichever machine the log is on —
    // so a log opened over ssh:// restarts the service THERE, over the exec channel the
    // transport already has. Empty means "not configured", which is what makes the menu
    // item explain itself instead of running nothing. RestartTarget.h turns this plus the
    // log's address into something runnable, and supplies LOGFILE/ARCHIVE/MEMBER.
    //
    // BESIDE FormatSettings for the same reason wrapMode and configPath are: MainWindow
    // diffs FormatSettings to pick what a change COSTS, and nothing about a restart
    // command changes how a single record is read.
    //
    // NOT trimmed of its interior: a script's blank lines and indentation are the
    // script's. LogProfileEditor trims the ENDS only, so a box holding nothing but
    // whitespace reads as unconfigured.
    QString        restartScript;

    // WHICH SERIAL PRESET a log on a device is read with (SPEC.md §3, §4) — the preset's NAME,
    // resolved through SerialProfileStore, empty meaning the built-in 115200 8N1.
    //
    // THIS IS THE FIELD THAT MAKES REQUIREMENT 2 WORK. The settings must not be bound to a
    // device, and they are not: the preset is a free-standing named thing, and WHICH log uses it
    // is answered by the ordinary three-level tree — so one `serial://*` pattern saying "every
    // board of ours is a Linux box, use MyBoard" serves every device, while one device's own row
    // overrides it. Nothing about the binding lives beside the presets.
    //
    // BESIDE FormatSettings for the same reason wrapMode, configPath and restartScript are, and
    // it is worth restating because it is the whole of why this field is here and not one struct
    // deeper: MainWindow diffs FormatSettings to pick what a change COSTS (an encoding rescan, a
    // timestamp reparse, a repaint). Nothing about which preset a device is read with changes how
    // a single record is read, so putting it inside would make editing the preset reindex the log
    // — a wrong answer that would look like a performance bug rather than a misplaced field.
    //
    // A NAME THAT IS NOT IN THE STORE FALLS BACK rather than refusing the open: the two files are
    // independently editable, so a renamed preset is an ordinary state and a log that will not
    // open because of it is worse than one that opens on the defaults and says so.
    QString        serialProfile;

    // WHAT THIS LOG IS CALLED ONCE IT HAS BEEN ROTATED OUT — a name template parsed by
    // RotationScheme (`{name}.1`, `{name}.%Y-%m-%d`, …), empty meaning NONE (SPEC.md §3,
    // §4). Set, a rotation of the open log is CONTINUED: the old file's records stay, the
    // bytes it got that loftail had not read yet are recovered from it, and the new file
    // follows below. None is exactly what every log did before the setting existed.
    //
    // BESIDE FormatSettings for the reason the four fields above give: nothing about it
    // changes how one record is read, so it must not make an edit cost a rescan. And it
    // reaches a log the way serialProfile does — through an address-keyed store a fetcher
    // re-reads per poll (RotationFetchOptions.h) and a setter on the Document — never by
    // being read off the profile on the paint or ingest path.
    QString        rotation;

    // What a log nobody has said anything about gets, before any node exists: the
    // conventional log4cplus layout, auto-detected encoding, zone inferred from the
    // pattern, no wrapping. This is the value the ROOT node is created with.
    static LogProfile builtIn();

    // EVERY FIELD, and a field added above without a clause here is silent data loss
    // rather than a missing feature. LogFileSettings::reduce() drops a per-log profile
    // that compares equal to what the log inherits, so a field this does not look at is
    // a field two profiles never differ in — the log's own entry is deleted on the next
    // write and the setting is gone, with nothing on screen to say so. Pinned per field
    // by tst_logsettings::aProfileDiffersWhenAnyOneFieldOfItDoes.
    bool operator==(const LogProfile &o) const
    {
        return format == o.format && wrapMode == o.wrapMode && configPath == o.configPath
            && restartScript == o.restartScript && serialProfile == o.serialProfile
            && rotation == o.rotation;
    }
    bool operator!=(const LogProfile &o) const { return !(*this == o); }
};

// The profile's JSON form, shared by the two stores that hold one: logsettings.json's
// defaults and pattern nodes (LogSettingsStore) and the per-log records (LogFileStore).
// One spelling in one place, because a profile moves between those two levels every time
// somebody presses Promote to Parent Pattern — two serializers would have to agree
// key for key, and would drift the first time a field was added to only one of them.
//
// The keys are the ones M3's FormatCache and the QSettings session already used for the
// same fields, kept verbatim, so a value still moves between stores with no mapping
// table (ARCHITECTURE.md §8). They are JSON keys and are NEVER translated (§9.1).
QJsonObject logProfileToJson(const LogProfile &p);

// PRESENCE, NOT EMPTINESS, for `pattern`. An empty saved pattern is a real answer — it
// parses nothing, so every log it applies to reaches the format dialog, which is how a
// user asks to be consulted about each one. Reading empty as "nothing saved" would
// silently reinstate the built-in and make that setting unreachable. Every other key
// falls back to its struct default, so a missing one is benign.
LogProfile logProfileFromJson(const QJsonObject &o);

} // namespace loftail
