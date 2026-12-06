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
#include <QMenu>
#include <QMimeData>
#include <QSettings>
#include <QTemporaryDir>
#include <QUrl>

#include <QAbstractButton>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QTabWidget>
#include <QStatusBar>
#include <QTimer>

#include "DiscoveryBrowser.h"
#include "Document.h"
#include "DocumentContext.h"
#include "DocumentView.h"
#include "ConfigReset.h"
#include "FakeFetcher.h"
#include "HostBookmarkStore.h"
#include "PreferencesDialog.h"
#include "LogView.h"
#include "MainWindow.h"
#include "OpenRemoteDialog.h"
#include "RecentRemotes.h"
#include "RemoteLocation.h"
#include "RotationFetchOptions.h"
#include "UiColors.h"
#include "SessionStore.h"

using namespace loftail;

// dropEvent() is protected, and a synthesized QDropEvent does not survive
// QApplication's drag machinery when no drag is actually in progress — so call the
// handler directly. What is under test is loftail's decision about which URLs to
// accept, not Qt's drag-and-drop plumbing.
class DroppableWindow : public loftail::MainWindow
{
public:
    using loftail::MainWindow::dropEvent;
};

// M11 — a remote log through the real MainWindow (SPEC.md §3). The promise is that
// an ssh:// URL works everywhere a path does, so the assertions here are about the
// APPLICATION treating it as an ordinary path: one tab per file however it is
// spelled, a sensible tab title, recent files, and a session that round-trips.
//
// The transport is a fake (tests/FakeFetcher.h), so this runs offscreen with no
// network — which is the whole reason SourceFetcher exists as a seam.
class TestRemoteOpen : public QObject
{
    Q_OBJECT

private:
    static constexpr auto kPattern = "%d{%Y-%m-%d %H:%M:%S,%q} [%t] %-5p %c - %m%n";
    static constexpr auto kUrl = "ssh://deploy@web1/var/log/app.log";

    static QString url() { return QString::fromLatin1(kUrl); }
    // Distinct addresses for the format-dialog cases. The format cache is persistent and
    // shared across every case in this binary, and a cached format suppresses the prompt.
    static QString formatUrl()
    {
        return QStringLiteral("ssh://deploy@fmt1/var/log/app.log");
    }
    static QString bgUrl() { return QStringLiteral("ssh://deploy@bg1/var/log/app.log"); }

    static QByteArray sampleLog()
    {
        return "2026-07-21 00:00:01,000 [t0] INFO  logger.a - first\n"
               "2026-07-21 00:00:02,000 [t1] WARN  logger.b - second\n";
    }

    // The window exposes itself to tests through object names, as the other UI
    // tests do (tst_multidoc), rather than through accessors that exist only for them.
    static QTabWidget *tabs(const MainWindow &w)
    {
        return w.findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    }
    static int tabCount(const MainWindow &w)
    {
        QTabWidget *t = tabs(w);
        return t ? t->count() : -1;
    }
    static QString statusText(const MainWindow &w)
    {
        QLabel *label = w.findChild<QLabel *>(QStringLiteral("statusLabel"));
        return label ? label->text() : QString();
    }

    // What an open that produced no tab says for itself: the strip above the document
    // well, which the next ingest tick cannot rewrite (SPEC.md §3).
    static QString noticeText(const MainWindow &w)
    {
        auto *label = w.findChild<QLabel *>(QStringLiteral("openNoticeText"));
        return label ? label->text() : QString();
    }

    // Let the queued work of an open settle (the scan runs on a worker thread).
    static void settle(int ms = 600) { QTest::qWait(ms); }

    // Click `button` on the next modal QMessageBox to appear. Armed BEFORE the call
    // that raises it: QMessageBox::question() runs its own event loop and does not
    // return until something answers, so there is no later moment to do this from.
    // Polls rather than firing once, because the box is not up yet when this is armed.
    static void answerNextMessageBox(QMessageBox::StandardButton button)
    {
        auto *timer = new QTimer(qApp);
        timer->setInterval(10);
        QObject::connect(timer, &QTimer::timeout, timer, [timer, button] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            timer->stop();
            timer->deleteLater();
            if (QAbstractButton *b = box->button(button))
                b->click();
            else
                box->reject();
        });
        timer->start();
    }

