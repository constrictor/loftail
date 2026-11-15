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

#include <QtTest>

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDateTimeEdit>
#include <QDoubleSpinBox>
#include <QFile>
#include <QGroupBox>
#include <QScrollBar>
#include <QSettings>
#include <QStatusBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>

#include <functional>

#include "ConfigReset.h"
#include "Document.h"
#include "DocumentContext.h"
#include "DocumentView.h"
#include "FilterPane.h"
#include "JumpToTimeDialog.h"
#include "LogModel.h"
#include "LogView.h"
#include "MainWindow.h"
#include "Priority.h"

using namespace loftail;

// Edit ▸ Go to Time… (SPEC.md §5), through a real window and a real Ctrl+G. The scan's
// own contract — first row in VIEW order, never a binary search — is tst_timejump's; this
// is where the record lands, what it looks like when it does, and what is said when there
// is nowhere to land.
class TestJumpToTime : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dir;
    QString       m_log;

    // 200 records one second apart from 10:00:00; every tenth is an ERROR, so filtering to
    // ERROR leaves rows 0, 10, 20, … — and a time between two of them names one that is
    // not in view.
    static constexpr int kRecords = 200;

    static void writeLog(const QString &path)
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        for (int i = 0; i < kRecords; ++i) {
            const QTime t = QTime(10, 0).addSecs(i);
            f.write(QStringLiteral("2026-07-21 %1,000 [main] %2 net.io - record %3\n")
                        .arg(t.toString(QStringLiteral("HH:mm:ss")),
                             i % 10 == 0 ? QStringLiteral("ERROR") : QStringLiteral("INFO "))
                        .arg(i)
                        .toUtf8());
        }
    }

    static DocumentView *activeView(const MainWindow &w)
    {
        auto *t = w.findChild<QTabWidget *>(QStringLiteral("documentTabs"));
        return t ? qobject_cast<DocumentView *>(t->currentWidget()) : nullptr;
    }

    static LogView *logView(const MainWindow &w)
    {
        DocumentView *v = activeView(w);
        return v ? v->logView() : nullptr;
    }

    static LogModel *model(const MainWindow &w)
    {
        DocumentView *v = activeView(w);
        return v ? v->context()->model : nullptr;
    }

    static void open(MainWindow &w, const QString &path)
    {
        w.resize(900, 500);
        w.show();
        w.openFile(path);
        QTRY_VERIFY([&w]() {
            auto *t = w.findChild<QTabWidget *>(QStringLiteral("documentTabs"));
            return t && t->count() == 1 && !t->tabText(0).contains(QStringLiteral("indexing"))
                && model(w) && model(w)->rowCount() > 0;
        }());
    }

    // Answers the next Go to Time dialog by handing its editor to `edit` and pressing
    // Go (or Cancel). The dialog runs a modal loop, so this has to be armed BEFORE Ctrl+G.
    struct Answer
    {
        QTimer timer;
        bool   seen = false;
    };
    static void answerNextDialog(Answer &a, std::function<void(JumpToTimeDialog *)> edit,
                                 bool accept = true)
    {
        a.timer.setInterval(10);
        QObject::connect(&a.timer, &QTimer::timeout, &a.timer, [&a, edit, accept]() {
            auto *dlg = qobject_cast<JumpToTimeDialog *>(QApplication::activeModalWidget());
            if (!dlg)
                return;
            a.seen = true;
            a.timer.stop();
            edit(dlg);
            if (accept)
                dlg->accept();
            else
                dlg->reject();
        });
        a.timer.start();
    }

    static void setWallClock(JumpToTimeDialog *dlg, QTime t)
    {
        auto *edit = dlg->findChild<QDateTimeEdit *>(QStringLiteral("jumpTimeEdit"));
        QVERIFY(edit);
        QVERIFY(!dlg->findChild<QDoubleSpinBox *>(QStringLiteral("jumpSecondsEdit")));
        // The digits as the column shows them, which in As Written is as the file wrote
        // them — so no zone arithmetic here, which is the point of asking in those terms.
        edit->setDateTime(QDateTime(QDate(2026, 7, 21), t));
    }

    static void pressCtrlG(MainWindow &w)
    {
        QTest::keyClick(&w, Qt::Key_G, Qt::ControlModifier);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_log = m_dir.filePath(QStringLiteral("jump.log"));
        writeLog(m_log);
    }

    void init()
    {
        QSettings settings;
        settings.remove(QStringLiteral("session"));
        settings.sync();
        clearLogSettings();
    }

    // The whole gesture: Ctrl+G, a time between two records, and the record AT OR AFTER it
    // selected with its first line at the top of the view — not merely scrolled into view,
    // which is Find's landing and puts a record at the bottom edge.
    void ctrlGLandsOnTheFirstRecordAtOrAfterTheTimeAtTheTop()
    {
        MainWindow w;
        open(w, m_log);
        LogView *view = logView(w);
        QVERIFY(view);
        QVERIFY(view->following()); // a log opens at its end, following

        Answer a;
        answerNextDialog(a, [](JumpToTimeDialog *d) { setWallClock(d, QTime(10, 0, 49, 500)); });
        pressCtrlG(w);
        QVERIFY(a.seen);

        QCOMPARE(view->currentRecord(), 50);
        // One line per record with wrapping off, so record 50's first line IS line 50.
        QCOMPARE(view->verticalScrollBar()->value(), 50);
        // A jump is the reader going somewhere: the view stops following the tail.
        QVERIFY(!view->following());
        // And the band is up.
        QVERIFY(view->flashStrength() > 0);
        w.close();
    }

    // The case that tells "at the top" from "scrolled into view": coming from ABOVE, the
    // minimal scroll Find uses would leave the record at the bottom edge of the page.
    // (Coming from the tail, as the case above does, the two coincide — which is how a
    // first draft of this file passed with the landing taken out.)
    void aJumpForwardStillPutsTheRecordAtTheTopRatherThanTheBottomEdge()
    {
        MainWindow w;
        open(w, m_log);
        LogView *view = logView(w);
        view->setCurrentRecord(0);
        QCOMPARE(view->verticalScrollBar()->value(), 0);
        QVERIFY(view->verticalScrollBar()->maximum() > 100); // room to put 100 at the top

        Answer a;
        answerNextDialog(a, [](JumpToTimeDialog *d) { setWallClock(d, QTime(10, 1, 40)); });
        pressCtrlG(w);
        QCOMPARE(view->currentRecord(), 100);
        QCOMPARE(view->verticalScrollBar()->value(), 100);
        w.close();
    }

    // "Where possible": near the end the range does not reach, and the record is simply
    // on the last page rather than at the top.
    void aRecordOnTheLastPageIsShownWhereTheRangeEnds()
    {
        MainWindow w;
        open(w, m_log);
        LogView *view = logView(w);
        Answer a;
        answerNextDialog(a, [](JumpToTimeDialog *d) { setWallClock(d, QTime(10, 3, 18)); });
        pressCtrlG(w);
        QCOMPARE(view->currentRecord(), 198);
        QCOMPARE(view->verticalScrollBar()->value(), view->verticalScrollBar()->maximum());
        w.close();
    }

    void cancellingMovesNothing()
    {
        MainWindow w;
        open(w, m_log);
        LogView *view = logView(w);
        view->setCurrentRecord(20);
        const int top = view->verticalScrollBar()->value();
        Answer a;
        answerNextDialog(a, [](JumpToTimeDialog *d) { setWallClock(d, QTime(10, 1)); },
                         /*accept=*/false);
        pressCtrlG(w);
        QVERIFY(a.seen);
        QCOMPARE(view->currentRecord(), 20);
        QCOMPARE(view->verticalScrollBar()->value(), top);
        QCOMPARE(view->flashStrength(), 0.0);
        w.close();
    }

    // The dialog opens on where the reader IS, in the column's own digits.
    void theDialogStartsAtTheSelectedRecordsTime()
    {
        MainWindow w;
        open(w, m_log);
        logView(w)->setCurrentRecord(75);
        Answer a;
        QDateTime shown;
        answerNextDialog(a, [&shown](JumpToTimeDialog *d) {
            shown = d->findChild<QDateTimeEdit *>(QStringLiteral("jumpTimeEdit"))->dateTime();
        }, /*accept=*/false);
        pressCtrlG(w);
        QCOMPARE(shown.time(), QTime(10, 1, 15));
        w.close();
    }

    // A time whose record is filtered out lands on the next record that IS in view: the
    // scan reads the table's own rows, not the file's.
    void underAFilterItLandsOnTheNextRecordInView()
    {
        MainWindow w;
        open(w, m_log);
        // The FILTER pane's axis — the Highlighters pane carries an editor with the same
        // object names, which is the one a window-wide findChild may answer with.
        auto *pane = w.findChild<FilterPane *>();
        QVERIFY(pane);
        auto *group = pane->findChild<QGroupBox *>(QStringLiteral("priorityGroup"));
        auto *combo = pane->findChild<QComboBox *>(QStringLiteral("priorityCombo"));
        QVERIFY(group && combo);
        const int error = combo->findData(int(Priority::Error));
        QVERIFY(error >= 0);
        combo->setCurrentIndex(error);
        group->setChecked(true);
        QTRY_COMPARE(model(w)->rowCount(), kRecords / 10);

        Answer a;
        answerNextDialog(a, [](JumpToTimeDialog *d) { setWallClock(d, QTime(10, 0, 51)); });
        pressCtrlG(w);
        LogView *view = logView(w);
        QCOMPARE(model(w)->sourceRow(view->currentRecord()), 60);
        w.close();
    }

    // In a seconds mode the question is asked in seconds, read against the same baseline
    // the column counts from.
    void inASecondsColumnTheTimeIsAskedForInSeconds()
    {
        MainWindow w;
        open(w, m_log);
        w.findChild<QAction *>(QStringLiteral("timeDisplaySecondsAction"))->trigger();
        const qint64 at = model(w)->viewGeometry().records.at(120).timestamp;

        Answer a;
        answerNextDialog(a, [at](JumpToTimeDialog *d) {
            QVERIFY(!d->findChild<QDateTimeEdit *>(QStringLiteral("jumpTimeEdit")));
            auto *secs = d->findChild<QDoubleSpinBox *>(QStringLiteral("jumpSecondsEdit"));
            QVERIFY(secs);
            secs->setValue(double(at) / 1000.0 - 0.5); // half a second before record 120
        });
        pressCtrlG(w);
        QCOMPARE(logView(w)->currentRecord(), 120);
        w.close();
    }

    // Nowhere to land is SAID — on the transient channel, since a disabled action would
    // swallow Ctrl+G with no answer at all.
    void aTimePastTheEndSaysSoAndShowsTheLastRecord()
    {
        MainWindow w;
        open(w, m_log);
        Answer a;
        answerNextDialog(a, [](JumpToTimeDialog *d) { setWallClock(d, QTime(11, 0)); });
        pressCtrlG(w);
        QCOMPARE(logView(w)->currentRecord(), kRecords - 1);
        QVERIFY(!w.statusBar()->currentMessage().isEmpty());
        w.close();
    }

    void theActionNeedsALogInFront()
    {
        MainWindow w;
        w.show();
        auto *action = w.findChild<QAction *>(QStringLiteral("jumpToTimeAction"));
        QVERIFY(action);
        QCOMPARE(action->shortcut(), QKeySequence(Qt::CTRL | Qt::Key_G));
        QVERIFY(!action->isEnabled());
        open(w, m_log);
        QVERIFY(action->isEnabled());
        w.close();
    }

    // The band is only observable in pixels. It has to show OVER the selection colour,
    // because the record it marks is the one the jump just selected — which a wash of the
    // highlight colour would not — and it has to go away.
    void theLandedRecordFlashesAndTheFlashFades()
    {
        MainWindow w;
        open(w, m_log);
        LogView *view = logView(w);
        Answer a;
        answerNextDialog(a, [](JumpToTimeDialog *d) { setWallClock(d, QTime(10, 0, 40)); });
        pressCtrlG(w);
        QCOMPARE(view->currentRecord(), 40);
        QVERIFY(view->flashStrength() > 0.9); // held at full strength at first

        const QImage flashing = view->viewport()->grab().toImage();
        QTRY_COMPARE_WITH_TIMEOUT(view->flashStrength(), 0.0, LogView::kFlashMs * 4);
        const QImage settled = view->viewport()->grab().toImage();
        QCOMPARE(flashing.size(), settled.size());

        // Record 40 is the top line; its band is the first line. Compare a pixel row
        // through its middle, and one well below it that the band never reached.
        const int lh = view->fontMetrics().height();
        const int bandY = lh / 2;
        const int belowY = qMin(settled.height() - 1, lh * 5 + lh / 2);
        int differ = 0;
        int differBelow = 0;
        for (int x = 0; x < settled.width(); ++x) {
            differ += flashing.pixel(x, bandY) != settled.pixel(x, bandY);
            differBelow += flashing.pixel(x, belowY) != settled.pixel(x, belowY);
        }
        QVERIFY2(differ > settled.width() / 2,
                 qPrintable(QStringLiteral("only %1 of %2 pixels on the landed record changed")
                                .arg(differ).arg(settled.width())));
        QCOMPARE(differBelow, 0);
        // Selected throughout: the flash came and went OVER the selection.
        QCOMPARE(view->currentRecord(), 40);
        w.close();
    }
};

int main(int argc, char *argv[])
{
    QTemporaryDir configHome;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());
    qputenv("XDG_DATA_HOME", configHome.path().toUtf8());
    qputenv("HOME", configHome.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");

    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("loftail-test-jumptotime"));
    QApplication::setApplicationName(QStringLiteral("loftail-test-jumptotime"));

    TestJumpToTime tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "tst_jumptotime.moc"
