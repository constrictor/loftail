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

#include <algorithm>

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QFile>
#include <QFontDatabase>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QTextCursor>
#include <QSettings>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QElapsedTimer>
#include <QCloseEvent>

#include "ConfigFileIO.h"
#include "ConfigReset.h"
#include "ConfigView.h"
#include "DocumentView.h"
#include "FindBar.h"
#include "Fonts.h"
#include "LogFileStore.h"
#include "LogProfile.h"
#include "LogSettings.h"
#include "LogSettingsStore.h"
#include "MainWindow.h"
#include "RestartDialog.h"
#include "RetryCountdown.h"
#include "SessionStore.h"
#include "UiColors.h"

using namespace loftail;

// The config-file editor as a page in the document well (SPEC.md §4), driven through a
// real MainWindow.
//
// Everything here is about the SEAM rather than about editing text: a second kind of page
// in a well that has held exactly one kind since M9. What that seam gets wrong, it gets
// wrong silently — an action that acts on the log behind the editor, a tab that cannot be
// closed, a font that stops following the zoom — so the assertions are on the surfaces
// those failures actually show up on.
class TestConfigEditor : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();

    void theEditorOpensAsATabBesideTheLog();
    void aMissingConfigFileOpensEmptyAndSayingSo();
    void theEditorUsesTheLogFontAndFollowsAZoom();
    void tabStillIndentsInTheEditorRatherThanHidingThePanes();
    void anEditorAloneInTheWindowShowsNoPanes();
    void saveIsVisibleOnlyOnAnEditorTab();
    void anEditedTabIsMarkedAndSavingClearsTheMark();
    void savingWritesTheBytesAndPreservesPermissions();
    void aSavedConfigKeepsTheEncodingTheBomAndTheLineEndingsItWasReadWith();
    void aConfigWhoseTextBeginsWithAMarkIsSavedWhole();
    void aSaveThatWouldNotReadBackIsRefusedAndTheEditsStay();
    void aMissingDirectoryIsRefusedByName();
    void perLogActionsDoNotActOnTheLogBehindTheEditor();
    void findSearchesTheEditorAndNotTheLog();
    void theSyntaxIsShownAndCanBeOverridden();
    void closingAnEditorTabWorksAndDoesNotDisturbTheLogs();
    void anEditorTabComesBackInPlaceAfterARelaunch();
    void cancellingTheUnsavedPromptAbortsTheQuitAndWritesNoSession();
    void aConnectSaysSoInTheMiddleOfTheEmptyPageAndASaveInTheStrip();
    void aSaveInFlightSaysSoInRedAndAConnectDoesNot();
    void aHostThatCannotBeReachedCountsDownToTheNextTry();
    void aRemoteConfigPutsItsTabUpBeforeTheFarEndAnswers();
    void closingATabMidConnectDoesNotWaitForIt();
    void aRemoteEditorTabComesBackAfterARelaunch();
    void aRestoredRemoteEditorNamesTheDependencyThatIsMissing();
    void saveInTheClosePromptWritesARemoteConfigOverSsh();

    void anUnfocusedCleanPageReloadsSilentlyAndKeepsItsPlace();
    void aPageHoldingTheFocusAsksBeforeReloading();
    void unsavedEditsAreNeverReloadedOverAndIgnoreKeepsThem();
    void ourOwnSaveIsNotAnExternalChange();
    void aDeletedFileIsReportedAndNeverReloadedIntoNothing();
    void aProbeThatStartedBeforeASaveIsDiscarded();

    void saveCloseRestartCarriesCtrlDAndLivesOnlyOnAnEditorTab();
    void saveCloseRestartWritesTheFileClosesTheTabAndRunsTheScript();
    void withNoRestartScriptTheGestureDoesNothingAtAll();

private:
    QString writeLog(const QString &name);
    QString configPathFor(const QString &logPath, const QString &configName);
    // Open `log`, having pointed it at `configName` in its own settings node.
    MainWindow *openWithConfig(const QString &logPath, const QString &configRelative);
    // Put a restart script at the DEFAULTS level, where the config path already goes.
    static bool setDefaultRestartScript(const QString &script);
    static bool haveShell() { return QFileInfo::exists(QStringLiteral("/bin/sh")); }
    // Open `configName` beside a fresh log, holding `contents`, as the editor tab in front.
    ConfigView *openEditorOn(std::unique_ptr<MainWindow> &w, const QString &configName,
                             const QByteArray &contents);
    // Replace the file the way an editor saving through a rename does — a new inode at
    // the path, which is the case a watch on the file alone loses.
    static bool writeExternally(const QString &path, const QByteArray &bytes);

    QTemporaryDir m_dir;
};

void TestConfigEditor::initTestCase()
{
    QVERIFY(m_dir.isValid());
}

void TestConfigEditor::init()
{
    QSettings settings;
    settings.remove(QStringLiteral("session"));
    settings.sync();
    // A log's settings now OUTLIVE its tab, so a config path left by an earlier case
    // would silently supply the very setting the next case is about — the failure that
    // broke six suites in M21.
    clearLogSettings();
}

QString TestConfigEditor::writeLog(const QString &name)
{
    const QString path = m_dir.filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return QString();
    f.write("2026-01-01 00:00:00,000 [main] INFO  app - hello\n");
    f.write("2026-01-01 00:00:01,000 [main] WARN  app - careful\n");
    return path;
}

QString TestConfigEditor::configPathFor(const QString &logPath, const QString &configName)
{
    return QFileInfo(logPath).absoluteDir().filePath(configName);
}

MainWindow *TestConfigEditor::openWithConfig(const QString &logPath,
                                             const QString &configRelative)
{
    // Through the settings TREE's defaults rather than a per-log node, so the case is
    // also exercising that a config path resolves per log against its own directory.
    LogSettingsStore store(LogSettingsStore::defaultDir());
    LogSettingsTree tree = store.load();
    LogProfile defaults = tree.defaults();
    defaults.configPath = configRelative;
    tree.setDefaults(defaults);
    store.save(tree);

    auto *w = new MainWindow;
    w->show();
    w->openFile(logPath);
    return w;
}

void TestConfigEditor::theEditorOpensAsATabBesideTheLog()
{
    const QString log = writeLog(QStringLiteral("app.log"));
    QVERIFY(!log.isEmpty());
    const QString config = configPathFor(log, QStringLiteral("log4cplus.properties"));
    QFile f(config);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write("log4cplus.rootLogger=DEBUG, STDOUT\n");
    f.close();

    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("log4cplus.properties")));
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QVERIFY(tabs);
    QCOMPARE(tabs->count(), 1);

    auto *open = w->findChild<QAction *>(QStringLiteral("openConfigAction"));
    QVERIFY(open);
    QVERIFY(open->isEnabled());
    open->trigger();

    // BESIDE the log, not instead of it: two pages, of two kinds.
    QCOMPARE(tabs->count(), 2);
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);
    QVERIFY(editor->editor()->toPlainText().contains(QStringLiteral("rootLogger")));
    // And the log tab is untouched.
    QVERIFY(qobject_cast<DocumentView *>(tabs->widget(0)));
}

void TestConfigEditor::aMissingConfigFileOpensEmptyAndSayingSo()
{
    const QString log = writeLog(QStringLiteral("missing-config.log"));
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("not-there.properties")));

    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    // THE SUPPORTED CASE, not a refusal: the buffer opens empty and Save will create it.
    QVERIFY(editor);
    QVERIFY(editor->editor()->toPlainText().isEmpty());
    QVERIFY(!editor->fileExisted());
    // And it SAYS so, rather than looking like an empty config file that already exists —
    // which would invite the reader to save over nothing and wonder where it went.
    auto *notice = editor->findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY(notice);
    QVERIFY(notice->isVisible());
    QVERIFY(!notice->text().isEmpty());
}