private slots:
    // EVERY STORE A CASE HERE CAN LEAVE SOMETHING IN. The session is the one that bites:
    // sessionRoundTripsARemoteDocument() closes a window on purpose, so the next case's
    // MainWindow restores that tab in its constructor, and an openFile() of the same
    // address then RAISES the restored tab instead of opening it — which adds nothing to
    // the recent-files list, and remoteOpenIsRemembered() fails on a list that is correct
    // for what actually happened. Order dependence, found by tests/shuffle_cases.py.
    void init()
    {
        QSettings s;
        s.remove(QStringLiteral("session"));
        s.sync();
        clearLogSettings();
        // A saved host renames every remote tab on it, so one left behind by a case
        // would move the next case's tab titles.
        QVERIFY(HostBookmarkStore(HostBookmarkStore::defaultDir()).replaceAll({}));
    }

    void opensARemoteUrlAsATab();
    void equivalentSpellingsRaiseTheSameTab();
    void dropOfAnSshUrlOpens();
    void remoteOpenIsRemembered();
    void aRemoteOpenRemembersItsMachineAndClearingForgetsIt();
    void sessionRoundTripsARemoteDocument();
    void menuEntriesExist();
    void savedHostsAreOneFlatLevel();
    void refusedRemoteReportsWithoutOpeningATab();
    void aTransportRefusalKeepsTheTabAndSaysWhy();
    void unreachableRemoteOpensAWaitingTab();
    void savingOverwritesTheBookmarkOfTheSameName();
    void anInteractiveRemoteOpenStillGetsTheFormatDialog();
    void aBackgroundResumeRaisesNoFormatDialog();
    void aChangedReasonReachesTheViewTheTabAndTheStatusBar();
    void aDisconnectKeepsTheRecordsAndSaysSoBesideThem();
    void aSavedHostNamesTheTabRatherThanItsAddress();
    void aDiscoveredTabKeepsItsTypeWatchedUntilItCloses();
    void aContinuedRotationKeepsTheRecordsAndMarksWhereItJoined();
    void aGapIsDrawnApartFromAContinuedJoin();
    void reloadingALogContinuedAcrossRotationsStartsItFresh();
};

void TestRemoteOpen::opensARemoteUrlAsATab()
{
    FakeRemoteFarm farm;
    farm.at(url())->setInitialContent(sampleLog());

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle();

    QCOMPARE(tabCount(window), 1);
    // A remote tab always says which machine it is reading, alone or not
    // (TabLabels.h). The title bar and the status line name the log in full.
    QCOMPARE(tabs(window)->tabText(0), QStringLiteral("app.log (web1)"));
    QCOMPARE(window.windowTitle(), QStringLiteral("loftail — app.log (web1)"));
    QVERIFY(statusText(window).contains(QStringLiteral("app.log (web1)")));
    QVERIFY(statusText(window).contains(QStringLiteral("2 records")));
}

void TestRemoteOpen::equivalentSpellingsRaiseTheSameTab()
{
    FakeRemoteFarm farm;
    farm.at(url())->setInitialContent(sampleLog());

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle();
    QCOMPARE(tabCount(window), 1);

    // The same file written four ways. Without normalization each would open its own
    // tab on one file — and remember its format four times over.
    window.openFile(QStringLiteral("ssh://deploy@web1:22/var/log/app.log"),
                    QString::fromLatin1(kPattern));
    window.openFile(QStringLiteral("sftp://deploy@web1/var/log/app.log"),
                    QString::fromLatin1(kPattern));
    window.openFile(QStringLiteral("SSH://deploy@web1/var/log/app.log"),
                    QString::fromLatin1(kPattern));
    settle(300);

    QCOMPARE(tabCount(window), 1);
    // And one connection, not four.
    QCOMPARE(farm.at(url())->startCount(), 1);
}

void TestRemoteOpen::dropOfAnSshUrlOpens()
{
    FakeRemoteFarm farm;
    farm.at(url())->setInitialContent(sampleLog());

    DroppableWindow window;

    // Dragging a file out of a file manager's SSH mount produces an sftp:// URL,
    // which is not a local file and so used to be silently ignored.
    QMimeData mime;
    mime.setUrls({QUrl(QStringLiteral("sftp://deploy@web1/var/log/app.log"))});
    QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    window.dropEvent(&drop);
    settle();

    QCOMPARE(tabCount(window), 1);
    QCOMPARE(tabs(window)->tabText(0), QStringLiteral("app.log (web1)"));
}

void TestRemoteOpen::remoteOpenIsRemembered()
{
    FakeRemoteFarm farm;
    farm.at(url())->setInitialContent(sampleLog());

    QSettings().remove(QStringLiteral("recentFiles"));
    {
        MainWindow window;
        window.openFile(url(), QString::fromLatin1(kPattern));
        settle();
    }

    const QStringList recent = QSettings().value(QStringLiteral("recentFiles")).toStringList();
    QVERIFY(recent.contains(RemoteLocation::normalize(url())));
    // The recent-files list is written to a settings file and shown in a menu, so it
    // must carry no credential even when one was typed into the address.
    for (const QString &entry : recent)
        QVERIFY(!entry.contains(QStringLiteral("hunter2")));
}

void TestRemoteOpen::aRemoteOpenRemembersItsMachineAndClearingForgetsIt()
{
    // What File ▸ Open Remote lists first (RecentRemotes.h), recorded where the recent files
    // are and so by every route that opens a log — newest first, one entry per machine.
    const QString second = QStringLiteral("ssh://deploy@web2/var/log/app.log");
    const QString sameHost = QStringLiteral("ssh://deploy@web1/var/log/other.log");
    FakeRemoteFarm farm;
    for (const QString &address : {url(), second, sameHost})
        farm.at(address)->setInitialContent(sampleLog());

    const QString key = QStringLiteral("recentRemoteMachines");
    QSettings().remove(key);
    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    window.openFile(second, QString::fromLatin1(kPattern));
    settle();
    QCOMPARE(QSettings().value(key).toStringList(),
             (QStringList{recentRemoteMachineKey(second), recentRemoteMachineKey(url())}));

    // A second log on the first machine moves that machine to the front, and adds nothing.
    window.openFile(sameHost, QString::fromLatin1(kPattern));
    settle();
    QCOMPARE(QSettings().value(key).toStringList(),
             (QStringList{recentRemoteMachineKey(url()), recentRemoteMachineKey(second)}));

    // Clear Recent Files forgets it with the files: what was opened is forgotten everywhere.
    auto *clear = window.findChild<QAction *>(QStringLiteral("clearRecentFilesAction"));
    QVERIFY(clear);
    clear->trigger();
    QVERIFY(!QSettings().contains(key));
}

