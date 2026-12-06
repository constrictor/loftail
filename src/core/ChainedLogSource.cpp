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

#include "ChainedLogSource.h"

#include "DiagnosticLog.h"
#include "RotationContinuation.h"
#include "RotationRecovery.h"
#include "SourceSpool.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace loftail {
namespace {

// The local filesystem, as RotationRecovery asks for it.
class LocalFarFileOps : public FarFileOps
{
public:
    std::optional<QStringList> listDir(const QString &dir) override
    {
        const QDir d(dir);
        if (!d.exists())
            return std::nullopt;
        return d.entryList(QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    }

    std::optional<QByteArray> readRange(const QString &path, qint64 offset, qint64 length) override
    {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly) || !f.seek(offset))
            return std::nullopt;
        return f.read(length);
    }

    std::optional<QByteArray> readWhole(const QString &path, qint64 cap) override
    {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly) || f.size() > cap)
            return std::nullopt;
        return f.readAll();
    }
};

std::atomic<quint64> g_historySerial{0};

} // namespace

// --- RotationHistory ----------------------------------------------------------------

RotationHistory::RotationHistory(const QString &logPath)
{
    // In THIS INSTANCE's spool directory, so the sweep that clears an abandoned instance's
    // spools clears a crashed one's history with them, and a live sibling's is never touched.
    const QString dir = SourceSpoolRegistry::instance().instanceDir();
    if (dir.isEmpty())
        return;
    const QByteArray digest = QCryptographicHash::hash(logPath.toUtf8(), QCryptographicHash::Sha1);
    m_cachePath = dir + QStringLiteral("/history-%1-%2.log")
                            .arg(QString::fromLatin1(digest.toHex().left(16)))
                            .arg(++g_historySerial);
    QFile f(m_cachePath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.close();
    m_reader.open(m_cachePath);
}

RotationHistory::~RotationHistory()
{
    m_reader.close();
    if (!m_cachePath.isEmpty())
        QFile::remove(m_cachePath);
}

qint64 RotationHistory::size() const
{
    const std::scoped_lock lock(m_mutex);
    return m_size;
}

SegmentMarks RotationHistory::marks() const
{
    const std::scoped_lock lock(m_mutex);
    return m_marks;
}

void RotationHistory::read(qint64 offset, qint64 length, QByteArray &into) const
{
    // SharedReadFile::read() is positional and touches no shared cursor, which is what lets
    // the index worker and the paint path read the history at once (bugs.md 25's rule).
    const_cast<SharedReadFile &>(m_reader).read(offset, length, into);
}

void RotationHistory::adopt(qint64 bytes)
{
    const std::scoped_lock lock(m_mutex);
    m_size += bytes;
}

void RotationHistory::addMark(const SegmentMark &mark)
{
    const std::scoped_lock lock(m_mutex);
    m_marks.append(mark);
}

// --- ChainedLogSource ---------------------------------------------------------------

ChainedLogSource::ChainedLogSource(QString path, std::shared_ptr<RotationHistory> history,
                                   std::unique_ptr<LogSource> current)
    : m_path(std::move(path)), m_history(std::move(history)), m_current(std::move(current))
{
    m_currentSize = m_current ? m_current->size() : 0;
    noteTail();
    latch();
}

ChainedLogSource::~ChainedLogSource()
{
    // JOINED, and cheaply: the worker copies a megabyte at a time and looks at the flag
    // between them, so this waits out at most one chunk.
    m_cancel = true;
    if (m_worker.joinable())
        m_worker.join();
}

QByteArrayView ChainedLogSource::bytes(qint64 offset, qint64 length, QByteArray &into)
{
    const qint64 h = m_history->size();
    if (offset < h) {
        m_history->read(offset, qMin(length, h - offset), into);
        // A RECORD never spans a mark (Indexer), but a read is not a record: the format and
        // encoding sniff takes the first 64 KB whatever is in them, and a copy of a range
        // may cross a join. Short of the end, a read crossing into the current file is
        // served whole — concatenated, which costs a copy only on the read that crosses.
        const qint64 rest = length - (h - offset);
        if (rest > 0 && into.size() == h - offset && m_current && m_phase != Phase::Between) {
            QByteArray more;
            const QByteArrayView tail = m_current->bytes(0, rest, more);
            into.append(tail.data(), tail.size());
        }
        return QByteArrayView(into);
    }
    if (!m_current || m_phase == Phase::Between)
        return {};
    return m_current->bytes(offset - h, length, into);
}

quint64 ChainedLogSource::identity() const
{
    return m_current ? m_current->identity() : 0;
}

bool ChainedLogSource::originVanished() const
{
    // NOT WHILE A ROTATION IS IN HAND. A renamed log whose writer creates the new file only
    // when it next writes (`nocreate`) has nothing at the path for as long as that takes, and
    // the vanish branch would empty the tab after two seconds — throwing away exactly the
    // history this source exists to keep. Between files, the history is shown and the new
    // file is picked up the moment it appears.
    if (m_phase != Phase::Following || !m_current)
        return false;
    return m_current->originVanished();
}

SegmentMarks ChainedLogSource::segments() const
{
    return m_history->marks();
}

void ChainedLogSource::noteTail()
{
    if (!m_current || m_currentSize <= 0) {
        m_tail.clear();
        return;
    }
    const qint64 w = qMin<qint64>(RecoveryRequest::kWitnessBytes, m_currentSize);
    QByteArray into;
    m_tail = m_current->bytes(m_currentSize - w, w, into).toByteArray();
}

qint64 ChainedLogSource::latch()
{
    m_size = m_history->size() + (m_current && m_phase != Phase::Between ? m_currentSize : 0);
    return m_size;
}

qint64 ChainedLogSource::refreshSize()
{
    m_passTruncated = false;
    m_passReplaced = false;

    switch (m_phase) {
    case Phase::Following: {
        if (!m_current)
            break;
        const qint64 before = m_currentSize;
        const qint64 now = m_current->refreshSize();
        const bool continuous = continuousRotationFor(m_path).has_value();
        // A SCHEME CLEARED while the log was open: the next rotation is today's, passed
        // straight through, and the rescan it causes reopens without a chain.
        if (!continuous) {
            m_passTruncated = m_current->wasTruncated();
            m_passReplaced = m_current->wasReplaced();
            m_currentSize = now;
            return latch();
        }
        if (m_current->wasTruncated()) {
            // COPIED AND TRUNCATED, or rewritten in place: the bytes loftail read are no
            // longer in the file it holds. The size stays where it was until the copy the
            // scheme names has put them back.
            diagLog("rotation", QStringLiteral("%1 shrank under its own name — recovering "
                                               "the old content from its rotated copy")
                                    .arg(m_path));
            startRecovery(before);
            return m_size;
        }
        if (m_current->wasReplaced() || m_current->originVanished()) {
            diagLog("rotation", QStringLiteral("%1 was renamed away — reading it until it "
                                               "goes quiet").arg(m_path));
            m_phase = Phase::Draining;
            m_quiet.start();
        }
        if (now != before) {
            m_currentSize = now;
            noteTail();
        }
        return latch();
    }
    case Phase::Draining: {
        // The source still holds the RENAMED file and its size follows that file's growth,
        // so whatever the writer adds before it reopens is read where it was written.
        const qint64 now = m_current->refreshSize();
        if (now > m_currentSize) {
            m_currentSize = now;
            noteTail();
            m_quiet.start();
        } else if (m_quiet.elapsed() >= kRotationQuiesceMs || m_current->wasTruncated()) {
            startCopy(m_currentSize);
        }
        return latch();
    }
    case Phase::Copying:
        if (!m_workerDone)
            return m_size;
        m_worker.join();
        if (!m_workerOk) {
            // NOTHING VERIFIED, so the segment's bytes are gone for good. Said as what it is
            // — a truncation, which LiveController answers with a rescan — and the history
            // keeps every earlier rotation through it, with a gap where this one was.
            if (m_history->size() > 0) {
                SegmentMark gap;
                gap.start = m_history->size();
                gap.whenMs = QDateTime::currentMSecsSinceEpoch();
                gap.kind = SegmentMark::Kind::Gap;
                m_history->addMark(gap);
            }
            m_passTruncated = true;
            m_phase = Phase::Between;
            m_current.reset();
            m_currentSize = 0;
            return latch();
        }
        m_history->adopt(m_workerBytes);
        // LET GO OF THE OLD FILE as soon as its bytes are in the history — the whole reason
        // there is a history rather than a list of held descriptors.
        m_current.reset();
        m_currentSize = 0;
        m_phase = Phase::Between;
        [[fallthrough]];
    case Phase::Between:
        tryJoin();
        return latch();
    }
    return latch();
}

bool ChainedLogSource::tryJoin()
{
    if (!QFileInfo::exists(m_path))
        return false;
    QString error;
    auto next = openLogSource(m_path, OpenPolicy::Reuse, &error);
    if (!next)
        return false;
    // THE MARK BEFORE THE NEW FILE'S FIRST BYTE: both are published by this same call, on the
    // thread every reader of segments() and size() is parked behind, so no scan can see the
    // new file's bytes without seeing where they begin.
    SegmentMark mark;
    mark.start = m_history->size();
    mark.whenMs = QDateTime::currentMSecsSinceEpoch();
    mark.kind = m_joinKind;
    m_history->addMark(mark);
    m_current = std::move(next);
    m_currentSize = m_current->size();
    m_joinKind = SegmentMark::Kind::Continued;
    m_phase = Phase::Following;
    noteTail();
    diagLog("rotation", QStringLiteral("%1 continued at %2").arg(m_path).arg(mark.start));
    return true;
}

void ChainedLogSource::startCopy(qint64 length)
{
    m_phase = Phase::Copying;
    m_workerDone = false;
    m_workerOk = false;
    m_workerBytes = 0;
    m_joinKind = SegmentMark::Kind::Continued;
    LogSource *old = m_current.get();
    const QString cache = m_history->cachePath();
    // A WORKER, because a rotated log can be gigabytes and the GUI thread is the one that
    // ticks. It reads the old source with storage of its own — bytes() is safe on several
    // threads at once — and the GUI thread does not refresh that source until it is done.
    m_worker = std::thread([this, old, cache, length] {
        QFile out(cache);
        bool ok = out.open(QIODevice::Append);
        constexpr qint64 kChunk = 1024 * 1024;
        qint64 at = 0;
        QByteArray into;
        while (ok && at < length && !m_cancel) {
            const QByteArrayView view = old->bytes(at, qMin(kChunk, length - at), into);
            if (view.isEmpty() || out.write(view.data(), view.size()) != view.size()) {
                ok = false;
                break;
            }
            at += view.size();
        }
        ok = ok && out.flush() && at == length;
        m_workerOk = ok;
        m_workerBytes = at;
        m_workerDone = true;
    });
}

void ChainedLogSource::startRecovery(qint64 consumed)
{
    m_phase = Phase::Copying;
    m_workerDone = false;
    m_workerOk = false;
    m_workerBytes = 0;
    const QString cache = m_history->cachePath();
    const QString path = m_path;
    const QByteArray witness = m_tail;
    m_worker = std::thread([this, cache, path, witness, consumed] {
        // The scheme names where the copy went; the witness says whether that file really
        // is the one loftail was reading; and the whole of the old segment is then read back
        // out of it — not just the remainder, the file loftail held having lost all of it.
        bool ok = false;
        qint64 wrote = 0;
        const auto scheme = continuousRotationFor(path);
        if (scheme && consumed > 0) {
            LocalFarFileOps ops;
            RecoveryRequest request;
            request.logPath = path;
            request.consumed = consumed;
            request.witness = witness;
            const RecoveryResult result = recoverRotatedTail(*scheme, request, ops);
            diagLog("rotation", describeJoin(path, result));
            if (result.outcome == RecoveryResult::Outcome::Recovered) {
                std::optional<QByteArray> head;
                if (RotationScheme::isCompressedName(result.source)) {
                    // The SAME caps recoverRotatedTail() expanded this file under: the
                    // expander REFUSES output past its cap rather than truncating it, so a
                    // cap of what is wanted refuses every file holding more than that —
                    // which a rotated file with a remainder always does.
                    const auto packed = ops.readWhole(result.source,
                                                      consumed + request.maxBytes);
                    QString why;
                    const Expander expand = defaultExpander();
                    if (packed && expand)
                        head = expand(*packed, consumed + request.maxBytes + 1, &why);
                    if (head)
                        *head = head->left(consumed);
                } else {
                    head = ops.readRange(result.source, 0, consumed);
                }
                if (head && head->size() == consumed) {
                    QFile out(cache);
                    const QByteArray whole = *head + result.remainder;
                    ok = out.open(QIODevice::Append) && out.write(whole) == whole.size()
                        && out.flush();
                    wrote = ok ? whole.size() : 0;
                    if (ok && result.missedNewer)
                        m_joinKind = SegmentMark::Kind::Gap;
                }
            }
        }
        m_workerOk = ok;
        m_workerBytes = wrote;
        m_workerDone = true;
    });
}

} // namespace loftail
