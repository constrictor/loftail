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

#include <QCoreApplication>
#include <QList>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include <optional>

namespace loftail {

// WHAT A ROTATED-OUT LOG IS CALLED, as the user's Rotation setting spells it (SPEC.md §4).
//
// A NAME TEMPLATE, relative to the log's own folder unless it starts with '/':
//   {name}   the log's file name            app.log
//   {stem}   the name before its last dot   app
//   {ext}    the last dot and what follows  .log   (empty when there is none)
//   %Y %m %d %H %M %S …                      strftime codes — the date a writer stamped
//   %%                                       a literal percent sign
//   /                                        a folder, for logrotate's `olddir`
// A compressed copy — the same name plus .gz, .bz2, .xz or .zst — is always also
// accepted, because a rotation tool that compresses (logrotate's `compress` without
// `delaycompress`) is the commonest way the old file stops being plain text.
//
// Two shapes, and which one a template is decides how much work finding it costs:
//   EXACT  — no date code: the rotated file has exactly one name (`{name}.1`), so
//            finding it needs no folder listing at all, only a read.
//   DATED  — a date code in the last component: the name depends on when the writer
//            rolled, which loftail cannot know, so the folder is listed and the entries
//            matching the template are tried NEWEST FIRST.
// A date code in a FOLDER component is refused rather than supported: it would need a
// listing per level, and no rotation scheme anybody uses spells its folders that way.
//
// Pure string work, always compiled, no I/O — tst_rotationscheme pins it with no files.
class RotationScheme
{
    Q_DECLARE_TR_FUNCTIONS(RotationScheme)

public:
    // The entries the setting's combo offers. `templ` is what is stored; `label` is
    // translated prose and NEVER stored — a stored label would change meaning with the
    // user's language. "None" is not in this list: it is the empty string.
    struct Preset
    {
        QString label;
        QString templ;
    };
    static QList<Preset> presets();

    // The suffixes a rotated file may carry beyond its template.
    static const QStringList &compressedSuffixes();

    // Parse a template. Empty (or all whitespace) is NONE, which is valid and inert;
    // anything else either parses or is refused with a sentence saying why.
    static std::optional<RotationScheme> parse(const QString &templ, QString *error = nullptr);

    bool isNone() const { return m_parts.isEmpty(); }
    bool isExact() const { return !m_dated; }
    const QString &text() const { return m_text; }

    // For a log at `logPath` — a path in the far end's own spelling, '/'-separated, as
    // RemoteLocation::path and a local absolute path both are:
    //
    // The folder the rotated file is in.
    QString directoryFor(const QString &logPath) const;
    // EXACT templates only: the rotated file's full path, uncompressed spelling.
    QString exactPathFor(const QString &logPath) const;
    // DATED templates only: of `entries` (bare names in directoryFor()), the ones the
    // template names, NEWEST FIRST — by the date the name spells, uncompressed before
    // compressed at the same date, then by name. Full paths.
    QStringList candidatesFor(const QString &logPath, const QStringList &entries) const;

    // Whether `path` ends in one of compressedSuffixes().
    static bool isCompressedName(const QString &path);

private:
    struct Part
    {
        enum class Kind { Literal, Name, Stem, Ext, Date };
        Kind kind = Kind::Literal;
        QString literal;  // Literal
        QChar code;       // Date
    };

    QString m_text;
    QString m_folder;      // the template's folder part, may hold {name}/{stem}/{ext}
    bool m_absolute = false;
    QList<Part> m_parts;   // the LAST component, the only one that may carry a date
    bool m_dated = false;

    QString renderFolder(const QString &logPath) const;
    QString renderExact(const QString &logPath) const;
};

} // namespace loftail