void TestRemoteOpen::sessionRoundTripsARemoteDocument()
{
    FakeRemoteFarm farm;
    farm.at(url())->setInitialContent(sampleLog());

    {
        MainWindow window;
        window.openFile(url(), QString::fromLatin1(kPattern));
        settle();
        QCOMPARE(tabCount(window), 1);
        window.close(); // triggers saveSession(), as a real quit does
    }

    // The session stores the URL in the existing `path` string — no schema change was
    // needed for any of this, which is the point worth pinning.
    QSettings store;
    const Session session = SessionStore::load(store);
    QCOMPARE(session.documents.size(), 1);
    QCOMPARE(session.documents.at(0).path, RemoteLocation::normalize(url()));

    {
        MainWindow window; // the constructor restores the session
        settle();
        QCOMPARE(tabCount(window), 1);
        QCOMPARE(tabs(window)->tabText(0), QStringLiteral("app.log (web1)"));
        QVERIFY(statusText(window).contains(QStringLiteral("2 records")));
    }
}

void TestRemoteOpen::menuEntriesExist()
{
    MainWindow window;
    auto *openRemote = window.findChild<QAction *>(QStringLiteral("openRemoteAction"));
    QVERIFY(openRemote);
    auto *hosts = window.findChild<QMenu *>(QStringLiteral("remoteHostsMenu"));
    QVERIFY(hosts);

    // LIVE IN EVERY BUILD since M28: telnet and ONVIF discovery need no optional dependency,
    // so a build without libssh2 still opens remote logs — and says what it cannot do.
    QVERIFY(openRemote->isEnabled());
    QVERIFY(hosts->isEnabled());
    auto *parameters = window.findChild<QAction *>(QStringLiteral("remoteParametersAction"));
    QVERIFY(parameters);
    QVERIFY(parameters->isEnabled());
#if !defined(LOFTAIL_HAVE_SSH)
    QVERIFY(openRemote->toolTip().contains(QStringLiteral("without SSH support")));
#endif
}

void TestRemoteOpen::savedHostsAreOneFlatLevel()
{
    // Every remembered log is one entry in Remote Hosts — "host: /path" — rather than
    // a per-host submenu holding its paths. A host with nothing remembered is still
    // listed on its own, because it reopens the form pre-filled.
    HostBookmarkStore store(HostBookmarkStore::defaultDir());
    HostBookmark web1;
    web1.user = QStringLiteral("deploy");
    web1.host = QStringLiteral("web1");
    web1.paths = {QStringLiteral("/var/log/app.log"), QStringLiteral("/var/log/other.log")};
    HostBookmark db1;
    db1.host = QStringLiteral("db1");
    db1.label = QStringLiteral("Database");
    QVERIFY(store.replaceAll({web1, db1}));

    MainWindow window;
    auto *hosts = window.findChild<QMenu *>(QStringLiteral("remoteHostsMenu"));
    QVERIFY(hosts);

    QStringList texts;
    for (QAction *action : hosts->actions()) {
        QVERIFY(!action->menu()); // nothing here opens a second level
        texts << action->text();
    }
    QCOMPARE(texts,
             QStringList({QStringLiteral("web1: /var/log/app.log"),
                          QStringLiteral("web1: /var/log/other.log"),
                          QStringLiteral("Database...")}));

    QVERIFY(store.replaceAll({})); // leave the store as the other cases expect it
}

void TestRemoteOpen::refusedRemoteReportsWithoutOpeningATab()
{
    // A refusal decided with NO I/O — no transport could be built for this address at
    // all. Those are still an open failure with no tab, exactly as a malformed path is,
    // because there is nothing to put in a tab and nothing that could change.
    // setStartFailure() is what models that since M17; a refusal by the far END is
    // aTransportRefusalKeepsTheTabAndSaysWhy() below.
    FakeRemoteFarm farm;
    farm.at(url())->setStartFailure(QStringLiteral("Authentication to deploy@web1 failed."));

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle(200);

    // A failed open leaves the window exactly as it was — the same contract a bad
    // local path has — and explains itself in the notice strip rather than a dialog.
    // The strip and not the status bar because there is no tab for it to report into
    // and updateStatus() rewrites that label on the next tick of any other open log.
    QCOMPARE(tabCount(window), 0);
    QVERIFY(noticeText(window).contains(QStringLiteral("Authentication")));
    QVERIFY(noticeText(window).contains(QStringLiteral("app.log (web1)")));
}

