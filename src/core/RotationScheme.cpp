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
#include "RotationScheme.h"

#include <QDir>

#include <algorithm>

namespace loftail {

namespace {

// The composite codes, expanded before parsing so `%F` and `%Y-%m-%d` are provably the
// same template — the rule the timestamp parser's own expansionOf() follows for %d{…}.
QString expandComposites(const QString &t)
{
    QString out;
    out.reserve(t.size());
    for (qsizetype i = 0; i < t.size(); ++i) {
        if (t.at(i) == QLatin1Char('%') && i + 1 < t.size()) {
            const QChar c = t.at(i + 1);
            const char *rep = nullptr;
            switch (c.toLatin1()) {
            case 'F': rep = "%Y-%m-%d"; break;
            case 'T': rep = "%H:%M:%S"; break;
            case 'R': rep = "%H:%M"; break;
            case 'D': rep = "%m/%d/%y"; break;
            default: break;
            }
            if (rep) {
                out += QLatin1String(rep);
            } else {
                out += t.at(i);
                out += c;
            }
            ++i;
            continue;
        }
        out += t.at(i);
    }
    return out;
}

// What one date code matches in a file name. Empty for a code the template may not use.
QString dateCodeRegex(QChar code)
{
    switch (code.toLatin1()) {
    case 'Y': case 'G': return QStringLiteral("(\\d{4})");
    case 'y': case 'g': case 'C': case 'm': case 'd': case 'H': case 'I': case 'M':
    case 'S': case 'U': case 'W': case 'V':
        return QStringLiteral("(\\d{2})");
    case 'e': return QStringLiteral("([ \\d]\\d)");
    case 'j': return QStringLiteral("(\\d{3})");
    case 'u': case 'w': return QStringLiteral("(\\d)");
    case 's': return QStringLiteral("(\\d+)");
    case 'z': return QStringLiteral("([+-]\\d{4})");
    case 'p': return QStringLiteral("([AaPp][Mm])");
    case 'a': case 'A': case 'b': case 'B': case 'h': case 'Z':
        return QStringLiteral("(\\p{L}+)");
    default: return {};
    }
}

int monthFromName(QStringView name)
{
    static const char *const kMonths[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                          "jul", "aug", "sep", "oct", "nov", "dec"};
    if (name.size() < 3)
        return 0;
    const QString lower = name.left(3).toString().toLower();
    for (int i = 0; i < 12; ++i)
        if (lower == QLatin1String(kMonths[i]))
            return i + 1;
    return 0;
}

QString logFolderOf(const QString &logPath)
{
    const qsizetype slash = logPath.lastIndexOf(QLatin1Char('/'));
    if (slash < 0)
        return QStringLiteral(".");
    if (slash == 0)
        return QStringLiteral("/");
    return logPath.left(slash);
}

QString logNameOf(const QString &logPath)
{
    return logPath.mid(logPath.lastIndexOf(QLatin1Char('/')) + 1);
}

QString joinPath(const QString &folder, const QString &name)
{
    if (folder.endsWith(QLatin1Char('/')))
        return folder + name;
    return folder + QLatin1Char('/') + name;
}

QString substituteNames(const QString &text, const QString &logName)
{
    const qsizetype dot = logName.lastIndexOf(QLatin1Char('.'));
    const QString stem = dot > 0 ? logName.left(dot) : logName;
    const QString ext = dot > 0 ? logName.mid(dot) : QString();
    QString out = text;
    out.replace(QLatin1String("{name}"), logName);
    out.replace(QLatin1String("{stem}"), stem);
    out.replace(QLatin1String("{ext}"), ext);
    out.replace(QLatin1String("%%"), QLatin1String("%"));
    return out;
}

} // namespace

QList<RotationScheme::Preset> RotationScheme::presets()
{
    return {
        {tr("Numbered (app.log.1)"), QStringLiteral("{name}.1")},
        {tr("Daily, log4cplus (app.log.2026-12-01)"), QStringLiteral("{name}.%Y-%m-%d")},
        {tr("Hourly, log4cplus (app.log.2026-12-01-14)"), QStringLiteral("{name}.%Y-%m-%d-%H")},
        {tr("Dated, logrotate dateext (app.log-20261201)"), QStringLiteral("{name}-%Y%m%d")},
        {tr("Date before the extension (app.2026-12-01.log)"), QStringLiteral("{stem}.%Y-%m-%d{ext}")},
    };
}

const QStringList &RotationScheme::compressedSuffixes()
{
    static const QStringList kSuffixes = {QStringLiteral(".gz"), QStringLiteral(".bz2"),
                                          QStringLiteral(".xz"), QStringLiteral(".zst")};
    return kSuffixes;
}

bool RotationScheme::isCompressedName(const QString &path)
{
    for (const QString &s : compressedSuffixes())
        if (path.endsWith(s, Qt::CaseInsensitive))
            return true;
    return false;
}

std::optional<RotationScheme> RotationScheme::parse(const QString &templIn, QString *error)
{
    RotationScheme scheme;
    const QString templ = templIn.trimmed();
    if (templ.isEmpty())
        return scheme; // None

    const auto fail = [&](const QString &why) -> std::optional<RotationScheme> {
        if (error)
            *error = why;
        return std::nullopt;
    };

    scheme.m_text = templ;
    const QString expanded = expandComposites(templ);
    scheme.m_absolute = expanded.startsWith(QLatin1Char('/'));
    const qsizetype lastSlash = expanded.lastIndexOf(QLatin1Char('/'));
    const QString folder = lastSlash >= 0 ? expanded.left(lastSlash) : QString();
    const QString last = expanded.mid(lastSlash + 1);
    if (last.isEmpty())
        return fail(tr("The rotated file's name is missing after the last '/'."));

    // The folder part: names only, never a date.
    for (qsizetype i = 0; i < folder.size(); ++i) {
        if (folder.at(i) == QLatin1Char('%')) {
            if (i + 1 < folder.size() && folder.at(i + 1) == QLatin1Char('%')) {
                ++i;
                continue;
            }
            return fail(tr("A date can only be part of the file name, not of a folder."));
        }
    }
    scheme.m_folder = folder;

    QString literal;
    const auto flush = [&]() {
        if (!literal.isEmpty()) {
            Part p;
            p.kind = Part::Kind::Literal;
            p.literal = literal;
            scheme.m_parts.append(p);
            literal.clear();
        }
    };
    for (qsizetype i = 0; i < last.size(); ++i) {
        const QChar c = last.at(i);
        if (c == QLatin1Char('{')) {
            const qsizetype close = last.indexOf(QLatin1Char('}'), i);
            const QString token = close > i ? last.mid(i, close - i + 1) : QString();
            Part p;
            if (token == QLatin1String("{name}"))
                p.kind = Part::Kind::Name;
            else if (token == QLatin1String("{stem}"))
                p.kind = Part::Kind::Stem;
            else if (token == QLatin1String("{ext}"))
                p.kind = Part::Kind::Ext;
            else
                return fail(tr("Unknown placeholder %1 — use {name}, {stem} or {ext}.")
                                .arg(token.isEmpty() ? QStringLiteral("{") : token));
            flush();
            scheme.m_parts.append(p);
            i = close;
            continue;
        }
        if (c == QLatin1Char('%')) {
            if (i + 1 >= last.size())
                return fail(tr("The template ends in a lone '%'."));
            const QChar code = last.at(i + 1);
            ++i;
            if (code == QLatin1Char('%')) {
                literal += QLatin1Char('%');
                continue;
            }
            if (dateCodeRegex(code).isEmpty())
                return fail(tr("%1 is not a date code a rotated file's name can use.")
                                .arg(QLatin1Char('%') + code));
            flush();
            Part p;
            p.kind = Part::Kind::Date;
            p.code = code;
            scheme.m_parts.append(p);
            scheme.m_dated = true;
            continue;
        }
        literal += c;
    }
    flush();

    if (folder.isEmpty() && !scheme.m_absolute && scheme.m_parts.size() == 1
        && scheme.m_parts.first().kind == Part::Kind::Name)
        return fail(tr("That names the log itself, not the file it is rotated to."));
    return scheme;
}

QString RotationScheme::renderFolder(const QString &logPath) const
{
    const QString name = logNameOf(logPath);
    if (m_absolute)
        return m_folder.isEmpty() ? QStringLiteral("/") : substituteNames(m_folder, name);
    const QString base = logFolderOf(logPath);
    if (m_folder.isEmpty())
        return base;
    return QDir::cleanPath(joinPath(base, substituteNames(m_folder, name)));
}

QString RotationScheme::directoryFor(const QString &logPath) const
{
    return renderFolder(logPath);
}

QString RotationScheme::renderExact(const QString &logPath) const
{
    const QString name = logNameOf(logPath);
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    QString out;
    for (const Part &p : m_parts) {
        switch (p.kind) {
        case Part::Kind::Literal: out += p.literal; break;
        case Part::Kind::Name: out += name; break;
        case Part::Kind::Stem: out += dot > 0 ? name.left(dot) : name; break;
        case Part::Kind::Ext: out += dot > 0 ? name.mid(dot) : QString(); break;
        case Part::Kind::Date: break; // not reached for an exact template
        }
    }
    return out;
}

QString RotationScheme::exactPathFor(const QString &logPath) const
{
    if (isNone() || m_dated)
        return {};
    return joinPath(renderFolder(logPath), renderExact(logPath));
}

QStringList RotationScheme::candidatesFor(const QString &logPath, const QStringList &entries) const
{
    if (isNone())
        return {};
    const QString name = logNameOf(logPath);
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));

    QString re = QStringLiteral("^");
    QList<QChar> codes;
    for (const Part &p : m_parts) {
        switch (p.kind) {
        case Part::Kind::Literal: re += QRegularExpression::escape(p.literal); break;
        case Part::Kind::Name: re += QRegularExpression::escape(name); break;
        case Part::Kind::Stem:
            re += QRegularExpression::escape(dot > 0 ? name.left(dot) : name);
            break;
        case Part::Kind::Ext:
            re += QRegularExpression::escape(dot > 0 ? name.mid(dot) : QString());
            break;
        case Part::Kind::Date:
            re += dateCodeRegex(p.code);
            codes.append(p.code);
            break;
        }
    }
    re += QStringLiteral("(\\.(?:gz|bz2|xz|zst))?$");
    const QRegularExpression matcher(re, QRegularExpression::CaseInsensitiveOption);

    struct Hit
    {
        QString entry;
        qint64 key = 0;
        bool compressed = false;
    };
    QList<Hit> hits;
    for (const QString &e : entries) {
        const QRegularExpressionMatch m = matcher.match(e);
        if (!m.hasMatch() || e == name)
            continue;
        qint64 Y = 0, mo = 0, d = 0, H = 0, M = 0, S = 0, epoch = -1;
        bool pm = false;
        for (int g = 0; g < codes.size(); ++g) {
            const QString v = m.captured(g + 1).trimmed();
            switch (codes.at(g).toLatin1()) {
            case 'Y': case 'G': Y = v.toLongLong(); break;
            case 'y': case 'g': Y = 2000 + v.toLongLong(); break;
            case 'm': mo = v.toLongLong(); break;
            case 'b': case 'B': case 'h': mo = monthFromName(v); break;
            case 'd': case 'e': d = v.toLongLong(); break;
            case 'j': mo = 0; d = v.toLongLong(); break;
            case 'H': case 'I': H = v.toLongLong(); break;
            case 'M': M = v.toLongLong(); break;
            case 'S': S = v.toLongLong(); break;
            case 's': epoch = v.toLongLong(); break;
            case 'p': pm = v.startsWith(QLatin1Char('p'), Qt::CaseInsensitive); break;
            default: break;
            }
        }
        if (pm && H < 12)
            H += 12;
        Hit h;
        h.entry = e;
        h.key = epoch >= 0 ? epoch
                           : ((((Y * 13 + mo) * 400 + d) * 25 + H) * 61 + M) * 62 + S;
        h.compressed = m.hasCaptured(codes.size() + 1);
        hits.append(h);
    }
    std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
        if (a.key != b.key)
            return a.key > b.key;
        if (a.compressed != b.compressed)
            return !a.compressed;
        return a.entry > b.entry;
    });

    const QString folder = renderFolder(logPath);
    QStringList out;
    out.reserve(hits.size());
    for (const Hit &h : hits)
        out.append(joinPath(folder, h.entry));
    return out;
}

} // namespace loftail