// TAB IN A CONFIG FILE STILL INDENTS, and this pins QT'S behaviour rather than
// loftail's — which is why it is worth a case at all. The window binds plain Tab to
// View ▸ Panes ▸ Hide All Panes (SPEC.md §8), and a window-scoped QAction shortcut is
// dispatched AHEAD of the focus widget, so on the face of it the editor loses the key.
// It does not: Qt offers the focus widget a ShortcutOverride first and QPlainTextEdit
// accepts it for Tab, so the key is delivered as an ordinary press and the action never
// sees it. An explicit override in WheelFilteringEdit was written, measured to be inert,
// and removed. If a future Qt stops claiming Tab there, this case fails and that
// override is the fix — which is the whole reason the measurement is written down here
// instead of in a comment beside code nobody would then be able to justify.
void TestConfigEditor::tabStillIndentsInTheEditorRatherThanHidingThePanes()
{
    const QString log = writeLog(QStringLiteral("indent.log"));
    const QString config = configPathFor(log, QStringLiteral("i.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("a=1\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("i.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->widget(tabs->currentIndex()));
    QVERIFY(editor);
    QVERIFY(QTest::qWaitForWindowExposed(w.get()));
    QTest::qWait(50);

    const QList<QDockWidget *> docks = w->findChildren<QDockWidget *>();
    QVERIFY(!docks.isEmpty());
    auto panesVisible = [&docks] {
        for (QDockWidget *dock : docks) {
            if (dock->objectName().endsWith(QLatin1String("Dock")) && !dock->isVisible())
                return false;
        }
        return true;
    };
    QVERIFY(panesVisible());

    // THROUGH THE QWindow, which is the only faithful path. QTest::keyClick on a WIDGET
    // sends the ShortcutOverride to that widget — aimed at the edit it skips the shortcut
    // dispatch altogether, and aimed at the window it asks the window a question Qt never
    // asks in a real press. The QWindow overload goes through the real QPA route.
    editor->editor()->setFocus();
    QTest::keyClick(w->windowHandle(), Qt::Key_Tab);
    QTest::qWait(50);

    QVERIFY2(editor->editor()->toPlainText().contains(QLatin1Char('\t')),
             "Tab did not indent in the config editor");
    QVERIFY2(panesVisible(), "Tab in the editor cleared the panes off the screen");

    // THE CONTROL, and without it the case above passes against a Tab that reached
    // nothing at all: the same key on the same path, with the focus on the log page,
    // must hide the panes. So what is being shown is that the editor WINS the key, not
    // merely that the panes stayed put.
    tabs->setCurrentIndex(0);
    if (QWidget *page = tabs->currentWidget())
        page->setFocus();
    QTest::qWait(50);
    QTest::keyClick(w->windowHandle(), Qt::Key_Tab);
    QTest::qWait(50);
    QVERIFY2(!panesVisible(), "Tab on the log page did not reach the pane toggle");
}

// THE PANES ARE AWAY WHILE NO LOG IS OPEN, and a window holding only an editor page has
// none (SPEC.md §5a, §8). The welcome page is the other half of that rule; this is the half
// it does not reach, because the well is not EMPTY here — the decision is taken on whether a
// log view exists, never on the tab bar. Tab then belongs to the editor as it always did.
void TestConfigEditor::anEditorAloneInTheWindowShowsNoPanes()
{
    const QString log = writeLog(QStringLiteral("alone.log"));
    const QString config = configPathFor(log, QStringLiteral("alone.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("a=1\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("alone.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QVERIFY(tabs);
    QTRY_COMPARE(tabs->count(), 2);
    auto *editor = qobject_cast<ConfigView *>(tabs->widget(tabs->currentIndex()));
    QVERIFY(editor);
    QVERIFY(QTest::qWaitForWindowExposed(w.get()));
    QTest::qWait(50);

    QList<QDockWidget *> panes;
    for (QDockWidget *dock : w->findChildren<QDockWidget *>()) {
        if (dock->objectName().endsWith(QLatin1String("Dock")))
            panes.append(dock);
    }
    QVERIFY(!panes.isEmpty());
    const auto anyPaneVisible = [&panes] {
        return std::ranges::any_of(panes, [](const QDockWidget *d) { return d->isVisible(); });
    };
    auto *hide = w->findChild<QAction *>(QStringLiteral("hidePanesAction"));
    QVERIFY(hide);
    QVERIFY(anyPaneVisible()); // a log is open beside the editor: the panes describe it
    QVERIFY(hide->isEnabled());

    // The log tab goes; the editor stays.
    int logIndex = -1;
    for (int i = 0; i < tabs->count(); ++i) {
        if (qobject_cast<DocumentView *>(tabs->widget(i)))
            logIndex = i;
    }
    QVERIFY(logIndex >= 0);
    QMetaObject::invokeMethod(tabs, "tabCloseRequested", Q_ARG(int, logIndex));
    QTRY_COMPARE(tabs->count(), 1);
    QCOMPARE(tabs->widget(0), editor);
    QTRY_VERIFY(!anyPaneVisible());
    QVERIFY(!hide->isEnabled());

    // Tab still indents — the editor wins the key exactly as it does with a log open.
    editor->editor()->setFocus();
    QTest::keyClick(w->windowHandle(), Qt::Key_Tab);
    QTest::qWait(50);
    QVERIFY2(editor->editor()->toPlainText().contains(QLatin1Char('\t')),
             "Tab did not indent in the config editor");
    QVERIFY(!anyPaneVisible());

    // A log opens again and the panes are back.
    w->openFile(log);
    QTRY_COMPARE(tabs->count(), 2);
    QTRY_VERIFY(anyPaneVisible());
    QVERIFY(hide->isEnabled());
}

void TestConfigEditor::theEditorUsesTheLogFontAndFollowsAZoom()
{
    if (QFontDatabase::families().isEmpty())
        QSKIP("no font database (Windows offscreen ships no fonts)");

    const QString log = writeLog(QStringLiteral("font.log"));
    QVERIFY(QFile(configPathFor(log, QStringLiteral("f.properties"))).open(QIODevice::WriteOnly));
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("f.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);

    QCOMPARE(editor->editor()->font().family(), logTextFont().family());
    const int before = editor->editor()->font().pointSize();

    // ONLY OBSERVABLE THIS WAY. The failure shape is "the application-wide size moved and
    // this widget did not", which no visible text shows: the editor keeps rendering
    // perfectly, at the wrong size, for the rest of the session.
    w->findChild<QAction *>(QStringLiteral("zoomInAction"))->trigger();
    QVERIFY(editor->editor()->font().pointSize() > before);
}

void TestConfigEditor::saveIsVisibleOnlyOnAnEditorTab()
{
    const QString log = writeLog(QStringLiteral("save-vis.log"));
    QVERIFY(QFile(configPathFor(log, QStringLiteral("v.properties"))).open(QIODevice::WriteOnly));
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("v.properties")));
    auto *save = w->findChild<QAction *>(QStringLiteral("saveConfigAction"));
    QVERIFY(save);
    // On a log tab: not merely disabled, ABSENT — which is what was asked for.
    QVERIFY(!save->isVisible());

    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    QVERIFY(save->isVisible());

    // Back to the log tab and it goes away again. Asserted on the ACTION's visibility
    // rather than on an internal flag, because that is the surface the requirement
    // names and the only one a reader can see.
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    tabs->setCurrentIndex(0);
    QVERIFY(!save->isVisible());
}

void TestConfigEditor::anEditedTabIsMarkedAndSavingClearsTheMark()
{
    const QString log = writeLog(QStringLiteral("mark.log"));
    const QString config = configPathFor(log, QStringLiteral("m.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("a=1\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("m.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    const int index = tabs->currentIndex();
    auto *editor = qobject_cast<ConfigView *>(tabs->widget(index));
    QVERIFY(editor);

    const QString clean = tabs->tabText(index);
    QVERIFY(!clean.contains(QChar(0x2022)));

    // TYPED, not setPlainText(): QPlainTextEdit::setPlainText() resets the document's
    // modified flag, so a test written that way asserts the mark against a document that
    // says it was never edited — and passes only if the mark is wrong.
    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=2\n"));
    // On the TAB TEXT, which is where the requirement says the mark lives.
    QVERIFY(tabs->tabText(index).contains(QChar(0x2022)));

    auto *save = w->findChild<QAction *>(QStringLiteral("saveConfigAction"));
    QVERIFY(save->isEnabled());
    save->trigger();
    QCOMPARE(tabs->tabText(index), clean);
    QVERIFY(!save->isEnabled()); // nothing left to save
}

void TestConfigEditor::savingWritesTheBytesAndPreservesPermissions()
{
    const QString log = writeLog(QStringLiteral("perm.log"));
    const QString config = configPathFor(log, QStringLiteral("p.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("a=1\n");
    }
    // A config that is deliberately NOT world-readable, which is the ordinary state of
    // one holding anything sensitive.
    const QFile::Permissions restricted =
        QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup;
    QVERIFY(QFile::setPermissions(config, restricted));
#ifndef Q_OS_WIN
    // Read back rather than reused: QFile::permissions() answers with the Owner AND the
    // User spelling of the same three Unix bits, so the mode to compare against later is
    // the one the filesystem reports, never the one that was asked for.
    //
    // POSIX-only, and so is the comparison at the end that reads it. Windows has no
    // mode: Qt synthesizes the nine bits from an NTFS ACL and setPermissions() cannot
    // clear the ones for everyone else, so this reads back 0x6 there with nothing wrong
    // — which is what it did, on the one platform nobody here can run.
    const QFile::Permissions modeBefore = QFile::permissions(config);
    QCOMPARE(modeBefore & (QFile::ReadOther | QFile::WriteOther), QFile::Permissions());
#endif

    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("p.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=3\n"));
    w->findChild<QAction *>(QStringLiteral("saveConfigAction"))->trigger();

    // THE BYTES ON DISK, never the widget's text, which is identical either way.
    QFile back(config);
    QVERIFY(back.open(QIODevice::ReadOnly));
    QCOMPARE(back.readAll(), QByteArray("a=1\nb=3\n"));
    back.close();

#ifndef Q_OS_WIN
    // The save is a temp-file-and-rename, so it creates a NEW inode: without the mode
    // being carried across, this file comes back 0644. A config that quietly became
    // world-readable because a viewer saved it is the worst thing this feature could do,
    // and nothing on screen would say it had happened.
    //
    // THE WHOLE MODE, not merely the bits for everyone else. Asking only whether the
    // other bits are off is weaker than the name of this case: a save that came back
    // 0600 would satisfy it while having taken the group's read away from a file whose
    // whole purpose is to be read by the service that runs as that group.
    QCOMPARE(QFile::permissions(config), modeBefore);
#endif
}

void TestConfigEditor::aSavedConfigKeepsTheEncodingTheBomAndTheLineEndingsItWasReadWith()
{
    const QString log = writeLog(QStringLiteral("encoding.log"));
    const QString config = configPathFor(log, QStringLiteral("e.properties"));

    // UTF-16LE with a BOM and CRLF endings — an ordinary shape for a config file written
    // on Windows, and one where every one of the three replays is separately visible.
    const QByteArray bom = QByteArrayLiteral("\xff\xfe");
    const QString original = QStringLiteral("a=1\r\n");
    QByteArray body;
    for (const QChar c : original) {
        body.append(char(c.unicode() & 0xff));
        body.append(char(c.unicode() >> 8));
    }
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(bom + body);
    }

    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("e.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);
    // The widget works in paragraphs, so what is on screen is '\n' whatever the file
    // holds — which is exactly why the ending has to be remembered rather than re-read
    // off the text on the way out.
    QCOMPARE(editor->editor()->toPlainText(), QStringLiteral("a=1\n"));

    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=3\n"));
    w->findChild<QAction *>(QStringLiteral("saveConfigAction"))->trigger();

    QFile back(config);
    QVERIFY(back.open(QIODevice::ReadOnly));
    const QByteArray written = back.readAll();

    // All three replays, stated as the bytes rather than as a decoded string, because a
    // decoded string is what every one of the three failures still reads back correctly.
    QByteArray expected = bom;
    for (const QChar c : QStringLiteral("a=1\r\nb=3\r\n")) {
        expected.append(char(c.unicode() & 0xff));
        expected.append(char(c.unicode() >> 8));
    }
    QCOMPARE(written, expected);
}

// bugs.md 43. A config file that carries a byte-order mark AND whose text then
// begins with a zero-width no-break space — what a file through a mark-adding
// editor twice looks like — used to come back one character shorter: decode()
// dropped the second mark and encode() wrote only what it had been given, so a
// file opened and saved lost a character with nothing on screen to say so.
//
// Stated as BYTES, for the reason the encoding-replay case above states its own
// that way: the editor shows the same text either way, and so does every viewer
// that guesses UTF-8. What moved is the file.
void TestConfigEditor::aConfigWhoseTextBeginsWithAMarkIsSavedWhole()
{
    const QString log = writeLog(QStringLiteral("mark.log"));
    const QString config = configPathFor(log, QStringLiteral("m.properties"));

    const QByteArray bom = QByteArrayLiteral("\xef\xbb\xbf");
    const QString text = QString(QChar(0xFEFF)) + QStringLiteral("a=1\n");
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(bom + text.toUtf8());
    }

    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("m.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);
    // The file's OWN mark is the BOM and is replayed from bomLength(); the one after
    // it is a character of the text and belongs on screen.
    QCOMPARE(editor->editor()->toPlainText(), text);

    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=3\n"));
    w->findChild<QAction *>(QStringLiteral("saveConfigAction"))->trigger();

    auto *notice = editor->findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY2(!notice->isVisible(), qPrintable(notice->text()));

    QFile back(config);
    QVERIFY(back.open(QIODevice::ReadOnly));
    QCOMPARE(back.readAll(), bom + (text + QStringLiteral("b=3\n")).toUtf8());
}

// The guard beside the fix: a save whose bytes would not read back as what is on
// screen is REFUSED, and the refusal is the honest one — nothing is written, the
// buffer keeps every keystroke and its modified flag, and the page says why.
//
// The loss here is not bugs.md 43's, which is fixed one layer down; it is an
// unpaired surrogate, which no encoding can spell and every one of them drops. It
// stands in for the next asymmetry, which is what the guard is for.
void TestConfigEditor::aSaveThatWouldNotReadBackIsRefusedAndTheEditsStay()
{
    const QString log = writeLog(QStringLiteral("lossy.log"));
    const QString config = configPathFor(log, QStringLiteral("l.properties"));
    const QByteArray before = QByteArrayLiteral("a=1\n");
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(before);
    }

    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("l.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);

    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=") + QString(QChar(0xD800)) + QStringLiteral("\n"));
    QVERIFY(editor->isModified());
    w->findChild<QAction *>(QStringLiteral("saveConfigAction"))->trigger();

    auto *notice = editor->findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY(notice->isVisible());
    QVERIFY2(notice->text().contains(QStringLiteral("not saved")), qPrintable(notice->text()));

    // THE FILE IS UNTOUCHED and the work is still here — the two halves of a
    // refusal that is better than the save it declined.
    QFile back(config);
    QVERIFY(back.open(QIODevice::ReadOnly));
    QCOMPARE(back.readAll(), before);
    QVERIFY(editor->isModified());
    QVERIFY(editor->editor()->toPlainText().contains(QChar(0xD800)));
}

void TestConfigEditor::aMissingDirectoryIsRefusedByName()
{
    const QString log = writeLog(QStringLiteral("nodir.log"));
    std::unique_ptr<MainWindow> w(
        openWithConfig(log, QStringLiteral("no-such-dir/x.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);

    QTextCursor typing = editor->editor()->textCursor();
    typing.insertText(QStringLiteral("a=1\n"));
    w->findChild<QAction *>(QStringLiteral("saveConfigAction"))->trigger();

    // BOTH halves. The reason has to NAME the directory, or the reader cannot act on it;
    // and the directory must still not exist, or the refusal was a refusal to report
    // rather than a refusal to create.
    auto *notice = editor->findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY(notice->isVisible());
    QVERIFY2(notice->text().contains(QStringLiteral("no-such-dir")),
             qPrintable(notice->text()));
    QVERIFY(!QDir(QFileInfo(log).absoluteDir().filePath(QStringLiteral("no-such-dir")))
                 .exists());
}

void TestConfigEditor::perLogActionsDoNotActOnTheLogBehindTheEditor()
{
    const QString log = writeLog(QStringLiteral("actions.log"));
    QVERIFY(QFile(configPathFor(log, QStringLiteral("a.properties"))).open(QIODevice::WriteOnly));
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("a.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();

    // THE WIDEST RISK IN THE FEATURE. The bound document deliberately does NOT move when
    // an editor page comes forward — unbinding it would cost a per-log file write on every
    // tab flip — so `hasFile` stays true here. Every per-log action therefore has to ask a
    // different question, and one that forgets acts on a log the reader is not looking at:
    // Reload would re-read it, Copy would copy from it, New View would open a second view
    // of it, all with no visible connection to the tab in front.
    for (const char *name : {"copyAction", "copyColumnsAction", "selectAllAction",
                             "reloadAction", "newViewAction", "followAction",
                             "toggleWrapAction"}) {
        auto *a = w->findChild<QAction *>(QLatin1String(name));
        QVERIFY2(a, name);
        QVERIFY2(!a->isEnabled(), name);
    }

    // Closing the tab, by contrast, must STAY available — an editor page is closable.
    QVERIFY(w->findChild<QAction *>(QStringLiteral("closeTabAction"))->isEnabled());
}

void TestConfigEditor::findSearchesTheEditorAndNotTheLog()
{
    const QString log = writeLog(QStringLiteral("find.log"));
    const QString config = configPathFor(log, QStringLiteral("find.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("alpha=1\nbeta=2\nalpha=3\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("find.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);

    // Find stays ENABLED on an editor page — the one deliberate exception to the rule
    // the previous case pins, because a config editor searches too.
    QVERIFY(w->findChild<QAction *>(QStringLiteral("findAction"))->isEnabled());
    QVERIFY(w->findChild<QAction *>(QStringLiteral("findNextAction"))->isEnabled());

    auto *bar = editor->findBar();
    QVERIFY(bar);
    auto *edit = bar->findChild<QLineEdit *>(QStringLiteral("findEdit"));
    QVERIFY(edit);
    edit->setText(QStringLiteral("alpha"));

    // The bar has to be VISIBLE as well as answered: a report written into a hidden bar
    // satisfies status() perfectly and tells the reader nothing, which is exactly how
    // that bug shipped once already.
    QVERIFY(bar->isVisible());
    QVERIFY2(bar->status().contains(QStringLiteral("of 2")), qPrintable(bar->status()));
    QVERIFY(editor->editor()->textCursor().hasSelection());
    QCOMPARE(editor->editor()->textCursor().selectedText(), QStringLiteral("alpha"));
}

void TestConfigEditor::theSyntaxIsShownAndCanBeOverridden()
{
    const QString log = writeLog(QStringLiteral("syntax.log"));
    const QString config = configPathFor(log, QStringLiteral("s.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("log4cplus.rootLogger=DEBUG\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("s.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);

    // `.properties` is log4cplus's own extension, so it decides — no sniffing needed.
    QCOMPARE(editor->syntax(), ConfigSyntax::Ini);
    auto *source = editor->findChild<QLabel *>(QStringLiteral("configSyntaxSource"));
    QVERIFY(source);
    QVERIFY(!source->text().isEmpty()); // it SAYS where the choice came from

    // And it is one click from being changed. The claim is that the COMBO DRIVES THE
    // HIGHLIGHTER — asserting the combo merely has entries would guard nothing.
    auto *box = editor->findChild<QComboBox *>(QStringLiteral("configSyntax"));
    QVERIFY(box);
    box->setCurrentIndex(box->findData(int(ConfigSyntax::Xml)));
    QCOMPARE(editor->syntax(), ConfigSyntax::Xml);
    QVERIFY(editor->syntaxWasChosen());
}

void TestConfigEditor::closingAnEditorTabWorksAndDoesNotDisturbTheLogs()
{
    const QString log = writeLog(QStringLiteral("close.log"));
    QVERIFY(QFile(configPathFor(log, QStringLiteral("c.properties"))).open(QIODevice::WriteOnly));
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("c.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QCOMPARE(tabs->count(), 2);

    // Ctrl+W on the editor page. Before the editor branch in closeViewAt() this did
    // NOTHING AT ALL — the qobject_cast to DocumentView failed and the function returned,
    // so the tab's own ✕ button was inert too, with nothing on screen to say why.
    w->findChild<QAction *>(QStringLiteral("closeTabAction"))->trigger();
    QCOMPARE(tabs->count(), 1);
    QVERIFY(qobject_cast<DocumentView *>(tabs->widget(0)));

    // Re-opening finds it again rather than being permanently gone.
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    QCOMPARE(tabs->count(), 2);
}

void TestConfigEditor::anEditorTabComesBackInPlaceAfterARelaunch()
{
    const QString log = writeLog(QStringLiteral("restore.log"));
    const QString config = configPathFor(log, QStringLiteral("r.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("a=1\n");
    }

    {
        std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("r.properties")));
        w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
        auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
        QCOMPARE(tabs->count(), 2);
        // A real quit, so the session is written by the path that actually writes it.
        QCloseEvent e;
        QApplication::sendEvent(w.get(), &e);
        QVERIFY(e.isAccepted());
    }

    // The relaunch.
    std::unique_ptr<MainWindow> back(new MainWindow);
    back->show();
    auto *tabs = back->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QVERIFY(tabs);
    QCOMPARE(tabs->count(), 2);
    QVERIFY(qobject_cast<DocumentView *>(tabs->widget(0)));
    auto *editor = qobject_cast<ConfigView *>(tabs->widget(1));
    QVERIFY(editor);
    // The FILE is re-read from disk rather than restored from the session — a session is
    // not a backing store for unsaved work.
    QVERIFY(editor->editor()->toPlainText().contains(QStringLiteral("a=1")));
}

void TestConfigEditor::cancellingTheUnsavedPromptAbortsTheQuitAndWritesNoSession()
{
    const QString log = writeLog(QStringLiteral("cancel.log"));
    const QString config = configPathFor(log, QStringLiteral("c2.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("a=1\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("c2.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);
    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=2\n"));
    QVERIFY(editor->isModified());

    // Dismiss the modal with Escape, which the box maps to Cancel.
    QTimer::singleShot(0, [] {
        if (QWidget *modal = QApplication::activeModalWidget())
            QTest::keyClick(modal, Qt::Key_Escape);
    });
    QCloseEvent e;
    QApplication::sendEvent(w.get(), &e);

    // BOTH halves, and the second is the one that would go wrong silently. The event is
    // refused, so the window stays — and the session on disk must be UNTOUCHED, because
    // saveSession() does not merely write the session: it persists every context's
    // settings and flushes the per-log pool. A Cancel that ran after that would have
    // performed half a quit, and checking only that the window survived would pass
    // against exactly that bug.
    QVERIFY(!e.isAccepted());
    QSettings check;
    QVERIFY(!check.childGroups().contains(QStringLiteral("session"))
            || check.value(QStringLiteral("session/schemaVersion")).isNull());

    // The edits are still there to be saved.
    QVERIFY(editor->isModified());
}

// An address that cannot answer. TEST-NET-1 (RFC 5737) is reserved for documentation and
// is not routed anywhere, so a connect to it hangs rather than being refused — which is
// what makes it a connect worth proving we did not run.
// Guarded like its two callers: without SSH built in, both of them are a QSKIP and this
// is a function nobody names.
#if defined(LOFTAIL_HAVE_SSH)
static QString blackHoleConfig()
{
    return QStringLiteral("ssh://198.51.100.7/etc/log4cplus.properties");
}
#endif

void TestConfigEditor::aConnectSaysSoInTheMiddleOfTheEmptyPageAndASaveInTheStrip()
{
    // Driven on the page itself rather than over a network: what is being pinned is
    // WHERE the two kinds of busy message go, which needs no far end at all — and the
    // remote case above cannot reach the save half, its connect never having finished.
    if (QFontDatabase::families().isEmpty())
        QSKIP("no font database; nothing would be drawn to measure");

    ConfigView view(QStringLiteral("/etc/log4cplus.properties"));
    view.resize(600, 400);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));

    auto *notice = view.findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY(notice);
    QWidget *viewport = view.editor()->viewport();

    // Nothing in the buffer: the sentence goes in the MIDDLE of the empty area, which is
    // LogView's rule for a log that is not there yet, and the header strip stays away.
    view.setBusy(true, QStringLiteral("Connecting to host…"));
    QCOMPARE(view.placeholderText(), QStringLiteral("Connecting to host…"));
    QVERIFY(!notice->isVisible());

    // The PIXEL half, which is the one nothing else can see: no assertion about a string
    // can tell a centred notice from one drawn where Qt's own placeholder goes, at the
    // top left corner. Measured as a band rather than as a coordinate, because where the
    // ink falls inside the middle third moves with the style and the interface font.
    QImage shot = viewport->grab().toImage();
    QVERIFY(!shot.isNull());
    const QRgb blank = shot.pixel(2, 2);
    int firstInked = -1;
    int lastInked = -1;
    for (int y = 0; y < shot.height(); ++y) {
        bool inked = false;
        for (int x = 0; x < shot.width() && !inked; ++x)
            inked = shot.pixel(x, y) != blank;
        if (inked) {
            if (firstInked < 0)
                firstInked = y;
            lastInked = y;
        }
    }
    QVERIFY2(firstInked >= 0, "the notice was not drawn at all");
    const int middle = (firstInked + lastInked) / 2;
    QVERIFY2(middle > shot.height() / 3 && middle < 2 * shot.height() / 3,
             qPrintable(QStringLiteral("ink centred on row %1 of %2")
                            .arg(middle)
                            .arg(shot.height())));

    view.setBusy(false, QString());
    QVERIFY(view.placeholderText().isEmpty());

    // With the file on screen there is no empty area to speak into, so a save keeps the
    // strip — and nothing is painted over the text, which is the half that would make
    // the alignment a regression rather than a fix.
    view.setContents(QByteArray("one=1\ntwo=2\n"), /*existed=*/true);
    view.setBusy(true, QStringLiteral("Saving…"));
    QVERIFY(view.placeholderText().isEmpty());
    QVERIFY(notice->isVisible());
    QCOMPARE(notice->text(), QStringLiteral("Saving…"));

    view.setBusy(false, QString());
    QVERIFY(view.placeholderText().isEmpty());
}

void TestConfigEditor::aSaveInFlightSaysSoInRedAndAConnectDoesNot()
{
    // A SAVE THAT TAKES TIME IS DRAWN IN THE ERROR COLOUR AND EVERY OTHER BUSY SENTENCE
    // IS NOT. A remote write is in place and not atomic (ARCHITECTURE.md 6.8), so while
    // "Saving x..." stands the file on the far end is part the old content and part the
    // new — the one busy state that is worth interrupting a reader over. "Connecting" is
    // not a failure and stays muted, or the tone would say nothing by saying it always.
    ConfigView view(QStringLiteral("/etc/log4cplus.properties"));
    view.resize(600, 400);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));

    auto *notice = view.findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY(notice);
    view.setContents(QByteArray("one=1\n"), /*existed=*/true);

    const QColor muted = mutedColor(view.palette());
    const QColor red = errorColor(view.palette());
    // The claim is only worth making where the two colours differ at all, which every
    // ordinary palette makes true and which a test may not simply assume.
    QVERIFY(red != muted);

    view.setBusy(true, QStringLiteral("Saving app.properties..."), /*retryAtMs=*/0,
                 ConfigView::BusyTone::Alert);
    QVERIFY(notice->isVisible());
    QCOMPARE(view.busyTone(), ConfigView::BusyTone::Alert);
    QCOMPARE(notice->palette().color(QPalette::WindowText), red);

    // AND THE TONE IS CLEARED WITH THE SENTENCE. Left standing, the next ordinary busy
    // message that does not name a tone would inherit this save's red.
    view.setBusy(false, QString());
    QCOMPARE(view.busyTone(), ConfigView::BusyTone::Ordinary);

    view.setBusy(true, QStringLiteral("Connecting to host..."));
    QVERIFY(notice->isVisible());
    QCOMPARE(notice->palette().color(QPalette::WindowText), muted);

    view.setBusy(false, QString());
}

void TestConfigEditor::aHostThatCannotBeReachedCountsDownToTheNextTry()
{
    // A config file's read is retried when the MACHINE could not be reached, exactly as
    // its log's is, and the page says how long until the next attempt (SPEC.md §4). The
    // sentence goes through the same formatter a log tab renders its own wait with, so
    // the two cannot come to word one thing differently.
    //
    // Driven on the page rather than over a network: what is pinned here is that the
    // countdown is rendered and that it MOVES, which needs a deadline and a clock and no
    // far end at all. That the transfer schedules one is ConfigTransfer's own rule, and
    // it is asked of a real host in the ssh-live harness.
    ConfigView view(QStringLiteral("/etc/log4cplus.properties"));
    view.resize(600, 400);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));

    const QString refusal = QStringLiteral("Cannot reach 127.0.0.1 — Connection refused");

    // No deadline: the sentence stands alone, which is what a failure that will NOT be
    // tried again looks like. The distinction is the whole feature.
    view.setBusy(true, refusal);
    QCOMPARE(view.placeholderText(), refusal);

    view.setBusy(true, refusal, fetchMonotonicMs() + 3000);
    QCOMPARE(view.placeholderText(), refusal + QStringLiteral(" (3)"));

    // AND IT MOVES WITHOUT BEING TOLD AGAIN. Nothing calls setBusy() in between — the
    // page's own timer re-renders the standing deadline against the clock, which is what
    // makes it a countdown rather than a number that was true once.
    QTRY_COMPARE_WITH_TIMEOUT(view.placeholderText(),
                              refusal + QStringLiteral(" (2)"), 2000);

    auto *countdown = view.findChild<QTimer *>(QStringLiteral("configRetryCountdown"));
    QVERIFY(countdown);
    QVERIFY(countdown->isActive());

    // A message with nothing to count down to stops the timer rather than leaving it
    // running for the life of the tab — the page is busy either way, so the flag cannot
    // stand in for it.
    view.setBusy(true, QStringLiteral("Connecting to host…"));
    QCOMPARE(view.placeholderText(), QStringLiteral("Connecting to host…"));
    QVERIFY(!countdown->isActive());

    view.setBusy(false, QString());
    QVERIFY(view.placeholderText().isEmpty());
    QVERIFY(!countdown->isActive());
}

void TestConfigEditor::aRemoteConfigPutsItsTabUpBeforeTheFarEndAnswers()
{
#if !defined(LOFTAIL_HAVE_SSH)
    QSKIP("SSH support is not built into this copy");
#else
    std::unique_ptr<MainWindow> w(new MainWindow);
    w->show();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QVERIFY(tabs);

    QElapsedTimer clock;
    clock.start();
    ConfigView *view = w->openConfigAt(blackHoleConfig());
    const qint64 took = clock.elapsed();

    // M17's rule, one level over: the tab is on screen BEFORE the far end answers. A
    // connect is up to twenty seconds and may stop to ask for a password, so running it
    // on this thread would freeze the window on a gesture that is supposed to open a tab.
    QVERIFY(view);
    QCOMPARE(tabs->count(), 1);
    QVERIFY2(took < 1000, qPrintable(QStringLiteral("opening blocked for %1 ms").arg(took)));

    // And it SAYS what it is doing. This assertion holds however the network behaves:
    // even a connect that fails instantly reports through a queued call, which cannot
    // have been delivered before this line runs.
    QVERIFY(view->isBusy());
    // IN THE MIDDLE OF THE EMPTY PAGE, which is where LogView says the same kind of
    // thing about a log that is not there yet — and NOT in the header strip, which is
    // where this used to be and which is what put an editor's connect and a log's in two
    // different places on one window.
    QVERIFY(!view->placeholderText().isEmpty());
    auto *notice = view->findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY(notice);
    QVERIFY(!notice->isVisible());

    // The text is not editable while there is nothing in it yet — typing into a buffer
    // about to be replaced by the file would throw the work away.
    QVERIFY(view->editor()->isReadOnly());
#endif
}

void TestConfigEditor::closingATabMidConnectDoesNotWaitForIt()
{
#if !defined(LOFTAIL_HAVE_SSH)
    QSKIP("SSH support is not built into this copy");
#else
    std::unique_ptr<MainWindow> w(new MainWindow);
    w->show();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QVERIFY(w->openConfigAt(blackHoleConfig()));
    QCOMPARE(tabs->count(), 1);

    // CLOSING A TAB IS ABANDONMENT, NOT A JOIN, and that is what keeps it instant.
    // Waiting for the worker here would make closing a tab on a host that is not
    // answering cost the whole connect timeout — and because that worker can be blocked
    // asking THIS thread for a password, the wait could be a deadlock rather than merely
    // slow. The transfer's destructor sets the abandon flag and aborts the session.
    QElapsedTimer clock;
    clock.start();
    w->findChild<QAction *>(QStringLiteral("closeTabAction"))->trigger();
    const qint64 took = clock.elapsed();

    QCOMPARE(tabs->count(), 0);
    QVERIFY2(took < 1000, qPrintable(QStringLiteral("closing waited %1 ms").arg(took)));

    // TEARING THE WINDOW DOWN IS A DIFFERENT CLAIM, and deliberately a weaker one. The
    // window drains on the way out — it waits, bounded, for the workers it abandoned —
    // because Qt's globals go with the application object and a worker still inside
    // QTcpSocket at that moment writes through a pointer that has just become null. That
    // is a real crash, caught by AddressSanitizer in CI, so the wait is the fix and not
    // an oversight.
    //
    // What is asserted is therefore that the teardown is BOUNDED, not that it is
    // instant: it must not wait out the connect. The bound is the drain budget plus
    // slack, and it is nowhere near the 20 s a connect is allowed. A worker can genuinely
    // take a couple of seconds to notice — Qt looks up the system proxy inside
    // connectToHost(), before anything of loftail's is consulted again.
    for (int round = 0; round < 3; ++round) {
        std::unique_ptr<MainWindow> victim(new MainWindow);
        victim->show();
        for (int i = 0; i < 2; ++i) {
            QVERIFY(victim->openConfigAt(
                QStringLiteral("ssh://198.51.100.%1/etc/x.properties").arg(10 + i)));
        }
        QCoreApplication::processEvents();
        clock.restart();
        victim.reset();
        QVERIFY2(clock.elapsed() < 6000,
                 qPrintable(QStringLiteral("shutdown waited %1 ms").arg(clock.elapsed())));
    }
#endif
}

void TestConfigEditor::aRemoteEditorTabComesBackAfterARelaunch()
{
#if !defined(LOFTAIL_HAVE_SSH)
    QSKIP("SSH support is not built into this copy");
#else
    // SPEC.md §4 promises two things at once — an open config file comes back where it
    // was on the bar, and a config file on another machine opens over SSH — and the
    // restore silently cancelled the first for every address the second covers: it
    // called readConfigFile(), the LOCAL reader, which refuses a remote address by
    // design, so the tab was never rebuilt and the launch reported "must be read over
    // SSH" on the notice strip instead, every time (bugs.md 32).
    {
        std::unique_ptr<MainWindow> w(new MainWindow);
        w->show();
        QVERIFY(w->openConfigAt(blackHoleConfig()));
        auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
        QVERIFY(tabs);
        QCOMPARE(tabs->count(), 1);
        // A real quit, so the session is written by the path that actually writes it —
        // and saveSession() has no remote filter, which is why the address is there to
        // be refused on every launch after this one.
        QCloseEvent e;
        QApplication::sendEvent(w.get(), &e);
        QVERIFY(e.isAccepted());
    }

    // The relaunch.
    std::unique_ptr<MainWindow> back(new MainWindow);
    back->show();
    auto *tabs = back->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QVERIFY(tabs);
    QCOMPARE(tabs->count(), 1);
    auto *editor = qobject_cast<ConfigView *>(tabs->widget(0));
    QVERIFY(editor);
    QCOMPARE(editor->address(), blackHoleConfig());

    // Restored the way it is OPENED, which is the whole point of routing the restore
    // through the same funnel: the bytes arrive over SSH on a later tick, so the page
    // comes back connecting rather than filled, with the tab up before the far end has
    // answered anything.
    QVERIFY(editor->isBusy());

    // And nothing was refused. This is the assertion that fails loudest against the old
    // restore, where the strip carried the local reader's sentence and the bar was empty.
    auto *notice = back->findChild<QLabel *>(QStringLiteral("openNoticeText"));
    QVERIFY(notice);
    QVERIFY2(notice->text().isEmpty(), qPrintable(notice->text()));
#endif
}

void TestConfigEditor::aRestoredRemoteEditorNamesTheDependencyThatIsMissing()
{
#if defined(LOFTAIL_HAVE_SSH)
    QSKIP("this copy has SSH support, so a remote config address is not refused");
#else
    // The other half of the same funnel. Without SSH a remote config is a no-I/O
    // refusal, and the restore used to skip the writability check entirely and reach
    // readConfigFile(), whose sentence is about a caller that forgot to ask rather than
    // about a dependency that is not built in.
    //
    // The session is seeded rather than quit into, because there is no way to open the
    // tab in this configuration — which is precisely the shape a store written by a
    // build WITH SSH and read by one without has.
    const QString address = QStringLiteral("ssh://198.51.100.7/etc/log4cplus.properties");
    {
        QSettings settings;
        Session s;
        SessionEditor e;
        e.address = address;
        e.tabIndex = 0;
        s.editors.append(e);
        s.activeTab = 0;
        SessionStore::save(settings, s);
        settings.sync();
    }

    std::unique_ptr<MainWindow> back(new MainWindow);
    back->show();
    auto *tabs = back->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QVERIFY(tabs);
    QCOMPARE(tabs->count(), 0);

    // Against the function's own wording, never a copy of the prose: the claim is that
    // the restore asked configAddressIsWritable(), not that any particular sentence is
    // on screen.
    QString expected;
    QVERIFY(!configAddressIsWritable(address, &expected));
    auto *notice = back->findChild<QLabel *>(QStringLiteral("openNoticeText"));
    QVERIFY(notice);
    QVERIFY2(notice->text().contains(expected), qPrintable(notice->text()));
#endif
}

bool TestConfigEditor::setDefaultRestartScript(const QString &script)
{
    LogSettingsStore store(LogSettingsStore::defaultDir());
    LogSettingsTree tree = store.load();
    LogProfile defaults = tree.defaults();
    defaults.restartScript = script;
    tree.setDefaults(defaults);
    return store.save(tree);
}

void TestConfigEditor::saveCloseRestartCarriesCtrlDAndLivesOnlyOnAnEditorTab()
{
    const QString log = writeLog(QStringLiteral("ctrld.log"));
    const QString config = configPathFor(log, QStringLiteral("d.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("a=1\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("d.properties")));

    auto *action = w->findChild<QAction *>(QStringLiteral("saveCloseRestartAction"));
    QVERIFY(action);
    QCOMPARE(action->shortcut(), QKeySequence(Qt::CTRL | Qt::Key_D));

    // "Ctrl+D is free" is a claim about the WHOLE window and it decays the next time
    // somebody reaches for an obvious accelerator, exactly as Ctrl+R's does.
    const QKeySequence ctrlD(Qt::CTRL | Qt::Key_D);
    int holders = 0;
    const auto actions = w->findChildren<QAction *>();
    for (const QAction *a : actions) {
        if (a->shortcuts().contains(ctrlD))
            ++holders;
    }
    QCOMPARE(holders, 1);

    // On the LOG page there is no editor to save and none to close, so it is gone with
    // Save rather than merely greyed.
    QVERIFY(!action->isVisible());

    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    QVERIFY(action->isVisible());
    // Enabled with NOTHING typed, unlike Save: the close and the restart are still two
    // thirds of a gesture worth making.
    auto *save = w->findChild<QAction *>(QStringLiteral("saveConfigAction"));
    QVERIFY(!save->isEnabled());
    QVERIFY(action->isEnabled());
}

void TestConfigEditor::saveCloseRestartWritesTheFileClosesTheTabAndRunsTheScript()
{
    if (!haveShell())
        QSKIP("no shell to run a script in");

    const QString log = writeLog(QStringLiteral("errand.log"));
    const QString config = configPathFor(log, QStringLiteral("e.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("a=1\n");
    }
    const QString marker = m_dir.filePath(QStringLiteral("errand-ran"));
    QFile::remove(marker);
    QVERIFY(setDefaultRestartScript(
        QStringLiteral("printf '%s' \"$LOGFILE\" > %1\n").arg(marker)));

    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("e.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    QCOMPARE(tabs->count(), 2);
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);

    // TYPED, so the document really is modified — setPlainText() clears that flag and the
    // case would then be exercising the nothing-to-save branch by accident.
    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=2\n"));

    // The restart dialog is modal and exec()s, so it is dismissed from a timer: a modal
    // exec()'d from a test is a nested event loop looking for a deadlock.
    QTimer poll;
    poll.setInterval(20);
    QObject::connect(&poll, &QTimer::timeout, [&]() {
        if (auto *dlg = qobject_cast<RestartDialog *>(QApplication::activeModalWidget())) {
            if (dlg->isFinished()) {
                dlg->accept();
                poll.stop();
            }
        }
    });
    poll.start();

    w->findChild<QAction *>(QStringLiteral("saveCloseRestartAction"))->trigger();
    poll.stop();

    // All three verbs, asserted on the three surfaces only a real run leaves behind.
    QFile written(config);
    QVERIFY(written.open(QIODevice::ReadOnly));
    QVERIFY2(QString::fromUtf8(written.readAll()).contains(QStringLiteral("b=2")),
             "the edit was never written");
    QCOMPARE(tabs->count(), 1); // the editor page is gone and the log tab is not
    QVERIFY(qobject_cast<DocumentView *>(tabs->widget(0)));
    QVERIFY2(QFileInfo::exists(marker), "the restart script never ran");
}

void TestConfigEditor::withNoRestartScriptTheGestureDoesNothingAtAll()
{
    // ALL THREE OR NONE. With no script configured the third verb cannot run, so the
    // first two must not either — the reader keeps their edits and their tab, and gets
    // the same explanation File ▸ Restart App gives.
    const QString log = writeLog(QStringLiteral("noscript-d.log"));
    const QString config = configPathFor(log, QStringLiteral("n.properties"));
    {
        QFile f(config);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("a=1\n");
    }
    std::unique_ptr<MainWindow> w(openWithConfig(log, QStringLiteral("n.properties")));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    auto *editor = qobject_cast<ConfigView *>(tabs->currentWidget());
    QVERIFY(editor);

    QTextCursor typing = editor->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=2\n"));

    bool sawBox = false;
    QTimer poll;
    poll.setInterval(20);
    QObject::connect(&poll, &QTimer::timeout, [&]() {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box || box->objectName() != QLatin1String("restartNotConfiguredBox"))
            return;
        sawBox = true;
        auto *close = box->findChild<QPushButton *>(QStringLiteral("restartNotConfiguredClose"));
        QVERIFY(close);
        close->click();
        poll.stop();
    });
    poll.start();

    w->findChild<QAction *>(QStringLiteral("saveCloseRestartAction"))->trigger();
    poll.stop();

    QVERIFY2(sawBox, "no explanation was given");
    QCOMPARE(tabs->count(), 2); // the tab stays
    QVERIFY(editor->isModified()); // and so do the edits, unwritten
    QFile written(config);
    QVERIFY(written.open(QIODevice::ReadOnly));
    QVERIFY2(!QString::fromUtf8(written.readAll()).contains(QStringLiteral("b=2")),
             "the file was written for a gesture that could not finish");
}

// --- Noticing that the file changed under the page ---------------------------------
//
// Every case asserts on the BAR and on the TEXT together: a page that reloaded behind a
// bar still asking, or a bar over text that never moved, are each wrong in a way only one
// of the two would show.

ConfigView *TestConfigEditor::openEditorOn(std::unique_ptr<MainWindow> &w,
                                           const QString &configName,
                                           const QByteArray &contents)
{
    const QString log = writeLog(configName + QStringLiteral(".log"));
    if (log.isEmpty() || !writeExternally(configPathFor(log, configName), contents))
        return nullptr;
    w.reset(openWithConfig(log, configName));
    w->findChild<QAction *>(QStringLiteral("openConfigAction"))->trigger();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    return qobject_cast<ConfigView *>(tabs->currentWidget());
}

bool TestConfigEditor::writeExternally(const QString &path, const QByteArray &bytes)
{
    // The same bounded retry writeConfigFile() makes, and for its reason: on the Windows
    // runner something (a virus scanner, the indexer) briefly holds a file just written
    // without delete-sharing, and a rename over it is refused with "Access is denied". This
    // helper stands in for SOMEBODY ELSE's editor, which is not under test, so a write that
    // a moment later would have landed must not fail the case it is setting up.
    int retryMs = kConfigSaveFirstRetryMs;
    for (int attempt = 1;; ++attempt) {
        QSaveFile f(path);
        if (!f.open(QIODevice::WriteOnly))
            return false;
        f.write(bytes);
        if (f.commit())
            return true;
        if (f.error() != QFileDevice::RenameError || attempt >= kConfigSaveRenameAttempts)
            return false;
        QTest::qSleep(retryMs);
        retryMs *= 2;
    }
}

static QPushButton *changeButton(ConfigView *view, const char *name)
{
    return view->findChild<QPushButton *>(QLatin1String(name));
}

// The focus somewhere on the page that is NOT the text — the one fact the rule turns on,
// set explicitly rather than trusted to whatever the offscreen platform did with the
// window's activation.
static void focusAwayFromTheText(ConfigView *view)
{
    view->findChild<QComboBox *>(QStringLiteral("configSyntax"))->setFocus();
}

void TestConfigEditor::anUnfocusedCleanPageReloadsSilentlyAndKeepsItsPlace()
{
    std::unique_ptr<MainWindow> w;
    QByteArray original;
    for (int i = 0; i < 60; ++i)
        original += "key" + QByteArray::number(i) + "=value\n";
    ConfigView *view = openEditorOn(w, QStringLiteral("silent.properties"), original);
    QVERIFY(view);
    // The reader's place: a cursor well down the file.
    QTextCursor c = view->editor()->textCursor();
    c.setPosition(int(original.indexOf("key40")));
    view->editor()->setTextCursor(c);
    const int block = view->editor()->textCursor().blockNumber();
    QCOMPARE(block, 40);
    focusAwayFromTheText(view);
    QVERIFY(!view->editor()->hasFocus());

    QVERIFY(writeExternally(m_dir.filePath(QStringLiteral("silent.properties")),
                            original + "added=1\n"));
    QTRY_VERIFY_WITH_TIMEOUT(
        view->editor()->toPlainText().contains(QStringLiteral("added=1")), 5000);
    QVERIFY(!view->changeBarShown());
    QVERIFY(!view->isModified());
    QCOMPARE(view->editor()->textCursor().blockNumber(), block);
}

void TestConfigEditor::aPageHoldingTheFocusAsksBeforeReloading()
{
    std::unique_ptr<MainWindow> w;
    ConfigView *view = openEditorOn(w, QStringLiteral("focused.properties"), "a=1\n");
    QVERIFY(view);
    w->activateWindow();
    if (!QTest::qWaitForWindowActive(w.get()))
        QSKIP("The platform will not activate the window, so nothing can hold the focus.");
    view->editor()->setFocus();
    QTRY_VERIFY(view->editor()->hasFocus());

    QVERIFY(writeExternally(m_dir.filePath(QStringLiteral("focused.properties")),
                            "a=2\nb=3\n"));
    QTRY_VERIFY_WITH_TIMEOUT(view->changeBarShown(), 5000);
    // Asked, and NOT done: clean as the buffer is, the reader is in it.
    QCOMPARE(view->editor()->toPlainText(), QStringLiteral("a=1\n"));
    QPushButton *reload = changeButton(view, "configChangedReload");
    QVERIFY(reload && reload->isVisible());
    reload->click();
    QCOMPARE(view->editor()->toPlainText(), QStringLiteral("a=2\nb=3\n"));
    QVERIFY(!view->changeBarShown());
    QVERIFY(!view->isModified());
}

void TestConfigEditor::unsavedEditsAreNeverReloadedOverAndIgnoreKeepsThem()
{
    std::unique_ptr<MainWindow> w;
    ConfigView *view = openEditorOn(w, QStringLiteral("dirty.properties"), "a=1\n");
    QVERIFY(view);
    QTextCursor typing = view->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("mine=1\n"));
    // NOT holding the focus: unsaved edits alone are reason enough to ask.
    focusAwayFromTheText(view);
    QVERIFY(!view->editor()->hasFocus());

    const QString path = m_dir.filePath(QStringLiteral("dirty.properties"));
    QVERIFY(writeExternally(path, "theirs=1\n"));
    QTRY_VERIFY_WITH_TIMEOUT(view->changeBarShown(), 5000);
    QVERIFY(view->editor()->toPlainText().contains(QStringLiteral("mine=1")));

    QPushButton *ignore = changeButton(view, "configChangedIgnore");
    QVERIFY(ignore);
    ignore->click();
    QVERIFY(!view->changeBarShown());
    QVERIFY(view->editor()->toPlainText().contains(QStringLiteral("mine=1")));
    QVERIFY(view->isModified());

    // The SAME change does not ask twice — two poll ticks and more.
    QTest::qWait(1600);
    QVERIFY(!view->changeBarShown());

    // A NEW one does.
    QVERIFY(writeExternally(path, "theirs=2\nmore=1\n"));
    QTRY_VERIFY_WITH_TIMEOUT(view->changeBarShown(), 5000);
    QVERIFY(view->editor()->toPlainText().contains(QStringLiteral("mine=1")));
}

void TestConfigEditor::ourOwnSaveIsNotAnExternalChange()
{
    std::unique_ptr<MainWindow> w;
    ConfigView *view = openEditorOn(w, QStringLiteral("own.properties"), "a=1\n");
    QVERIFY(view);
    // Every condition a silent reload asks for, so a save mistaken for somebody else's
    // change would move the text rather than merely raise a bar.
    focusAwayFromTheText(view);
    QTextCursor typing = view->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=2\n"));
    view->editor()->setTextCursor(typing);
    const int position = view->editor()->textCursor().position();
    QVERIFY(position > 0);
    // Straight after the save, and again after two poll ticks: the save's rename
    // provokes a directory event and a stat that moved, and both have had every chance.
    w->findChild<QAction *>(QStringLiteral("saveConfigAction"))->trigger();
    QVERIFY(!view->isModified());
    QTest::qWait(1600);
    QVERIFY(!view->changeBarShown());
    QVERIFY(!view->isModified());
    QCOMPARE(view->editor()->toPlainText(), QStringLiteral("a=1\nb=2\n"));
    QCOMPARE(view->editor()->textCursor().position(), position);
    // THE DISCRIMINATING HALF. A silent reload of our own bytes puts back the same text
    // and, by design, the same cursor — so neither of the two above can see one. What it
    // cannot put back is the undo history, which setContents() starts afresh: the edit
    // typed before the save must still be undoable.
    QVERIFY(view->editor()->document()->isUndoAvailable());

    // And the watch is still live after the save replaced the file's inode.
    typing = view->editor()->textCursor();
    typing.insertText(QStringLiteral("c=3\n"));
    QVERIFY(writeExternally(m_dir.filePath(QStringLiteral("own.properties")), "x=9\n"));
    QTRY_VERIFY_WITH_TIMEOUT(view->changeBarShown(), 5000);
}

void TestConfigEditor::aDeletedFileIsReportedAndNeverReloadedIntoNothing()
{
    std::unique_ptr<MainWindow> w;
    ConfigView *view = openEditorOn(w, QStringLiteral("gone.properties"), "a=1\n");
    QVERIFY(view);
    // Clean and unfocused — everything a silent reload asks for — and still it asks,
    // because an empty buffer is not "the file now".
    focusAwayFromTheText(view);
    QVERIFY(QFile::remove(m_dir.filePath(QStringLiteral("gone.properties"))));
    QTRY_VERIFY_WITH_TIMEOUT(view->changeBarShown(), 5000);
    QCOMPARE(view->editor()->toPlainText(), QStringLiteral("a=1\n"));
    QPushButton *reload = changeButton(view, "configChangedReload");
    QVERIFY(reload && reload->isHidden());
}

void TestConfigEditor::aProbeThatStartedBeforeASaveIsDiscarded()
{
    // The REMOTE watcher's discard rule, stated where it can be reached with no server:
    // the generation a probe notes moves under a read, a write and a reconciliation of
    // the page's own, and under nothing the reader merely types.
    ConfigView view(QStringLiteral("/etc/log4cplus.properties"));
    view.setContents("a=1\n", true);
    quint64 g = view.diskGeneration();
    view.setBusy(true, QStringLiteral("Saving…"));
    QVERIFY(view.diskGeneration() != g);
    g = view.diskGeneration();
    view.setBusy(false, QString());
    QVERIFY(view.diskGeneration() != g);
    g = view.diskGeneration();
    view.markWrittenAs("a=2\n");
    QVERIFY(view.diskGeneration() != g);
    g = view.diskGeneration();
    view.setModified(true);
    QCOMPARE(view.diskGeneration(), g);

    // And the bytes it wrote are the baseline: finding them on disk is no change.
    view.externalChange("a=2\n", true);
    QVERIFY(!view.changeBarShown());
    // While bytes that differ are one.
    view.externalChange("a=3\n", true);
    QVERIFY(view.changeBarShown());
}

void TestConfigEditor::saveInTheClosePromptWritesARemoteConfigOverSsh()
{
    // SAVE IN THE PROMPT USED TO CALL THE LOCAL WRITER, which refuses an ssh:// address
    // by name, so for a config on another machine it wrote nothing, said "must be
    // written over SSH" and cancelled the close. It now starts the ordinary remote save
    // and defers the close until the write lands. A black-hole host never answers, so
    // what this case can see is the half before the far end: the save STARTED (busy, in
    // the save's own red) and the refusal is nowhere — which is exactly what fails on
    // the old code. The half after it is the live harness's.
#if !defined(LOFTAIL_HAVE_SSH)
    QSKIP("SSH support is not built into this copy");
#else
    std::unique_ptr<MainWindow> w(new MainWindow);
    w->show();
    auto *tabs = w->findChild<QTabWidget *>(QStringLiteral("documentTabs"));
    ConfigView *view = w->openConfigAt(blackHoleConfig());
    QVERIFY(view);
    // As though the read had landed: the page's own reply does exactly these two things,
    // and the host is one that never replies.
    view->setBusy(false, QString());
    view->setContents("a=1\n", true);
    QTextCursor typing = view->editor()->textCursor();
    typing.movePosition(QTextCursor::End);
    typing.insertText(QStringLiteral("b=2\n"));
    QVERIFY(view->isModified());

    bool prompted = false;
    QTimer::singleShot(0, [&prompted] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            prompted = true;
            box->button(QMessageBox::Save)->click();
        }
    });
    QMetaObject::invokeMethod(tabs, "tabCloseRequested", Q_ARG(int, tabs->indexOf(view)));
    QVERIFY(prompted);

    // The close waits for the write, so the tab is still here with its edits.
    QCOMPARE(tabs->indexOf(view) >= 0, true);
    QVERIFY(view->isModified());
    // And the write STARTED, the remote way — in the save's own red.
    QVERIFY(view->isBusy());
    QCOMPARE(view->busyTone(), ConfigView::BusyTone::Alert);
    auto *notice = view->findChild<QLabel *>(QStringLiteral("configNotice"));
    QVERIFY(notice);
    QVERIFY2(!notice->text().contains(QStringLiteral("must be written over SSH")),
             qPrintable(notice->text()));

    // A second close while that write is out asks NOTHING: a second Save would race the
    // first over an in-place, non-atomic file.
    bool promptedAgain = false;
    QTimer::singleShot(0, [&promptedAgain] {
        if (QWidget *modal = QApplication::activeModalWidget()) {
            promptedAgain = true;
            QTest::keyClick(modal, Qt::Key_Escape);
        }
    });
    QMetaObject::invokeMethod(tabs, "tabCloseRequested", Q_ARG(int, tabs->indexOf(view)));
    QTest::qWait(50);
    QVERIFY(!promptedAgain);
    QVERIFY(tabs->indexOf(view) >= 0);
#endif
}

int main(int argc, char *argv[])
{
    QTemporaryDir configHome;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());
    qputenv("XDG_DATA_HOME", configHome.path().toUtf8());
    qputenv("HOME", configHome.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");

    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("loftail-test"));
    QApplication::setApplicationName(QStringLiteral("loftail-test-configeditor"));

    TestConfigEditor tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "tst_configeditor.moc"