void TestRemoteOpen::unreachableRemoteOpensAWaitingTab()
{
    // M13, and the contrast with the case above is the whole point: a host that is
    // DOWN is not a host that says no. The tab opens, says it is waiting, and picks the
    // log up when the host comes back — without the user reopening anything.
    FakeRemoteFarm farm;
    auto remote = farm.at(url());
    remote->setInitialContent(sampleLog());
    remote->setInitiallyUnavailable(QStringLiteral("Cannot reach web1:22 — Connection refused"));

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle(200);

    QCOMPARE(tabCount(window), 1);
    // Marked in the tab bar, so a log that is not there is tellable from an empty one.
    QCOMPARE(tabs(window)->tabText(0), QStringLiteral("◦ app.log (web1)"));
    QVERIFY(statusText(window).contains(QStringLiteral("Connection refused")));

    auto *view = window.findChild<LogView *>(QStringLiteral("logView"));
    QVERIFY(view);
    QCOMPARE(view->recordCount(), 0);
    QVERIFY(!view->placeholderText().isEmpty()); // and it says so in the view itself

    // The host comes back. The watch tick — a real one, on the real 750 ms timer —
    // brings the log in with no reopening and no dialog.
    remote->becomeAvailable();
    QTRY_VERIFY_WITH_TIMEOUT(view->recordCount() > 0, 5000);
    QCOMPARE(tabs(window)->tabText(0), QStringLiteral("app.log (web1)"));
    QVERIFY(statusText(window).contains(QStringLiteral("2 records")));
}

void TestRemoteOpen::savingOverwritesTheBookmarkOfTheSameName()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HostBookmarkStore store(dir.path());
    OpenRemoteDialog dialog(&store);

    auto *list = dialog.findChild<QListWidget *>(QStringLiteral("remoteBookmarkList"));
    auto *name = dialog.findChild<QLineEdit *>(QStringLiteral("remoteNameField"));
    auto *host = dialog.findChild<QLineEdit *>(QStringLiteral("remoteHostField"));
    auto *path = dialog.findChild<QLineEdit *>(QStringLiteral("remotePathField"));
    QVERIFY(list && name && host && path);

    // By object name, not by label: the button's text is now part of what it tells the
    // user — it reads "Update" whenever pressing it would replace an existing row —
    // and it carries an accelerator, so its text() is never the bare word either.
    auto *save = dialog.findChild<QPushButton *>(QStringLiteral("remoteSaveButton"));
    auto *remove = dialog.findChild<QPushButton *>(QStringLiteral("remoteRemoveButton"));
    QVERIFY(save && remove);

    const auto fill = [&](const QString &n, const QString &h, const QString &p) {
        name->setText(n);
        host->setText(h);
        path->setText(p);
    };

    fill(QStringLiteral("prod"), QStringLiteral("web1"), QStringLiteral("/var/log/a.log"));
    save->click();
    QCOMPARE(list->count(), 1);
    QCOMPARE(list->item(0)->text(), QStringLiteral("prod"));

    // Same name, same machine, another log: one entry still, now remembering both —
    // the Remote Hosts submenu lists a host's logs under it.
    fill(QStringLiteral("prod"), QStringLiteral("web1"), QStringLiteral("/var/log/b.log"));
    save->click();
    QCOMPARE(list->count(), 1);
    QCOMPARE(store.all().size(), 1);
    QCOMPARE(store.all().at(0).paths.size(), 2);

    // Same name, different machine: the name has been reused for something else, so it
    // is overwritten outright and the old machine's paths do not follow it over.
    fill(QStringLiteral("prod"), QStringLiteral("web2"), QStringLiteral("/var/log/c.log"));
    save->click();
    QCOMPARE(list->count(), 1);
    QCOMPARE(store.all().size(), 1);
    QCOMPARE(store.all().at(0).host, QStringLiteral("web2"));
    QCOMPARE(store.all().at(0).paths, QStringList{QStringLiteral("/var/log/c.log")});

    // A new name is a new entry, on the same machine or not.
    fill(QStringLiteral("staging"), QStringLiteral("web2"), QStringLiteral("/var/log/c.log"));
    save->click();
    QCOMPARE(list->count(), 2);

    // Remove goes by the same identity, so it takes the row that was clicked. It asks
    // first — a saved host may be carrying a remembered password and there is no undo.
    list->setCurrentRow(0);
    answerNextMessageBox(QMessageBox::No);
    remove->click();
    QCOMPARE(list->count(), 2); // declined: nothing removed

    answerNextMessageBox(QMessageBox::Yes);
    remove->click();
    QCOMPARE(list->count(), 1);
    QCOMPARE(list->item(0)->text(), QStringLiteral("staging"));
}

