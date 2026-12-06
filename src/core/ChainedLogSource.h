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

#include "LogSegment.h"
#include "LogSource.h"
#include "SharedReadFile.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QString>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

namespace loftail {

// EVERY FILE A LOCAL LOG HAS ROTATED OUT OF, KEPT IN ONE CACHE FILE (SPEC.md §3,
// ARCHITECTURE.md §6.2). Owned by the Document, not by the source, because a Document
// replaces its source on every reopen — a format, encoding or zone change in Preferences
// among them — and each of those must keep the history; only File ▸ Reload starts over.
//
// THE OLD FILES THEMSELVES ARE NEVER HELD. A descriptor kept on a rotated-out file pins its
// space on POSIX after logrotate deletes it, and on Windows leaves a delete-pending name that
// breaks log4cplus's next shift-up rotation — invariant #5's second clause, broken by the
// act of reading. So a closed segment is COPIED here, and the descriptor let go.
//
// Reads are positional (SharedReadFile), so the paint path and the index worker read it at
// once; the size and the marks move only in ChainedLogSource::refreshSize(), on the GUI
// thread, while the worker is parked — LogSource's own rule.
class RotationHistory
{
public:
    explicit RotationHistory(const QString &logPath);
    ~RotationHistory();
    RotationHistory(const RotationHistory &) = delete;
    RotationHistory &operator=(const RotationHistory &) = delete;

    bool isValid() const { return m_reader.isOpen(); }
    qint64 size() const;
    SegmentMarks marks() const;
    QString cachePath() const { return m_cachePath; }

    // Bytes [offset, offset + length) of the history, into the caller's storage.
    void read(qint64 offset, qint64 length, QByteArray &into) const;

    // Make `bytes` — already appended to the cache file past size() — part of the history.
    void adopt(qint64 bytes);
    // A join at the history's current end.
    void addMark(const SegmentMark &mark);

private:
    QString        m_cachePath;
    SharedReadFile m_reader;
    mutable std::mutex m_mutex;
    qint64         m_size = 0;
    SegmentMarks   m_marks;
};

// A LOCAL log read across its rotations: the history's bytes, then the current file's, as
// one byte space (LogSegment.h). Wraps the ordinary Mapped/Buffered source for the current
// file and absorbs what that source would report as a rotation:
//
//   RENAMED — the source still holds the old file and goes on reading it until it has been
//   quiet for kRotationQuiesceMs of elapsed time (a writer under logrotate's `create` keeps
//   writing until told to reopen); then it is COPIED into the history on a worker thread,
//   let go, and the new file at the path is joined on with a mark.
//
//   COPIED AND TRUNCATED — the bytes are gone from the file loftail holds, so they are read
//   back out of the copy the rotation scheme names, verified against the last bytes held
//   (RotationRecovery.h), and written into the history. Nothing verifies → the source says
//   it was TRUNCATED, which is today's rescan — of the history and the new file, the earlier
//   rotations surviving it — with a gap mark where the lost segment was.
//
// Constructed only when the log has a rotation scheme (Document::openSource()), so a log
// with none is read by the bare source exactly as before. The scheme is re-read at each
// rotation: one cleared in Preferences makes the next rotation an ordinary rescan.
class ChainedLogSource final : public LogSource
{
public:
    ChainedLogSource(QString path, std::shared_ptr<RotationHistory> history,
                     std::unique_ptr<LogSource> current);
    ~ChainedLogSource() override;

    QByteArrayView bytes(qint64 offset, qint64 length, QByteArray &into) override;
    qint64 size() const override { return m_size; }
    qint64 refreshSize() override;
    bool isRandomAccess() const override { return true; }
    quint64 identity() const override;
    bool wasTruncated() const override { return m_passTruncated; }
    bool wasReplaced() const override { return m_passReplaced; }
    bool originVanished() const override;
    SegmentMarks segments() const override;

private:
    enum class Phase {
        Following, // the current file is the log
        Draining,  // renamed away; still reading it until it goes quiet
        Copying,   // a worker is writing the old segment into the history
        Between,   // the old segment is history; waiting for a file at the path
    };

    void noteTail();
    void startCopy(qint64 length);
    void startRecovery(qint64 consumed);
    bool tryJoin();
    qint64 latch();

    QString                          m_path;
    std::shared_ptr<RotationHistory> m_history;
    std::unique_ptr<LogSource>       m_current;
    Phase                            m_phase = Phase::Following;
    qint64                           m_currentSize = 0; // of m_current, latched
    qint64                           m_size = 0;
    QByteArray                       m_tail;            // the witness for a copytruncate
    QElapsedTimer                    m_quiet;
    SegmentMark::Kind                m_joinKind = SegmentMark::Kind::Continued;
    bool                             m_passTruncated = false;
    bool                             m_passReplaced = false;

    // The copy or recovery worker. Its outcome is read only once `m_workerDone` is set.
    std::thread       m_worker;
    std::atomic<bool> m_workerDone{false};
    std::atomic<bool> m_cancel{false};
    bool              m_workerOk = false;
    qint64            m_workerBytes = 0;
};

} // namespace loftail
