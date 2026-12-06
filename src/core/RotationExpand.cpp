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
// defaultExpander(): the one part of rotation recovery that needs libarchive. Always
// compiled — the function exists in every build and is EMPTY where the dependency is
// not, which recoverRotatedTail() reads as "a compressed rotated file is a gap".

#include "RotationRecovery.h"

#if defined(LOFTAIL_HAVE_ARCHIVE)
#include "ArchiveReader.h"
#include "LogSource.h"
#endif

namespace loftail {

#if defined(LOFTAIL_HAVE_ARCHIVE)

namespace {

struct RotationExpand
{
    Q_DECLARE_TR_FUNCTIONS(RotationExpand)
};

// The compressed bytes as a complete, in-memory LogSource — ArchiveStream reads only
// through that interface, and a complete input buys it a seek callback too.
class BytesSource final : public LogSource
{
public:
    explicit BytesSource(const QByteArray &data) : m_data(data) {}
    QByteArrayView bytes(qint64 offset, qint64 length, QByteArray &into) override
    {
        Q_UNUSED(into);
        if (offset < 0 || length <= 0 || offset >= m_data.size())
            return {};
        return QByteArrayView(m_data.constData() + offset,
                              qMin<qint64>(length, m_data.size() - offset));
    }
    qint64 size() const override { return m_data.size(); }
    qint64 refreshSize() override { return m_data.size(); }
    bool isRandomAccess() const override { return true; }
    quint64 identity() const override { return 1; }
    bool wasTruncated() const override { return false; }

private:
    const QByteArray &m_data;
};

} // namespace

Expander defaultExpander()
{
    return [](const QByteArray &compressed, qint64 cap, QString *why) -> std::optional<QByteArray> {
        BytesSource input(compressed);
        QString error;
        std::unique_ptr<ArchiveStream> stream =
            ArchiveStream::open(&input, AwaitInput(), /*allowRaw=*/true, &error);
        ArchiveEntry entry;
        if (!stream || !stream->nextEntry(&entry, &error)) {
            if (why)
                *why = error;
            return std::nullopt;
        }
        QByteArray out;
        QByteArray block(256 * 1024, Qt::Uninitialized);
        for (;;) {
            const qint64 n = stream->read(block.data(), block.size(), &error);
            if (n < 0) {
                if (why)
                    *why = error;
                return std::nullopt;
            }
            if (n == 0)
                break;
            out.append(block.constData(), n);
            if (out.size() > cap) {
                if (why)
                    *why = RotationExpand::tr("it expands to more than will be read");
                return std::nullopt;
            }
        }
        return out;
    };
}

#else

Expander defaultExpander()
{
    return {};
}

#endif

} // namespace loftail