void TestRemoteOpen::aTransportRefusalKeepsTheTabAndSaysWhy()
{
    // A refusal by the far end — a rejected password, a changed host key. Since M17 the
    // tab is already on screen by the time the answer comes back, so tearing it down
    // would mean a tab appearing and vanishing on its own. It stays and reports the
    // transport's own words instead, and File ▸ Reconnect is how the user tries again
    // (SPEC.md §3).
    FakeRemoteFarm farm;
    auto remote = farm.at(url());
    remote->setInitialContent(sampleLog());
    remote->setConnectRefusal(QStringLiteral("Authentication to deploy@web1 failed."));

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle(200);

    QCOMPARE(tabCount(window), 1);
    QCOMPARE(tabs(window)->tabText(0), QStringLiteral("◦ app.log (web1)"));
    QVERIFY(statusText(window).contains(QStringLiteral("Authentication")));

    auto *view = window.findChild<LogView *>(QStringLiteral("logView"));
    QVERIFY(view);
    QCOMPARE(view->recordCount(), 0);
    QVERIFY(view->placeholderText().contains(QStringLiteral("Authentication")));

    // Reconnect is offered, because a refused spooled log still has its spool.
    auto *reconnect = window.findChild<QAction *>(QStringLiteral("reconnectAction"));
    QVERIFY(reconnect);
    QVERIFY(reconnect->isEnabled());
}

void TestRemoteOpen::anInteractiveRemoteOpenStillGetsTheFormatDialog()
{
    // THE SILENT REGRESSION THIS PREVENTS. openWithSettings() suppresses the format
    // prompt for a waiting document, and since M17 EVERY remote log opens waiting — so
    // without the deferral, no remote log would ever see Preferences again,
    // M8's autodetection would be unreachable for them, and nothing would be persisted,
    // so every reopen would repeat the non-offer. All without an error anywhere.
    FakeRemoteFarm farm;
    // A URL of its own: the format cache is shared across the cases in this binary,
    // and a cached format would suppress the very prompt being tested.
    auto remote = farm.at(formatUrl());
    // Content the default pattern cannot parse, so the dialog is genuinely warranted.
    remote->setInitialContent(QByteArrayLiteral("<12>Jul 21 00:00:01 host app: first\n"
                                                "<12>Jul 21 00:00:02 host app: second\n"));
    remote->setConnectDelayed();

    // A STACK timer, deliberately, and not one parented to qApp. It captures `shown` by
    // reference, and a QVERIFY that fails returns from this function immediately — so a
    // heap timer would outlive the frame it points into and fire again during a later
    // test, reading freed stack. That is a segfault whose cause is nowhere near where it
    // lands. A stack timer dies with the frame on every path, including that one.
    bool shown = false;
    QTimer watcher;
    watcher.setInterval(10);
    QObject::connect(&watcher, &QTimer::timeout, &watcher, [&watcher, &shown] {
        auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!qobject_cast<loftail::PreferencesDialog *>(dlg))
            return;
        shown = true;
        watcher.stop();
        dlg->reject(); // declining is enough; the point is that it was offered
    });
    watcher.start();

    MainWindow window;
    window.show();
    // No pattern passed, so this is the "prompt if the default does not match" path an
    // ordinary File ▸ Open takes.
    window.openFile(formatUrl());
    QCOMPARE(tabCount(window), 1); // the tab is there before anything has connected

    remote->becomeAvailable();
    QTRY_VERIFY_WITH_TIMEOUT(shown, 5000);
}

void TestRemoteOpen::aBackgroundResumeRaisesNoFormatDialog()
{
    // The other side of the same rule, and the one §6.5 has always insisted on: a log
    // arriving on a watch tick raises nothing when its tab is NOT the one on screen,
    // because the user is reading something else and a modal dialog over it is an
    // interruption about a file they are not looking at.
    //
    // What makes the tab a background one is the second log below, and nothing else.
    // This case used to arrange it by passing a --pattern, back when a supplied pattern
    // silently switched the prompt off — which is the very thing bugs.md 15 was about:
    // a pattern is judged against the log now, so a pattern that does not fit owes a
    // dialog exactly as a resolved node does, and only the tab being in the background
    // withholds it.
    FakeRemoteFarm farm;
    auto remote = farm.at(bgUrl());
    remote->setInitialContent(QByteArrayLiteral("<12>Jul 21 00:00:01 host app: first\n"));
    remote->setConnectDelayed();

    // The log that takes the window while the one above is still connecting. It parses,
    // so it asks nothing of its own.
    const QString front = QStringLiteral("ssh://deploy@bg2/var/log/app.log");
    auto other = farm.at(front);
    other->setInitialContent(sampleLog());

    // Stack-scoped for the reason given in the case above: it captures `shown`, and an
    // assertion that fails returns from here without running any teardown.
    bool shown = false;
    QTimer watcher;
    watcher.setInterval(10);
    QObject::connect(&watcher, &QTimer::timeout, &watcher, [&shown] {
        auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (qobject_cast<loftail::PreferencesDialog *>(dlg)) {
            shown = true;
            dlg->reject();
        }
    });
    watcher.start();

    MainWindow window;
    window.show();
    window.openFile(bgUrl(), QString::fromLatin1(kPattern));
    window.openFile(front, QString::fromLatin1(kPattern)); // this tab is now the active one
    QCOMPARE(tabCount(window), 2);
    remote->becomeAvailable();

    // Wait for the background resume to have happened, then check nothing was raised on
    // the way. Its own view, taken by tab index — it was opened first, and its address
    // is not the string passed in: openFile() normalizes a remote URL (the port is
    // filled in), so a lookup by path here would compare against the wrong spelling.
    auto *dv = qobject_cast<DocumentView *>(tabs(window)->widget(0));
    QVERIFY(dv);
    QVERIFY(dv != tabs(window)->currentWidget());
    QTRY_VERIFY_WITH_TIMEOUT(dv->logView()->recordCount() > 0, 5000);
    settle(300);
    watcher.stop();

    QVERIFY(!shown);
    // It says where to fix it instead, which is the whole of §6.5's alternative — on the
    // context that owns the log, since the status bar is describing the other tab.
    QVERIFY(dv->context()->formatNotice.contains(QStringLiteral("format not recognised")));
}

void TestRemoteOpen::aChangedReasonReachesTheViewTheTabAndTheStatusBar()
{
    // THREE SURFACES, and only one of them used to follow. A spooled log opens on
    // "Connecting…" because the worker has not answered yet (M17), and the answer
    // arrives on a later poll tick. The status bar tracked it; the view placeholder and
    // the tab tooltip were written once, on the waiting transition, and stayed there
    // for the life of the tab — so a refused archive member said "Connecting…" in the
    // middle of an empty table with no network anywhere.
    const QString address = QStringLiteral("ssh://deploy@refuse1/var/log/app.log");
    FakeRemoteFarm farm;
    auto remote = farm.at(address);
    remote->setInitialContent(sampleLog());
    remote->setConnectDelayed();

    MainWindow window;
    window.openFile(address, QString::fromLatin1(kPattern));
    settle(200);

    QCOMPARE(tabCount(window), 1);
    auto *view = window.findChild<LogView *>(QStringLiteral("logView"));
    QVERIFY(view);
    QVERIFY(view->placeholderText().contains(QStringLiteral("connecting"), Qt::CaseInsensitive));

    const QString refusal =
        QStringLiteral("The archive holds no member named var/log/nosuch.log.");
    remote->refuseWhileWaiting(refusal);

    // The 750 ms poll tick is what notices; nothing else is driving this.
    QTRY_VERIFY_WITH_TIMEOUT(view->placeholderText().contains(QStringLiteral("no member")),
                             5000);
    QVERIFY(tabs(window)->tabToolTip(0).contains(QStringLiteral("no member")));
    QVERIFY(statusText(window).contains(QStringLiteral("no member")));

    // And the second symptom, which is the half users read first: updateStatus() only
    // joins the reason to the source status when they differ, so a reason that tracks
    // the status collapses "Connecting…  |  The archive holds no member…" back to one
    // sentence.
    QVERIFY(!statusText(window).contains(QStringLiteral("connecting"), Qt::CaseInsensitive));
    QVERIFY(!statusText(window).contains(QStringLiteral("  |  ")));
    QCOMPARE(statusText(window), refusal);

    // Still a waiting tab, not a failed one: the ◦ is there and the record count is 0.
    QVERIFY(tabs(window)->tabText(0).startsWith(QString::fromUtf8("◦ ")));
    QCOMPARE(view->recordCount(), 0);
}

// THE SAME THREE SURFACES ONE STATE OVER, and the point is that the middle one is not
// available here. A log that has already been fetched keeps its records when the link
// drops (SPEC.md §3), so there is no empty table for a placeholder to explain anything
// in — the sentence has to sit beside the records instead, and the tab has to carry a
// mark of its own or a background tab says nothing at all.
void TestRemoteOpen::aDisconnectKeepsTheRecordsAndSaysSoBesideThem()
{
    FakeRemoteFarm farm;
    auto remote = farm.at(url());
    remote->setInitialContent(sampleLog());

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle();

    auto *view = window.findChild<LogView *>(QStringLiteral("logView"));
    QVERIFY(view);
    const int before = view->recordCount();
    QVERIFY(before > 0);

    auto *page = window.findChild<DocumentView *>();
    QVERIFY(page);
    QVERIFY(page->staleBar());
    QVERIFY(page->staleBar()->isHidden());

    const QString gone = QStringLiteral("Lost the connection to web1 — reconnecting…");
    remote->becomeUnavailable(gone);

    // The 750 ms poll tick is what notices; nothing else is driving this.
    QTRY_VERIFY_WITH_TIMEOUT(!page->staleBar()->isHidden(), 5000);

    // Nothing was emptied, and nothing took the reader's place in the log.
    QCOMPARE(view->recordCount(), before);
    QVERIFY(view->placeholderText().isEmpty());

    // The strip says what happened and how much of the log it is showing, and offers
    // the one gesture worth having here.
    auto *text = window.findChild<QLabel *>(QStringLiteral("staleBarText"));
    QVERIFY(text);
    QVERIFY(text->text().contains(gone));
    QVERIFY(text->text().contains(QString::number(before)));
    QVERIFY(window.findChild<QPushButton *>(QStringLiteral("staleBarReconnect")));

    // The tab wears a mark of its own — not the waiting ◦, which means "no records" —
    // and the reason is on its tooltip, the mark having room for no words.
    QVERIFY(tabs(window)->tabText(0).startsWith(QString::fromUtf8("⊘ ")));
    QVERIFY(tabs(window)->tabToolTip(0).contains(gone));

    // And the status bar keeps the record count it always shows, with the reason
    // appended rather than replacing it: the log is still readable.
    QVERIFY(statusText(window).contains(gone));
    QVERIFY(statusText(window).contains(QStringLiteral("records")));

    // Back again: every surface clears, with nothing left behind.
    remote->becomeAvailable();
    QTRY_VERIFY_WITH_TIMEOUT(page->staleBar()->isHidden(), 5000);
    QVERIFY(!tabs(window)->tabText(0).startsWith(QString::fromUtf8("⊘ ")));
    QVERIFY(!statusText(window).contains(gone));
    QCOMPARE(view->recordCount(), before);
}

// The name a host was saved under in File ▸ Remote Hosts is what its tabs call it — which
// is the whole point of naming a host whose address is an IP nobody reads a tab by. The
// match is the connection's identity (user, host, port), so the bookmark must name the
// same account the address does.
void TestRemoteOpen::aSavedHostNamesTheTabRatherThanItsAddress()
{
    // The farm FIRST: it switches QStandardPaths into test mode, which moves
    // HostBookmarkStore::defaultDir(), so a host saved before it is saved somewhere the
    // window never reads.
    FakeRemoteFarm farm;
    farm.at(url())->setInitialContent(sampleLog());

    HostBookmarkStore store(HostBookmarkStore::defaultDir());
    HostBookmark web1;
    web1.user = QStringLiteral("deploy");
    web1.host = QStringLiteral("web1");
    web1.label = QStringLiteral("Production");
    QVERIFY(store.replaceAll({web1}));

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle();

    QCOMPARE(tabCount(window), 1);
    QCOMPARE(tabs(window)->tabText(0), QStringLiteral("app.log (Production)"));
    // The tooltip is still the full address: the name says which machine, the address
    // says exactly where.
    QVERIFY(tabs(window)->tabToolTip(0).startsWith(RemoteLocation::normalize(url())));

    QVERIFY(store.replaceAll({})); // inside the farm's test mode, where it was written
}

namespace {

// A browser that looks for nothing: the case is about WHICH types are watched, and a real
// backend would go looking on whatever network the runner has.
class SilentBrowser final : public DiscoveryBrowser
{
public:
    using DiscoveryBrowser::DiscoveryBrowser;
    void start(const RemoteType &) override {}
    void stop() override {}
};

} // namespace

void TestRemoteOpen::aDiscoveredTabKeepsItsTypeWatchedUntilItCloses()
{
    // The standing watch follows the set of open logs (DiscoveryWatch.h): browsing a type
    // starts with the first log open on one of its devices and stops with the last — and a
    // window with no such log browses nothing at all.
    FakeRemoteFarm farm;
    setDiscoveryBrowserFactory([](const RemoteType &, QObject *parent) {
        return std::make_unique<SilentBrowser>(parent);
    });
    const QString address = QStringLiteral("discover://Lab%20Cams/cam-1/var/log/app.log");
    farm.at(address)->setInitialContent(sampleLog());

    HostBookmarkStore store(HostBookmarkStore::defaultDir());
    RemoteType cams;
    cams.name = QStringLiteral("Lab Cams");
    cams.connection = RemoteType::Connection::Telnet;
    RemoteType printers;
    printers.name = QStringLiteral("Printers");
    QVERIFY(store.replaceTypes({cams, printers}));

    {
        MainWindow window;
        QVERIFY(window.watchedRemoteTypes().isEmpty());
        window.openFile(address, QString::fromLatin1(kPattern));
        settle();
        QCOMPARE(tabCount(window), 1);
        // The type of the open log, and not every type there is.
        QCOMPARE(window.watchedRemoteTypes(), QStringList{QStringLiteral("Lab Cams")});

        auto *close = window.findChild<QAction *>(QStringLiteral("closeTabAction"));
        QVERIFY(close);
        close->trigger();
        QTRY_COMPARE(tabCount(window), 0);
        QTRY_VERIFY(window.watchedRemoteTypes().isEmpty());
    }

    setDiscoveryBrowserFactory(nullptr);
    QVERIFY(store.replaceTypes({})); // inside the farm's test mode, where it was written
}

// A ROTATION CONTINUED rather than re-read (SPEC.md §3): the records the log already had stay
// where they were, the old file's unread line and then the new file's follow them, a rule is
// drawn where the new file begins, and the reader is told — none of which a rotation under a
// log with no scheme does. The fetcher's half of this is tst_rotationcontinued; this is what
// the window makes of the marks it publishes.
void TestRemoteOpen::aContinuedRotationKeepsTheRecordsAndMarksWhereItJoined()
{
    FakeRemoteFarm farm;
    auto remote = farm.at(url());
    remote->setInitialContent(sampleLog());

    MainWindow window;
    window.resize(1000, 600);
    window.show();
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle();

    auto *view = window.findChild<LogView *>(QStringLiteral("logView"));
    QVERIFY(view);
    QCOMPARE(view->recordCount(), 2);
    QVERIFY(view->rotationDividers().isEmpty());

    remote->rotateContinued("2026-07-21 00:00:03,000 [t0] INFO  logger.a - third\n",
                            "2026-07-21 00:00:04,000 [t0] INFO  logger.a - fourth\n");
    QTRY_COMPARE_WITH_TIMEOUT(view->recordCount(), 4, 5000);

    // Nothing was re-read: no generation moved, so every record the reader had is still the
    // same record, in the same place.
    QCOMPARE(remote->status().generation, quint64(1));

    // The rule sits over the first record of the NEW file — the fourth — and nowhere else.
    QTRY_COMPARE_WITH_TIMEOUT(view->rotationDividers().size(), 1, 5000);
    const LogView::RotationDivider d = view->rotationDividers().first();
    QCOMPARE(d.y, 3 * view->lineHeight());
    QCOMPARE(d.mark.kind, SegmentMark::Kind::Continued);

    // And it is DRAWN: no assertion about a list of dividers can tell a painted rule from
    // one that was only computed. Read off the right-hand edge, which no short record's text
    // reaches.
    const QImage shot = view->viewport()->grab().toImage();
    const int x = shot.width() - 3;
    // Within one step of eight bits: the colour is computed in floating point and the image
    // holds a byte per channel.
    const QColor rule = mutedColor(view->palette());
    const auto isRule = [&rule](const QColor &c) {
        return qAbs(c.red() - rule.red()) <= 1 && qAbs(c.green() - rule.green()) <= 1
            && qAbs(c.blue() - rule.blue()) <= 1;
    };
    bool drawn = false;
    for (int y = qMax(0, d.y - 1); y <= qMin(shot.height() - 1, d.y + 3); ++y)
        drawn = drawn || isRule(shot.pixelColor(x, y));
    QVERIFY2(drawn, "no rule was painted where the rotation joined");
    bool elsewhere = false;
    for (int y = 0; y < d.y - 4 && y < shot.height(); ++y)
        elsewhere = elsewhere || isRule(shot.pixelColor(x, y));
    QVERIFY2(!elsewhere, "a rule was painted where nothing joined");

    // Said once, in words of its own: "reloaded" would claim the records went and came back.
    QVERIFY2(window.statusBar()->currentMessage().contains(QStringLiteral("rotated")),
             qPrintable(window.statusBar()->currentMessage()));
    QVERIFY(!window.statusBar()->currentMessage().contains(QStringLiteral("reloaded")));
}

void TestRemoteOpen::aGapIsDrawnApartFromAContinuedJoin()
{
    FakeRemoteFarm farm;
    auto remote = farm.at(url());
    remote->setInitialContent(sampleLog());

    MainWindow window;
    window.resize(1000, 600);
    window.show();
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle();
    auto *view = window.findChild<LogView *>(QStringLiteral("logView"));
    QVERIFY(view);

    remote->rotateContinued(QByteArray(), "2026-07-21 00:00:04,000 [t0] INFO  logger.a - next\n",
                            /*gap=*/true);
    QTRY_COMPARE_WITH_TIMEOUT(view->rotationDividers().size(), 1, 5000);
    QCOMPARE(view->rotationDividers().first().mark.kind, SegmentMark::Kind::Gap);
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("missing")));

    // Drawn in the warning colour, which a continued join never is.
    const LogView::RotationDivider d = view->rotationDividers().first();
    const QImage shot = view->viewport()->grab().toImage();
    const QColor warn = warningColor(view->palette());
    bool drawn = false;
    for (int x = 0; x < shot.width() && !drawn; ++x)
        for (int y = qMax(0, d.y - 1); y <= qMin(shot.height() - 1, d.y + 3); ++y)
            drawn = drawn || (qAbs(shot.pixelColor(x, y).red() - warn.red()) <= 1
                              && qAbs(shot.pixelColor(x, y).green() - warn.green()) <= 1
                              && qAbs(shot.pixelColor(x, y).blue() - warn.blue()) <= 1);
    QVERIFY2(drawn, "a gap was not drawn in the warning colour");
}

// RELOAD STARTS FRESH for a log continued across rotations: it asks the transport for a new
// generation rather than re-reading the spool, which would hand back every rotation the
// reload is for getting rid of. Under no scheme it re-reads, as it always has.
void TestRemoteOpen::reloadingALogContinuedAcrossRotationsStartsItFresh()
{
    FakeRemoteFarm farm;
    auto remote = farm.at(url());
    remote->setInitialContent(sampleLog());

    MainWindow window;
    window.openFile(url(), QString::fromLatin1(kPattern));
    settle();
    auto *reload = window.findChild<QAction *>(QStringLiteral("reloadAction"));
    QVERIFY(reload);

    reload->trigger();
    settle(200);
    QCOMPARE(remote->freshCount(), 0);

    // AFTER the open, which primes the log's own setting — none — over anything set before.
    setRotationTemplate(url(), QStringLiteral("{name}.1"));
    reload->trigger();
    QCOMPARE(remote->freshCount(), 1);
    clearRotationTemplates();
}

int main(int argc, char *argv[])
{
    // Isolate persistent state: recent files, the format cache and the session must
    // all start empty, and spool files must not land in the developer's real cache.
    QTemporaryDir configHome;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());
    qputenv("XDG_DATA_HOME", configHome.path().toUtf8());
    qputenv("XDG_CACHE_HOME", configHome.path().toUtf8());
    qputenv("HOME", configHome.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");

    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("loftail-test"));
    QApplication::setApplicationName(QStringLiteral("loftail-test-remoteopen"));

    TestRemoteOpen tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "tst_remoteopen.moc"
