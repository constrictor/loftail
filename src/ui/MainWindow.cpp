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

#include "MainWindow.h"

#include "Decoder.h"
#include "DetectingFormatProvider.h"
#include "DiagnosticLog.h"
#include "Document.h"
#include "DocumentContext.h"
#include "ConfigFileIO.h"
#include "ConfigLocation.h"
#include "RestartDialog.h"
#include "JumpToTimeDialog.h"
#include "TimeJump.h"
#include "TimeTerms.h"
#include "RestartTarget.h"
#include "ConfigChangeWatcher.h"
#include "ConfigView.h"
#include "CopyHighlightersDialog.h"
#include "DensityScrollBar.h"
#include "DocumentView.h"
#include "Fonts.h"
#include "Filter.h"
#include "FilterPane.h"
#include "FindBar.h"
#include "FormatPreview.h"
#include "HighlighterPane.h"
#include "IndexController.h"
#include "RecordViewDialog.h"
#include "LiveController.h"
#include "LogFormat.h"
#include "LogModel.h"
#include "LogSource.h"
#include "ManualFormatProvider.h"
#include "MessageLabel.h"
#include "UiColors.h"
#include "DiscoveredFetcher.h"
#include "DiscoveryBrowser.h"
#include "DiscoveryWatch.h"
#include "HostBookmarkStore.h"
#include "TelnetSession.h"
#include "ArchiveLocation.h"
#include "OpenArchiveDialog.h"
#include "PreferencesDialog.h"
#include "SourceSpool.h"
#include "SpooledLogSource.h"
#include "Version.h"

#include <QElapsedTimer>
#include <QTimer>
#include "OpenRemoteDialog.h"
#include "RecentRemotes.h"
#include "RemoteBrowserDialog.h"
#include "RemoteParametersDialog.h"
#include "OpenSerialDialog.h"
#include "RotationContinuation.h"
#include "RotationFetchOptions.h"
#include "SerialDevices.h"
#include "SerialEnumerator.h"
#include "SerialFetchOptions.h"
#include "SerialProfileStore.h"
#include "SerialSettingsDialog.h"
#include "WelcomeView.h"
#if defined(LOFTAIL_HAVE_PRESETS)
#include "PresetPane.h"
#endif
#include "PaneTitleStyle.h"
#include "RemoteLocation.h"
#include "RunPane.h"
#include "SshFetcher.h"
#include "SshPromptDialogs.h"
#include "SessionStore.h"
#include "TabLabels.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCloseEvent>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QEvent>
#include <QFileDialog>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QUrl>
#include <QMimeData>
#include <QProgressBar>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStatusBar>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QTabBar>
#include <QTabWidget>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace loftail {

namespace {
// What a never-seen log is tried with lives in the settings tree (M20): the defaults,
// the file patterns, and the per-log nodes, with the built-in log4cplus layout only as
// what the defaults fall back to. A log that matches nothing still opens with unparsed
// lines as plain text (SPEC.md §4).
constexpr int  kMaxRecentFiles = 10;
// How often the welcome page looks at what is plugged in. A replug is a person's gesture,
// so two seconds is prompt; and an enumeration is a sysfs walk and a /dev/serial/by-id scan,
// cheap but not free, on the GUI thread.
constexpr int  kSerialWatchMs = 2000;

// How often the restore checks whether its remote logs have finished connecting, and the
// ceiling on how long it will keep the bulk-prompt mode armed waiting for them. The cap
// exists so that one host that neither answers nor fails cannot leave "Skip All
// Remaining" on every password dialog for the rest of the session.
constexpr int  kBulkRestoreWatchMs = 500;
constexpr int  kBulkRestoreCapMs = 60000;
constexpr auto kRecentFilesKey = "recentFiles";
// The machines remote logs were most recently opened on, which File ▸ Open Remote lists first
// (RecentRemotes.h). Beside the recent files and recorded with them, so "recently opened"
// means one thing in both places, and cleared with them.
constexpr auto kRecentRemotesKey = "recentRemoteMachines";
// The log text size (SPEC.md §5). An application preference, deliberately NOT in the
// session group: the session describes one window's tabs, and two windows would
// otherwise disagree about how big the text is. Absent means "the platform's own size".
constexpr auto kLogFontSizeKey = "logFontPointSize";
// Whether the scrollbar carries the density marks (SPEC.md §5). An application
// preference like the log text size directly above, and for the same reason: it answers
// a question about how somebody reads rather than about a particular log, so it lives in
// plain QSettings and applies to every view at once. Default ON — it is the feature.
//
// The KEY keeps the name it was written under when the marks were a separate strip. It
// is stale prose and a stale name is worth less than somebody's setting: rename it and
// every reader who had switched the marks off gets them back on, once, silently, on the
// first launch after upgrade.
constexpr auto kDensityStripKey = "densityStrip";

// How long a rotation notice stays up (SPEC.md §3). Longer than announceLogFontSize()'s
// 2000, because a zoom is a setting the reader just pressed and this is something that
// happened to their data while they were reading it. Not longer still: a temporary
// message COVERS m_statusLabel for its whole life, so every second of it is a second the
// record count and the filtered/total pair are off screen — at the one moment they have
// just changed the most.
constexpr int kReloadNoticeMs = 5000;

// View ▸ Panes ▸ Hide All Panes. A constant because it is set in two places: once when the
// menu is built, and again each time a log opens after the panes were put away with no log
// open — when the action gives the key up so that Tab moves the focus (setPanesSetAside()).
constexpr Qt::Key kHidePanesKey = Qt::Key_Tab;

// How far Find will go to count the matches behind its "3 of 47" (SPEC.md §5).
// Finding a match stops at the first one; counting them asks the text of EVERY visible
// record, which on a four-million-record log is several seconds — per keystroke, since
// typing in the bar re-searches. So the count is bounded twice over: by rows, which
// keeps it predictable, and by wall clock, which is what actually holds when a record
// is a hundred wrapped lines or the query is an expensive regex. Whichever bound bites
// first, the total is reported as a floor rather than as a fact (ARCHITECTURE.md
// §7.1.3).
//
// The wall-clock bound is what the reader meets, and it used to be 30 ms — a whole
// keystroke's worth of latency was all there was to spend, because the query box
// searched on every one of them. It does not any more: the box COALESCES once a search
// has measured itself slow (FindBar.cpp), so the budget is no longer "how much may one
// keypress cost" but "how long may the bar take to answer once the typing stops", and a
// floor of `530+` where `2119` was affordable is a worse answer than a wait nobody is
// waiting through. The two constants are coupled in the other direction as well and that
// is the easy thing to undo: this bound CAPS what a search costs, so leaving it at 30 ms
// would hold every search below FindBar's 40 ms debounce threshold by construction and
// the coalescing this raise depends on would never engage at all.
//
// It is deliberately not raised further. The debounce covers typing and nothing else —
// Enter, F3 and the two arrow buttons are each one deliberate gesture and pay this in
// full, so a held-down F3 repeats at whatever rate this allows, and past a few hundred
// milliseconds that stops reading as a search and starts reading as a stall.
constexpr int kFindTallyRows = 200000;
constexpr int kFindTallyMs = 120;

// May a pane be torn off into a window of its own?
//
// Not under Wayland. Dragging a dock out is a two-part trick: keep receiving pointer
// motion after the pointer has left the widget, and place the resulting window under
// the cursor. Wayland grants neither — a client cannot grab the pointer (the plugin
// says so out loud: "This plugin supports grabbing the mouse only for popup
// windows"), and it cannot position its own top-level windows. What Wayland does
// give is an IMPLICIT grab for as long as a button is held, delivered to the surface
// that received the press — which is why a drag that stays inside the main window
// works, and a tear-off, which moves the dock to a NEW surface mid-drag, loses the
// rest of the gesture and leaves the pane wedged mid-drag.
//
// So on Wayland panes move and close but do not float. The test is the QPA platform,
// not the OS: the same machine under XWayland (`QT_QPA_PLATFORM=xcb`) can do both.
bool panesMayFloat()
{
    return QGuiApplication::platformName() != QLatin1String("wayland");
}
} // namespace

MainWindow::MainWindow(SessionRestore restore, QWidget *parent)
    : QMainWindow(parent)
{
    {
        // THE SETTINGS TREE (M20), read once here so an open never touches the disk for
        // it and kept in step by showPreferences().
        //
        // The migration runs FIRST, and that ordering is load-bearing: restoreSession()
        // later in this constructor resolves each restored tab's settings through the
        // tree instead of carrying its own copy, so migrating after it would open every
        // restored tab on the built-in defaults, once, on the first launch after upgrade.
        QSettings store;
        m_settingsStore.migrateLegacy(store);
        m_logSettings = m_settingsStore.load();

        // THE PER-LOG POOL (M21). Only the map is read here — a record is read when its
        // log is opened — so this costs one small file however many logs are remembered.
        m_fileStore.load();

        // The one-time drain of the per-log profiles that used to live in the tree's
        // `files[]` and, before that, in M18's `formatCache`. It runs HERE for the reason
        // the migration above does: restoreSession() resolves each restored tab through
        // the pool, so draining after it would open every restored tab on the built-in
        // defaults, once, on the first launch after upgrade.
        //
        // Rewriting the tree is what CLOSES it: save() no longer emits `files[]`, so the
        // next launch has nothing to take and there is no "migrated" flag to keep.
        if (const auto legacy = m_settingsStore.takeLegacyFiles(); !legacy.isEmpty()) {
            m_fileStore.adoptLegacy(legacy, m_logSettings);
            m_fileStore.flush();
            m_settingsStore.save(m_logSettings);
        }

        // THE ONE-TIME PATTERN SEED (SPEC.md §4). loftail ships knowing what
        // /var/log/messages looks like, so a system log opens split into columns
        // instead of raising the format dialog — but it says so by writing a pattern
        // into the user's own list ONCE, which they may then edit or delete for good.
        // A flag in QSettings is what makes the deletion stick; see the header.
        //
        // AFTER the drain above rather than before it, so the migration resolves every
        // adopted record against exactly the tree it would have seen without this
        // feature. It saves itself when it changed anything.
        m_settingsStore.seedBuiltInPatterns(m_logSettings, store);

        // The remembered log text size (SPEC.md §5). Read HERE, with the settings tree
        // and before restoreSession(), because every LogView is constructed with
        // logTextFont() — so a restored tab has to find the size already set rather than
        // be re-fonted afterwards. An absent key leaves the platform's own size alone.
        const int savedFontSize = store.value(QLatin1String(kLogFontSizeKey), 0).toInt();
        if (savedFontSize > 0)
            setLogFontPointSize(savedFontSize);

        // And whether the density strip is shown, for the same reason and at the same
        // moment: createView() reads it, and restoreSession() below builds views.
        m_densityStripOn = store.value(QLatin1String(kDensityStripKey), true).toBool();
    }

    setWindowTitle(QStringLiteral("loftail"));
    resize(1100, 720);
    setAcceptDrops(true);

    // Docking applies to the SIDE PANES ONLY (ARCHITECTURE.md §12.2): panes tab and
    // split among themselves along the edges, while open files are tabs in the
    // central document well below and take no part in it. A real central widget is
    // what keeps the two apart — Qt's dock areas cannot encroach on it, so no pane
    // can be dropped into the document area and no log can be dragged out into the
    // panes'.
    //
    // Deliberately WITHOUT GroupedDragging: it makes a drag on any dock's title bar
    // move that dock's whole tab group, so pulling the Filters pane out took the
    // other three with it. Its purpose is dragging a whole group on purpose, which
    // is not worth making the ordinary single-pane drag do something else.
    //
    // Dock options must be set BEFORE any dock widget is added.
    setDockOptions(QMainWindow::AnimatedDocks | QMainWindow::AllowNestedDocks
                   | QMainWindow::AllowTabbedDocks);
    setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::North);

    // Remote logs ask questions — an unknown host key, a password — and this is what
    // answers them. Installed unconditionally: in a build without SSH nothing ever
    // calls it, and having it here means the two builds differ in one place only.
    m_sshPrompter = std::make_unique<GuiSshPrompter>(this);
    m_sshPrompter->setBookmarkDir(HostBookmarkStore::defaultDir());
    setSshPrompter(m_sshPrompter.get());

    // Scan progress, and beside it the one way to stop the scan (SPEC.md §3). The stop
    // button lives here rather than in a menu because the progress bar is the only thing
    // that says a scan is running at all, and on any ordinary log the whole opportunity
    // to act lasts a fraction of a second — long enough to click what is already under
    // the eye, not long enough to go looking through the menu bar for it.
    m_progressBox = new QWidget(this);
    m_progressBox->setObjectName(QStringLiteral("scanProgress")); // findChild, for tests
    auto *progressLayout = new QHBoxLayout(m_progressBox);
    progressLayout->setContentsMargins(0, 0, 0, 0);
    progressLayout->setSpacing(4);
    m_progressBar = new QProgressBar(m_progressBox);
    m_progressBar->setObjectName(QStringLiteral("scanProgressBar")); // findChild, for tests
    m_progressBar->setMaximumWidth(200);
    auto *cancelIndexButton = new QToolButton(m_progressBox);
    cancelIndexButton->setObjectName(QStringLiteral("cancelIndexButton")); // findChild, for tests
    cancelIndexButton->setAutoRaise(true);
    // Icon, never a letter: the glyph sits in a 16 px box beside a progress bar, and a
    // "✕" typed as text is a blank on any platform whose font database is empty (the
    // Windows offscreen case). The close mark is one of QCommonStyle's own built-in
    // pixmaps, so it resolves without an icon theme; the text is the fallback of last
    // resort for a style that answers with nothing.
    const QIcon stopIcon = style()->standardIcon(QStyle::SP_TitleBarCloseButton);
    if (stopIcon.isNull())
        cancelIndexButton->setText(QString::fromUtf8("✕"));
    else
        cancelIndexButton->setIcon(stopIcon);
    cancelIndexButton->setToolTip(tr("Stop scanning this log. What has been scanned so "
                                     "far stays usable."));
    cancelIndexButton->setAccessibleName(tr("Cancel indexing"));
    connect(cancelIndexButton, &QToolButton::clicked, this, [this]() {
        if (DocumentContext *ctx = activeContext(); ctx && ctx->controller)
            ctx->controller->cancel();
    });
    progressLayout->addWidget(m_progressBar);
    progressLayout->addWidget(cancelIndexButton);

    m_statusLabel = new QLabel(tr("No file open"), this);
    m_statusLabel->setObjectName(QStringLiteral("statusLabel")); // findChild, for tests
    statusBar()->addWidget(m_statusLabel, 1);
    statusBar()->addPermanentWidget(m_progressBox);
    // AFTER the add, never before: QStatusBar shows what it is handed once it is itself
    // visible, so hiding first is a race with when the window is shown.
    m_progressBox->setVisible(false);

    // The document well: every open file is a page here (SPEC.md §5a). Movable so
    // tabs can be reordered, closable so a tab carries its own close button; NOT a
    // dock, so it can be neither a drag source nor a drop target for the panes.
    m_tabs = new QTabWidget(this);
    m_tabs->setObjectName(QStringLiteral("documentTabs")); // findChild, for tests
    m_tabs->setDocumentMode(true);
    m_tabs->setMovable(true);
    m_tabs->setTabsClosable(true);
    m_tabs->tabBar()->setUsesScrollButtons(true);
    m_tabs->tabBar()->setElideMode(Qt::ElideMiddle);
    connect(m_tabs, &QTabWidget::currentChanged, this, &MainWindow::onCurrentTabChanged);
    connect(m_tabs, &QTabWidget::tabCloseRequested, this, &MainWindow::closeViewAt);
    connect(m_tabs->tabBar(), &QTabBar::tabMoved, this, &MainWindow::onTabMoved);

    // The empty state shares the centre with the tabs, rather than sitting behind an
    // empty tab frame; updateEmptyState() swaps between them. It used to be one centred
    // sentence naming two menus; it is now the two lists themselves (SPEC.md §3).
    //
    // Built HERE and never lazily, because restoreSession() runs later in this
    // constructor — before show() — and calls updateEmptyState() on its ShellOnly early
    // return, where a null welcome view would be a crash on `loftail app.log`.
    m_welcome = new WelcomeView(this);
    // Both open buttons go to the slots the File menu's own items go to, so a gesture
    // made here and one made from the menu are the same gesture.
    connect(m_welcome, &WelcomeView::browseRequested, this, &MainWindow::chooseFileToOpen);
    connect(m_welcome, &WelcomeView::openRemoteRequested, this,
            &MainWindow::chooseRemoteToOpen);
    connect(m_welcome, &WelcomeView::recentActivated, this,
            [this](const QString &address) { openFile(address); });
    // Through the SAME funnel the Remote Hosts menu goes through, never a second copy of
    // its body: that is what keeps setSshFetchOptions() on this path, and a host with no
    // remembered log answering with the dialog preset to it rather than a guessed path.
    connect(m_welcome, &WelcomeView::remoteActivated, this,
            &MainWindow::openRemoteBookmark);
    connect(m_welcome, &WelcomeView::clearRecentRequested, this,
            &MainWindow::clearRecentFiles);
    // The serial rows go through the menu's own funnel, which builds the address at activation
    // from a device that may have been replugged since the row was drawn.
    connect(m_welcome, &WelcomeView::serialActivated, this, &MainWindow::openSerialDevice);
    connect(m_welcome, &WelcomeView::serialSettingsRequested, this,
            &MainWindow::chooseSerialSettings);
    // Read once here rather than first on the menu's aboutToShow: the welcome page needs the
    // remembered logs before anybody has opened a menu, and relabelTabs() reads the same list.
    m_serialDevices = SerialProfileStore(SerialProfileStore::defaultDir()).devices();
#if defined(LOFTAIL_HAVE_SERIAL)
    m_serialWatch = new QTimer(this);
    m_serialWatch->setObjectName(QStringLiteral("serialWatchTimer")); // findChild, for tests
    m_serialWatch->setInterval(kSerialWatchMs);
    connect(m_serialWatch, &QTimer::timeout, this, &MainWindow::refreshWelcomeSerial);
#endif

    m_centre = new QStackedWidget(this);
    m_centre->addWidget(m_welcome);
    m_centre->addWidget(m_tabs);

    // ABOVE the well, spanning it: what an open that did not happen says for itself
    // (SPEC.md §3). It is the one channel a refusal has — the tab it would have
    // explained itself in is exactly what a no-I/O refusal does not get — so it must
    // outlast the tick that follows it, which is what the status bar cannot do. Not
    // modal either: restoreSession() runs in this constructor, BEFORE show(), so a box
    // raised on a refusal there would be a dialog on top of no window, and a session of
    // several unreachable logs a stack of them.
    m_openNotice = new QFrame(this);
    m_openNotice->setObjectName(QStringLiteral("openNotice")); // findChild, for tests
    m_openNotice->setFrameShape(QFrame::StyledPanel);
    auto *noticeLayout = new QHBoxLayout(m_openNotice);
    noticeLayout->setContentsMargins(8, 4, 4, 4);
    noticeLayout->setSpacing(6);
    // A MessageLabel, because the message is a list of addresses with their reasons and
    // wraps at any ordinary window width — a plain wrapped QLabel is sized from a hint
    // its own text does not fit in (MessageLabel.h).
    m_openNoticeText = new MessageLabel(m_openNotice);
    m_openNoticeText->setObjectName(QStringLiteral("openNoticeText")); // findChild, for tests
    // Selectable: the address and the transport's wording are what a reader takes to a
    // colleague or a search box, and they are otherwise only retypable.
    m_openNoticeText->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto *dismiss = new QToolButton(m_openNotice);
    dismiss->setObjectName(QStringLiteral("openNoticeDismiss")); // findChild, for tests
    dismiss->setAutoRaise(true);
    // The same close pixmap the scan's stop button uses, and the same reason: a "✕"
    // typed as text is a blank wherever the font database is empty.
    if (const QIcon closeIcon = style()->standardIcon(QStyle::SP_TitleBarCloseButton);
        closeIcon.isNull())
        dismiss->setText(QString::fromUtf8("✕"));
    else
        dismiss->setIcon(closeIcon);
    dismiss->setToolTip(tr("Dismiss this message"));
    dismiss->setAccessibleName(tr("Dismiss this message"));
    connect(dismiss, &QToolButton::clicked, this, &MainWindow::clearOpenNotice);
    noticeLayout->addWidget(m_openNoticeText, 1);
    noticeLayout->addWidget(dismiss, 0, Qt::AlignTop);
    m_openNotice->setVisible(false);

    auto *centreBox = new QWidget(this);
    auto *centreLayout = new QVBoxLayout(centreBox);
    centreLayout->setContentsMargins(0, 0, 0, 0);
    centreLayout->setSpacing(0);
    centreLayout->addWidget(m_openNotice);
    centreLayout->addWidget(m_centre, 1);
    setCentralWidget(centreBox);

    // The side panes (SPEC.md §8): filters, highlighters, runs — and presets, which is a
    // build option and off by default, so a stock build has three. Each binds to the
    // active document by signal (invariant #7 / §12.3), never a fixed Document; the
    // presets pane is the exception that binds to nothing, being file-independent.
    m_filterPane = new FilterPane(this);
    QDockWidget *filterDock = addPaneDock(m_filterPane, QStringLiteral("filtersDock"),
                                          tr("Filter"));
    connect(this, &MainWindow::activeDocumentChanged, m_filterPane, &FilterPane::setDocument);
    connect(m_filterPane, &FilterPane::filtersChanged, this, &MainWindow::applyActiveFilters);
    // End a run of typed edits when the caret leaves the box producing them, so a word
    // typed, abandoned and resumed is two entries on the filter history rather than one
    // (FilterUndoStack::breakRun). The focus predicate cannot do it alone: leaving and
    // returning moves focus twice without a filter change in between, so nothing else
    // would ever see that the run had ended.
    connect(qApp, &QApplication::focusChanged, this, [this] {
        if (DocumentContext *ctx = activeContext())
            ctx->filterUndo.breakRun();
    });
    // Mark the dock while anything is being hidden. The four panes ship TABBED, so
    // three times out of four the Filters pane is behind another tab with every axis
    // still in force — and a tab label is the only part of it still on screen. The
    // marker rides the window TITLE, which is what a QDockWidget's tab shows, and the
    // object name (what restoreState() keys off) is untouched.
    m_filtersDock = filterDock;
    connect(m_filterPane, &FilterPane::activityChanged, this, [this](bool active) {
        if (m_filtersDock)
            m_filtersDock->setWindowTitle(active ? tr("Filter •") : tr("Filter"));
        // The same answer drives View ▸ Clear Filters, from the same signal: this is
        // the only notification that a filter edit has landed, and it arrives AFTER
        // the pane's debounce rather than per keystroke. The pane's own change guard
        // is what keeps it off the per-tick path (FilterPane::updateActivity).
        updateClearFiltersState();
    });

    m_highlighterPane = new HighlighterPane(this);
    QDockWidget *highlightDock = addPaneDock(m_highlighterPane,
                                             QStringLiteral("highlightersDock"),
                                             tr("Highlighters"));
    connect(this, &MainWindow::activeDocumentChanged, m_highlighterPane, &HighlighterPane::setDocument);
    connect(m_highlighterPane, &HighlighterPane::highlightersChanged,
            this, &MainWindow::applyActiveHighlighters);
    // The pane's Copy From… button asks and does nothing else: which logs are open and
    // which one was picked are the window's to answer, because no pane may include
    // MainWindow.h (invariant #7). Same slot as the View-menu item.
    connect(m_highlighterPane, &HighlighterPane::copyFromAnotherLogRequested,
            this, &MainWindow::copyHighlightersFromAnotherLog);
    // The same marker the Filters dock carries, for the same reason: with the panes
    // tabbed, rules colour the log while the pane that holds them is out of sight.
    // "Not the seeded rules", not "present": every log opens with the three default
    // rules (HighlighterSet::defaults), so a marker meaning "there are rules" would be
    // on for every file from the moment it opened and would say nothing. The pane
    // compares its whole list, in order, against that seed (hasCustomRules).
    m_highlightersDock = highlightDock;
    connect(m_highlighterPane, &HighlighterPane::activityChanged, this, [this](bool active) {
        if (m_highlightersDock)
            m_highlightersDock->setWindowTitle(active ? tr("Highlighters •") : tr("Highlighters"));
    });

#if defined(LOFTAIL_HAVE_PRESETS)
    m_presetPane = new PresetPane(m_filterPane, m_highlighterPane, this);
    QDockWidget *presetDock = addPaneDock(m_presetPane, QStringLiteral("presetsDock"),
                                          tr("Presets"));
#endif

    // Run selection pane (§3a): a run-start pattern splits the file into runs and the
    // user views one at a time. Binds to the active document by signal like the rest.
    // The pattern itself is set in Preferences, which the pane's button opens on it.
    m_runPane = new RunPane(this);
    QDockWidget *runDock = addPaneDock(m_runPane, QStringLiteral("runsDock"),
                                       tr("Runs"));
    connect(this, &MainWindow::activeDocumentChanged, m_runPane, &RunPane::setDocument);
    connect(m_runPane, &RunPane::preferencesRequested, this,
            [this] { openPreferences(PreferencesReveal::RunSplitting); });
    connect(m_runPane, &RunPane::runSelected, this, &MainWindow::onRunSelected);

    // Tab the panes together by default so they share the right edge; the user can
    // pull any out, and the arrangement is part of the saved session.
    // The chain runs through a cursor rather than naming each link, because the presets
    // pane is optional and dropping the middle link of a written-out chain would leave
    // the Runs pane docked on its own instead of tabbed with the rest.
    tabifyDockWidget(filterDock, highlightDock);
    QDockWidget *lastTabbed = highlightDock;
#if defined(LOFTAIL_HAVE_PRESETS)
    tabifyDockWidget(highlightDock, presetDock);
    lastTabbed = presetDock;
#endif
    tabifyDockWidget(lastTabbed, runDock);
    filterDock->raise();

    buildMenus();

    // Restore the previous working state last, once every pane dock exists with its
    // object name (restoreState keys off those) — SPEC.md §10.
    restoreSession(restore);
}

MainWindow::~MainWindow()
{
    // qApp outlives this window, and passing `this` as the context object only
    // disconnects in ~QObject() — which runs LAST. ~QWidget() runs before it and
    // closes the window, and closing re-emits QApplication::focusChanged onto a
    // MainWindow whose own subobject is already gone, so the lambda at the focus
    // connection above calls activeContext() through a vptr that now says QWidget.
    // This body runs ahead of every base destructor, which is what makes it the
    // one place the connection can be taken down in time. Latent in every teardown
    // and invisible without UBSan, which is where it surfaced (six GUI tests, all
    // reporting the same site).
    disconnect(qApp, nullptr, this, nullptr);
    closeAllDocuments();
    // Every config transfer this window started has just been abandoned along with the
    // tab that owned it; this is what WAITS for their threads to notice. Abandoning is
    // enough while the process is alive, and not enough on the way out: Qt's own globals
    // go with the application object, and a worker still inside QTcpSocket then writes
    // through a pointer that has just become null (ConfigFileIO.h). Bounded, so a host
    // that is not answering cannot hang the quit.
    drainConfigTransfers();
    // The prompter is about to be destroyed; a stale pointer would outlive it and be
    // reachable from any later open (a second window, in the multi-instance case).
    if (sshPrompter() == m_sshPrompter.get())
        setSshPrompter(nullptr);
}

void MainWindow::buildMenus()
{
    QMenu *fileMenu = menuBar()->addMenu(tr("&File"));
    QAction *openAction = fileMenu->addAction(tr("&Open..."));
    openAction->setShortcut(QKeySequence::Open);
    connect(openAction, &QAction::triggered, this, &MainWindow::chooseFileToOpen);

    // Remote logs (M11, SPEC.md §3). Both entries are present whether or not SSH was
    // compiled in — a disabled item with a tooltip explains the situation, where a
    // missing one would just look like the feature does not exist.
    m_openRemoteAction = fileMenu->addAction(tr("Open &Remote..."));
    m_openRemoteAction->setObjectName(QStringLiteral("openRemoteAction")); // findChild, for tests
    m_openRemoteAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+O")));
    connect(m_openRemoteAction, &QAction::triggered, this, &MainWindow::chooseRemoteToOpen);

    // M28 — how loftail reaches other machines, apart from opening anything: the remote types
    // that find devices by discovery, and the saved hosts reached by address.
    m_remoteParametersAction = fileMenu->addAction(tr("Remote Para&meters..."));
    m_remoteParametersAction->setObjectName(QStringLiteral("remoteParametersAction"));
    connect(m_remoteParametersAction, &QAction::triggered, this,
            &MainWindow::editRemoteParameters);

    m_recentMenu = fileMenu->addMenu(tr("Open &Recent"));
    m_recentMenu->setObjectName(QStringLiteral("recentMenu")); // findChild, for tests
    // A menu shows an action's tooltip only when asked to, and here the tooltip is the
    // whole reason the entry itself can be short: it carries the full address.
    m_recentMenu->setToolTipsVisible(true);
    refreshRecentFilesMenu();

    m_remoteHostsMenu = fileMenu->addMenu(tr("Remote &Hosts"));
    m_remoteHostsMenu->setObjectName(QStringLiteral("remoteHostsMenu"));
    refreshRemoteHostsMenu();

    // The serial devices plugged in right now (SPEC.md §3, requirement 1).
    //
    // POPULATED ON aboutToShow AND NOT FROM A TIMER, which is the whole of the refresh schedule.
    // A timer rebuilding this once a second would allocate a QAction per device per tick for the
    // life of the window, for a surface nobody is looking at — the dock-title and tab-bar trap
    // says never rewrite chrome when nothing changed. Showing the menu IS the moment the list is
    // wanted, and the enumeration is a fresh look every time it opens, so polling buys nothing a
    // reader can see. (A surface that is on screen CONTINUOUSLY — the welcome page — would need
    // a timer with a change guard, and that is in FUTURE.md rather than here.)
    m_serialMenu = fileMenu->addMenu(tr("&Serial"));
    m_serialMenu->setObjectName(QStringLiteral("serialMenu")); // findChild, for tests
    m_serialMenu->setToolTipsVisible(true);
    connect(m_serialMenu, &QMenu::aboutToShow, this, &MainWindow::refreshSerialMenu);

#if !defined(LOFTAIL_HAVE_SERIAL)
    {
        // ONE BLOCK, so the menu's answer and the dialog's cannot drift — the shape the SSH gate
        // below uses. Present and disabled with a sentence, never absent: a vanished entry reads
        // as a feature that does not exist.
        const QString noSerial = tr("This copy of loftail was built without serial support, so a "
                                    "log on a device cannot be opened. Rebuild with Qt "
                                    "SerialPort available to enable it.");
        m_serialMenu->setEnabled(false);
        m_serialMenu->setToolTip(noSerial);
    }
#endif

#if !defined(LOFTAIL_HAVE_SSH)
    // NOTHING IS GREYED ANY MORE, AND THAT IS M28's DOING: telnet needs no optional
    // dependency and ONVIF discovery none either, so a build without libssh2 can still open a
    // remote log — just not over SSH. The menu items stay live and say what is missing; the
    // form says so again where SSH is chosen, and an SSH open refuses in words (M17).
    const QString noSsh = tr(
        "This copy of loftail was built without SSH support: logs over telnet and on "
        "discovered telnet devices still open, logs over SSH do not.");
    m_openRemoteAction->setToolTip(noSsh);
    m_remoteHostsMenu->setToolTip(noSsh);
#endif

    fileMenu->addSeparator();

    // The config-file editor (SPEC.md §4). Reading a log and tuning what goes into it
    // are the same errand, so the way in sits with the other opens rather than off in a
    // menu of its own.
    m_openConfigAction = fileMenu->addAction(tr("Open Config File &Editor"));
    m_openConfigAction->setObjectName(QStringLiteral("openConfigAction")); // findChild
    m_openConfigAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_E));
    m_openConfigAction->setEnabled(false);
    connect(m_openConfigAction, &QAction::triggered, this, &MainWindow::openConfigEditor);

    // VISIBLE only on an editor tab, which is what was asked for — and paired with
    // setEnabled() rather than relying on Qt to take the shortcut away with the
    // visibility. This is the one place the window's usual argument inverts: elsewhere a
    // disabled QAction "swallows its shortcut with no feedback", and that is a cost
    // because there is an answer to give; on a log tab there is genuinely nothing for
    // Ctrl+S to do.
    m_saveConfigAction = fileMenu->addAction(tr("&Save"));
    m_saveConfigAction->setObjectName(QStringLiteral("saveConfigAction")); // findChild
    m_saveConfigAction->setShortcut(QKeySequence::Save); // Ctrl+S
    m_saveConfigAction->setVisible(false);
    m_saveConfigAction->setEnabled(false);
    connect(m_saveConfigAction, &QAction::triggered, this, &MainWindow::saveActiveConfig);

    // The whole errand in one gesture: the reason somebody has a config file open beside
    // a log is almost always that they are about to change what goes into it and watch
    // what comes out. Visible only on an editor page, exactly as Save is and for the same
    // reason — on a log tab there is no editor to save and none to close.
    //
    // Ctrl+D, which is free. NOT gated on the buffer being modified, unlike Save: with
    // nothing typed the close and the restart are still two thirds of a gesture worth
    // making, where Save alone would have nothing to do.
    m_saveCloseRestartAction = fileMenu->addAction(tr("Save, Close, an&d Restart"));
    m_saveCloseRestartAction->setObjectName(
        QStringLiteral("saveCloseRestartAction")); // findChild, for tests
    m_saveCloseRestartAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_D));
    m_saveCloseRestartAction->setVisible(false);
    m_saveCloseRestartAction->setEnabled(false);
    connect(m_saveCloseRestartAction, &QAction::triggered, this,
            &MainWindow::saveCloseAndRestart);

    fileMenu->addSeparator();

    // Write what the active view shows — the filtered subset, in the log's own bytes — to
    // a file (SPEC.md §5). On onLog, as Copy is: it acts on m_activeView, and on a config
    // editor page that is a log the reader is not looking at.
    m_exportVisibleAction = fileMenu->addAction(tr("E&xport Visible..."));
    m_exportVisibleAction->setObjectName(QStringLiteral("exportVisibleAction")); // findChild
    m_exportVisibleAction->setEnabled(false);
    connect(m_exportVisibleAction, &QAction::triggered, this, &MainWindow::exportVisible);

    // Restart the application that WRITES this log (SPEC.md §4). The third verb in the
    // same errand as the two above — read the log, tune what goes into it, bounce the
    // thing producing it — so it sits with them and not among the closes.
    //
    // Ctrl+R, which is free precisely because Reload deliberately took F5 instead (see
    // the comment on the reload action). Mnemonic T: this menu already spends R twice,
    // on Open Recent and Reconnect, and a third would make the cycle useless.
    //
    // NOT hidden without SSH, exactly as Open Remote is not: a remote target in such a
    // build refuses in words through restartTargetIsRunnable(), which is a sentence
    // somebody can act on where a missing menu item is a mystery.
    m_restartAppAction = fileMenu->addAction(tr("Res&tart App..."));
    m_restartAppAction->setObjectName(QStringLiteral("restartAppAction")); // findChild
    m_restartAppAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_R));
    m_restartAppAction->setEnabled(false);
    connect(m_restartAppAction, &QAction::triggered, this, &MainWindow::restartActiveApp);

    fileMenu->addSeparator();
    m_closeTabAction = fileMenu->addAction(tr("&Close Tab"));
    m_closeTabAction->setObjectName(QStringLiteral("closeTabAction")); // findChild, for tests
    m_closeTabAction->setShortcut(QKeySequence::Close); // Ctrl+W
    m_closeTabAction->setEnabled(false);
    connect(m_closeTabAction, &QAction::triggered, this, &MainWindow::closeActiveView);

    m_closeAllAction = fileMenu->addAction(tr("Close &All"));
    m_closeAllAction->setObjectName(QStringLiteral("closeAllAction")); // findChild, for tests
    m_closeAllAction->setEnabled(false);
    connect(m_closeAllAction, &QAction::triggered, this,
            [this]() { closeAllDocuments(Prompt::Ask); });

    // Ask a spooled log's fetcher to try again NOW rather than at its next backoff.
    // The one case it is required for, rather than merely convenient: a reconnect that
    // needs a password cannot prompt from the fetcher thread, so it stops trying and
    // says so — and this is how the user says "ask me again" (§6.5).
    m_reconnectAction = fileMenu->addAction(tr("&Reconnect"));
    m_reconnectAction->setObjectName(QStringLiteral("reconnectAction")); // findChild, for tests
    m_reconnectAction->setEnabled(false);
    connect(m_reconnectAction, &QAction::triggered, this,
            [this]() { reconnectSpool(activeContext()); });


    // M18 — application-wide settings. Deliberately NOT disabled when no log is open:
    // the default format is what the NEXT open uses, so the moment before there is a
    // document is exactly when someone wants to set it. PreferencesRole is what moves it
    // into the application menu on macOS, where a File menu entry is the wrong place for it.
    fileMenu->addSeparator();
    QAction *preferencesAction = fileMenu->addAction(tr("&Preferences..."));
    preferencesAction->setObjectName(QStringLiteral("preferencesAction")); // findChild, for tests
    // Ctrl+P, ADDED to whatever the platform binds rather than instead of it, and not
    // added at all on macOS, where Cmd+, is the convention and Cmd+P is Print.
    //
    // QKeySequence::Preferences alone is not an accelerator anybody can press: it is
    // empty on Windows, and on X11/Wayland it resolves to Qt::Key_Settings — a system
    // key that virtually no keyboard carries — so the entry read "Settings" in the menu
    // and answered nothing. It is kept in the list because a desktop that DOES deliver
    // that key should still reach this. Ctrl+P collides with nothing: loftail does not
    // print. It is FIRST because a QMenu shows the first sequence beside the entry.
    QList<QKeySequence> preferencesKeys = QKeySequence::keyBindings(QKeySequence::Preferences);
#ifndef Q_OS_MACOS
    const QKeySequence ctrlP(Qt::CTRL | Qt::Key_P);
    if (!preferencesKeys.contains(ctrlP))
        preferencesKeys.prepend(ctrlP);
#else
    // Cmd+, comes from the PLATFORM THEME's key bindings, and only the Cocoa one has it: a
    // build run under any other QPA plugin (offscreen, which is every test run) answers the
    // generic scheme, where Preferences is bound to nothing. Spelled out so the convention
    // does not depend on which plugin loaded. Qt::CTRL is Cmd on macOS.
    if (preferencesKeys.isEmpty())
        preferencesKeys.append(QKeySequence(Qt::CTRL | Qt::Key_Comma));
#endif
    preferencesAction->setShortcuts(preferencesKeys);
    preferencesAction->setMenuRole(QAction::PreferencesRole);
    connect(preferencesAction, &QAction::triggered, this, &MainWindow::showPreferences);

    fileMenu->addSeparator();
    QAction *quitAction = fileMenu->addAction(tr("&Quit"));
    quitAction->setShortcut(QKeySequence::Quit);
    connect(quitAction, &QAction::triggered, this, &QWidget::close);

    QMenu *editMenu = menuBar()->addMenu(tr("&Edit"));
    m_copyAction = editMenu->addAction(tr("&Copy"));
    m_copyAction->setObjectName(QStringLiteral("copyAction")); // findChild, for tests
    m_copyAction->setShortcut(QKeySequence::Copy);
    m_copyAction->setEnabled(false);
    connect(m_copyAction, &QAction::triggered, this, [this]() {
        if (LogView *v = activeLogView())
            v->copySelectionRaw();
    });
    m_copyColumnsAction = editMenu->addAction(tr("Copy as &Columns"));
    m_copyColumnsAction->setObjectName(QStringLiteral("copyColumnsAction")); // findChild, for tests
    m_copyColumnsAction->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C));
    m_copyColumnsAction->setEnabled(false);
    connect(m_copyColumnsAction, &QAction::triggered, this, [this]() {
        if (LogView *v = activeLogView())
            v->copySelectionAsColumns();
    });
    m_copyMessageAction = editMenu->addAction(tr("Copy &Message Only"));
    m_copyMessageAction->setObjectName(QStringLiteral("copyMessageAction")); // findChild, for tests
    m_copyMessageAction->setEnabled(false);
    connect(m_copyMessageAction, &QAction::triggered, this, [this]() {
        if (LogView *v = activeLogView())
            v->copySelectionMessages();
    });

    // Select All (SPEC.md §5). It acts on the ACTIVE log view — the same activeLogView()
    // the copy actions above resolve, so what is copied afterwards is what was selected,
    // whatever happens to hold the keyboard focus (a window-scoped shortcut is dispatched
    // before the key reaches a widget, so the digest strip cannot intercept it). "All" is
    // every record IN VIEW, which is the filtered subset while a filter is active.
    editMenu->addSeparator();
    m_selectAllAction = editMenu->addAction(tr("Select &All"));
    m_selectAllAction->setObjectName(QStringLiteral("selectAllAction")); // findChild, for tests
    m_selectAllAction->setShortcut(QKeySequence::SelectAll);
    m_selectAllAction->setEnabled(false);
    connect(m_selectAllAction, &QAction::triggered, this, [this]() {
        if (LogView *v = activeLogView())
            v->selectAllRecords();
    });

    // Find / Find Next / Find Previous (SPEC.md §5). Find opens the bar; F3 /
    // Shift+F3 navigate the current query over the visible rows. All three need a view
    // to act on — the bar is a DocumentView child — so all three start disabled and are
    // tracked in updateActionStates() beside Copy and Select All.
    editMenu->addSeparator();
    m_findAction = editMenu->addAction(tr("&Find..."));
    m_findAction->setObjectName(QStringLiteral("findAction")); // findChild, for tests
    m_findAction->setShortcut(QKeySequence::Find);
    m_findAction->setEnabled(false);
    connect(m_findAction, &QAction::triggered, this, [this]() {
        if (ConfigView *editor = activeConfigView())
            editor->activateFind();
        else if (m_activeView)
            m_activeView->activateFind();
    });
    m_findNextAction = editMenu->addAction(tr("Find &Next"));
    m_findNextAction->setObjectName(QStringLiteral("findNextAction")); // findChild, for tests
    m_findNextAction->setShortcut(QKeySequence::FindNext); // F3
    m_findNextAction->setEnabled(false);
    connect(m_findNextAction, &QAction::triggered, this, [this]() { runFind(true, false); });
    m_findPreviousAction = editMenu->addAction(tr("Find Pre&vious"));
    m_findPreviousAction->setObjectName(QStringLiteral("findPreviousAction"));
    m_findPreviousAction->setShortcut(QKeySequence::FindPrevious); // Shift+F3
    m_findPreviousAction->setEnabled(false);
    connect(m_findPreviousAction, &QAction::triggered, this, [this]() { runFind(false, false); });
    // Go to Time (SPEC.md §5). Ctrl+G, which nothing else binds. Enabled on a LOG page,
    // the copy actions' rule, because what it moves is a log view; the ways it can have
    // nothing to do on one are answered in jumpToTime() rather than by greying it.
    m_jumpToTimeAction = editMenu->addAction(tr("&Go to Time..."));
    m_jumpToTimeAction->setObjectName(QStringLiteral("jumpToTimeAction"));
    m_jumpToTimeAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_G));
    m_jumpToTimeAction->setEnabled(false);
    connect(m_jumpToTimeAction, &QAction::triggered, this, &MainWindow::jumpToTime);

    QMenu *viewMenu = menuBar()->addMenu(tr("&View"));
    QMenu *wrapMenu = viewMenu->addMenu(tr("Line &Wrap"));
    m_wrapGroup = new QActionGroup(this);
    QAction *wrapOff = wrapMenu->addAction(tr("&Off"));
    QAction *wrapSel = wrapMenu->addAction(tr("&Selected Record Only"));
    QAction *wrapAll = wrapMenu->addAction(tr("&Always On"));
    // Object names, because a test that finds a menu entry by its visible text stops
    // working the day the entry is translated or reworded (ARCHITECTURE.md §9.1).
    wrapOff->setObjectName(QStringLiteral("wrapOffAction"));
    wrapSel->setObjectName(QStringLiteral("wrapSelectedAction"));
    wrapAll->setObjectName(QStringLiteral("wrapAlwaysOnAction"));
    wrapOff->setData(int(LogView::WrapMode::Off));
    wrapSel->setData(int(LogView::WrapMode::SelectedRecordOnly));
    wrapAll->setData(int(LogView::WrapMode::AlwaysOn));
    for (QAction *a : {wrapOff, wrapSel, wrapAll}) {
        a->setCheckable(true);
        m_wrapGroup->addAction(a);
    }
    wrapOff->setChecked(true);
    auto setWrap = [this](LogView::WrapMode mode) {
        LogView *v = activeLogView();
        if (!v)
            return;
        v->setWrapMode(mode);
        // Remembered for this log (M20), so it opens the same way next time. It is
        // still the VIEW that owns the live mode — a second view of the same log keeps
        // its own, and the session restores each view's — but the node is what a NEW
        // view starts from, and a gesture the user made is the best answer it can hold.
        if (DocumentContext *ctx = activeContext(); ctx && ctx->doc) {
            if (!ctx->fileSettings.profile)
                ctx->fileSettings.profile = resolvedProfile(ctx->doc->path());
            ctx->fileSettings.profile->wrapMode = mode;
            persistFileSettings(ctx);
        }
    };
    connect(wrapOff, &QAction::triggered, this, [setWrap]() { setWrap(LogView::WrapMode::Off); });
    connect(wrapSel, &QAction::triggered, this,
            [setWrap]() { setWrap(LogView::WrapMode::SelectedRecordOnly); });
    connect(wrapAll, &QAction::triggered, this,
            [setWrap]() { setWrap(LogView::WrapMode::AlwaysOn); });

    // The keyboard gesture (SPEC.md §5). It TOGGLES Off <-> Always On rather than cycling
    // all three, and the third mode is deliberately not on the way: Selected Record Only
    // is a reading aid picked for one record, not a state anybody wants to land in while
    // reaching for the other one — a three-way cycle would make the key's effect depend
    // on invisible state and would re-lay out the whole view on the way past. From
    // Selected Record Only the key means "wrap it all", which is the useful reading of a
    // toggle pressed from a third state.
    //
    // It sets nothing itself: it TRIGGERS one of the three actions above, so the mode,
    // the checkmark and the write into this log's settings node all happen exactly once
    // and in one place.
    //
    // Alt+Z is the editors' own binding for this and collides with nothing here: Ctrl+W
    // is Close Tab, and no menu on the bar answers to Z.
    wrapMenu->addSeparator();
    m_toggleWrapAction = wrapMenu->addAction(tr("&Toggle Wrap"));
    m_toggleWrapAction->setObjectName(QStringLiteral("toggleWrapAction")); // findChild, for tests
    m_toggleWrapAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_Z));
    m_toggleWrapAction->setEnabled(false);
    connect(m_toggleWrapAction, &QAction::triggered, this, [this, wrapOff, wrapAll]() {
        LogView *v = activeLogView();
        if (!v)
            return;
        (v->wrapMode() == LogView::WrapMode::AlwaysOn ? wrapOff : wrapAll)->trigger();
    });

    // Log text size (SPEC.md §5). One size for the whole application — see
    // MainWindow::setLogFontSize — so these are enabled with no file open too: the size
    // is a preference, and the next log opens at it.
    QMenu *zoomMenu = viewMenu->addMenu(tr("Text &Size"));
    QAction *zoomInAction = zoomMenu->addAction(tr("Zoom &In"));
    zoomInAction->setObjectName(QStringLiteral("zoomInAction")); // findChild, for tests
    // Ctrl+= as well as whatever the platform calls ZoomIn, because on most keyboards
    // Ctrl++ is really Ctrl+Shift+= and the unshifted key is what people press.
    QList<QKeySequence> zoomInKeys = QKeySequence::keyBindings(QKeySequence::ZoomIn);
    const QKeySequence ctrlEquals(Qt::CTRL | Qt::Key_Equal);
    if (!zoomInKeys.contains(ctrlEquals))
        zoomInKeys.append(ctrlEquals);
    zoomInAction->setShortcuts(zoomInKeys);
    connect(zoomInAction, &QAction::triggered, this, [this]() { stepLogFontSize(1); });

    QAction *zoomOutAction = zoomMenu->addAction(tr("Zoom &Out"));
    zoomOutAction->setObjectName(QStringLiteral("zoomOutAction")); // findChild, for tests
    zoomOutAction->setShortcuts(QKeySequence::keyBindings(QKeySequence::ZoomOut));
    connect(zoomOutAction, &QAction::triggered, this, [this]() { stepLogFontSize(-1); });

    // Explicit, not a QKeySequence role: Qt has no "zoom reset" binding, and Ctrl+0 is
    // what every browser and editor uses for it.
    QAction *zoomResetAction = zoomMenu->addAction(tr("&Reset Size"));
    zoomResetAction->setObjectName(QStringLiteral("zoomResetAction")); // findChild, for tests
    zoomResetAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_0));
    connect(zoomResetAction, &QAction::triggered, this, [this]() {
        if (resetLogFontPointSize()) {
            applyLogFontToViews();
            QSettings().remove(QLatin1String(kLogFontSizeKey));
        }
        announceLogFontSize();
    });

    // The density marks in the scrollbar (SPEC.md §5). Enabled with no file open, like
    // the zoom items above and for the same reason: it is a preference about how logs
    // are read, and the next one opens with it.
    m_densityAction = viewMenu->addAction(tr("&Marks in the Scrollbar"));
    m_densityAction->setObjectName(QStringLiteral("densityStripAction")); // findChild, for tests
    m_densityAction->setCheckable(true);
    m_densityAction->setChecked(m_densityStripOn);
    connect(m_densityAction, &QAction::toggled, this, &MainWindow::setDensityStripVisible);

    buildTimeDisplayMenu();
    buildColumnWidthActions();

    // Return-to-bottom / follow control (SPEC.md §3, M6). Checked reflects whether
    // the view is currently following; triggering it re-attaches and jumps to the end.
    viewMenu->addSeparator();
    m_followAction = viewMenu->addAction(tr("&Follow Tail"));
    m_followAction->setObjectName(QStringLiteral("followAction")); // findChild, for tests
    m_followAction->setCheckable(true);
    m_followAction->setChecked(true);
    m_followAction->setEnabled(false);
    m_followAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_End));
    connect(m_followAction, &QAction::triggered, this, [this]() {
        if (LogView *v = activeLogView())
            v->followTail();
    });

    // Re-read the log from the beginning (SPEC.md §3 "Reloading by hand"). Everything
    // else about following a log is automatic and deliberately has no control — there is
    // no tail mode to turn on and no rotation notice to acknowledge — so this is not a
    // setting either: it is the one gesture for the case where what is on screen has
    // stopped agreeing with the file and the user should not have to work out why.
    //
    // F5 rather than Ctrl+R: QKeySequence::Refresh IS F5 on every platform loftail
    // targets, and it is what a person reaches for without being told.
    viewMenu->addSeparator();
    m_reloadAction = viewMenu->addAction(tr("&Reload"));
    m_reloadAction->setObjectName(QStringLiteral("reloadAction")); // findChild, for tests
    m_reloadAction->setShortcut(QKeySequence::Refresh);
    m_reloadAction->setEnabled(false);
    connect(m_reloadAction, &QAction::triggered, this, &MainWindow::reloadActiveDocument);

    // The one way back to an unfiltered view that does not mean visiting five axes by
    // hand — and the ONLY way, the pane having no Clear button of its own: the pane can
    // be closed outright (View ▸ Panes), and a filter left in force with no pane to
    // clear it from is the state this exists for.
    //
    // Which is also why its enablement is worth having. It is the one place the window
    // can say whether anything is being hidden without the Filters tab in view, so a
    // live item means "something is in force here" and a grey one answers the question a
    // reader of a short-looking log actually has. It is not the undo item below it: this
    // clears whatever is in force whether or not this window is what put it there, which
    // a log reopened with its stored filters is exactly the case for. Off until a document with
    // filters in force is in front; updateClearFiltersState() is the only writer.
    viewMenu->addSeparator();
    m_clearFiltersAction = viewMenu->addAction(tr("&Clear Filters"));
    m_clearFiltersAction->setObjectName(QStringLiteral("clearFiltersAction"));
    m_clearFiltersAction->setEnabled(false);
    connect(m_clearFiltersAction, &QAction::triggered, this, [this] {
        if (m_filterPane)
            m_filterPane->clearAll();
    });

    // One step back through this log's filters, and one forward (SPEC.md §6). Beside
    // Clear Filters because they answer the same want at two sizes — that one throws
    // the lot away, these take back what was just done.
    //
    // NEITHER CARRIES A Qt SHORTCUT, and that is not an oversight. The keys are Esc and
    // Shift+Esc, bound in MainWindow::keyPressEvent for the reason given there: a
    // window-scoped action's shortcut is dispatched ahead of the focus widget, so it
    // would take Escape away from the Find bar and from an open menu. The tab-separated
    // suffix is how a menu renders a key hint as TEXT, in the shortcut column, without
    // registering anything — a hint being the whole reason these items exist, since a
    // key nothing on screen mentions is a key nobody finds.
    //
    // The hint is CONCATENATED and not inside the tr(), for the reason the Filters pane's
    // arrow glyphs are not translated: a key name is not prose, and a catalogue that
    // rendered it would put a word on the menu that no keyboard answers to.
    //
    // Mnemonics U and D: this menu already spends W, S, M, F, R, C, H and P.
    const QString kEscHint = QStringLiteral("\tEsc");
    const QString kShiftEscHint = QStringLiteral("\tShift+Esc");
    m_undoFilterAction = viewMenu->addAction(tr("&Undo Filter Change") + kEscHint);
    m_undoFilterAction->setObjectName(QStringLiteral("undoFilterAction")); // findChild, for tests
    m_undoFilterAction->setEnabled(false);
    connect(m_undoFilterAction, &QAction::triggered, this, [this] { undoFilterChange(); });

    m_redoFilterAction = viewMenu->addAction(tr("Re&do Filter Change") + kShiftEscHint);
    m_redoFilterAction->setObjectName(QStringLiteral("redoFilterAction")); // findChild, for tests
    m_redoFilterAction->setEnabled(false);
    connect(m_redoFilterAction, &QAction::triggered, this, [this] { redoFilterChange(); });

    // Take another open log's whole rule list (SPEC.md §7). The second of two entry
    // points into one slot — the Highlighters pane carries the other, as a button under
    // its rule table, where somebody looking at the rules will find it.
    //
    // "Log", not "Tab", and deliberately: one file can back several tabs and the offer
    // is one entry per file, so a menu promising tabs would list fewer things than it
    // named. Ellipsis because it opens a picker; no shortcut, because this is a rare
    // gesture and nothing near it is free.
    m_copyHighlightersAction = viewMenu->addAction(tr("Copy &Highlighters from Another Log…"));
    m_copyHighlightersAction->setObjectName(QStringLiteral("copyHighlightersAction"));
    m_copyHighlightersAction->setEnabled(false);
    connect(m_copyHighlightersAction, &QAction::triggered,
            this, &MainWindow::copyHighlightersFromAnotherLog);

    // Panes are closable docks, so without this a closed pane could not be brought
    // back (SPEC.md §8). Qt's own toggleViewAction does the work.
    viewMenu->addSeparator();
    QMenu *panesMenu = viewMenu->addMenu(tr("&Panes"));

    // Tab clears the panes off the screen and Tab puts them back, so the log has the
    // whole window for as long as the reader wants it (SPEC.md §8).
    //
    // THIS ONE IS A QAction SHORTCUT, and it is the deliberate inverse of the Esc rule
    // recorded above: Escape must NOT be an action because the Find bar and an open menu
    // have claims on it, and Tab IS one precisely because focus traversal has a claim we
    // are taking. Three things follow and each is easy to undo. The context is Qt's
    // default `WindowShortcut` and must stay so — a dialog is its own top-level, so
    // Preferences, the format editor and the prompts keep Tab traversal for free, where
    // ApplicationShortcut would take it from all of them. `Qt::Key_Backtab` (Shift+Tab)
    // is deliberately left UNBOUND, so backwards traversal survives and is the escape
    // hatch for anyone driving the panes from the keyboard. And Tab still indents in the
    // config editor, which is QT'S behaviour rather than ours: Qt offers the focus widget
    // a ShortcutOverride before this action fires and QPlainTextEdit accepts it for Tab.
    // An explicit override in WheelFilteringEdit was written for that, measured to be
    // inert, and removed — tst_configeditor pins the Qt behaviour instead, so if a future
    // Qt stops claiming the key that case fails and the override is the fix.
    //
    // No mnemonic collision: this submenu's other items are Qt's toggleViewAction()s,
    // whose text is each dock's window title and carries no `&` at all. The View menu's
    // own free letter is N, if this is ever promoted out of the submenu. Bare Tab does
    // not collide with the Window menu's Ctrl+Tab / Ctrl+Shift+Tab — shortcut matching
    // is exact on modifiers.
    //
    // NEVER DISABLED WHILE A LOG IS OPEN, for Find's and Restart App's reason: a disabled
    // QAction swallows its shortcut with no feedback, and with a log open this one always
    // has an answer to give. With NO log open it is greyed AND gives up its shortcut
    // (setPanesSetAside()): the panes are already away, so Tab has nothing to toggle, and
    // an action holding no shortcut can swallow nothing on any Qt — Tab moves the focus
    // round the welcome page instead.
    m_hidePanesAction = panesMenu->addAction(tr("&Hide All Panes"));
    m_hidePanesAction->setObjectName(QStringLiteral("hidePanesAction")); // findChild, for tests
    m_hidePanesAction->setCheckable(true);
    m_hidePanesAction->setShortcut(QKeySequence(kHidePanesKey));
    connect(m_hidePanesAction, &QAction::triggered, this, &MainWindow::toggleAllPanes);
    panesMenu->addSeparator();

    for (QDockWidget *dock : std::as_const(m_paneDocks))
        panesMenu->addAction(dock->toggleViewAction());

    // Window: move between the open files (SPEC.md §3). The list of open views is
    // rebuilt each time the menu opens, since tabs come and go.
    m_windowMenu = menuBar()->addMenu(tr("&Window"));
    // Parented to the window, not the menu, so refreshWindowMenu()'s clear() does not
    // delete it out from under updateActionStates().
    m_newViewAction = new QAction(tr("&New View"), this);
    m_newViewAction->setObjectName(QStringLiteral("newViewAction")); // findChild, for tests
    m_newViewAction->setEnabled(false);
    connect(m_newViewAction, &QAction::triggered, this, &MainWindow::newViewOfActiveDocument);
    connect(m_windowMenu, &QMenu::aboutToShow, this, &MainWindow::refreshWindowMenu);
    refreshWindowMenu();

    // Help: where a running binary says which build it is (SPEC.md §1 "Which build
    // this is"). Until now that answer existed only on the command line, in
    // `--version` — which an installed .deb or an AppImage double-clicked from a file
    // manager never shows, so the one identity a bug report needs was the one identity
    // the application would not tell you. AboutRole moves it into the application menu
    // on macOS, exactly as PreferencesRole does for Preferences above.
    QMenu *helpMenu = menuBar()->addMenu(tr("&Help"));

    // Where loftail's own log lives (SPEC.md §3 "Diagnostics", DiagnosticLog.h). The file
    // is written whether or not anybody ever opens this, which is the point of it — but a
    // diagnostic log nobody can find is one nobody attaches to a bug report, and it lands
    // in a per-platform data directory that no user should be expected to know. Opens the
    // containing FOLDER rather than the file: there is a rolled-over copy beside it, both
    // are wanted, and no desktop reliably has an application registered for a .log.
    QAction *diagAction = helpMenu->addAction(tr("Show &Diagnostics Log"));
    diagAction->setObjectName(QStringLiteral("diagnosticsLogAction")); // findChild, for tests
    diagAction->setStatusTip(diagLogPath());
    diagAction->setToolTip(diagLogPath());
    connect(diagAction, &QAction::triggered, this, [this]() {
        const QString path = diagLogPath();
        // Flushed per line, so there is always something to look at — except on the very
        // first run of a session that has done nothing yet, where the file may not exist.
        diagLogSessionStart();
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()))) {
            // No file manager, or a headless session. The path itself is still the answer,
            // and it is the thing worth copying into a report.
            QMessageBox::information(this, tr("Diagnostics Log"),
                                     tr("loftail's own log is at:\n\n%1").arg(path));
        }
    });
    helpMenu->addSeparator();

    QAction *aboutAction = helpMenu->addAction(tr("&About loftail"));
    aboutAction->setObjectName(QStringLiteral("aboutAction")); // findChild, for tests
    aboutAction->setMenuRole(QAction::AboutRole);
    connect(aboutAction, &QAction::triggered, this, &MainWindow::showAbout);

    // Qt is LGPL-3.0-or-later and loftail redistributes it in the AppImage, the .app
    // and the Windows zip — so which Qt this is, and under what terms, is a question
    // the shipped binary has to be able to answer. Qt's own dialog is the whole answer
    // and needs no maintenance. AboutQtRole puts it in the application menu on macOS,
    // beside About, exactly as AboutRole does above.
    QAction *aboutQtAction = helpMenu->addAction(tr("About &Qt"));
    aboutQtAction->setObjectName(QStringLiteral("aboutQtAction")); // findChild, for tests
    aboutQtAction->setMenuRole(QAction::AboutQtRole);
    connect(aboutQtAction, &QAction::triggered, qApp, &QApplication::aboutQt);
}

void MainWindow::refreshWindowMenu()
{
    if (!m_windowMenu)
        return;
    m_windowMenu->clear();
    m_windowMenu->addAction(m_newViewAction);
    m_windowMenu->addSeparator();

    QAction *next = m_windowMenu->addAction(tr("&Next Tab"));
    next->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Tab));
    next->setEnabled(m_views.size() > 1);
    connect(next, &QAction::triggered, this, [this]() { cycleView(1); });

    QAction *prev = m_windowMenu->addAction(tr("&Previous Tab"));
    prev->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Tab));
    prev->setEnabled(m_views.size() > 1);
    connect(prev, &QAction::triggered, this, [this]() { cycleView(-1); });

    if (m_views.isEmpty())
        return;
    m_windowMenu->addSeparator();
    // In TAB order, so the menu reads down the bar rather than in the order the logs
    // happened to be opened.
    const QVector<DocumentView *> ordered = viewsInTabOrder();
    for (DocumentView *view : ordered) {
        const int index = m_tabs->indexOf(view);
        QAction *a = m_windowMenu->addAction(index >= 0 ? m_tabs->tabText(index) : QString());
        a->setCheckable(true);
        a->setChecked(view == m_activeView);
        connect(a, &QAction::triggered, this, [this, view]() { showView(view); });
    }
}

void MainWindow::cycleView(int delta)
{
    const int size = m_tabs->count();
    if (size < 2)
        return;
    const int current = qMax(0, m_tabs->currentIndex());
    m_tabs->setCurrentIndex(((current + delta % size) + size) % size);
    // The page that is now in front, whichever kind it is. Both kinds carry a focus
    // proxy, so this reaches the table or the text without asking which.
    if (QWidget *page = m_tabs->currentWidget())
        page->setFocus();
}

// --- Side panes ------------------------------------------------------------

QDockWidget *MainWindow::addPaneDock(QWidget *pane, const QString &objectName,
                                     const QString &title)
{
    auto *dock = new QDockWidget(title, this);
    dock->setObjectName(objectName); // restoreState() keys off this
    dock->setWidget(pane);

    // Painted by PaneTitleStyle: the panes ship tabbed, so the title bar would
    // otherwise repeat the tab's own label a row below it, above two hairline buttons
    // that are hard to see and harder to hit. Installed on the DOCK, never on the
    // window, so nothing outside the panes inherits any of it (PaneTitleStyle.h
    // explains why the bar cannot simply be hidden — Qt only starts a drag from its
    // own title bar).
    if (!m_paneStyle)
        m_paneStyle = new PaneTitleStyle(this);
    dock->setStyle(m_paneStyle);
    // Left or right only. SPEC.md §8 offers a pane "on either side", and a pane
    // dropped as a full-width strip above or below the log is a drag people make by
    // accident, not on purpose. (Restricting areas used to be forbidden here because
    // it broke GroupedDragging; that option is gone.)
    dock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);

    QDockWidget::DockWidgetFeatures features =
        QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable;
    if (panesMayFloat())
        features |= QDockWidget::DockWidgetFloatable;
    dock->setFeatures(features);

    addDockWidget(Qt::RightDockWidgetArea, dock);
    m_paneDocks.append(dock);

    // Asking for ONE pane while they are all hidden ends the hidden state, and leaves the
    // others away: the reader named a pane, so restoring the other three would be the
    // window arguing with them. The next Tab then hides whatever is on screen at that
    // moment, and the one after brings that back.
    //
    // It hangs off the menu item's `triggered` and NOT off `visibilityChanged`, which
    // also fires for a tab raise, for a minimised window and for every one of this
    // window's own hide()/show()/restoreState() calls — i.e. it would cancel the mode
    // from inside the very transition that entered it. `triggered` is a real activation
    // of the menu item and nothing else.
    connect(dock->toggleViewAction(), &QAction::triggered, this, [this](bool on) {
        if (!on || !m_panesHidden)
            return;
        m_panesHidden = false;
        m_panesPreHideState.clear();
        // Null while the docks are built: they come before buildMenus().
        if (m_hidePanesAction)
            m_hidePanesAction->setChecked(false);
    });
    return dock;
}

// Tab, and View ▸ Panes ▸ Hide All Panes (SPEC.md §8, ARCHITECTURE.md §12.2).
void MainWindow::toggleAllPanes()
{
    // Never reached while the panes are set aside for want of a log: the action is greyed
    // then and holds no shortcut. Stated rather than assumed, because a stray call here
    // would replay the blob onto the welcome page.
    if (m_panesSetAside) {
        m_hidePanesAction->setChecked(m_panesHidden);
        return;
    }

    if (m_panesHidden) {
        m_panesHidden = false;
        replayPanes();
        m_hidePanesAction->setChecked(false);
        return;
    }

    // Nothing on screen to hide is not a mode to enter: a toggle that ticks itself while
    // nothing moves reports a state it is not in, and the next Tab would then "restore" a
    // layout the user had already emptied by hand.
    const bool anyVisible = std::ranges::any_of(
        std::as_const(m_paneDocks), [](const QDockWidget *dock) { return dock->isVisible(); });
    if (!anyVisible) {
        // triggered(bool) has already flipped a checkable action before this runs, so
        // every branch has to state the answer rather than leaving it.
        m_hidePanesAction->setChecked(false);
        statusBar()->showMessage(tr("No panes are open."), kReloadNoticeMs);
        return;
    }

    m_panesHidden = true;
    stashPanes();
    m_hidePanesAction->setChecked(true);

    // The focus may have been inside a pane that is no longer there. Qt would move it
    // somewhere; this is what makes "the log has the window" true for the keyboard as
    // well as the eye, and it is cycleView()'s own one-liner — both page kinds carry a
    // focus proxy, so it reaches the table or the text without asking which.
    if (QWidget *page = m_tabs->currentWidget())
        page->setFocus();
}

// The first reason for the panes to be away has just arrived. The blob is taken BEFORE
// anything hides, which is the whole of what makes "exactly as they were" true: hiding
// collapses the dock area, and a blob taken after it records the collapse.
void MainWindow::stashPanes()
{
    m_panesPreHideState = saveState();
    for (QDockWidget *dock : std::as_const(m_paneDocks))
        dock->hide(); // hide(), not close(): no close event, and nothing else is told
}

// The last reason has just gone.
void MainWindow::replayPanes()
{
    // NOT `m_layoutRestored = true` — see the member's own comment. This blob may be the
    // layout from before any file was open.
    if (!restoreState(m_panesPreHideState)) {
        // Never seen. A restore that failed must still not leave the panes unreachable,
        // so fall back to simply showing what was hidden.
        for (QDockWidget *dock : std::as_const(m_paneDocks))
            dock->show();
    }
    unfloatPanesIfPlatformForbids();
    m_panesPreHideState.clear();
}

// No log open, or a log open again (SPEC.md §3, §8; ARCHITECTURE.md §12.2). The panes
// describe a log — its filters, its rules, its runs — and with none open every one of them
// is bound to nothing, so they are put away and the page in front has the window.
//
// A SECOND REASON BESIDE TAB'S, NEVER A SECOND MECHANISM: one blob serves both, taken on
// the edge where the first reason arrives and replayed where the last one goes. So Tab
// mode survives the last log closing — the panes stay away when the next log opens, with
// the menu still ticked — and a layout the reader arranged comes back from the same blob
// whichever way it went away.
void MainWindow::setPanesSetAside(bool aside)
{
    if (aside == m_panesSetAside)
        return;
    const bool wasAway = panesAway();
    m_panesSetAside = aside;
    if (!wasAway && panesAway())
        stashPanes();
    else if (wasAway && !panesAway())
        replayPanes();

    // A pane cannot be summoned with nothing for it to describe. These items carry no
    // shortcut, so greying them swallows nothing. Re-enabled as QDockWidget::setFeatures()
    // enables them — on the pane being closable — and never unconditionally.
    for (QDockWidget *dock : std::as_const(m_paneDocks)) {
        dock->toggleViewAction()->setEnabled(
            !aside && dock->features().testFlag(QDockWidget::DockWidgetClosable));
    }

    // Tab has nothing to toggle here, so it goes back to moving the focus — round the
    // welcome page's lists and buttons, which it could never reach before. The key is
    // DROPPED as well as the action greyed. Measured on Qt 6.10, a greyed action still
    // holding Tab did not take the key; the floor is 6.4, where that has not been measured,
    // and the window's standing rule is that a disabled action swallows its shortcut. An
    // action holding no key cannot take it on any version, so the drop is what this relies
    // on — and tst_panechrome guards it by asserting the empty shortcut, the focus check
    // there being unable to see a missing drop on 6.10. The tick is left alone, so it goes
    // on saying whether Tab mode will hold once a log opens.
    if (m_hidePanesAction) { // null only before buildMenus(), which runs first
        m_hidePanesAction->setEnabled(!aside);
        m_hidePanesAction->setShortcut(aside ? QKeySequence() : QKeySequence(kHidePanesKey));
    }
}

// A saved layout — the session's, or the one Tab took — may name a floating pane on a
// platform that cannot place one (§12.2). One function, so the two restores cannot drift.
void MainWindow::unfloatPanesIfPlatformForbids()
{
    if (panesMayFloat())
        return;
    for (QDockWidget *dock : std::as_const(m_paneDocks)) {
        if (dock->isFloating())
            dock->setFloating(false);
    }
}

// --- Document tabs ---------------------------------------------------------

void MainWindow::onCurrentTabChanged(int index)
{
    // The current page is the active view WHEN IT IS A LOG. An editor page leaves the
    // bound document exactly where it was, deliberately: setActiveView() ends in
    // stashPaneState(), which writes a per-log record, so unbinding on every flip to an
    // editor tab and back would cost a file write per flip — and the Filters and
    // Highlighters panes staying on the log being read is also what a reader editing
    // that log's config wants to see.
    //
    // The consequence is that `hasFile` stays true with an editor in front, which is why
    // every per-log action asks activePageIsLog() instead.
    if (auto *view = qobject_cast<DocumentView *>(m_tabs->widget(index)))
        setActiveView(view);
    else if (index < 0)
        setActiveView(nullptr); // the last tab closed: nothing to be looking at

    // The bound log does not move for an editor page, but which page is in front does,
    // and both items are gated on that. Beside updateActionStates() below rather than
    // inside it, for the reason updateFilterUndoState() itself records.
    updateFilterUndoState();

    // UNCONDITIONALLY, and after the branch above rather than inside its else. What the
    // per-page actions may act on has moved whether or not the bound DOCUMENT did — and
    // setActiveView() early-returns when the view is unchanged, which is exactly what
    // happens coming back from an editor tab to the log that was already active. Put
    // this in the else and Save stays visible on the log tab, with every per-log action
    // still greyed out, until something else happens to refresh them.
    updateActionStates();
    updateStatus();
}

void MainWindow::onTabMoved(int /*from*/, int /*to*/)
{
    // NOTHING TO REORDER. m_views no longer carries tab order — viewsInTabOrder() reads
    // it off the bar, which has already moved by the time this runs — so the old
    // m_views.move(from, to) is not merely unnecessary, it is the bug: those arguments
    // are tab indices, and indexing m_views with one is only correct while every page
    // in the well is a DocumentView.
    //
    // Two views of one file are numbered by tab position, so moving a tab renumbers
    // its file's — and only a file with several views can be affected.
    for (auto &ctx : m_contexts) {
        if (ctx->views.size() > 1)
            updateTabTitles(ctx.get());
    }
}

QVector<DocumentView *> MainWindow::viewsInTabOrder() const
{
    QVector<DocumentView *> ordered;
    ordered.reserve(m_views.size());
    for (int i = 0; i < m_tabs->count(); ++i) {
        if (auto *view = qobject_cast<DocumentView *>(m_tabs->widget(i)))
            ordered.append(view);
    }
    return ordered;
}

void MainWindow::updateEmptyState()
{
    // Asked of the TAB BAR, not of m_views: the welcome screen means "the well is
    // empty", and a well holding a page of some other kind is not empty even with no log
    // in it. On m_views this would hide a live page behind the welcome screen.
    const bool empty = m_tabs->count() == 0;
    m_centre->setCurrentWidget(empty ? static_cast<QWidget *>(m_welcome)
                                     : static_cast<QWidget *>(m_tabs));
    // The device poll runs while the welcome page is what is shown and at no other time. It
    // looks once at once on the way in, so a page that has just come back does not show a
    // two-second-old list.
    if (m_serialWatch) {
        if (empty && !m_serialWatch->isActive()) {
            refreshWelcomeSerial();
            m_serialWatch->start();
        } else if (!empty) {
            m_serialWatch->stop();
        }
    }
    // The session restore's "these logs could not be reopened" sentence is spent the
    // moment anything opens, and this is the one place that knows. It matters more than
    // it did for the label this replaced: that label was seen once and then covered for
    // the life of the window, whereas the welcome screen comes back every time the last
    // tab closes — so a sentence about a restore that happened hours ago would be read
    // as being about the window as it stands. No store is read to do it.
    if (!empty && m_welcome)
        m_welcome->setMessage(QString());

    // The panes are away while no LOG is open — asked of m_views, not of the tab bar like
    // the swap above, because a window holding only config-editor pages is not empty and
    // its panes are bound to nothing all the same. This function is already called at
    // every point a log view comes or goes, which is the whole of the schedule.
    setPanesSetAside(m_views.isEmpty());
}

void MainWindow::onViewDestroyed(QObject *obj)
{
    // `obj` is mid-destruction: compare it, never dereference it — and, since M17's
    // sanitizer work, never DOWNCAST it either. ~QObject runs after ~DocumentView, so by
    // the time this fires the object's dynamic type has degraded to QWidget and
    // static_cast<DocumentView *>(obj) is undefined behaviour on an object that is no
    // longer one. UBSan reports it as "downcast of address ... which does not point to an
    // object of type 'DocumentView'"; the pointer it produced happened to be right,
    // because the bases are all primary, which is exactly why it went unnoticed.
    //
    // Compare in the safe direction instead: converting each LIVE list entry up to
    // QObject * is a pointer adjustment that reads no vtable. See ARCHITECTURE.md §13.
    const auto isThisView = [obj](DocumentView *v) { return v == obj; };
    m_views.removeIf(isThisView);
    for (auto &ctx : m_contexts)
        ctx->views.removeIf(isThisView);
    if (m_activeView == obj)
        m_activeView = nullptr;

    // A file with no views left is closed: its index, workers and model go with it.
    const auto before = m_contexts.size();
    std::erase_if(m_contexts, [this](const auto &ctx) {
        if (!ctx->views.isEmpty())
            return false;
        // BEFORE the Document goes. The Filters pane may be holding a deferred edit
        // aimed at it, and landing that after the fact resolves names through a freed
        // intern table (FilterPane::documentClosing).
        if (m_filterPane)
            m_filterPane->documentClosing(ctx->doc.get());
        if (m_lastNotified == ctx.get())
            m_lastNotified = nullptr; // about to dangle
        return true;
    });
    // Closing the last log that wanted notifications takes the tray icon with it (M19).
    if (m_contexts.size() != before)
        updateTrayPresence();

    // A closed log takes its share of the ambiguity with it: the last two app.logs left
    // standing say which is which, and the last one standing is app.log again.
    relabelTabs();

    // A file down to its last view is a plain name again, not "name [1]".
    for (auto &ctx : m_contexts)
        updateTabTitles(ctx.get());

    updateEmptyState();
    if (m_activeView)
        return;

    // Removing the tab already moved the current page, and with it the active view;
    // reaching here with none means the last tab went. Unbind the panes (invariant
    // #7) and disable the per-file actions.
    if (m_views.isEmpty())
        documentsUnbound();
}

void MainWindow::documentsUnbound()
{
    // m_lastNotified is a raw DocumentContext * into m_contexts and the tray's
    // messageClicked lambda dereferences it, so it dangles the moment its context goes;
    // and the icon itself must not outlive the rules that asked for it — an icon sitting
    // in the user's tray for a feature nothing is currently asking for is a claim on
    // their desktop that loftail has not earned (updateTrayPresence). Both are already
    // true on the per-view route, whose std::erase_if nulls the pointer per reaped
    // context and calls updateTrayPresence() when the count moved; restating them here
    // is what makes them true on the wholesale one as well, and the repeat costs
    // nothing — with no contexts left, updateTrayPresence() answers "not wanted".
    m_lastNotified = nullptr;
    updateTrayPresence();
    // Close All takes the set down without reaching relabelTabs(), so the watch is told here.
    syncDiscoveryWatch({});

    // Unbind the panes from the now-gone document (invariant #7).
    emit activeDocumentChanged(nullptr);
    updateActionStates();
    // updateStatus() is the ONLY writer of m_statusLabel's "No file open", and nothing
    // else repaints it while no document is open: leave it out and the bar goes on
    // naming the log that was in front, beside a well showing the empty-state notice.
    updateStatus();
}

// --- The config-file editor (SPEC.md §4) -----------------------------------

ConfigView *MainWindow::activeConfigView() const
{
    return qobject_cast<ConfigView *>(m_tabs->currentWidget());
}

bool MainWindow::activePageIsLog() const
{
    // NOT `activeContext() != nullptr`. The bound document deliberately does NOT move
    // when an editor tab comes to the front — setActiveView() ends in stashPaneState(),
    // which writes a per-log record, and a tab flip must not cost a file write — so
    // `hasFile` stays true with an editor in front. Every action that acts on
    // m_activeView therefore has to ask THIS instead, or it operates on a log the reader
    // is not looking at.
    //
    // AND IT IMPLIES `hasFile`, which is not decoration. Written as the cast alone this
    // answered true for a log page that was NOT the active view — which happens
    // transiently while tabs are being taken down — and updateActionStates() then
    // dereferenced a null context on the Reconnect line, whose guard this replaced.
    // That crashed on Windows and nowhere else: every case in tst_recordmenu passed on
    // its own and the binary segfaulted running them together, which is what a
    // teardown-ordering bug looks like from the outside. Asking the whole question here
    // is what makes every caller safe, rather than a null check at the one site that
    // happened to be found first.
    auto *page = qobject_cast<DocumentView *>(m_tabs->currentWidget());
    return page != nullptr && page == m_activeView && activeContext() != nullptr;
}

void MainWindow::openConfigEditor()
{
    DocumentContext *ctx = activeContext();
    if (!ctx || !ctx->doc)
        return;
    const QString logPath = ctx->doc->path();

    ConfigAddress target = resolveConfigAddress(logPath, resolvedProfile(logPath).configPath);

    if (target.state == ConfigAddress::State::Refused) {
        reportOpenRefusal(logSourceDisplayName(logPath), target.reason);
        return;
    }

    if (target.state == ConfigAddress::State::Unset) {
        // Nothing configured, so ASK — and the answer becomes this log's own setting,
        // through the ordinary write funnel, which means the redundancy rule applies to
        // it exactly as it does to everything else: if the chosen path is what the log
        // would have inherited anyway, no per-log entry is left behind.
        const QString dir = QFileInfo(logPath).absolutePath();
        const QString chosen = QFileDialog::getOpenFileName(
            this, tr("Config file for %1").arg(logSourceDisplayName(logPath)), dir,
            tr("Config files (*.properties *.ini *.conf *.cfg *.xml *.json);;All files (*)"));
        if (chosen.isEmpty())
            return; // cancelled: nothing chosen, nothing remembered

        LogProfile stored = resolvedProfile(logPath);
        stored.configPath = chosen;
        ctx->fileSettings.profile = stored;
        persistFileSettings(ctx);

        target = resolveConfigAddress(logPath, chosen);
        if (target.state != ConfigAddress::State::Resolved) {
            reportOpenRefusal(logSourceDisplayName(logPath), target.reason);
            return;
        }
    }

    openConfigAt(target.address);
}

void MainWindow::restartActiveApp()
{
    DocumentContext *ctx = activeContext();
    if (!ctx || !ctx->doc)
        return;
    const QString path = ctx->doc->path();

    const std::optional<RestartTarget> target = runnableRestartTarget(path);
    if (!target)
        return; // it has already said why, in whichever of the three ways applies

    RestartDialog dlg(logSourceDisplayName(path), *target, this);
    dlg.run();
    dlg.exec();
}

std::optional<RestartTarget> MainWindow::runnableRestartTarget(const QString &path)
{
    const QString name = logSourceDisplayName(path);

    const RestartTarget target =
        resolveRestartTarget(path, resolvedProfile(path).restartScript);

    if (target.state == RestartTarget::State::Refused) {
        // The strip above the document well, never the status bar: updateStatus() rewrites
        // m_statusLabel from the active document on every ingest tick, so beside a live log
        // a reason written there is gone before it is read.
        reportOpenRefusal(name, target.reason);
        return {};
    }

    if (target.state == RestartTarget::State::Unset) {
        // NOT a refusal, which is why the menu item is not disabled for it: a disabled
        // QAction swallows Ctrl+R with no feedback, and there is an answer to give. So it
        // explains itself, and offers the one place the answer can be written.
        QMessageBox box(this);
        box.setObjectName(QStringLiteral("restartNotConfiguredBox")); // findChild, for tests
        box.setWindowTitle(tr("Restart App"));
        box.setIcon(QMessageBox::Information); // Information, not Warning: nothing is wrong
        box.setTextFormat(Qt::PlainText);      // a log name is a path; `<` is not markup
        box.setText(tr("No restart script is configured for %1.").arg(name));
        box.setInformativeText(
            tr("A restart script is a shell script loftail runs to restart the application "
               "that writes this log. Set one in File ▸ Preferences, at whichever of the "
               "three levels it belongs to — one entry on a file pattern can serve every "
               "log it matches."));
        QPushButton *prefs = box.addButton(tr("Open &Preferences..."), QMessageBox::ActionRole);
        prefs->setObjectName(QStringLiteral("restartNotConfiguredPreferences")); // findChild
        QPushButton *close = box.addButton(QMessageBox::Close);
        close->setObjectName(QStringLiteral("restartNotConfiguredClose")); // findChild
        box.setDefaultButton(prefs);
        box.exec();
        // AFTER exec() returns, never from the button's own handler: Preferences opening
        // over a message box that is still up is two modals deep on one gesture.
        if (box.clickedButton() == prefs)
            showPreferences();
        return {};
    }

    if (QString why; !restartTargetIsRunnable(target, &why)) {
        reportOpenRefusal(name, why);
        return {};
    }

    return target;
}

ConfigView *MainWindow::openConfigAt(const QString &address)
{
    // Already open: RAISE it rather than opening a second tab onto one file, which is
    // openWithSettings()'s rule for a log and is more important here — two editors over
    // one buffer would let the reader save one over the other.
    for (ConfigView *existing : std::as_const(m_editors)) {
        if (existing->address() == address) {
            m_tabs->setCurrentWidget(existing);
            existing->setFocus();
            return existing;
        }
    }

    ConfigView *view = buildConfigTab(address, /*insertAt=*/-1, std::nullopt);
    if (!view)
        return nullptr;

    // Raising is THIS caller's, not the builder's: session restore builds its editor
    // pages through the same funnel and must leave the current tab alone, because
    // `session.activeTab` decides which page is in front and is applied after every
    // page — log and editor alike — is on the bar.
    m_tabs->setCurrentWidget(view);
    view->setFocus();
    return view;
}

ConfigView *MainWindow::buildConfigTab(const QString &address, int insertAt,
                                       std::optional<ConfigSyntax> chosenSyntax)
{
    // A build with no SSH cannot reach a remote config at all, and that is a no-I/O
    // refusal — decidable without asking anybody — so it makes no tab, exactly as a
    // remote LOG open does in this configuration (§6.5).
    if (QString reason; !configAddressIsWritable(address, &reason)) {
        reportOpenRefusal(logSourceDisplayName(address), reason);
        return nullptr;
    }

    // THE SPLIT IS WHY THIS FUNCTION EXISTS. readConfigFile() opens with a refusal for a
    // remote address by design — it is the local reader — so anything that reaches it
    // without asking configAddressIsRemote() first refuses every config file on another
    // machine. Session restore did exactly that with a copy of this body, so a remote
    // editor tab was never rebuilt and the launch reported "must be read over SSH" in the
    // notice strip instead, on every launch, for as long as the address stayed in the
    // session (bugs.md 32). One funnel, and a second remote branch is never grown beside
    // this one.
    const bool remote = configAddressIsRemote(address);
    ConfigReadResult read;
    if (!remote) {
        read = readConfigFile(address);
        if (!read.ok) {
            reportOpenRefusal(logSourceDisplayName(address), read.error);
            return nullptr;
        }
    }

    auto *view = new ConfigView(address, this);
    // BEFORE setContents(), which re-sniffs the grammar only while nothing was chosen by
    // hand — and it has to be before for the remote branch in any case, where the bytes
    // arrive on a later tick and there is no other moment that covers both paths.
    if (chosenSyntax)
        view->setSyntax(*chosenSyntax, /*chosen=*/true);
    if (!remote)
        view->setContents(read.bytes, read.existed);
    m_editors.append(view);

    connect(view, &ConfigView::zoomStepRequested, this, &MainWindow::stepLogFontSize);
    connect(view, &ConfigView::modifiedChanged, this,
            [this, view](bool) { updateConfigTabTitle(view); });
    connect(view, &QObject::destroyed, this, [this](QObject *obj) {
        m_editors.removeIf([obj](ConfigView *v) { return v == obj; });
    });

    // A negative index appends; the restore passes the page's recorded position, which is
    // what walks the bar back to the shape it had with the log tabs already in place.
    if (insertAt < 0)
        m_tabs->addTab(view, QString());
    else
        m_tabs->insertTab(qMin(insertAt, m_tabs->count()), view, QString());
    updateConfigTabTitle(view);
    updateEmptyState();

    // BOTH branches, so a session-restored page is watched exactly as an opened one is.
    // Remote, it holds its first probe while the page's own read is in flight (the page
    // is busy); locally the read above has already set the baseline.
    new ConfigChangeWatcher(view);

    if (remote) {
        // THE TAB IS UP BEFORE THE FAR END ANSWERS, which is M17's rule for a log and is
        // the same rule here: a connect is up to twenty seconds and may stop to ask for a
        // password, and the thread that opens must not be the thread that waits. A
        // refusal then KEEPS ITS TAB and says why, because a tab that appears and
        // vanishes is worse than one that explains itself.
        const auto host = RemoteLocation::parse(address);
        view->setBusy(true, host ? tr("Connecting to %1…").arg(host->displayHost())
                                 : tr("Connecting…"));
        auto *transfer = new ConfigTransfer(view); // destroying the tab abandons it
        connect(transfer, &ConfigTransfer::readFinished, view,
                [this, view, transfer](const ConfigReadResult &result) {
                    view->setBusy(false, QString());
                    if (!result.ok) {
                        view->showNotice(result.error);
                    } else {
                        view->setContents(result.bytes, result.existed);
                        if (result.existed)
                            view->clearNotice();
                        else
                            view->showNotice(tr("%1 does not exist yet. Saving will "
                                                "create it.")
                                                 .arg(logSourceDisplayPath(view->address())));
                    }
                    updateConfigTabTitle(view);
                    transfer->deleteLater();
                });
        // A HOST THAT COULD NOT BE REACHED IS TRIED AGAIN, and the tab counts down to it
        // exactly as a log tab does (SPEC.md §4). The transfer stays alive across this —
        // `readFinished` still means the errand is over — so nothing is deleted here.
        connect(transfer, &ConfigTransfer::readRetryScheduled, view,
                [view](const QString &error, qint64 retryAtMs) {
                    view->setBusy(true, error, retryAtMs);
                });
        // The transfer owns the relay that carries a host-key question or a password
        // prompt to this thread — see ConfigTransfer, where the lifetime argument is.
        transfer->startRead(address);
        return view;
    }

    if (!read.existed) {
        view->showNotice(tr("%1 does not exist yet. Saving will create it.")
                             .arg(logSourceDisplayPath(address)));
    }
    return view;
}

void MainWindow::updateConfigTabTitle(ConfigView *view)
{
    const int index = m_tabs->indexOf(view);
    if (index < 0)
        return;
    QString name = view->displayName();
    name.replace(u'&', QLatin1String("&&")); // the tab bar reads '&' as a mnemonic
    // A TRAILING mark, which is already this application's vocabulary for "something is
    // in force here" — the pane docks wear one. The two leading marks are taken and mean
    // something else: the hollow one is "not there yet" and the filled one is "something
    // arrived while you were away".
    const QString title = view->isModified() ? QStringLiteral("%1 •").arg(name) : name;
    // Only on a real change: QTabBar::setTabText relays the whole bar out whether or not
    // the text moved, and this runs on every keystroke that flips the modified flag.
    if (m_tabs->tabText(index) != title)
        m_tabs->setTabText(index, title);
    const QString tip = logSourceDisplayPath(view->address());
    if (m_tabs->tabToolTip(index) != tip)
        m_tabs->setTabToolTip(index, tip);
    updateActionStates();
}

void MainWindow::saveActiveConfig()
{
    saveConfig(activeConfigView(), {});
}

void MainWindow::saveConfig(ConfigView *view, std::function<void()> then)
{
    if (!view || view->isBusy())
        return;

    if (configAddressIsRemote(view->address())) {
        // THE BYTES ARE TAKEN NOW, and the revision with them. Clearing the modified flag
        // when the reply arrives is only honest if nothing was typed while it was in
        // flight — otherwise a keystroke made during a slow remote save is marked saved
        // and is lost at the next close with no prompt.
        QByteArray payload;
        QString lossy;
        if (!view->bytesToSave(&payload, &lossy)) {
            // REFUSED BEFORE THE ROUND TRIP, so nothing reaches the far end and the in-
            // place remote write — which has no previous inode behind it — is never
            // started. The buffer keeps its modified flag and every keystroke with it.
            view->showNotice(lossy);
            return;
        }
        const int sentAt = view->revision();
        // IN RED, which the ordinary busy sentence is not: the remote write is in place
        // and not atomic, so for as long as this stands the file on the far end is part
        // the old content and part the new — see ConfigView::BusyTone.
        view->setBusy(true, tr("Saving %1…").arg(view->displayName()), /*retryAtMs=*/0,
                      ConfigView::BusyTone::Alert);
        updateActionStates();
        auto *transfer = new ConfigTransfer(view);
        connect(transfer, &ConfigTransfer::writeFinished, view,
                [this, view, transfer, sentAt, then, payload](const ConfigWriteResult &result) {
                    view->setBusy(false, QString());
                    if (!result.ok) {
                        view->showNotice(result.error);
                    } else {
                        // The bytes SENT, not the buffer now: that is what is on the far
                        // end, and the next probe must find it unchanged.
                        view->markWrittenAs(payload);
                        if (view->revision() == sentAt)
                            view->setModified(false);
                        view->clearNotice();
                        statusBar()->showMessage(tr("Saved %1").arg(view->displayName()), 5000);
                    }
                    updateConfigTabTitle(view);
                    updateActionStates();
                    transfer->deleteLater();
                    // QUEUED, and only here. The continuation closes the editor page, and
                    // `view` is this connection's own receiver — deleting it on the stack
                    // of its own slot is the one thing this lambda may not do. The local
                    // branch below runs it directly, there being no signal in flight.
                    if (result.ok && then)
                        QMetaObject::invokeMethod(this, then, Qt::QueuedConnection);
                });
        transfer->startWrite(view->address(), payload);
        return;
    }

    QByteArray payload;
    QString lossy;
    if (!view->bytesToSave(&payload, &lossy)) {
        view->showNotice(lossy);
        return;
    }
    const ConfigWriteResult result = writeConfigFile(view->address(), payload);
    if (!result.ok) {
        // A save failure names a directory or a permission the reader has to act on, so
        // it goes in the page's own notice, which stays — not the status bar's transient
        // channel and not m_statusLabel, which updateStatus() rewrites on every tick.
        view->showNotice(result.error);
        return;
    }
    // BEFORE control returns to the event loop, which is where the watch event this
    // write provokes will be delivered — so it finds these bytes and says nothing.
    view->markWrittenAs(payload);
    view->setModified(false);
    updateConfigTabTitle(view);
    if (!result.error.isEmpty()) {
        // Saved, but with something worth saying — a permission that could not be put
        // back. Not a failure, so the flag is cleared above, and still not silent.
        view->showNotice(result.error);
        // The bytes ARE on disk, so the continuation runs: this is not the failure branch
        // above, and declining to restart here would leave the reader looking at a saved
        // file and a service still running the old one, with nothing saying why.
        if (then)
            then();
        return;
    }
    view->clearNotice();
    statusBar()->showMessage(tr("Saved %1").arg(view->displayName()), 5000);
    if (then)
        then();
}

void MainWindow::saveCloseAndRestart()
{
    ConfigView *view = activeConfigView();
    if (!view || view->isBusy())
        return;
    // The BOUND log, which an editor page keeps (see onCurrentTabChanged) — that is what
    // makes this command reachable from the page it is about at all.
    DocumentContext *ctx = activeContext();
    if (!ctx || !ctx->doc)
        return;
    const QString path = ctx->doc->path();

    // UP FRONT, before a byte is written or a tab is closed. A gesture whose third verb
    // cannot run does none of the three: the reader is left exactly where they were, with
    // their edits and their tab, and with the explanation runnableRestartTarget() has
    // already given — which for the ordinary case (no script configured yet) is a box
    // offering Preferences, i.e. the place to make Ctrl+D work.
    const std::optional<RestartTarget> target = runnableRestartTarget(path);
    if (!target)
        return;

    // Everything after the save is the CONTINUATION, because a remote save is a round
    // trip on another thread and lands on a later turn of the event loop. Written as two
    // statements it would close the editor and bounce the service while the bytes were
    // still in flight — restarting the application onto the config it already had.
    auto then = [this, view = QPointer<ConfigView>(view), name = logSourceDisplayName(path),
                 target = *target]() {
        if (!view)
            return; // the page went away while the save was in flight
        closeEditorPage(view);
        RestartDialog dlg(name, target, this);
        dlg.run();
        dlg.exec();
    };

    // Nothing typed: there is nothing to write, and writing anyway would move the file's
    // mtime — and, on a remote config, spend a round trip that can fail — to put back the
    // bytes already there. The other two verbs still run.
    if (!view->isModified()) {
        then();
        return;
    }
    saveConfig(view, then);
}

bool MainWindow::confirmDiscard(ConfigView *view, std::function<void()> retry)
{
    if (!view || !view->isModified())
        return true;
    // A remote save of this very buffer is already in flight — started by an earlier
    // answer to this prompt, or by Ctrl+S. Asking again would offer a second write racing
    // the first over an in-place, non-atomic file; the gesture waits instead, and the
    // red "Saving…" on the page says why nothing happened.
    if (view->isBusy())
        return false;
    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(tr("Unsaved changes"));
    box.setText(tr("%1 has unsaved changes.").arg(view->displayName()));
    box.setInformativeText(tr("Save them before closing?"));
    box.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    box.setDefaultButton(QMessageBox::Save);
    box.setEscapeButton(QMessageBox::Cancel);
    switch (box.exec()) {
    case QMessageBox::Save: {
        if (configAddressIsRemote(view->address())) {
            // THE SAVE GOES THE WAY EVERY REMOTE SAVE GOES — writeConfigFile() is the
            // local writer and refuses an ssh:// address outright, which is what this
            // branch used to call, so Save here wrote nothing, said "must be written over
            // SSH" and cancelled the close. saveConfig() refuses lossy bytes before any
            // round trip, shows the save in red, keeps the tab and the reason on failure,
            // and runs `retry` QUEUED and only on success — so the re-issued close never
            // runs inside a slot of the page it may delete.
            saveConfig(view, std::move(retry));
            return false;
        }
        QByteArray payload;
        QString lossy;
        if (!view->bytesToSave(&payload, &lossy)) {
            // A refused save is a Cancel here too, for the reason below: the tab stays,
            // with its edits, which is the only thing that keeps them.
            view->showNotice(lossy);
            return false;
        }
        const ConfigWriteResult result = writeConfigFile(view->address(), payload);
        if (!result.ok) {
            // A FAILED save is a Cancel. Closing anyway would throw the work away after
            // the reader explicitly asked to keep it, which is the one outcome this
            // dialog exists to prevent.
            view->showNotice(result.error);
            return false;
        }
        view->markWrittenAs(payload);
        view->setModified(false);
        return true;
    }
    case QMessageBox::Discard:
        return true;
    default:
        return false;
    }
}

void MainWindow::closeViewAt(int index)
{
    // An editor page is closed here too. Without this branch the qobject_cast below
    // fails, the function returns, and the tab's own ✕ button silently does nothing.
    if (auto *editor = qobject_cast<ConfigView *>(m_tabs->widget(index))) {
        const QPointer<ConfigView> guard(editor);
        // By POINTER, never by the index: the tabs may move while a remote save is out.
        if (!confirmDiscard(editor, [this, guard]() {
                if (guard)
                    closeViewAt(m_tabs->indexOf(guard));
            }))
            return; // cancelled, failed, or saving remotely: the tab stays, with its edits
        closeEditorPage(editor);
        return;
    }

    auto *view = qobject_cast<DocumentView *>(m_tabs->widget(index));
    if (!view)
        return;
    // Out of the tab widget first: that moves the current page (and so the active
    // view) to a surviving tab while this one is still whole. Deleting it then runs
    // onViewDestroyed, which reaps the file if this was its last view.
    m_tabs->removeTab(index);
    delete view;
}

// Takes the page down with NO prompt: every caller has already settled what becomes of
// the buffer — closeViewAt() through confirmDiscard(), saveCloseAndRestart() by having
// just written it out.
void MainWindow::closeEditorPage(ConfigView *editor)
{
    const int index = m_tabs->indexOf(editor);
    if (index < 0)
        return;
    m_tabs->removeTab(index);
    delete editor; // its destroyed handler takes it out of m_editors
    updateEmptyState();
    updateActionStates();
}

void MainWindow::closeActiveView()
{
    closeViewAt(m_tabs->currentIndex());
}

// --- Active view / document ------------------------------------------------

DocumentContext *MainWindow::activeContext() const
{
    return m_activeView ? m_activeView->context() : nullptr;
}

DocumentView *MainWindow::viewOfPath(const QString &path) const
{
    for (DocumentView *view : m_views) {
        if (view->context()->doc->path() == path)
            return view;
    }
    return nullptr;
}

DocumentContext *MainWindow::contextOfPath(const QString &address) const
{
    // Compared through logSettingsKey(), unlike viewOfPath() above, because the callers
    // here arrive with a SETTINGS address — one that has been round-tripped through the
    // store — while a context holds the spelling the log was opened with. The two differ
    // over a relative path and an `ssh://` URL with no port. (Not over a symlink: the key
    // resolves none, which is the whole of bugs.md 27.)
    const QString key = logSettingsKey(address);
    for (const auto &ctx : m_contexts) {
        if (ctx->doc && logSettingsKey(ctx->doc->path()) == key)
            return ctx.get();
    }
    return nullptr;
}

Document *MainWindow::activeDocument() const
{
    DocumentContext *ctx = activeContext();
    return ctx ? ctx->doc.get() : nullptr;
}

LogView *MainWindow::activeLogView() const
{
    return m_activeView ? m_activeView->logView() : nullptr;
}

LogModel *MainWindow::activeModel() const
{
    DocumentContext *ctx = activeContext();
    return ctx ? ctx->model : nullptr;
}

void MainWindow::setActiveView(DocumentView *view)
{
    if (m_activeView == view)
        return;

    DocumentContext *outgoing = activeContext();
    Document *before = activeDocument();
    m_activeView = view;
    Document *after = activeDocument();

    updateActionStates();

    // Rebind the panes only when the FILE changes: a second view onto the same log
    // shares its filters and highlighters, and a needless rebind would reset the
    // filter pane's discovered-value state (invariant #7, ARCHITECTURE.md §12.3).
    if (before != after) {
        // The WHOLE block, not merely hydratePanes(). m_activeView has already moved, and
        // the activeDocumentChanged in the middle reaches FilterPane::setDocument(), which
        // lands any pending debounce — so an edit made on the outgoing log would otherwise
        // be recorded against the incoming one's history. The cost is that such an edit
        // leaves no undo entry; it is still applied and still persisted, as before.
        ++m_filterRebind;
        stashPaneState(outgoing);
        emit activeDocumentChanged(after);
        hydratePanes(activeContext());
        --m_filterRebind;
        // What the incoming log's pane actually holds is its history's starting point.
        // The first such call on a context is what establishes one at all.
        if (DocumentContext *ctx = activeContext(); ctx && m_filterPane)
            ctx->filterUndo.settle(m_filterPane->saveState());
    }

    // Arriving at a log is what "seen" means (M19, SPEC.md §7). Outside the
    // file-changed branch above, because switching between two views of one file still
    // brings that file forward even though the panes do not rebind.
    clearUnseenMatch(activeContext());

    // AFTER the rebind above, never from updateActionStates() at the top: this reads the
    // context's own history, and up there the incoming tab would be answered against the
    // outgoing tab's stack. (updateClearFiltersState() sits in updateActionStates() for
    // the mirror-image reason — it asks the PANE, which up there is still the old one.)
    updateFilterUndoState();
    updateStatus();
}

void MainWindow::stashPaneState(DocumentContext *ctx)
{
    if (!ctx || !m_filterPane)
        return;
    ctx->filterState = m_filterPane->saveState();
    // A tab switched away persists what its pane held. applyActiveFilters() has usually
    // done it already — this is the case it cannot cover, where the pane's debounce had
    // not fired before the reader moved on.
    persistFileSettings(ctx);
}

void MainWindow::hydratePanes(DocumentContext *ctx)
{
    if (!ctx || !m_filterPane)
        return;
    // Unconditionally, including for an empty state: restoreState() falls back to the
    // pane's defaults key by key, which is exactly what a file with no stashed state
    // should show. Skipping it would leave the PREVIOUS file's filters on screen,
    // now bound to this one. This emits filtersChanged, which applies them to the
    // freshly-bound document.
    m_filterPane->restoreState(ctx->filterState);
}

void MainWindow::updateActionStates()
{
    DocumentContext *ctx = activeContext();
    const bool hasFile = ctx != nullptr;
    // `hasFile` says a LOG IS BOUND; `onLog` says the page in front is that log. They
    // used to be the same question and are not any more: the bound document deliberately
    // does not move when an editor tab comes forward (see onCurrentTabChanged), so every
    // action that acts on m_activeView must ask `onLog` or it acts on a log the reader is
    // not looking at.
    const bool onLog = activePageIsLog();
    ConfigView *editor = activeConfigView();

    if (m_copyAction)
        m_copyAction->setEnabled(onLog);
    if (m_copyColumnsAction)
        m_copyColumnsAction->setEnabled(onLog);
    if (m_copyMessageAction)
        m_copyMessageAction->setEnabled(onLog);
    if (m_selectAllAction)
        m_selectAllAction->setEnabled(onLog);
    if (m_exportVisibleAction)
        m_exportVisibleAction->setEnabled(onLog);
    // The config editor's own two. Save is VISIBLE only on an editor page, which is what
    // was asked for; Open Config File Editor needs a log to resolve a path against.
    if (m_openConfigAction)
        m_openConfigAction->setEnabled(hasFile);
    if (m_saveConfigAction) {
        m_saveConfigAction->setVisible(editor != nullptr);
        m_saveConfigAction->setEnabled(editor != nullptr && editor->isModified());
    }
    if (m_saveCloseRestartAction) {
        // Visible with Save, and enabled without its isModified() term: with nothing typed
        // there is still a page to close and a service to bounce. It DOES need a bound log,
        // which Save does not — the restart is that log's, not the editor's.
        m_saveCloseRestartAction->setVisible(editor != nullptr);
        m_saveCloseRestartAction->setEnabled(editor != nullptr && hasFile);
    }
    // hasFile, NOT onLog, and for openConfigAction's reason one line up: this acts on the
    // BOUND log's address and never on the view in front, so it stays live on that log's
    // config-editor page — which is exactly where somebody is standing when they decide to
    // bounce the service they have just reconfigured. It is live on a WAITING log too,
    // which is the case it is most wanted in: the application is down, which is why the
    // log has not turned up.
    //
    // Deliberately NOT gated on a script being configured. A disabled QAction swallows
    // Ctrl+R with no feedback, and there is an answer to give — see restartActiveApp().
    if (m_restartAppAction)
        m_restartAppAction->setEnabled(hasFile);
    // Find and its two navigations, on hasFile and nothing else. NOT on the query being
    // non-empty: these two carry F3 and Shift+F3, and a disabled QAction swallows its
    // shortcut with no feedback at all — so gating on the query would delete the only
    // place that can answer somebody who pressed F3 with an empty box. That answer is
    // runFind()'s empty-pattern branch instead. The query is also per VIEW (the bar is a
    // DocumentView child) and changes per keystroke, so it would put a window-wide menu
    // state on the typing path to tell the reader something the empty box in front of
    // them already says.
    // Find is the deliberate EXCEPTION to the onLog rule above: a config editor searches
    // too, so these stay enabled on either kind of page. The comment above still governs
    // why they are not gated on the query being non-empty.
    if (m_jumpToTimeAction)
        m_jumpToTimeAction->setEnabled(onLog);
    const bool canFind = hasFile || editor != nullptr;
    if (m_findAction)
        m_findAction->setEnabled(canFind);
    if (m_findNextAction)
        m_findNextAction->setEnabled(canFind);
    if (m_findPreviousAction)
        m_findPreviousAction->setEnabled(canFind);
    // Only a spooled log has a fetcher to poke; a local one is watched, not connected.
    if (m_reconnectAction) {
        m_reconnectAction->setEnabled(
            onLog && dynamic_cast<SpooledLogSource *>(ctx->doc->source()) != nullptr);
    }
    // Enabled for a WAITING document too: there it means "try now" rather than
    // "re-read", which is exactly what somebody staring at a tab that says a log has not
    // turned up wants the key to do.
    if (m_reloadAction)
        m_reloadAction->setEnabled(onLog);
    // Any page can be closed, log or editor — the editor branch in closeViewAt() is what
    // answers for one. Gated on hasFile it would take Ctrl+W away from an editor tab.
    if (m_closeTabAction)
        m_closeTabAction->setEnabled(m_tabs->count() > 0);
    if (m_closeAllAction)
        m_closeAllAction->setEnabled(m_tabs->count() > 0);
    if (m_newViewAction)
        m_newViewAction->setEnabled(onLog);
    if (m_followAction) {
        m_followAction->setEnabled(onLog);
        // With no file the next open follows again (SPEC.md §3); with one, the
        // checkbox tracks that view's own follow state.
        m_followAction->setChecked(hasFile ? m_activeView->logView()->following() : true);
    }
    if (m_toggleWrapAction)
        m_toggleWrapAction->setEnabled(onLog);
    if (m_wrapGroup) {
        // Wrap belongs to the view (invariant #7) and a log now opens in the mode its
        // settings name, so the checked entry has to follow whichever view is in front
        // rather than record one window-wide choice.
        const int mode =
            hasFile ? int(m_activeView->logView()->wrapMode()) : int(LogView::WrapMode::Off);
        for (QAction *a : m_wrapGroup->actions()) {
            a->setEnabled(onLog);
            if (a->data().toInt() == mode)
                a->setChecked(true);
        }
    }
    // The timestamp mode is per FILE, so the checkmark has to follow the active tab.
    updateTimeDisplayActions();
    // Filters are per FILE too (invariant #7), so switching tabs can move this either
    // way even though nothing about the filters themselves changed.
    updateClearFiltersState();
    // Whether there is another log to copy rules FROM moves with the active tab as well
    // as with the set of open logs — hence the second call site, in relabelTabs().
    updateCopyHighlightersState();
    if (m_progressBox) {
        m_progressBox->setVisible(hasFile && ctx->indexing);
        if (hasFile && ctx->indexing)
            m_progressBar->setValue(ctx->progressPercent);
    }

    // The title names WHAT IS IN FRONT, which with an editor page is the config file
    // and not the log still bound behind it. Naming the log there would be a title
    // describing a tab the reader is not looking at.
    if (editor)
        setWindowTitle(tr("loftail — %1").arg(editor->displayName()));
    else if (hasFile)
        setWindowTitle(tr("loftail — %1").arg(logSourceDisplayName(ctx->doc->path())));
    else
        setWindowTitle(QStringLiteral("loftail"));
}

void MainWindow::updateClearFiltersState()
{
    if (!m_clearFiltersAction)
        return;
    // One question, asked in one place. hasActiveFilters() is the resolved answer the
    // Filters tab's marker is already drawn from — an axis that is ticked but excludes
    // nothing does not count, because applyToDocument() collapses it — and it answers
    // false with no document bound, which is the no-file-open case as well.
    //
    // Context (M15's before/after N) counts, exactly as it does for the marker, and the
    // reason is what this action DOES rather than what the FilterSet holds: clearAll()
    // zeroes the two spinners, so a pane with context set and nothing else has work for
    // this item to do and a grey menu entry would be a lie. That it is inert without a
    // text axis is a statement about what the reader sees, not about whether the
    // setting is there to be cleared.
    //
    // The active-tab check is on the pane's binding rather than on activeContext():
    // setActiveView() calls updateActionStates() BEFORE it rebinds the panes, so
    // reading the context here would report the incoming tab's presence against the
    // outgoing tab's filters. The rebind emits activityChanged() whenever the answer
    // actually moves, so the pane's own state is what settles it either way.
    m_clearFiltersAction->setEnabled(m_filterPane && m_filterPane->hasActiveFilters());
}

void MainWindow::updateCopyHighlightersState()
{
    // hasFile, NOT activePageIsLog(), for File ▸ Restart App's reason one screen up:
    // this edits the BOUND log's rules through the pane, and the bound log deliberately
    // does not move when a config-editor page comes forward (M22) — so the pane goes on
    // showing that log's rules there, and an item greyed on that page would be greyed
    // over a pane that is plainly offering the thing it does.
    //
    // Asked of the WINDOW and never of the pane, which is what makes it safe to call
    // from updateActionStates(): that runs BEFORE setActiveView() rebinds the panes, so
    // a pane-derived answer would report the outgoing log's state for the incoming tab
    // (the trap updateClearFiltersState() answers the other way round, because its
    // question is about the filters themselves). m_activeView has already moved by
    // then, so activeContext() names the incoming log.
    //
    // ONE writer for both surfaces. The button and the menu item are the same command
    // and must be live in exactly the same states, or one of them is a lie.
    const bool can = activeContext() != nullptr && !otherLogContexts().isEmpty();
    if (m_copyHighlightersAction)
        m_copyHighlightersAction->setEnabled(can);
    if (m_highlighterPane)
        m_highlighterPane->setCanCopyFromAnotherLog(can);
}

void MainWindow::updateFilterUndoState()
{
    // The bound log's history, and only while its own page is in front. The document
    // stays bound across a config-editor tab (see onCurrentTabChanged), and undoing a
    // filter on a log the reader cannot see is a change with nothing on screen to show
    // for it — keyPressEvent gates Escape on the same question.
    const DocumentContext *ctx = activePageIsLog() ? activeContext() : nullptr;
    if (m_undoFilterAction)
        m_undoFilterAction->setEnabled(ctx && ctx->filterUndo.canUndo());
    if (m_redoFilterAction)
        m_redoFilterAction->setEnabled(ctx && ctx->filterUndo.canRedo());
}

bool MainWindow::undoFilterChange()
{
    return applyFilterHistory(/*back=*/true);
}

bool MainWindow::redoFilterChange()
{
    return applyFilterHistory(/*back=*/false);
}

bool MainWindow::applyFilterHistory(bool back)
{
    DocumentContext *ctx = activePageIsLog() ? activeContext() : nullptr;
    if (!ctx || !m_filterPane)
        return false;
    if (back ? !ctx->filterUndo.canUndo() : !ctx->filterUndo.canRedo())
        return false;

    const QJsonObject state = back ? ctx->filterUndo.undo() : ctx->filterUndo.redo();
    // Through the pane's ordinary restore, which ends in one filtersChanged() and so
    // reaches applyActiveFilters() -> applyFiltersFor(ctx, KeepPosition::Yes). That is
    // what keeps the reader's place across an undo (SPEC.md §6) with nothing written
    // here for it, and what persists the result like any other filter edit.
    //
    // Bracketed, or the restore's own notification would be recorded as a fresh edit —
    // which would push the state we just came from straight back on and make Esc a
    // no-op that alternates between two states for ever.
    ++m_filterRebind;
    m_filterPane->restoreState(state);
    --m_filterRebind;
    // What the pane ACTUALLY holds, which need not be `state`: AxisEditor::criteria() is
    // not the inverse of setCriteria() (LogFileSettings.h). Nothing in the suite tells
    // this apart from settle(state) today — every divergence reachable through the window
    // is one the value lists then re-close, since a coversAll axis reloads as the
    // statement it is rather than as its name list. It is written this way because the
    // stack's baseline is meant to BE what is on screen, and asking is free next to
    // assuming: the day a state does come back changed, assuming would make the next edit
    // record a difference nobody made.
    ctx->filterUndo.settle(m_filterPane->saveState());
    // restoreState() went through applyToDocument(), so the stash and the log's record
    // are stale until this runs. persistFileSettings() came from applyActiveFilters()
    // above; the stash is this window's alone.
    ctx->filterState = m_filterPane->saveState();
    updateFilterUndoState();
    return true;
}

void MainWindow::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape) {
        // Shift picks the direction. Any other modifier belongs to somebody else's
        // gesture, so it is left alone rather than folded in.
        const Qt::KeyboardModifiers mods = event->modifiers() & ~Qt::KeypadModifier;
        if (mods == Qt::NoModifier || mods == Qt::ShiftModifier) {
            if (applyFilterHistory(/*back=*/mods != Qt::ShiftModifier)) {
                event->accept();
                return;
            }
        }
    }
    // NOT accepted when there was nothing to walk to, so Escape goes on meaning whatever
    // it means to anything else — this key is not ours to swallow.
    QMainWindow::keyPressEvent(event);
}

void MainWindow::chooseFileToOpen()
{
    // getOpenFileNames, not getOpenFileName: several logs are open at once (SPEC.md
    // §3), and dragging them onto the window used to be the only way to ask for more
    // than one — which leaves out anyone without a file manager on screen.
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, tr("Open Log Files"), QString(),
        // The archive filter is offered whether or not libarchive is compiled in, so
        // the two builds' dialogs look alike: a file that simply vanished from the list
        // would read as "loftail cannot see this", where trying it explains itself.
        tr("Log files (*.log *.txt);;"
                       "Compressed and archived logs "
                       "(*.gz *.bz2 *.xz *.zst *.zip *.tar *.tgz *.tar.gz *.tar.bz2 "
                       "*.tar.xz *.txz *.tar.zst *.7z);;"
                       "All files (*)"));
    openFiles(paths);
}

void MainWindow::exportVisible()
{
    if (!activePageIsLog())
        return;
    const Document *doc = activeDocument();
    if (!doc)
        return;
    // Beside the log for a local one, where the reader is already looking; the home
    // directory for anything spooled, whose "directory" is on another machine or inside
    // an archive. The bare name, so no host bracket reaches a file name.
    const QString address = doc->path();
    const QFileInfo bare(logSourceBareName(address));
    const QString suffix = bare.suffix();
    const QString name = bare.completeBaseName() + QStringLiteral("-filtered")
                         + (suffix.isEmpty() ? QString() : QLatin1Char('.') + suffix);
    const QString dir = logPathIsSpooled(address)
                            ? QStandardPaths::writableLocation(QStandardPaths::HomeLocation)
                            : QFileInfo(address).absolutePath();
    const QString path = QFileDialog::getSaveFileName(
        this, tr("Export Visible Records"), QDir(dir).filePath(name),
        tr("Log files (*.log *.txt);;All files (*)"));
    if (path.isEmpty())
        return;
    exportVisibleTo(path);
}

bool MainWindow::exportVisibleTo(const QString &path)
{
    LogView *view = activePageIsLog() ? activeLogView() : nullptr;
    const Document *doc = activeDocument();
    if (!view || !doc)
        return false;

    // Never over the log being read: QSaveFile would replace it with a new inode under
    // the writer and the mapping alike — a disturbance invariant #5 forbids.
    const QString address = doc->path();
    if (!logPathIsSpooled(address)) {
        const QString target = QFileInfo(path).canonicalFilePath();
        if (!target.isEmpty() && target == QFileInfo(address).canonicalFilePath()) {
            QMessageBox::warning(this, tr("Export Visible"),
                                 tr("%1 is the log being exported. Choose another file.")
                                     .arg(QDir::toNativeSeparators(path)));
            return false;
        }
    }

    QString error;
    qint64 records = 0;
    switch (view->exportVisible(path, &error, &records)) {
    case LogView::ExportResult::Written:
        // The transient channel, never m_statusLabel, which updateStatus() rewrites on
        // the next ingest tick (announceReload()'s rule).
        statusBar()->showMessage(tr("Exported %n record(s) to %1", nullptr, int(records))
                                     .arg(QDir::toNativeSeparators(path)),
                                 5000);
        return true;
    case LogView::ExportResult::Cancelled:
        return false;
    case LogView::ExportResult::Failed:
        QMessageBox::warning(this, tr("Export Visible"),
                             tr("Could not export to %1: %2")
                                 .arg(QDir::toNativeSeparators(path), error));
        return false;
    }
    return false;
}

void MainWindow::chooseRemoteToOpen()
{
    // THE BROWSER (M28): discovered devices, saved hosts and an address typed outright, in one
    // list. Each answer goes through the funnel that answer already had — a saved host through
    // openRemoteBookmark(), so its cadence and tail-start apply; everything else through
    // openFile(), whose priming carries a discovered device's type and a telnet host's preset.
    HostBookmarkStore store(HostBookmarkStore::defaultDir());
    RemoteBrowserDialog dialog(
        &store, QSettings().value(QLatin1String(kRecentRemotesKey)).toStringList(), this);
    const bool accepted = dialog.exec() == QDialog::Accepted;
    refreshRemoteHostsMenu(); // the dialog may have saved or removed a host or a type
    if (!accepted)
        return;
    switch (dialog.choice()) {
    case RemoteBrowserDialog::Choice::SavedHost:
        openRemoteBookmark(dialog.chosenHost(), dialog.chosenPath());
        break;
    case RemoteBrowserDialog::Choice::Direct:
        if (!dialog.chosenConsolePreset().isEmpty())
            m_adHocConsolePresets.insert(normalizeLogPath(dialog.chosenUrl()),
                                         dialog.chosenConsolePreset());
        openFile(dialog.chosenUrl());
        break;
    case RemoteBrowserDialog::Choice::Discovered:
        openFile(dialog.chosenUrl());
        break;
    case RemoteBrowserDialog::Choice::None:
        break;
    }
}

void MainWindow::editRemoteParameters()
{
    HostBookmarkStore store(HostBookmarkStore::defaultDir());
    RemoteParametersDialog dialog(&store, this);
    dialog.exec();
    // The ONE refresh that carries an edit everywhere: the menu, the welcome page, the tab
    // names, and the type snapshot every discovered log's fetcher reads on its next connect.
    refreshRemoteHostsMenu();
    // And re-primed, as an edited serial preset is: a discovered log's poll cadence, tail-start
    // and console preset are the TYPE's, and its fetcher reads them back under its address.
    for (const std::unique_ptr<DocumentContext> &ctx : m_contexts) {
        if (!ctx || !ctx->doc)
            continue;
        const auto location = RemoteLocation::parse(ctx->doc->path());
        if (location && location->transport == RemoteLocation::Transport::Discovered)
            primeDiscoveredRemote(*location);
    }
}

void MainWindow::refreshRemoteHostsMenu()
{
    // ONE ENUMERATION, TWO RENDERINGS. The saved-host list is read exactly once here and
    // handed to the menu and to the welcome screen together, so the two cannot disagree
    // and hosts.json — which HostBookmarkStore::all() re-reads and re-parses on every
    // call, being a file and not a cached model — is parsed once per refresh rather than
    // once per surface. This function is already called at every point the list can move:
    // the constructor, after the Open Remote dialog has saved or removed a host, and
    // after a host entry has opened one.
    const HostBookmarkStore store(HostBookmarkStore::defaultDir());
    const QVector<HostBookmark> hosts = store.all();
    // THE REMOTE TYPES FROM THE SAME FILE, IN THE SAME PASS (M28): the snapshot a discovered
    // log's fetcher reads its type out of on every connect, so this refresh — already called at
    // every point hosts.json can move — is also what carries an edited type to the logs open
    // through it. Set before the constructor's restoreSession(), which buildMenus() precedes.
    m_remoteTypes = store.types();
    setKnownRemoteTypes(m_remoteTypes);

    QVector<WelcomeView::Entry> welcome;

    if (m_remoteHostsMenu) {
        m_remoteHostsMenu->clear();
        if (hosts.isEmpty()) {
            QAction *none = m_remoteHostsMenu->addAction(tr("(none saved)"));
            none->setEnabled(false);
        }
    }

    for (const HostBookmark &host : hosts) {
        const QString name = host.displayName();
        if (host.paths.isEmpty()) {
            // A host with no remembered log opens the dialog pre-filled rather than
            // guessing at a path. The trailing "..." is what says so on both surfaces.
            const QString label = QStringLiteral("%1...").arg(name);
            if (m_remoteHostsMenu) {
                QAction *action = m_remoteHostsMenu->addAction(label);
                connect(action, &QAction::triggered, this,
                        [this, name] { openRemoteBookmark(name, QString()); });
            }
            // An empty `path` is the whole of how a row says it has no log to open.
            welcome.append({label, tr("No log remembered on %1 yet").arg(name),
                            QString(), name, QString(), QString()});
            continue;
        }
        // One flat entry per remembered log rather than a submenu per host: a host
        // usually has one or two logs worth reopening, and a submenu that deep costs
        // a hover and a second aim for what is a single click's worth of choice.
        for (const QString &path : host.paths) {
            const QString label = QStringLiteral("%1: %2").arg(name, path);
            if (m_remoteHostsMenu) {
                QAction *action = m_remoteHostsMenu->addAction(label);
                connect(action, &QAction::triggered, this,
                        [this, name, path] { openRemoteBookmark(name, path); });
            }
            welcome.append({label, host.locationFor(path).toString(), QString(),
                            name, path, QString()});
        }
    }

    if (m_welcome)
        m_welcome->setRemotes(welcome);

    // A THIRD rendering of the same enumeration: a remote tab names its machine by the
    // name it was saved under, so adding, renaming or removing a host relabels the tabs
    // already open on it. Only with tabs to relabel: the constructor calls this before
    // the tab widget and the actions relabelTabs() reaches exist.
    m_hostBookmarks = hosts;
    if (!m_contexts.empty())
        relabelTabs();
}

void MainWindow::refreshSerialMenu()
{
    if (!m_serialMenu)
        return;

    // ONE ENUMERATION, and it is this one. The devices are read here and nowhere else on this
    // path; the Serial Settings dialog keeps its own list because it is on screen while this menu
    // is not, which is the one case the "one enumeration, two renderings" rule does not cover.
    const QList<SerialDeviceInfo> devices = availableSerialDevices();
    const SerialProfileStore store(SerialProfileStore::defaultDir());
    const QVector<SerialDeviceBookmark> remembered = store.devices();
    // KEPT, for the reason upstream keeps the host bookmarks: relabelTabs() runs on every open
    // and every close, and a serial.json parse there would be a file read per tab change.
    // Refreshed here because this is where the list can move, exactly as the hosts are.
    m_serialDevices = remembered;
    relabelTabs();   // a device renamed since the last refresh retitles its open tabs

    m_serialMenu->clear();

    if (devices.isEmpty()) {
        QAction *none = m_serialMenu->addAction(tr("(no devices found)"));
        none->setEnabled(false);
        none->setToolTip(tr("Plug in a USB-to-serial adapter, or a board with a USB console. "
                            "Built-in ports are not listed."));
    }

    for (const SerialEntry &entry : serialEntriesFor(devices, remembered)) {
        QString text = entry.label;
        text.replace(u'&', QLatin1String("&&")); // a menu reads '&' as a mnemonic; a list row does not
        QAction *action = m_serialMenu->addAction(text);
        action->setToolTip(entry.tooltip);
        // LOOKED UP AT ACTIVATION, NEVER CAPTURED — and here that matters more than it does
        // for a saved host: a replug between the menu opening and the click is exactly the
        // event this menu exists for, and a captured device may be gone or renumbered. An
        // empty path opens the form pre-filled rather than guessing at one.
        const QString id = entry.deviceId;
        const QString path = entry.path;
        connect(action, &QAction::triggered, this, [this, id, path] { openSerialDevice(id, path); });
    }

    m_serialMenu->addSeparator();
    QAction *settings = m_serialMenu->addAction(tr("Se&ttings..."));
    settings->setObjectName(QStringLiteral("serialSettingsAction")); // findChild, for tests
    connect(settings, &QAction::triggered, this, &MainWindow::chooseSerialSettings);
}

void MainWindow::refreshWelcomeSerial()
{
    if (!m_welcome)
        return;
    // The hardware is looked at every tick; the remembered logs come from m_serialDevices,
    // which is refreshed where serial.json is written — never a file parse per tick.
    const QVector<SerialEntry> entries =
        serialEntriesFor(availableSerialDevices(), m_serialDevices);
    if (entries == m_lastWelcomeSerial)
        return; // the change guard: nothing plugged in or out, nothing remembered or forgotten
    m_lastWelcomeSerial = entries;
    QVector<WelcomeView::Entry> rows;
    rows.reserve(entries.size());
    for (const SerialEntry &e : entries) {
        WelcomeView::Entry row;
        row.label = e.label; // unescaped: a list row shows '&' as itself
        row.tooltip = e.tooltip;
        row.path = e.path;
        row.deviceId = e.deviceId;
        rows.append(row);
    }
    m_welcome->setSerial(rows);
}

void MainWindow::chooseSerialSettings()
{
    SerialProfileStore store(SerialProfileStore::defaultDir());
    SerialSettingsDialog dialog(&store, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    store.replacePresets(dialog.presets());

    // RE-PRIMED HERE RATHER THAN WAITED FOR, which is what "change the settings on the fly" means
    // at this end: the fetcher re-reads its options on every poll and decides for itself whether
    // the edit costs a reopened port, a fresh login or nothing (serialChangeCost()) — but it would
    // not know the preset had moved until something told it, because the options hash is what it
    // reads and this dialog writes the FILE.
    for (const std::unique_ptr<DocumentContext> &ctx : m_contexts) {
        if (!ctx || !ctx->doc)
            continue;
        const auto location = RemoteLocation::parse(ctx->doc->path());
        if (!location
            || (location->transport != RemoteLocation::Transport::Serial
                && location->transport != RemoteLocation::Transport::Telnet)) {
            continue;
        }
        primeSerialProfile(*location);
        // And poke it, so the change lands on the next turn rather than at the next poll. This is
        // what File ▸ Reconnect already does, reaching the same place.
        reconnectSpool(ctx.get());
    }
}

void MainWindow::openSerialDevice(const QString &deviceId, const QString &path)
{
    if (deviceId.isEmpty())
        return;

    if (path.isEmpty()) {
        OpenSerialDialog dialog(deviceId, this);
        if (dialog.exec() != QDialog::Accepted || dialog.chosenPath().isEmpty())
            return;
        rememberSerialPath(deviceId, dialog.chosenPath());
        openSerialDevice(deviceId, dialog.chosenPath());
        return;
    }

    const auto location =
        RemoteLocation::parse(QStringLiteral("serial://%1%2").arg(deviceId, path));
    if (!location) {
        reportOpenRefusal(deviceId, tr("Not a valid serial log address."));
        return;
    }
    rememberSerialPath(deviceId, path);
    // serial.json just moved, and the welcome page reads the remembered logs from this copy.
    m_serialDevices = SerialProfileStore(SerialProfileStore::defaultDir()).devices();
    primeSerialProfile(*location);
    openFile(location->toString());
}

void MainWindow::rememberSerialPath(const QString &deviceId, const QString &path)
{
    const SerialProfileStore store(SerialProfileStore::defaultDir());
    QVector<SerialDeviceBookmark> all = store.devices();
    for (SerialDeviceBookmark &b : all) {
        if (b.id != deviceId)
            continue;
        if (!b.paths.contains(path)) {
            b.paths.prepend(path);   // the one just opened first, as a saved host's list does
            store.saveDevice(b);
        }
        return;
    }
    SerialDeviceBookmark fresh;
    fresh.id = deviceId;
    fresh.paths = QStringList{path};
    store.saveDevice(fresh);
}

void MainWindow::primeSerialProfile(const RemoteLocation &location)
{
    // BOTH LOGIN CONSOLES (M28): a telnet log signs in with the same kind of preset a serial
    // one does — prompts, startup commands, a reboot pattern — and reaches the fetcher through
    // the same mutex-guarded options store. Only the line settings mean nothing over telnet.
    if (location.transport != RemoteLocation::Transport::Serial
        && location.transport != RemoteLocation::Transport::Telnet) {
        return;
    }

    // THE HANDOFF, AND IT IS IN openFile()'s SINGLE FUNNEL rather than only in the menu — which
    // is the gap ARCHITECTURE.md §8 records for the network transport's own options: those reach
    // the fetcher only from the Open Remote dialog and the Remote Hosts menu, so the same address
    // arriving from the command line, the recent-files list or a restored session silently gets
    // the defaults. Every way in carries it here.
    const SerialProfileStore store(SerialProfileStore::defaultDir());
    const LogProfile resolved = resolvedProfile(location.toString());
    // A SAVED TELNET HOST NAMES ITS OWN PRESET, and that wins over the settings tree: the
    // preset is a property of how this machine signs in, which is what a saved host is. The
    // tree still answers for a telnet address nobody saved, so `telnet://*` is one entry.
    QString presetName = resolved.serialProfile;
    // A preset chosen in the host form for an open that was not saved as a host, for the life
    // of this window — the form is the only place it was ever written down.
    if (const auto adHoc = m_adHocConsolePresets.constFind(location.toString());
        adHoc != m_adHocConsolePresets.constEnd()) {
        presetName = *adHoc;
    }
    if (location.transport == RemoteLocation::Transport::Telnet) {
        bool found = false;
        const HostBookmark host = HostBookmarkStore::find(m_hostBookmarks, location, &found);
        if (found && !host.consolePreset.isEmpty())
            presetName = host.consolePreset;
    }
    SerialFetchOptions options;
    options.profile = store.presetNamed(presetName);
    if (!presetName.isEmpty() && options.profile.name != presetName) {
        // Named a preset that is not there. FALLS BACK RATHER THAN REFUSING, because the settings
        // tree and serial.json are independently editable — and it says so in the one place that
        // can be read afterwards, rather than opening on the wrong settings in silence.
        diagLog("serial", QStringLiteral("%1: preset \"%2\" is not configured — using the "
                                        "built-in defaults")
                              .arg(location.toString(), presetName));
    }
    setSerialFetchOptions(location, options);
}

void MainWindow::primeDiscoveredRemote(const RemoteLocation &location)
{
    const int at = HostBookmarkStore::indexOfType(m_remoteTypes, location.discoveryType);
    if (at < 0)
        return;   // the factory refuses it, in words, with no I/O
    const RemoteType &type = m_remoteTypes.at(at);
    SshFetchOptions ssh;
    ssh.pollMs = type.pollMs > 0 ? type.pollMs : 1000;
    ssh.tailStartBytes = type.tailStartBytes;
    ssh.compress = type.compress;
    setSshFetchOptions(location, ssh);

    SerialFetchOptions console;
    const SerialProfileStore presets(SerialProfileStore::defaultDir());
    console.profile = presets.presetNamed(type.consolePreset);
    console.tailStartBytes = type.tailStartBytes;
    setTelnetFetchOptions(location, console);
}

void MainWindow::openRemoteBookmark(const QString &hostName, const QString &path)
{
    // The bookmark is looked up AT ACTIVATION rather than captured, because the surfaces
    // that reach here outlive the refresh that built them: the Open Remote dialog may
    // have edited this very host in between, and a captured copy would then open the log
    // with the poll cadence and tail-start it had before the edit.
    HostBookmarkStore store(HostBookmarkStore::defaultDir());
    const QVector<HostBookmark> hosts = store.all();
    const int index = HostBookmarkStore::indexOfName(hosts, hostName);
    if (index < 0) {
        // The host was removed since the list was built. Nothing to preset and nothing
        // to open, so rebuild both surfaces and let them say so.
        refreshRemoteHostsMenu();
        return;
    }
    const HostBookmark &host = hosts.at(index);

    if (path.isEmpty()) {
        OpenRemoteDialog dialog(&store, this);
        dialog.preset(host, QString());
        if (dialog.exec() == QDialog::Accepted && !dialog.chosenUrl().isEmpty())
            openFile(dialog.chosenUrl());
        refreshRemoteHostsMenu(); // the dialog may have saved or removed a host
        return;
    }

    // BEFORE the open, and load-bearing: this is what carries the host's poll cadence,
    // tail-start and compression choice into the fetcher about to be built for it.
    // Without it the log still opens and every one of those is silently the default.
    setSshFetchOptions(host.locationFor(path), host.fetchOptions());
    openFile(host.locationFor(path).toString());
}

void MainWindow::closeAllDocuments(Prompt prompt)
{
    // The editor pages first, and a Cancel on any of them ABANDONS the whole gesture —
    // File ▸ Close All means all of them or none, not "as many as happened to be clean".
    // AlreadyAsked is what keeps the quit path from asking twice: closeEvent() has to ask
    // BEFORE it saves the session, so by the time it reaches here the answer is in.
    if (prompt == Prompt::Ask) {
        const QVector<ConfigView *> editors = m_editors;
        for (ConfigView *editor : editors) {
            if (!confirmDiscard(editor, [this, prompt]() { closeAllDocuments(prompt); }))
                return;
        }
    }
    {
        const QSignalBlocker block(m_tabs);
        const QVector<ConfigView *> editors = m_editors;
        for (ConfigView *editor : editors) {
            if (const int index = m_tabs->indexOf(editor); index >= 0)
                m_tabs->removeTab(index);
            delete editor;
        }
        m_editors.clear();
    }

    if (m_contexts.empty()) {
        m_activeView = nullptr;
        updateEmptyState();
        // This exit needs the same reset as the one below: only editor pages were open,
        // and their names and unsaved-changes sentences are in the status bar too.
        documentsUnbound();
        return;
    }

    // Take the whole set down at once, so the per-view reaping in onViewDestroyed —
    // which erases from the very containers being iterated here — stays out of it.
    const QVector<DocumentView *> views = m_views;
    m_views.clear();
    m_activeView = nullptr;
    // Empty the tab bar before deleting anything: removing tabs one at a time would
    // walk the current page through every surviving view on the way down.
    {
        const QSignalBlocker block(m_tabs);
        m_tabs->clear(); // removes the pages; ownership returns to us
    }
    for (DocumentView *view : views) {
        disconnect(view, &QObject::destroyed, this, &MainWindow::onViewDestroyed);
        delete view;
    }

    // Only now the contexts: a view references its context's model and Document,
    // and ~DocumentContext destroys both.
    for (auto &ctx : m_contexts) {
        ctx->views.clear();
        // As in onViewDestroyed: a deferred filter edit must not outlive the document
        // it was made against.
        if (m_filterPane)
            m_filterPane->documentClosing(ctx->doc.get());
    }
    m_contexts.clear(); // ~DocumentContext stops the workers and deletes the model

    updateEmptyState();
    documentsUnbound();
}

void MainWindow::primeRemoteCredentials(const QString &path)
{
    // SSH ONLY, and gated on the TRANSPORT rather than on isRemote(), which has answered
    // true for `serial://` since M27. What follows is a saved-HOST lookup, and
    // HostBookmarkStore::find() matches on user, host and port — a serial location carries
    // the default port and a device name in the host field, so a device called `ttyUSB0`
    // would match a saved host of that name and be primed with its password. That is the
    // same collision class target()'s `serial:` prefix exists to prevent one layer down,
    // arriving from the other direction.
    //
    // TELNET IS PRIMED TOO (M28), and safely, because find() now compares the transport: a
    // telnet host's saved password can only reach a telnet login on that host.
    const auto transport = RemoteLocation::transportOf(path);
    if (transport == RemoteLocation::Transport::Discovered) {
        // A DISCOVERED DEVICE SIGNS IN WITH ITS TYPE'S ACCOUNT, so its saved password is the
        // type's, filed under the type's own key (RemoteType::credentialTarget()) — which is
        // what the resolved far end asks for, whatever address the device has today.
        const auto location = RemoteLocation::parse(path);
        if (!location)
            return;
        // Through the published snapshot rather than a member: this function is static, and
        // the snapshot is the same pass of hosts.json the window's own copy came from.
        const auto known = knownRemoteType(location->discoveryType);
        if (!known)
            return;
        const RemoteType &type = *known;
        if (type.savePassword && !type.password.isEmpty() && !type.user.isEmpty()
            && !SshCredentialCache::has(type.credentialTarget())) {
            SshCredentialCache::remember(type.credentialTarget(), type.password);
        }
        return;
    }
    if (transport != RemoteLocation::Transport::Ssh
        && transport != RemoteLocation::Transport::Telnet) {
        return;
    }
    const auto location = RemoteLocation::parse(path);
    if (!location)
        return;

    const HostBookmarkStore store(HostBookmarkStore::defaultDir());
    bool found = false;
    const HostBookmark bookmark = HostBookmarkStore::find(store.all(), *location, &found);
    if (!found || !bookmark.savePassword || bookmark.password.isEmpty())
        return;

    // Never overwrite one the server has already accepted this session.
    const QString target = location->target();
    if (!SshCredentialCache::has(target))
        SshCredentialCache::remember(target, bookmark.password);

    // Only the FILE is primed here, deliberately. The cache is consulted after the agent
    // and the key files, so priming cannot cause a stored password to be sent to a host
    // that would have signed in with a key — and reading hosts.json is a silent local
    // file read. A keychain read is neither: it can raise an unlock dialog, so it stays
    // where the auth chain puts it, behind the agent (SshSession::authenticate).
}

void MainWindow::reportOpenRefusal(const QString &displayName, const QString &reason)
{
    m_openRefusals.append({displayName, reason});
    // Outside any gesture — a single openFile() from a menu item or a recent-files
    // entry — there is nothing to wait for, so say it now.
    if (m_openBatchDepth == 0)
        showOpenRefusals();
}

void MainWindow::beginOpenBatch()
{
    ++m_openBatchDepth;
}

void MainWindow::endOpenBatch()
{
    if (--m_openBatchDepth > 0)
        return;
    m_openBatchDepth = 0;
    showOpenRefusals();
    // The pool's MRU index, once per GESTURE rather than once per log. touch() moves a
    // tick in memory and nothing else, so a restored session of twenty tabs costs one
    // atomic map write here instead of twenty — which is the whole reason it defers.
    m_fileStore.flush();
}

void MainWindow::showOpenRefusals()
{
    if (m_openRefusals.isEmpty())
        return;

    // Capped, because one gesture can name any number of logs — a drop of a directory's
    // worth, a session of a hundred tabs — and a strip that grows with them would push
    // the log off the screen to say the same thing a hundred ways.
    constexpr int kMaxRefusalsShown = 8;

    QString text;
    if (m_openRefusals.size() == 1) {
        text = tr("Cannot open %1: %2")
                   .arg(m_openRefusals.first().first, m_openRefusals.first().second);
    } else {
        QStringList lines;
        for (const auto &refusal : std::as_const(m_openRefusals)) {
            if (lines.size() == kMaxRefusalsShown)
                break;
            // Not tr(): a name, a colon and a reason, both halves already translated.
            lines.append(QStringLiteral("%1: %2").arg(refusal.first, refusal.second));
        }
        if (const int more = int(m_openRefusals.size() - lines.size()); more > 0)
            lines.append(tr("… and %1 more").arg(more));
        text = tr("Cannot open these logs:") + u'\n' + lines.join(u'\n');
    }
    m_openRefusals.clear();

    m_openNoticeText->setText(text);
    // Taken from the CURRENT palette every time rather than at construction, so the
    // colour follows a theme changed under a running window (UiColors.h).
    QPalette notice = m_openNoticeText->palette();
    notice.setColor(QPalette::WindowText, errorColor(palette()));
    m_openNoticeText->setPalette(notice);
    m_openNotice->setVisible(true);
}

void MainWindow::clearOpenNotice()
{
    m_openRefusals.clear();
    m_openNoticeText->clear();
    m_openNotice->setVisible(false);
}

// openFiles() and openFile() call each other by design — picking several members out
// of one archive opens them through openFiles(), which is why beginOpenBatch() /
// endOpenBatch() nest and only the outermost renders. The recursion is one level deep
// and cannot become more: an archive inside an archive is refused in words rather than
// expanded (CLAUDE.md, M12).
// NOLINTNEXTLINE(misc-no-recursion)
bool MainWindow::openFiles(const QStringList &rawPaths, const QString &pattern)
{
    // ONE message for the lot, and the bracket is what makes it one: each refusal
    // inside the loop reports its own address and its own reason, and they are shown
    // together when the gesture ends. Reported one at a time, only the last one's
    // reason would be left on screen, with the earlier files silently missing from the
    // tab bar and nothing anywhere saying they had been asked for.
    beginOpenBatch();
    bool allOpened = true;
    for (const QString &raw : rawPaths) {
        // Each refusal has already named itself through reportOpenRefusal(); all that
        // is left to answer here is whether there were any.
        if (!openFile(raw, pattern))
            allOpened = false;
    }
    endOpenBatch();
    return allOpened;
}

// NOLINTNEXTLINE(misc-no-recursion): the other half of the openFiles() cycle above.
bool MainWindow::openFile(const QString &rawPath, const QString &pattern)
{
    // Normalize a remote URL to its one spelling FIRST, before it becomes a Document
    // path (RemoteLocation.h). Everything downstream compares these strings —
    // viewOfPath(), the recent-files dedupe, the format-cache key, the session — so
    // two spellings of one remote file would otherwise open two tabs on it and
    // remember its format twice. A local path passes through untouched.
    const QString path = normalizeLogPath(rawPath);

    // A saved host's remembered password, before anything tries to connect. Here because
    // openFile() is the single funnel every entry point goes through — the Open dialog,
    // Open Remote, the Remote Hosts menu, recent files, drag-and-drop, the command line
    // and session restore.
    primeRemoteCredentials(path);
    // Beside it, and in the same funnel for the same reason: every way in must carry the
    // device's settings, not only the two surfaces that happen to know about them.
    if (const auto console = RemoteLocation::parse(path);
        console
        && (console->transport == RemoteLocation::Transport::Serial
            || console->transport == RemoteLocation::Transport::Telnet)) {
        primeSerialProfile(*console);
    }
    // And a discovered device's: its type's poll cadence, tail-start, compression and console
    // preset, keyed on the ADDRESS, which is what its fetcher reads them back under.
    if (const auto discovered = RemoteLocation::parse(path);
        discovered && discovered->transport == RemoteLocation::Transport::Discovered) {
        primeDiscoveredRemote(*discovered);
    }
    primeRotation(path);

    // An archive naming no member cannot be opened, so ask which log is wanted —
    // EXACTLY HERE and nowhere else. Document::prepare(), rescan() and session restore
    // must only ever see an address that already names one, or a dialog could appear
    // behind the user's back during a rotation or a relaunch. Cancelling abandons the
    // open silently, the same contract cancelling Preferences has.
    if (const auto archive = ArchiveLocation::split(path); archive && archive->needsMember()) {
        QString error;
        const QStringList members =
            OpenArchiveDialog::chooseMembers(archive->container, this, &error);
        if (!error.isEmpty()) {
            reportOpenRefusal(logSourceDisplayName(path), error);
            return false;
        }
        // Several picked logs open as several tabs, exactly as dropping several files
        // does (SPEC.md §3) — through the same funnel, so a member that will not open
        // is reported the way one of several dropped files is. A CANCELLED pick lands
        // here as an empty list and is a success: abandoning the open is silent.
        return openFiles(members, pattern);
    }

    // THREE LEVELS, ONE ANSWER (SPEC.md §4). The deepest node that names this log wins
    // WHOLE — its own per-log node, else the first file pattern that matches it, else
    // the defaults. The levels never mix: a node is taken entire, exactly as the
    // per-file cache and the default this replaced never merged.
    //
    // An explicitly supplied pattern (--pattern) overrides just the pattern, so a
    // command line naming one keeps the resolved encoding and source zone rather than
    // silently reverting them to auto-detect. It WINS over every level — that is what
    // the switch is for — but it is not BELIEVED: it goes on to be checked against the
    // file exactly as a resolved node is, and openWithSettings() persists it only if it
    // fits (SPEC.md §3, §4). An empty value carries no pattern and is the bare launch:
    // there is nothing to override with, so the resolved levels stand.
    FormatSettings settings = resolvedProfile(path).format;
    if (!pattern.isEmpty())
        settings.pattern = pattern;

    return openWithSettings(path, settings);
}

bool MainWindow::openWithSettings(const QString &path, FormatSettings settings,
                                  std::optional<RunSelection> runRestore)
{
    // Prepare the candidate document and settle its format BEFORE touching the
    // document currently on screen: cancelling the format dialog aborts the open
    // entirely (SPEC.md §4), and an aborted open must leave the open file alone.
    auto doc = std::make_unique<Document>();
    ManualFormatProvider provider(settings.pattern);
    {
        // No wait cursor, and nothing to wait for: opening a remote log no longer
        // connects on this thread (§6.3.3). It returns in microseconds with a tab that
        // says it is connecting, and the connect happens behind it.
        const bool prepared =
            doc->prepare(path, provider, settings.encoding, settings.sourceZone.toZone());
        if (!prepared) {
            reportOpenRefusal(logSourceDisplayName(path), doc->lastError());
            return false;
        }
    }
    doc->setTimeDisplay(settings.timeDisplay);
    doc->setDateStyle(settings.dateStyle);

    // EVERY format is checked against the file, whatever supplied it — a resolved
    // per-log node, a file pattern, the defaults, or --pattern (SPEC.md §4). This is a
    // LOCAL and it starts true: it was a parameter, and the one caller that ever set it
    // false was the command line, which is how `--pattern` came to overwrite a working
    // remembered format with an unparseable one and SAVE it (bugs.md 15). A format that
    // does not fit costs a dialog; it never costs a wall of plain text, and it never
    // costs the settings that were already there.
    bool promptIfNoMatch = true;

    // Decide whether to remember this format on close of the flow. A dialog the user
    // accepted, or a format that actually matched, are worth persisting; one the user
    // declined is not (so reopen re-prompts rather than silently showing plain text),
    // and neither is one nothing has been judged against yet.
    bool persist = false;

    // A log with no bytes yet has nothing to preview, autodetect from, or seed a dialog
    // with — and asking about a format before anyone has seen a line of the file would
    // be asking the user to guess too. It opens anyway and settles its format from the
    // bytes that actually arrive (Document::resume). Nothing is persisted either: a
    // pattern never checked against a line of the log is not knowledge, and remembering
    // it would suppress the format prompt forever.
    //
    // TWO KINDS OF NO BYTES, one rule. A log that is not there yet opens WAITING; a log
    // that is there and EMPTY opens as an ordinary tab, because it exists and may stay
    // empty for ever — that is the file a service that has not logged yet leaves behind,
    // and the very one somebody opens to watch it start. Asking formatSettled() rather
    // than isWaiting() is what covers the second: before this it went to offerFormat()
    // with a 0-byte sample, so Preferences appeared over "No sample lines to preview."
    // with Detect greyed out, and cancelling it — the only sensible answer — refused the
    // open outright.
    const bool nothingToJudgeYet = doc->isWaiting() || !doc->formatSettled();
    const bool deferFormatPrompt = nothingToJudgeYet && promptIfNoMatch;
    if (nothingToJudgeYet) {
        promptIfNoMatch = false;
        persist = false;
    }

    if (promptIfNoMatch) {
        switch (offerFormat(doc.get(), path, &settings)) {
        case FormatOutcome::Matched:
            persist = true; // the default matched — remember it
            break;
        case FormatOutcome::Chosen: {
            ManualFormatProvider chosen(settings.pattern);
            if (!doc->prepare(path, chosen, settings.encoding, settings.sourceZone.toZone())) {
                reportOpenRefusal(logSourceDisplayName(path), doc->lastError());
                return false;
            }
            doc->setTimeDisplay(settings.timeDisplay);
            doc->setDateStyle(settings.dateStyle);
            persist = true;
            break;
        }
        case FormatOutcome::Declined:
            // The only format we have is one the user just refused to confirm, and
            // opening with it would show a wall of unparsed plain text — so abort the
            // open instead (SPEC.md §4). Whatever was already open stays open, untouched.
            m_statusLabel->setText(tr("Open cancelled: %1").arg(logSourceDisplayName(path)));
            return false;
        }
    }

    // An open ADDS a file: several logs are open at once, each in its own tab
    // (SPEC.md §3). Reopening a file already open just raises its view.
    if (DocumentView *existing = viewOfPath(path)) {
        showView(existing);
        return true;
    }

    auto ctx = std::make_unique<DocumentContext>();
    ctx->doc = std::move(doc);
    ctx->settings = settings;
    // WHAT IS STORED FOR THIS LOG (M21), read once as the tab is made and kept EXACTLY
    // as it was read. It is the baseline persistFileSettings()'s change gate compares
    // against, so filling its profile in with the settings this open is about would make
    // the very first write look like no change — which is how a fitting `--pattern`
    // silently stopped being remembered.
    ctx->fileSettings = m_fileStore.read(path);
    // HOW THIS LOG WAS BEING READ, back from where it was left (SPEC.md §10). An ordinary
    // open restores it now, not only a session restore: the filters belong to the log, so
    // returning to a log a week later shows it the way it was being read rather than
    // unfiltered. Empty means the pane's defaults, which is what a log nobody has
    // filtered gets.
    ctx->filterState = ctx->fileSettings.filters;
    // AN OPEN is what the MRU counts, and this is one. In memory only; the map rides out
    // with endOpenBatch().
    m_fileStore.touch(path);
    // The caller's explicit choice wins; otherwise the log's own stored run, which is
    // why an ordinary open now restores one and not only a session restore. Inert
    // until a run-start pattern actually splits the log, so it costs nothing on a log
    // that has no runs.
    ctx->pendingRunRestore = runRestore;
    if (!ctx->pendingRunRestore && !settings.runStartPattern.isEmpty()
        && !ctx->fileSettings.run.saysNothing())
        ctx->pendingRunRestore = ctx->fileSettings.run;
    // The prompt this open could not raise, deferred to the first resume that has bytes.
    ctx->pendingFormatPrompt = deferFormatPrompt;

    // A log nothing has ever been saved for starts with the level colours (SPEC.md §7):
    // ERROR and FATAL rendered exactly like TRACE otherwise, which is the one thing a
    // reader opens a log to find. Here and in prepareContext(), which are the only two
    // routes to a new Document, and NOT in Document itself — a seed belongs where "has
    // anything been stored for this file?" can be asked, and putting it in core would
    // colour every document every test builds. The rules are the user's from this moment
    // on: deleting them all is saved as an empty list, and the restore route below reads
    // an empty list as an answer rather than as silence.
    //
    // AFTER the format has settled, never before: a rule is resolved against a format,
    // and the FormatOutcome::Chosen branch above re-prepares the document.
    //
    // PRESENCE, NEVER EMPTINESS. A record that has never spoken about rules gets the
    // seed; one carrying an EMPTY list is the user having deleted every rule, and it
    // stays deleted. Reading the emptiness instead re-seeds the level colours on every
    // launch, which is the shape of a bug nobody can get rid of.
    // Bound to a local first, and not `ctx->fileSettings.highlighters` twice over: the
    // check that reads an optional cannot follow the second mention back through
    // unique_ptr's operator-> to the first, and calls the dereference unguarded.
    const std::optional<QJsonArray> &storedRules = ctx->fileSettings.highlighters;
    ctx->doc->highlighters() = storedRules ? HighlighterSet::fromJson(*storedRules)
                                           : HighlighterSet::defaults();
    ctx->doc->resolveHighlighters();

    m_contexts.push_back(std::move(ctx));
    // Before the view exists, so the tab is titled right the first time — and so the
    // logs already open grow a parent directory now if this one shares their name.
    relabelTabs();

    buildViewAndIndex(m_contexts.back().get());

    if (persist)
        persistFileSettings(m_contexts.back().get());
    rememberRecentFile(path);
    return true;
}

DocumentView *MainWindow::createView(DocumentContext *ctx)
{
    auto *view = new DocumentView(ctx);
    ctx->views.append(view);
    connect(view, &DocumentView::findRequested, this, &MainWindow::runFind);
    connect(view, &DocumentView::highlightRequested, this, &MainWindow::highlightFind);
    // The Reconnect button in this view's disconnected strip. Bound to THIS view's
    // context rather than to the active one: a background tab's strip is on screen the
    // moment its tab is raised, and pressing it must poke that log's fetcher.
    connect(view, &DocumentView::reconnectRequested, this,
            [this, ctx]() { reconnectSpool(ctx); });

    LogView *logView = view->logView();
    // The mode a new view starts in comes from this log's settings node (M20, SPEC.md
    // §5) — a seed, not a per-file property: the view owns it from here, and the
    // session restores each view's own saved mode over this one.
    logView->setWrapMode(resolvedProfile(ctx->doc->path()).wrapMode);
    // The density strip is application-wide (see kDensityStripKey), so a view made
    // after the reader switched it on comes up with it rather than waiting for the next
    // toggle.
    logView->setDensityStripVisible(m_densityStripOn);
    // A view made for a document that is ALREADY waiting — the first view of a waiting
    // open, a restored tab, or a second view onto one — needs the message now; the
    // waitingChanged signal it would otherwise learn from has already fired.
    if (ctx->doc->isWaiting())
        logView->setPlaceholderText(ctx->doc->waitReason());
    // And a view made for a document whose scan is ALREADY running — a second view onto
    // a large log, or the first one, which is made after buildIndexController().
    if (ctx->indexing)
        refreshScanNotice(ctx); // one wording, in one place — the view is already in ctx->views
    // And the same for a view made for a document that is already DISCONNECTED: the
    // staleChanged signal that would otherwise raise the strip fired before this view
    // existed. A second view onto a log whose host went an hour ago is the ordinary way
    // to reach this.
    if (ctx->doc->isStale())
        view->setStaleNotice(ctx->doc->staleReason());
    // Reflect follow state in the View menu (M6): the checkbox tracks the ACTIVE
    // view, and the overlay button/scroll gestures keep them in sync.
    connect(logView, &LogView::followingChanged, this, [this, view](bool following) {
        if (m_followAction && m_activeView == view)
            m_followAction->setChecked(following);
    });
    logView->header()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(logView->header(), &QWidget::customContextMenuRequested,
            this, &MainWindow::showColumnMenu);
    // Right-clicking a RECORD offers what that record can filter and highlight by
    // (SPEC.md §5). The view carries the click; the window builds the menu, because
    // it is the only thing that can reach both the record's fields and the panes the
    // items edit.
    connect(logView, &LogView::recordMenuRequested, this,
            [this, view](int row, int column, const QPoint &globalPos) {
                showRecordMenu(view, row, column, globalPos);
            });
    // Double-clicking a Subsystem or Thread cell shows only that value (SPEC.md §5) —
    // the same menu item, reached without the menu. Connected on the table only, for the
    // reason recordMenuRequested is: the digest strip's rows are its own index's, and
    // the window reads the DOCUMENT's when it resolves a view row.
    connect(logView, &LogView::recordDoubleClicked, this,
            [this, view](int row, int column) { activateRecordColumn(view, row, column); });
    // Ctrl+Alt+click and Alt+click on a cell are the record menu's Show Only and Hide,
    // reached without the menu (SPEC.md §5). Connected on the table only, for the reason
    // the two above are.
    connect(logView, &LogView::recordShowOnlyRequested, this,
            [this, view](int row, int column) {
                applyRecordFilter(view, row, column, RecordFilterCommand::ShowOnly);
            });
    connect(logView, &LogView::recordHideRequested, this,
            [this, view](int row, int column) {
                applyRecordFilter(view, row, column, RecordFilterCommand::Hide);
            });
    // Ctrl+wheel over either table asks for a size, and the WINDOW answers — one size
    // for the application, so a view that re-fonted itself would leave every other tab
    // behind. The strip is wired too: it is a log table under the pointer like any other.
    connect(logView, &LogView::zoomStepRequested, this, &MainWindow::stepLogFontSize);
    connect(view->digestView(), &LogView::zoomStepRequested, this,
            &MainWindow::stepLogFontSize);

    // Into the bookkeeping BEFORE the tab bar: adding the first tab makes it current
    // at once, and the active-view handling that fires from it reads m_views.
    m_views.append(view);
    connect(view, &QObject::destroyed, this, &MainWindow::onViewDestroyed);
    m_tabs->addTab(view, QString()); // titled by updateTabTitles below

    // BEFORE the sizing below, and load-bearing: with no log open the panes were put away
    // (setPanesSetAside()), and this is what brings them back. Sized first, they would be
    // resized while hidden — which does nothing — and the flag would then say the
    // proportions had been chosen.
    updateEmptyState();

    // First run only: the panes' size hints would otherwise claim about half the
    // window. A restored session brings its own proportions.
    //
    // Not while the panes are away (Tab, SPEC.md §8): resizing a hidden dock does
    // nothing, and the flag would then say the proportions had been chosen — so the
    // panes would come back at their size hints, claiming half the window, which is the
    // very thing this branch exists to prevent. Left undone, it runs at the first open
    // that has the panes on screen.
    if (!m_layoutRestored && !panesAway() && m_contexts.size() == 1 && !m_paneDocks.isEmpty()) {
        m_layoutRestored = true;
        resizeDocks({m_paneDocks.first()}, {width() / 3}, Qt::Horizontal);
    }

    updateTabTitles(ctx); // numbers the tabs when a file has several views
    return view;
}

void MainWindow::showView(DocumentView *view)
{
    // Adding a tab does not raise it, so without this the status bar and panes would
    // describe a tab that is not on top.
    if (m_tabs->indexOf(view) >= 0)
        m_tabs->setCurrentWidget(view); // -> onCurrentTabChanged -> setActiveView
    setActiveView(view);
    view->logView()->setFocus();
}

void MainWindow::newViewOfActiveDocument()
{
    DocumentContext *ctx = activeContext();
    if (!ctx)
        return;

    // A second view onto the same file starts as a copy of the one it was made from
    // and diverges as the user scrolls, selects, wraps or resizes columns. Everything
    // else — index, filters, highlighters, run selection, live tail — is shared.
    LogView *source = m_activeView->logView();
    DocumentView *view = createView(ctx);
    LogView *fresh = view->logView();
    fresh->setWrapMode(source->wrapMode());
    fresh->restoreColumnState(source->saveColumnState());
    // Open where the source view is looking, rather than at record 0 — the new view
    // is a second window onto the same place, and the user splits it to compare
    // against what they were already reading.
    if (source->following())
        fresh->followTail();
    else if (source->currentRecord() >= 0)
        fresh->setCurrentRecord(source->currentRecord());
    showView(view);
}

DocumentContext *MainWindow::prepareContext(const SessionDocument &d, QString *error)
{
    // Resolved through the settings tree like any other open (M20), not carried in the
    // session: one home for a log's settings means a Preferences edit reaches a restored
    // tab, which it could not while the session held its own copy.
    const FormatSettings format = resolvedProfile(d.path).format;
    // Before the source exists: a restored tab's fetcher and a restored local Document both
    // read the rotation scheme as they open, exactly as one opened by hand does.
    primeRotation(d.path);

    auto doc = std::make_unique<Document>();
    ManualFormatProvider provider(format.pattern);
    if (!doc->prepare(d.path, provider, format.encoding, format.sourceZone.toZone())) {
        if (error)
            *error = doc->lastError();
        return nullptr;
    }
    doc->setTimeDisplay(format.timeDisplay);
    doc->setDateStyle(format.dateStyle);

    auto owned = std::make_unique<DocumentContext>();
    DocumentContext *ctx = owned.get();
    ctx->doc = std::move(doc);
    ctx->settings = format;
    // The stored record, as openWithSettings() reads it — this and that function are the
    // only two routes to a new Document, and both have to ask (M21).
    ctx->fileSettings = m_fileStore.read(d.path);
    m_fileStore.touch(d.path);

    // The log's own record answers; the SESSION's copy is consulted only where it says
    // nothing, which is the one-time migration off the old home (M21). A session written
    // by an older build still carries these keys and this build no longer writes them, so
    // the first quit after upgrade takes them away and there is nothing to remember that
    // the migration ran. A record that already speaks WINS, so a crash before that quit
    // re-adopts the same values harmlessly and a later edit is never overwritten.
    ctx->filterState = ctx->fileSettings.filters.isEmpty() ? d.filters
                                                           : ctx->fileSettings.filters;
    if (!format.runStartPattern.isEmpty()) {
        // The record answers; the session's copy is the one-time migration, consulted
        // only where the record says nothing (see the filters above).
        ctx->pendingRunRestore = ctx->fileSettings.run.saysNothing()
            ? RunSelection{d.runAll, d.selectedRunStartOffset, d.selectedRunStartTimestamp}
            : ctx->fileSettings.run;
    }
    m_contexts.push_back(std::move(owned));
    // Restore builds its contexts one at a time, so every one of them relabels the set:
    // two same-named logs coming back from a session read exactly as they would if they
    // had just been opened by hand.
    relabelTabs();

    // Highlight rules go straight onto the Document rather than through the pane:
    // the pane holds one file's rules at a time, and every restored file needs its
    // own. HighlighterPane::setDocument reads them back out when this file is shown.
    //
    // PRESENCE, NEVER the array's emptiness — the same rule HighlightRule::fromJson
    // applies one level down to "actions" and LogProfile to "pattern". A stored EMPTY
    // list is the user having deleted every rule, which must stay deleted; only a store
    // that says nothing about this file's rules AT ALL gets the level colours seeded,
    // exactly as a first open does. Read empty as absent and a deleted default comes back
    // on every launch, which is the shape of a bug nobody can get rid of.
    //
    // The log's own record answers first; the session's copy is the one-time migration
    // (see the filters above), and asks the same question of the key it used to own.
    if (ctx->fileSettings.highlighters)
        ctx->doc->highlighters() = HighlighterSet::fromJson(*ctx->fileSettings.highlighters);
    else if (d.highlighters.contains(QStringLiteral("rules")))
        ctx->doc->highlighters() =
            HighlighterSet::fromJson(d.highlighters.value(QStringLiteral("rules")).toArray());
    else
        ctx->doc->highlighters() = HighlighterSet::defaults();
    // Rules match nothing until they have been resolved once. Indexing has not run
    // yet, so this binds only the format and display zone (and compiles each text
    // axis) — the intern-table pass follows when the scan reports names.
    ctx->doc->resolveHighlighters();

    // The model and the controller only. Views are created by the caller, which is
    // what lets session restore rebuild a file's several views in their saved tab
    // order; and indexing is not started, so every tab exists before any worker runs.
    buildContext(ctx);
    return ctx;
}

void MainWindow::buildContext(DocumentContext *ctx)
{
    Document *doc = ctx->doc.get();

    const bool dark = palette().base().color().lightness()
                      < palette().text().color().lightness();

    ctx->model = new LogModel(doc);
    ctx->model->setDarkTheme(dark);

    // The digest strip's model (M19): the same Document, read through its digest subset
    // instead of its filtered one, and coloured by the Digest action rather than the
    // Color one — which is what makes a digest row wear the colours of the rule that put
    // it there whether or not that rule also colours the log above.
    ctx->digestModel = new LogModel(doc);
    ctx->digestModel->setDarkTheme(dark);
    ctx->digestModel->setViewIndex(&doc->digest());
    ctx->digestModel->setHighlightAction(HighlightAction::Digest);

    // Configure the run-start matcher from the (remembered) format before binding the
    // panes, so the Run pane shows the pattern. Runs are detected once indexing
    // finishes (the index is empty here); see onIndexFinished (§3a).
    doc->setRunStart(ctx->settings.runStartPattern, ctx->settings.runStartIsRegex,
                     ctx->settings.runStartCaseSensitive ? Qt::CaseSensitive
                                                         : Qt::CaseInsensitive);

    buildIndexController(ctx);
}

// The scanning half of buildContext(), on its own because a RELOAD rebuilds exactly this
// and nothing else: the model and the digest model are what the live views hold, so they
// must survive, while the controller is destroyed by stopWorkers() and has to come back.
void MainWindow::refreshScanNotice(DocumentContext *ctx)
{
    // Empty while nothing is scanning, which is what CLEARS it: the view falls back to
    // its own placeholder (a wait reason, or nothing at all for an ordinary empty log).
    const QString notice = ctx->indexing
        ? tr("Indexing %1 — %2%").arg(logSourceDisplayName(ctx->doc->path()))
                                 .arg(ctx->progressPercent)
        : QString();
    for (DocumentView *v : std::as_const(ctx->views))
        v->logView()->setScanNotice(notice);
}

void MainWindow::buildIndexController(DocumentContext *ctx)
{
    ctx->controller = new IndexController(ctx->doc.get(), ctx->model);
    connect(ctx->controller, &IndexController::progress, this,
            [this, ctx](qint64 done, qint64 total) { onIndexProgress(ctx, done, total); });
    connect(ctx->controller, &IndexController::finished, this,
            [this, ctx](bool cancelled) { onIndexFinished(ctx, cancelled); });
    ctx->indexing = true;
    ctx->progressPercent = 0;
    m_progressBar->setRange(0, 100);
    // A fresh open is not the active tab yet — showView() makes it so and
    // updateActionStates() shows the box then. A reload and a resume from waiting
    // rebuild the scan of a tab that may already BE in front, which nothing else would
    // show the box for: the scan ran with no progress and no way to stop it.
    if (ctx == activeContext()) {
        m_progressBar->setValue(0);
        m_progressBox->setVisible(true);
    }
    // A reload has views already; a fresh open makes them below, and createView() asks
    // for the notice itself.
    refreshScanNotice(ctx);
}

void MainWindow::buildViewAndIndex(DocumentContext *ctx)
{
    buildContext(ctx);

    // Column layout is per VIEW and lives in the session (SPEC.md §5). A newly
    // opened file starts on the format's own default columns.
    DocumentView *view = createView(ctx);

    // Show the file just opened and make it active, which binds the panes to its
    // Document (invariant #7). Their discovered subsystem/thread lists fill in as
    // indexing progresses.
    showView(view);
    ctx->controller->start();
}

// Does `settings->pattern` actually fit the bytes now readable in `doc`, and if not, what
// does the user want to do about it?
//
// ONE COPY, shared by the two moments this question arises: an ordinary open, and the
// first time a log that opened WAITING has real bytes to judge against
// (resumeOrSettleDocument). Those two used to be a copy of each other with a comment
// promising they agreed; since M17 every remote and archived log takes the second route,
// so a divergence would mean the format prompt behaving differently for local and remote
// logs — the sort of thing nobody would notice for a year.
// Does this document's compiled format actually match the bytes it can now read? The
// half of offerFormat() that asks nobody anything, for the callers that must not.
bool MainWindow::formatFits(Document *doc, const FormatSettings &settings)
{
    const qint64 sampleLen = qMin<qint64>(64LL * 1024, doc->source()->size());
    const QByteArray sample = sampleLen > 0
        ? doc->source()->bytesCopy(0, sampleLen) : QByteArray();
    Decoder decoder = Decoder::detect(sample, settings.encoding);
    return FormatPreview::build(doc->format(), sample, decoder).matchedCount > 0;
}

MainWindow::FormatOutcome MainWindow::offerFormat(Document *doc, const QString &path,
                                                  FormatSettings *settings)
{
    if (formatFits(doc, *settings))
        return FormatOutcome::Matched;

    const qint64 sampleLen = qMin<qint64>(64LL * 1024, doc->source()->size());
    const QByteArray sample = sampleLen > 0
        ? doc->source()->bytesCopy(0, sampleLen) : QByteArray();

    // What resolved for this log did not match. Autodetect (M8, ARCHITECTURE.md §9) and
    // PRE-FILL the node with the detected pattern for confirmation — never applied
    // silently. A no-detection result leaves it seeded with what was resolved.
    LogProfile seed = resolvedProfile(path);
    seed.format = *settings;
    DetectingFormatProvider detector(settings->encoding);
    detector.formatFor(QByteArrayView(sample.constData(), sample.size()));
    if (detector.detected())
        seed.format.pattern = detector.detectedPattern();

    // Preferences, opened on a node for THIS log. The whole tree is reachable from it,
    // so the answer can be given once for a class of logs (a file pattern) rather than
    // for this one — which is the level the two-store arrangement had no room for.
    PreferencesDialog dlg(m_logSettings, logSourceDisplayName(path), sample, this);
    dlg.selectLog(path, m_fileStore.read(path).profile, seed);
    if (dlg.exec() != QDialog::Accepted) {
        // Everything the dialog touched went with its working copy. Nothing is persisted
        // and nothing is applied.
        return FormatOutcome::Declined;
    }
    commitPreferences(dlg, path);
    *settings = resolvedProfile(path).format;
    return FormatOutcome::Chosen;
}

void MainWindow::showPreferences()
{
    openPreferences(PreferencesReveal::Nothing);
}

void MainWindow::openPreferences(PreferencesReveal reveal)
{
    // Preview the default against whichever log is open, so it can be checked against
    // real lines instead of typed blind. There may be none — the dialog is reachable
    // with an empty window, which is when someone most wants to set this up.
    QByteArray sample;
    if (DocumentContext *ctx = activeContext(); ctx && ctx->doc && ctx->doc->source()) {
        const qint64 sampleLen = qMin<qint64>(64LL * 1024, ctx->doc->source()->size());
        if (sampleLen > 0)
            sample = ctx->doc->source()->bytesCopy(0, sampleLen);
    }

    // Re-read before showing rather than trusting the in-memory copy: another instance
    // may have written the tree since this window started (§8.1, last writer wins).
    m_logSettings = m_settingsStore.load();

    QString activePath;
    if (DocumentContext *ctx = activeContext(); ctx && ctx->doc)
        activePath = ctx->doc->path();

    PreferencesDialog dlg(m_logSettings,
                          activePath.isEmpty() ? QString() : logSourceDisplayName(activePath),
                          sample, this);
    if (!activePath.isEmpty()) {
        // Open on the log in front of the user, so the common errand — "this one is not
        // parsing" — needs no navigation. The row shows what the log has stored, or what
        // it inherits where it has stored nothing; OK stores that only if it ends up
        // saying something new.
        dlg.selectLog(activePath, m_fileStore.read(activePath).profile,
                      resolvedProfile(activePath));
        dlg.setApplyTarget(logSourceDisplayName(activePath));
    }
    if (reveal == PreferencesReveal::RunSplitting)
        dlg.revealRunSplitting();
    if (dlg.exec() != QDialog::Accepted)
        return;

    const bool haveActive = !activePath.isEmpty();

    commitPreferences(dlg, activePath);

    // LAST, because applying re-reads the log: it stops this document's workers, empties
    // its index and starts a fresh scan. The context and the Document itself now SURVIVE
    // that — a format change rebuilds them in place rather than replacing them (§6.6) —
    // but everything this function has read about them is stale afterwards, so nothing
    // that depends on the old format may follow.
    //
    // OK ALONE APPLIES, when and only when the edit moved what THIS log resolves to.
    // "Apply to current file" used to be the only route, which made the ordinary errand
    // — "this log is not parsing; fix its pattern" — end in a dialog whose preview showed
    // the columns correctly over a tab that went on showing the whole file in the message
    // column, with nothing on screen to say the setting had been saved and would arrive
    // the next time the log was opened.
    //
    // The comparison is what keeps this from being a surprise: editing a pattern node for
    // some other class of logs, or a default this log overrides, leaves `after == before`
    // and re-reads nothing. The button survives because it says something this cannot:
    // it names a node other than the active log's and applies THAT (dlg.applyProfile()),
    // which is how a setting is tried against the file in front of you before it is
    // committed to the node that will own it.
    if (dlg.applyRequested()) {
        applyProfileToActive(dlg.applyProfile());
    } else if (haveActive) {
        // What the STORES now say this log should be read as, asked WITHOUT going through
        // resolvedProfile() — that function answers an open log from its own tab, on
        // purpose (a format just confirmed reaches ctx->settings before the pool), so
        // asking it here would compare the tab against itself and never see a change.
        const auto own = m_fileStore.read(activePath).profile;
        // Through the key, like every other site that asks the tree (resolvedProfile()).
        const LogProfile stored =
            own ? *own : m_logSettings.inherited(logSettingsKey(activePath));
        if (!(stored == resolvedProfile(activePath)))
            applyProfileToActive(stored);
    }
    // EVERY open log, not only the active one: a Rotation template set on a pattern node
    // reaches each log the node claims, and the setting needs no rescan to take effect —
    // it is asked at the log's next rotation.
    reprimeRotations();
}

void MainWindow::primeRotation(const QString &path)
{
    const QString templ = resolvedProfile(path).rotation;
    // AN ARCHIVED LOG NEVER ROTATES — a member is written once — so the setting is inert
    // there, and an archive address is never primed. That also keeps a remote container's
    // own spool (keyed by the container's address, which is never a log of its own) out
    // of continuous mode: a rotating container is the transport's to rescan.
    if (ArchiveLocation::split(path))
        return;
    // Local and remote alike: a fetcher reads the store on every poll, and a local
    // Document reads it each time it opens its source (Document::openSource()), so a
    // scheme set while a local log is open applies from its next reopen.
    setRotationTemplate(path, templ);
}

void MainWindow::reprimeRotations()
{
    for (const auto &ctx : std::as_const(m_contexts))
        if (ctx && ctx->doc)
            primeRotation(ctx->doc->path());
}

void MainWindow::applyProfileToActive(const LogProfile &p)
{
    DocumentContext *ctx = activeContext();
    if (!ctx || !ctx->doc)
        return;
    const QString path = ctx->doc->path();

    // Wrap first, into the record AND the views already on screen: applySettings() below
    // may reindex, and a view built afterwards seeds its mode from the record.
    // EVERY non-format field has to be named here by hand, and a field added to
    // LogProfile without a line of its own is one "Apply to current file" silently
    // ignores — the button appears to do nothing for that setting alone, which reads as
    // the whole button being broken. `stored` starts from resolvedProfile(), so an
    // unnamed field keeps its OLD value rather than being cleared, which is why the
    // omission is invisible until somebody changes that setting and presses Apply.
    LogProfile stored = resolvedProfile(path);
    stored.wrapMode = p.wrapMode;
    stored.configPath = p.configPath;
    stored.restartScript = p.restartScript;
    stored.serialProfile = p.serialProfile;
    stored.rotation = p.rotation;
    ctx->fileSettings.profile = stored;
    persistFileSettings(ctx);
    primeRotation(path);
    for (DocumentView *v : std::as_const(ctx->views))
        v->logView()->setWrapMode(p.wrapMode);

    // The format last: a pattern or encoding change re-reads the log in place from here
    // (§6.6), which is what makes this the one entry point Preferences has.
    applySettings(p.format);
}

QString MainWindow::aboutText()
{
    // The release and the build are shown on lines of their own rather than as the
    // single `0.1.0+100.g443daf4` token --version prints: that token is one word
    // because a shell grep and a Windows message box both wanted it to be, and here
    // there is room to say which half is which. Both are still present verbatim, so
    // pasting either into a bug report matches what CI stamped.
    const QString build = applicationBuildId();
    const QString buildLine = build.isEmpty()
        // Empty is the ordinary value for a build made on a developer's machine, not
        // a failure to read one (Version.h) — so it says what the binary IS, rather
        // than leaving a blank field that reads as a missing value.
        ? tr("Build: local build")
        : tr("Build: %1").arg(build);

    // The licence, on a line of its own and NOT through tr(): "GPL-3.0-or-later" is the
    // SPDX identifier, which is a name rather than prose — translating it would make the
    // one string a lawyer or a packager greps for depend on the user's locale. The
    // sentence after it is prose and is translated. The full text ships beside the
    // binary (share/doc/loftail/LICENSE on Linux, Contents/Resources in the .app,
    // LICENSE.txt in the Windows zip), which is what GPLv3 §4 asks for; this line is
    // only what a running loftail says when asked what it is.
    const QString licenceLine = QStringLiteral("License: GPL-3.0-or-later")
        + QLatin1Char('\n')
        + tr("Free software with NO WARRANTY. See the LICENSE file shipped with it.");

    return QStringLiteral("loftail ") + applicationVersion() + QLatin1Char('\n')
        + buildLine + QLatin1Char('\n') + tr("A viewer for log4cplus logs.")
        + QLatin1Char('\n') + QLatin1Char('\n') + licenceLine;
}

void MainWindow::showAbout()
{
    QMessageBox box(this);
    box.setWindowTitle(tr("About loftail"));
    box.setIcon(QMessageBox::NoIcon);
    // Plain text, because the build id is machine-written and a '<' arriving from a
    // stamped value must not be read as markup — QMessageBox auto-detects otherwise.
    box.setTextFormat(Qt::PlainText);
    box.setText(aboutText());
    // Selectable: the reason this dialog exists is to be copied into a bug report,
    // and a QMessageBox's text is not selectable by default.
    box.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    box.exec();
}

void MainWindow::applySettings(const FormatSettings &newSettings)
{
    DocumentContext *ctx = activeContext();
    if (!ctx)
        return;
    Document *doc = ctx->doc.get();

    const QString path = doc->path();
    const FormatSettings old = ctx->settings;
    const bool patternChanged  = newSettings.pattern != old.pattern;
    const bool encodingChanged = newSettings.encoding != old.encoding;
    const bool sourceChanged   = newSettings.sourceZone != old.sourceZone;
    const bool displayChanged  = newSettings.timeDisplay != old.timeDisplay
                              || newSettings.dateStyle != old.dateStyle;
    const bool runStartChanged = newSettings.runStartPattern != old.runStartPattern
                              || newSettings.runStartIsRegex != old.runStartIsRegex
                              || newSettings.runStartCaseSensitive != old.runStartCaseSensitive;

    // A format change re-indexes (or reparses) but does not carry a persisted run
    // selection; the newest run is the default afterwards. Nor does a new run-start
    // pattern, whose runs are a different partition from the one the restore names. A
    // display-mode change re-derives nothing, so it must NOT drop a restore still
    // waiting on a scan.
    if (patternChanged || encodingChanged || sourceChanged || runStartChanged)
        ctx->pendingRunRestore.reset();

    ctx->settings = newSettings;
    persistFileSettings(activeContext());

    // A NEW RUN-START PATTERN RE-SPLITS THE LOG HERE, and Preferences is the only place
    // it is set (§3a) — so without this branch an OK that moved only the pattern stored
    // it and left the open log split the old way until it was next opened. Reconfigured
    // ABOVE the rebuild branch below and not inside its own: reformat() keeps the
    // Document's matcher (only prepare() clears it) and onIndexFinished() re-detects runs
    // from it, so a pattern edited together with the format must already be in place
    // when that rebuild returns early. Over the existing index otherwise — the offsets
    // do not move (invariant #3), so there is nothing to re-read.
    if (runStartChanged) {
        doc->setRunStart(newSettings.runStartPattern, newSettings.runStartIsRegex,
                         newSettings.runStartCaseSensitive ? Qt::CaseSensitive
                                                           : Qt::CaseInsensitive);
        if (!patternChanged && !encodingChanged) {
            if (m_runPane)
                m_runPane->refresh();
            applyActiveFilters();
            for (DocumentView *v : std::as_const(ctx->views)) {
                if (v->logView()->following())
                    v->logView()->followTail();
            }
        }
    }

    // Pattern or encoding change alters record boundaries and byte offsets (§6.1,
    // invariant #3), so the index is invalid — read the file again through the new
    // format, IN PLACE.
    //
    // This used to call openWithSettings(), and had done nothing at all since M9. That
    // function begins "reopening a file already open just raises its view" — which is
    // right for an open and fatal here, because the file being reformatted is by
    // definition already open: the freshly prepared Document was discarded and the
    // existing tab merely raised. Before tabs (commit f197c0d) the same line read
    // teardownDocument(), which is what had made a format change reindex. So Preferences
    // ▸ Apply to current file, the timestamp header menu and the deferred format prompt
    // all silently did nothing for four milestones. It goes through the rebuild path now,
    // which keeps the tab, the views, the filters and the highlight rules rather than
    // replacing the document — the thing openWithSettings() could never have done.
    if (patternChanged || encodingChanged) {
        // A WAITING document has no bytes to re-read and must not have its workers torn
        // down (§6.5). It settles its format on the resume instead — but only if it is
        // asked to: a log that vanished AFTER it had been read is still "settled", so
        // without this it would come back wearing the format it had when it disappeared.
        if (doc->isWaiting()) {
            doc->unsettleFormat();
            diagLog("app", QStringLiteral("format changed while waiting for %1 — it will "
                                          "settle when the log arrives").arg(path));
            updateStatus();
            return;
        }
        diagLog("app", QStringLiteral("format changed for %1 — re-reading (%2)")
                           .arg(path, QString::fromLatin1(patternChanged ? "pattern"
                                                                         : "encoding")));
        rebuildDocument(ctx, KeepFormat::No);
        return;
    }

    // Source-zone change re-derives timestamps only, over the existing index (§5.1).
    if (sourceChanged)
        doc->reparseTimestamps(newSettings.sourceZone.toZone());

    // A display-mode change (or a source change, which moves the derived zone when
    // the mode is "as written") is a free reformat — just repaint (§5.1). This
    // branch can never lead to a rescan or a reparse.
    if (sourceChanged || displayChanged) {
        doc->setTimeDisplay(newSettings.timeDisplay);
        doc->setDateStyle(newSettings.dateStyle);
        for (DocumentView *v : std::as_const(ctx->views)) {
            v->logView()->viewport()->update();
            // The Date cell's TEXT moved, and the bar's find lane matched the query
            // against the text as it was: a mark scanned off the old rendering points at
            // a row the search would not land on now, or misses one it would.
            if (DensityScrollBar *bar = v->logView()->densityBar())
                bar->invalidateFind();
        }
        // Run labels and the two panes' time-range editors all render in the display
        // zone, so they go stale with it if left alone. A highlight rule's time axis
        // holds wall clock exactly as a filter's does — leaving its digits alone would
        // silently re-point the rule at a different instant.
        if (m_runPane)
            m_runPane->refresh();
        if (m_filterPane)
            m_filterPane->refreshTimeBounds();
        if (m_highlighterPane)
            m_highlighterPane->refreshTimeBounds();
        updateTimeDisplayActions();
    }

    updateStatus();
}

void MainWindow::commitPreferences(const PreferencesDialog &dlg, const QString &address)
{
    // THE DIALOG APPLIES NOTHING and now writes to nothing either: it hands back a tree
    // and one log's own settings, and this is the single place both are stored. Two exits
    // reach it — offerFormat()'s mid-open confirmation and File ▸ Preferences — and they
    // used to write the one store between them with two spellings.
    //
    // The SWEEP is gated on the tree having actually moved, and that gate is not an
    // optimisation. A per-log record stops saying anything of its own just as surely when
    // the pattern above it is edited, added, reordered or deleted — and nothing writes
    // that record, so nothing re-tests it. But re-testing means reading every record in
    // the pool, which is affordable once on an OK and not at all on the keystroke-by-
    // keystroke rebuilds inside the dialog, where its predecessor used to live.
    const bool treeMoved = dlg.tree() != m_logSettings;
    m_logSettings = dlg.tree();
    m_settingsStore.save(m_logSettings);
    if (treeMoved)
        m_fileStore.pruneAgainst(m_logSettings);

    if (address.isEmpty())
        return;

    // What the log itself should have afterwards — nullopt when the row ended up saying
    // exactly what it inherits, which is also how Delete and Promote finish.
    //
    // Written STRAIGHT to the store rather than through persistFileSettings(), and
    // `ctx->settings` is deliberately left alone. That funnel builds the record's format
    // out of `ctx->settings`, which is what the tab is reading NOW — and this dialog does
    // not apply anything (SPEC.md §4): the settings reach the log on the next open, or
    // through "Apply to current file", which the caller performs after this returns.
    // Writing `ctx->settings` here would also make applySettings()'s diff — the thing
    // that decides between a rescan, a reparse and a repaint — see no change at all, so
    // the apply would store the new format and never re-read the log with it.
    DocumentContext *ctx = contextOfPath(address);
    LogFileSettings record = ctx ? ctx->fileSettings : m_fileStore.read(address);
    record.address = logSettingsKey(address);
    record.profile = dlg.fileProfile();
    // THE KEY ON BOTH HALVES OF THE STATEMENT. What the record is reduced against has to
    // be what the record is filed under, or the redundancy rule is applied to one log's
    // settings on behalf of another's node — see resolvedProfile().
    m_fileStore.save(record, m_logSettings.inherited(record.address));
    if (ctx)
        ctx->fileSettings = record; // the change gate's baseline moves with the disk
}

LogProfile MainWindow::resolvedProfile(const QString &address)
{
    // AN OPEN LOG IS ANSWERED FROM ITS TAB. The context holds what that tab is actually
    // reading — a format the user has just changed reaches ctx->fileSettings before it
    // reaches the pool — so a second view created in between must not open on the older
    // answer, and a resolution taken mid-gesture must not disagree with the one on screen.
    //
    // ONE SPELLING, and every site that asks the tree must use it. `key` is what the log's
    // own record is filed under, and it is also what the two inherited levels are asked
    // about below: the raw address and the key were two different strings here for as long
    // as logSettingsKey() canonicalised a local path, so a symlinked log could be READ
    // through one pattern node and STORED against another — a per-log record for merely
    // opening it, filed under a name its pattern does not claim, shadowing that pattern
    // afterwards. The four asking sites are this function's two calls, commitPreferences()
    // and showPreferences()'s comparison; persistFileSettings() already asks about the key
    // it is writing. They move together or the split comes back.
    const QString key = logSettingsKey(address);
    for (const auto &ctx : m_contexts) {
        if (!ctx->doc || logSettingsKey(ctx->doc->path()) != key)
            continue;
        // The tab's LIVE answer: the format it is actually reading, over the wrap seed its
        // own record or its pattern supplies. `settings` is the half that can be newer
        // than the disk — a `--pattern` override, or a format just confirmed in the
        // dialog — so a second view created in between must not open on the older one.
        LogProfile p = ctx->fileSettings.profile.value_or(m_logSettings.inherited(key));
        p.format = ctx->settings;
        return p;
    }

    // Otherwise the log's own record, and failing that what it inherits — the deepest
    // level that names it, taken WHOLE, exactly as the three-level tree always resolved
    // (SPEC.md §4). The two upper levels simply live in another file now.
    if (const auto own = m_fileStore.read(address).profile)
        return *own;
    return m_logSettings.inherited(key);
}

std::optional<RunSelection> MainWindow::runSelectionOf(const DocumentContext *ctx)
{
    // NOTHING TO READ YET, so nothing is written and the stored section is left exactly
    // as it was. While the scan is running — or while a restore is still armed, which is
    // the same thing one step later — runs() is empty and selectedRun() is -1, and -1
    // with a run-start pattern set is the "all runs" branch below. So a format change or
    // a resume arriving mid-scan would silently overwrite a PINNED run with "all runs",
    // which is the one state SPEC.md §3a says only the user moves.
    if (!ctx || !ctx->doc || ctx->indexing || ctx->pendingRunRestore)
        return std::nullopt;

    const Document *doc = ctx->doc.get();
    RunSelection out;

    // "LAST RUN" IS ASKED FIRST and names no run, so it saves no offset at all: storing
    // the run it currently resolves to would bring the log back PINNED to a run that has
    // since finished, which is the one thing the mode exists not to do.
    const int sel = doc->selectedRun();
    if (doc->followingLastRun()) {
        out.all = false;
        out.startOffset = -1;
    } else if (sel >= 0 && sel < doc->runs().size()) {
        out.all = false;
        out.startOffset = doc->runs().at(sel).startOffset;
        out.startTimestamp = doc->runs().at(sel).startTimestamp;
    } else {
        out.all = !ctx->settings.runStartPattern.isEmpty();
        out.startOffset = -1;
    }
    return out;
}

void MainWindow::persistFileSettings(DocumentContext *ctx)
{
    if (!ctx || !ctx->doc)
        return;

    LogFileSettings next = ctx->fileSettings;
    next.address = logSettingsKey(ctx->doc->path());
    // The wrap mode is carried over from what the record already holds, so a format
    // change does not quietly reset it: this is reached from the format dialog, the
    // timestamp header menu and the Run pane, none of which sets it.
    LogProfile p = next.profile.value_or(m_logSettings.inherited(next.address));
    p.format = ctx->settings;
    next.profile = p;

    // THE PANE ONLY WHERE IT IS THIS LOG'S. The Filters pane is global and follows the
    // active document, so reading it for a BACKGROUND context would persist the tab on
    // screen wearing another log's filters. Every other context is answered by its stash,
    // which is what stashPaneState() keeps up to date — the same split saveSession()
    // already makes.
    next.filters = (ctx == activeContext() && m_filterPane) ? m_filterPane->saveState()
                                                            : ctx->filterState;

    // Straight off the Document, which HighlighterPane keeps authoritative — it syncs on
    // every edit — so this is right for a background file just as much as for the one on
    // screen, and needs no stash of its own.
    next.highlighters = ctx->doc->highlighters().toJson();

    // Left exactly as stored while there is nothing to read: see runSelectionOf().
    if (const auto run = runSelectionOf(ctx))
        next.run = *run;

    // THE CHANGE GATE, and it is not an optimisation. This is reached on every resume of
    // a remote or archived log, so without it an identical record is rewritten — and the
    // map with it — once per poll.
    if (next == ctx->fileSettings)
        return;
    ctx->fileSettings = next;

    // Creates, updates or DELETES the record — one exists only while it says something
    // the log would not inherit anyway, which is what save() applies on the way in.
    m_fileStore.save(next, m_logSettings.inherited(next.address));
}

void MainWindow::reconnectSpool(DocumentContext *ctx)
{
    if (!ctx || !ctx->doc)
        return;
    if (auto *spooled = dynamic_cast<SpooledLogSource *>(ctx->doc->source())) {
        if (const auto &spool = spooled->spool())
            spool->poke();
    }
}

void MainWindow::updateTabTitles(DocumentContext *ctx)
{
    // A background file's scan has no claim on the status bar, so its progress shows
    // in its own tab title instead.
    //
    // The name comes from relabelTabs(), which decided it against every OTHER open log
    // (TabLabels.h) — two logs called app.log each bracket on the most prominent thing
    // that tells them apart. Read from the cache and never recomputed here: this runs on
    // every ingest tick, and the answer cannot have moved unless a log opened or closed.
    // The fallback keeps a context that has somehow not been labelled yet showing its own
    // name rather than an empty tab.
    QString name = ctx->tabLabel.isEmpty() ? logSourceDisplayName(ctx->doc->path())
                                           : ctx->tabLabel;
    name.replace(u'&', QLatin1String("&&")); // the tab bar reads '&' as a mnemonic
    QString base = name;
    if (ctx->indexing)
        base = tr("%1 — indexing %2%").arg(name).arg(ctx->progressPercent);
    else if (ctx->doc->isWaiting())
        // A tab with no records in it, so that a glance at the tab bar tells a log
        // that is empty from one that is not there (SPEC.md §3). The tooltip carries
        // the sentence; the title only has room for the mark.
        base = QStringLiteral("◦ %1").arg(name);
    else if (ctx->doc->isStale())
        // Disconnected, with records still on screen. Above unseenMatch because it is
        // the more urgent of the two — a log that has stopped arriving is why its
        // newest record is old — and below the waiting mark because a document is never
        // both. Slashed against the hollow "not there yet" and the filled "something
        // arrived": the three read as a set with no legend, and none of them is a
        // letter, which is a blank wherever the font database is empty.
        base = QStringLiteral("⊘ %1").arg(name);
    else if (ctx->unseenMatch)
        // A highlight rule carrying the Tab action matched something while this log was
        // not on screen (M19, SPEC.md §7). Filled against the hollow mark above, so the
        // pair reads as "something arrived" against "not there yet" with no legend.
        //
        // The order of these three is not cosmetic. A LiveController only exists once
        // indexing has finished, and a waiting document ingests nothing — so both
        // earlier branches are states in which this marker cannot arise, and putting
        // this one first would only make the "indexing" text unreachable for a tab that
        // matched something on a previous open. tst_multidoc's waitUntilIndexed() polls
        // for the absence of "indexing" in every title, which "● " does not contain.
        base = QStringLiteral("● %1").arg(name);
    // Several views onto one file are numbered, so two identically-named tabs are
    // still tellable apart. The numbering runs left to right along the tab bar, not
    // in creation order, so a dragged tab does not end up as [2] left of [1].
    QVector<int> indices;
    indices.reserve(ctx->views.size());
    for (DocumentView *view : std::as_const(ctx->views)) {
        if (const int index = m_tabs->indexOf(view); index >= 0)
            indices.append(index);
    }
    std::ranges::sort(indices);
    const bool numbered = indices.size() > 1;
    for (int i = 0; i < indices.size(); ++i) {
        const QString title =
            numbered ? QStringLiteral("%1 [%2]").arg(base).arg(i + 1) : base;
        // Only on a real change. QTabBar::setTabText relays the whole bar out whether or
        // not the text moved, and this runs on every ingest tick of every open log — the
        // trap the Filters pane's dock title already guards against.
        if (m_tabs->tabText(indices.at(i)) != title)
            m_tabs->setTabText(indices.at(i), title);
        // Unchanged by the labelling above: the tooltip is the FULL address, which is
        // what makes shortening the label safe.
        QString tip = ctx->doc->path();
        // The mark has room for no words, so the sentence is here — for the disconnected
        // tab exactly as for the waiting one, since a mark nobody can read the reason
        // for is a mark that only says "something".
        if (ctx->doc->isWaiting())
            tip = QStringLiteral("%1\n%2").arg(tip, ctx->doc->waitReason());
        else if (ctx->doc->isStale())
            tip = QStringLiteral("%1\n%2").arg(tip, ctx->doc->staleReason());
        if (m_tabs->tabToolTip(indices.at(i)) != tip)
            m_tabs->setTabToolTip(indices.at(i), tip);
    }
}

void MainWindow::syncDiscoveryWatch(const QStringList &openAddresses)
{
    // THE TYPES OF THE OPEN `discover://` LOGS, as hosts.json defines them now — m_remoteTypes,
    // taken in refreshRemoteHostsMenu()'s one pass, so this parses nothing. A type renamed or
    // deleted while its logs are open simply stops being watched; the logs then go on at the
    // address they have, and find out at their next connect that the type is gone.
    QVector<RemoteType> wanted;
    for (const QString &address : openAddresses) {
        const auto location = RemoteLocation::parse(address);
        if (!location || location->transport != RemoteLocation::Transport::Discovered)
            continue;
        const int at = HostBookmarkStore::indexOfType(m_remoteTypes, location->discoveryType);
        if (at < 0)
            continue;
        const RemoteType &type = m_remoteTypes.at(at);
        const bool already = std::any_of(wanted.cbegin(), wanted.cend(), [&](const RemoteType &t) {
            return t.name.compare(type.name, Qt::CaseInsensitive) == 0;
        });
        if (!already)
            wanted.append(type);
    }
    if (wanted.isEmpty() && !m_discoveryWatch)
        return;
    if (!m_discoveryWatch)
        m_discoveryWatch = new DiscoveryWatch(this);
    m_discoveryWatch->setWatchedTypes(wanted);
}

QStringList MainWindow::watchedRemoteTypes() const
{
    return m_discoveryWatch ? m_discoveryWatch->watchedTypeNames() : QStringList();
}

void MainWindow::relabelTabs()
{
    QStringList addresses;
    addresses.reserve(int(m_contexts.size()));
    for (const auto &ctx : m_contexts)
        addresses.append(ctx->doc->path());

    // The standing watch follows the same set (DiscoveryWatch.h): this is where it changes,
    // and refreshRemoteHostsMenu() — where a type's definition changes — ends here too.
    syncDiscoveryWatch(addresses);

    // WHAT MAY NOT BE EVICTED (M21). The pool is bounded, so storing one log's settings
    // can cost another log theirs — and the one cost that is never acceptable is a log
    // somebody has open, whose tab is still reading the record and will rewrite it. This
    // is where the set of open logs changes, which is the whole definition of this
    // function, so this is where the pool is told.
    m_fileStore.setPinned(QSet<QString>(addresses.begin(), addresses.end()));

    // One pass over the whole set: what a log is called depends on which others are
    // open, so closing one of two app.logs has to shorten the survivor back again.
    //
    // A remote log's machine is named by what it was saved under in File ▸ Remote Hosts,
    // where it was saved under anything; the address's own host otherwise. The match is
    // HostBookmarkStore::find()'s — user, host and port, the connection's identity — and
    // `label` rather than displayName(), which falls back to the bookmark's host and
    // would name `ssh://h:2222/...` after a bookmark's `h` spelled differently.
    const QStringList labels = tabLabelsFor(
        addresses, kMaxTabQualifierChars, [this](const RemoteLocation &location) -> QString {
            // A DEVICE IS NAMED THE SAME WAY, AND IT NEEDS IT MORE THAN A HOST DOES. The device
            // axis is always spent now, and a serial device's own id is a forty-character vendor
            // string — `usb-FTDI_FT232R_USB_UART_A50285BI-if00-port0` — which is the right thing
            // to key settings on and an unreadable thing to put on a tab. So: the label the user
            // gave the device, else the PORT NAME it currently resolves to (`ttyUSB0`, which is
            // what a person recognises), else the id, which is better than nothing.
            // A DISCOVERED DEVICE is named by what it last called itself — the Bonjour instance
            // name or the ONVIF name scope — and never by its id, which may be a forty-character
            // `urn:uuid:` (displayHost() is the fallback that shortens one).
            if (location.transport == RemoteLocation::Transport::Discovered) {
                if (const auto seen = lastSeenDevice(location.discoveryType, location.host);
                    seen && !seen->displayName.isEmpty() && seen->displayName != seen->id) {
                    return seen->displayName;
                }
                return location.displayHost();
            }
            if (location.transport == RemoteLocation::Transport::Serial) {
                for (const SerialDeviceBookmark &d : m_serialDevices) {
                    if (d.id == location.host && !d.label.isEmpty())
                        return d.label;
                }
                return shortSerialDeviceName(location.host, availableSerialDevices());
            }
            bool found = false;
            const HostBookmark host =
                HostBookmarkStore::find(m_hostBookmarks, location, &found);
            return found ? host.label : QString();
        });
    for (int i = 0; i < labels.size(); ++i) {
        if (m_contexts[i]->tabLabel == labels.at(i))
            continue;
        m_contexts[i]->tabLabel = labels.at(i);
        updateTabTitles(m_contexts[i].get()); // a file with no view yet is a no-op
    }

    // The set of open logs is what "somewhere to copy rules from" is asked about, and
    // this function IS where that set changes — which is why the call is here and not
    // only in updateActionStates(). Closing a BACKGROUND tab leaves the active view
    // exactly where it was, so the reap runs relabelTabs() and reaches
    // updateActionStates() only when the last view has gone: without this line the
    // menu item and the pane's button would stay live with nothing left to offer.
    updateCopyHighlightersState();
}

void MainWindow::onIndexProgress(DocumentContext *ctx, qint64 done, qint64 total)
{
    if (total > 0)
        ctx->progressPercent = int((done * 100) / total);
    updateTabTitles(ctx);
    refreshScanNotice(ctx);
    // Guarded the way isBeingRead() is, and for the same reason: activeContext() is
    // null when no tab is current, and a bare `ctx == activeContext()` then reads as
    // true for a null ctx — which cannot happen (the handler is a lambda holding the
    // context that owns this controller) but which nothing in the signature says.
    if (ctx && ctx == activeContext()) {
        m_progressBar->setValue(ctx->progressPercent);
        updateStatus();
    }
}

void MainWindow::onIndexFinished(DocumentContext *ctx, bool cancelled)
{
    Document *doc = ctx->doc.get();
    ctx->indexing = false;
    if (ctx->resumeScan) {
        // The line LiveController writes after an inline resume, kept greppable in the
        // same shape now that the scan is a worker's (DiagnosticLog.h).
        ctx->resumeScan = false;
        diagLog("wait", QStringLiteral("%1 is back — resumed, records=%2")
                            .arg(doc->path()).arg(doc->index().records.size()));
    }
    updateTabTitles(ctx);
    refreshScanNotice(ctx); // the scan is over: every view drops the notice
    const bool isActive = ctx == activeContext();
    if (isActive)
        m_progressBox->setVisible(false);

    // The full subsystem/thread value sets are known now, so fill the panes'
    // auto-discovered lists (SPEC.md §6) and re-run any active filter over the
    // completed index. The panes show the ACTIVE document, so only refresh them
    // when this is it; another file finishing in the background must not repaint
    // its values into the pane bound to a different log.
    if (isActive) {
        if (m_filterPane)
            m_filterPane->refreshDiscoveredLists();
        // Re-resolve highlight rules against the now-complete intern table so rules
        // naming subsystems discovered late in the scan take effect (SPEC.md §6, §7).
        if (m_highlighterPane)
            m_highlighterPane->refreshDiscoveredLists();
    }

    // The intern tables are complete too, so a Subsystem or Thread column can now be
    // seeded from the widest name in the file rather than from a guess (SPEC.md §5,
    // ARCHITECTURE.md §7.1). Here and nowhere else on this path: once per scan, never
    // per ingest tick, and the seed itself skips every column the user, a fit or a
    // restored session has already spoken for. Every view of the file, not just the
    // active one — a background tab is read the moment it is raised.
    for (DocumentView *v : std::as_const(ctx->views))
        v->logView()->seedColumnWidths();

    doc->resolveHighlighters();
    // Runs are detected now that the full index exists (§3a). Restore the
    // persisted selection if this open came from session restore, else default
    // to the last run — and to FOLLOWING it (decision: open a live log on the run
    // the application is in now, and stay on it across a restart).
    doc->detectRuns();
    if (ctx->pendingRunRestore) {
        if (ctx->pendingRunRestore->all)
            doc->selectRun(RunPane::kAllRuns);
        else if (ctx->pendingRunRestore->startOffset < 0)
            // No offset saved with runAll false is how "following the last run" is
            // written: it names no run because it names none — see saveSession(), which
            // is also why this needed no schema bump.
            doc->selectLastRun();
        else
            doc->selectRunByStart(ctx->pendingRunRestore->startOffset,
                                  ctx->pendingRunRestore->startTimestamp);
        ctx->pendingRunRestore.reset();
    } else {
        doc->selectLastRun();
    }
    if (isActive && m_runPane)
        m_runPane->refresh();
    if (doc->filters().anyActive() || doc->viewRestricted())
        applyFiltersFor(ctx, KeepPosition::No); // every view is sent to the end below
    // AFTER the run selection settles, never with resolveHighlighters() above it: the
    // digest is bounded by the selected run, so building it before selectNewestRun()
    // would scan the whole file and then describe the wrong part of it.
    rebuildDigestFor(ctx);

    for (DocumentView *v : std::as_const(ctx->views)) {
        v->logView()->viewport()->update(); // repaint with resolved highlights
        // A rule naming a subsystem discovered late in the scan matched nothing until
        // resolveHighlighters() above; anything the strip scanned before that is an
        // answer given against the rules as they were half-resolved.
        v->logView()->invalidateDensityRules();
        v->logView()->scrollToEnd();        // open at the file's end (SPEC.md §3)
    }
    if (isActive)
        updateStatus();
    if (cancelled) {
        // Cancelling the scan cancels the FETCHING too. No LiveController is created
        // below, so nothing would ever read what a fetcher went on writing — and for
        // an archive that means expanding gigabytes into a cache for a log the user
        // has just said they are done with.
        if (auto *spooled = dynamic_cast<SpooledLogSource *>(doc->source())) {
            if (const auto &spool = spooled->spool())
                spool->cancel();
        }
        if (isActive) {
            m_statusLabel->setText(m_statusLabel->text()
                                   + tr("  (indexing cancelled)"));
        }
        return; // a cancelled scan is not watched — the user chose to stop reading it
    }

    startWatching(ctx);
}

// Activate the always-watched model (SPEC.md §3, M6): from here the file auto-updates as
// it grows. The scan that just finished captured the size at open, so the controller's
// first check catches up anything appended while it ran.
//
// Its own function because a RELOAD has to re-arm it too — stopWorkers() destroys the
// live controller along with the index worker, and a log that came back without its watch
// would look identical to one that is being watched right up until it next grew.
void MainWindow::startWatching(DocumentContext *ctx)
{
    {
        ctx->live = new LiveController(ctx->doc.get(), ctx->model);
        // So the digest's wholesale ordinal remap is bracketed by a model reset before
        // the mutation rather than after it (M19).
        ctx->live->setDigestModel(ctx->digestModel);
        connect(ctx->live, &LiveController::ingested, this, [this, ctx](qint64) {
            // ABOVE the early return, deliberately (M19). A background tab is the ONLY
            // case the tab marker and the notification exist for, so anything that
            // handles them below this line works perfectly with one tab open and never
            // fires in real use.
            handleAlerts(ctx);
            // ABOVE the early return for the same reason, and a stronger one: this
            // moves what a background tab is SHOWING (§3a). Below the line, a log that
            // restarts while its tab is in the background would stay on the finished
            // run until something else re-applied its view.
            followLastRunIfMoved(ctx);
            if (ctx != activeContext()) {
                updateStatus();
                return;
            }
            // Newly discovered subsystems/threads and the growing counts (SPEC.md §6).
            if (m_filterPane)
                m_filterPane->refreshDiscoveredLists();
            if (m_highlighterPane)
                m_highlighterPane->refreshDiscoveredLists();
            // A new run may have begun in the appended data (§3a): reflect it in the
            // Run pane. The Document already folded it into its run list during ingest.
            if (m_runPane)
                m_runPane->refresh();
            updateStatus();
        });
        // Expansion and fetch progress, and the failures SPEC.md §3 promises are
        // reported rather than popped up. Stored per file; only the active one shows.
        connect(ctx->live, &LiveController::sourceStatusChanged, this,
                [this, ctx](const QString &text) {
                    ctx->sourceStatus = text;
                    updateStatus();
                });
        // The log this document is waiting for is back — or a log that opened empty has
        // just been written to for the first time, which asks for exactly the same thing
        // and comes down the same signal. The pattern lives here, not in core, so this
        // is where the provider gets built and resume() gets called (invariant #3).
        // resume() may decline — the log can go again between the check and the open —
        // in which case the document stays waiting and the next tick tries once more.
        connect(ctx->live, &LiveController::resumeRequested, this,
                [this, ctx]() { resumeOrSettleDocument(ctx); });
        connect(ctx->live, &LiveController::waitingChanged, this,
                [this, ctx](bool, const QString &reason) {
                    for (DocumentView *v : std::as_const(ctx->views))
                        v->logView()->setPlaceholderText(reason);
                    updateTabTitles(ctx);
                    updateStatus();
                });
        // Disconnected, but still showing what it fetched (SPEC.md §3). Three surfaces,
        // because the one that carries a wait — the placeholder — is unavailable here by
        // definition: there are records in the way. The strip says it in the view, the
        // tab mark says it for a background tab, and the status bar says it through
        // sourceStatus, which is already appended to the record count.
        connect(ctx->live, &LiveController::staleChanged, this,
                [this, ctx](bool, const QString &reason) {
                    for (DocumentView *v : std::as_const(ctx->views))
                        v->setStaleNotice(reason);
                    updateTabTitles(ctx);
                    updateStatus();
                });
        connect(ctx->live, &LiveController::rescanned, this, [this, ctx]() {
            // A rotation replaced every record, so anything this log was owing a
            // notification about described records that no longer exist (M19).
            ctx->alerts.reset();
            // Rotation/truncation reloaded silently (SPEC.md §3): refresh the panes
            // against the fresh index and keep following if we were.
            if (ctx == activeContext()) {
                if (m_filterPane)
                    m_filterPane->refreshDiscoveredLists();
                if (m_highlighterPane)
                    m_highlighterPane->refreshDiscoveredLists();
                if (m_runPane)
                    m_runPane->refresh();
            }
            for (DocumentView *v : std::as_const(ctx->views)) {
                if (v->logView()->following())
                    v->logView()->followTail();
            }
            updateStatus();
        });
        connect(ctx->live, &LiveController::reloaded, this,
                [this, ctx](ReloadCause cause) {
                    // BELOW the guard, and nothing may be hoisted above it — unlike the
                    // ingest handler, where handleAlerts() and followLastRunIfMoved()
                    // sit above their identical line deliberately (M19). A transient
                    // message is window chrome and there is one status bar: a background
                    // tab's rotation would spend it on a log the reader is not looking
                    // at, and cover the count of the one they are.
                    // The `!ctx ||` half is what onIndexProgress()'s comment records:
                    // activeContext() is null with no current tab, so the bare
                    // inequality would let a null ctx through to the dereference below.
                    if (!ctx || ctx != activeContext())
                        return;
                    announceReload(cause, ctx->doc->path());
                });
        // A rotation CONTINUED rather than re-read: every view repaints for its divider, and
        // the active tab says so once — below the same guard as the reload notice, and for
        // its reason.
        connect(ctx->live, &LiveController::rotationContinued, this,
                [this, ctx](const SegmentMark &mark) {
                    if (!ctx)
                        return;
                    for (DocumentView *v : std::as_const(ctx->views))
                        v->logView()->viewport()->update();
                    if (ctx != activeContext())
                        return;
                    announceRotationContinued(mark, ctx->doc->path());
                });
        ctx->live->start();
    }
}

// The log `ctx` has been waiting for is back (M13, SPEC.md §3). Reopen it, index it,
// and — if this document has never yet seen a byte of it — settle its format from the
// bytes that have now arrived.
//
// This lives here rather than in LiveController because the PATTERN lives here: core
// holds a compiled LogFormat and never a pattern string (invariant #3), so only the
// window can build the provider that resume() needs.
void MainWindow::reloadActiveDocument()
{
    DocumentContext *ctx = activeContext();
    if (!ctx || !ctx->doc)
        return;

    // A log that is not there yet has nothing to re-read, and tearing its workers down
    // would stop the one thing that is making progress — the watch tick that brings it
    // back (§6.5). So a reload of a WAITING document means "try now" instead: poke a
    // spooled one's fetcher, and for a local one simply leave the tick alone, since it
    // is already retrying within 750 ms of the key being pressed.
    if (ctx->doc->isWaiting()) {
        diagLog("app", QStringLiteral("reload of %1 while waiting — poking instead")
                           .arg(ctx->doc->path()));
        if (auto *spooled = dynamic_cast<SpooledLogSource *>(ctx->doc->source())) {
            if (const auto &spool = spooled->spool())
                spool->poke();
        }
        return;
    }

    // A SPOOLED LOG CONTINUED ACROSS ROTATIONS STARTS FRESH (SPEC.md §3): re-reading the spool
    // would hand back every rotation it has accumulated, which is the one thing a reload of
    // such a log is for getting rid of. The fetcher opens a new generation from the file as it
    // is now, and the ordinary replaced-source path re-reads it — so nothing here rebuilds.
    if (auto *spooled = dynamic_cast<SpooledLogSource *>(ctx->doc->source())) {
        if (continuousRotationFor(ctx->doc->path()) && spooled->spool()) {
            diagLog("app", QStringLiteral("reload requested: %1 — starting fresh, rotations "
                                          "dropped")
                               .arg(ctx->doc->path()));
            spooled->spool()->startFresh();
            return;
        }
    }

    diagLog("app", QStringLiteral("reload requested: %1 (records=%2)")
                       .arg(ctx->doc->path()).arg(ctx->doc->index().records.size()));
    // A LOCAL log continued across rotations starts fresh the same way: the history of what
    // rotated out is the Document's, and the rebuild below re-reads through it unless it is
    // dropped first.
    ctx->doc->resetRotationHistory();
    rebuildDocument(ctx, KeepFormat::Yes);
}

// THE one way an open document is rebuilt in place, and both callers matter:
//
//   KeepFormat::Yes — View ▸ Reload (F5). Re-read the same bytes with the same compiled
//                     format (invariant #3).
//   KeepFormat::No  — the conversion pattern or the encoding changed, so every record
//                     boundary and byte offset in the index is wrong and the file has to
//                     be read again through a new format (§6.1).
//
// One function because the two differ in exactly one call and in nothing else, and the
// half they share is the half that is easy to get wrong: stopping the workers in the
// right order, bracketing the wholesale row replacement, re-arming the watch on BOTH
// outcomes, and handing the scan to the worker thread so a large log does not freeze the
// window. Two functions that promised to agree is how one of them quietly stops entering
// the waiting state when the log has gone.
void MainWindow::rebuildDocument(DocumentContext *ctx, KeepFormat keep)
{
    Document *doc = ctx->doc.get();

    // Both workers first, and in that order (stopWorkers): the live watcher would
    // otherwise tick into a document whose source is being replaced, and a scan in flight
    // would go on appending batches into the index this is about to empty.
    ctx->stopWorkers();

    // The visible set is replaced wholesale, which is the same signal — and the same
    // bracket — a rotation uses (LiveController::doRescan). The digest goes with it,
    // because every ordinal it holds names a record that is about to stop existing.
    ctx->model->beginFilterReset();
    if (ctx->digestModel)
        ctx->digestModel->beginFilterReset();
    bool ok = false;
    if (keep == KeepFormat::Yes) {
        ok = doc->reopen();
    } else {
        ManualFormatProvider provider(ctx->settings.pattern);
        ok = doc->reformat(provider, ctx->settings.encoding,
                           ctx->settings.sourceZone.toZone());
        if (ok) {
            doc->setTimeDisplay(ctx->settings.timeDisplay);
            doc->setDateStyle(ctx->settings.dateStyle);
        }
    }
    if (ctx->digestModel)
        ctx->digestModel->endFilterReset();
    ctx->model->endFilterReset();

    if (!ok) {
        // The log went away between the gesture and the reopen. reopen()/reformat() have
        // already put the document into the waiting state where that is what happened, so
        // the watch below is what brings it back — which is why the live controller is
        // rebuilt on this path too, rather than only on the successful one.
        for (DocumentView *v : std::as_const(ctx->views))
            v->logView()->setPlaceholderText(doc->waitReason());
        if (!doc->isWaiting())
            ctx->formatNotice = tr("could not re-read this log — %1").arg(doc->lastError());
        startWatching(ctx);
        updateTabTitles(ctx);
        updateStatus();
        return;
    }

    ctx->formatNotice.clear();

    // A NEW format means new answers to questions the panes asked when they bound: which
    // axes this log can even offer (a pattern with no %t has no Thread axis, one with no
    // %d has no Time range), and what the timestamp editors are written in. Nothing else
    // would ask them again — the Document pointer has not changed, so activeDocumentChanged
    // does not fire on its own — and a pane left holding the old answers offers an axis
    // the format cannot fill.
    //
    // Through stash/hydrate, exactly as a tab switch does, so the user's own filter state
    // survives the rebind: setDocument() clears the pane's discovered-value bookkeeping by
    // design, and restoreState() is what puts the choices back.
    if (keep == KeepFormat::No && ctx == activeContext()) {
        stashPaneState(ctx);
        emit activeDocumentChanged(doc);
        hydratePanes(ctx);
    }

    // Re-scanned on a worker thread, exactly as an ordinary open is, so a rebuild of a
    // very large log shows a progress bar rather than freezing the window. Everything that
    // has to happen afterwards — runs re-detected, filters re-applied, highlights
    // re-resolved against the rebuilt intern tables, the digest rebuilt, the views sent to
    // the end, and the live watch re-armed — is onIndexFinished()'s job already, and is
    // reached here by the same signal an open reaches it by.
    buildIndexController(ctx);
    updateTabTitles(ctx);
    updateStatus();
    ctx->controller->start();
}

void MainWindow::resumeOrSettleDocument(DocumentContext *ctx)
{
    Document *doc = ctx->doc.get();
    const bool settleFormat = !doc->formatSettled();
    ManualFormatProvider provider(ctx->settings.pattern);

    // A LOG COMING BACK FROM WAITING IS SCANNED ON A WORKER, exactly as an ordinary open
    // and a reload are. That is every archived and every remote log's first arrival
    // (M17 opens them all waiting), and resume() used to index the whole spool inline,
    // here, on the GUI thread: a 40 MB zip member froze the window for ~0.4 s with no
    // notice and no progress, on top of the wait for the tick that noticed it — while
    // the same file opened plainly scanned behind "Indexing … %" with the window live.
    //
    // ONLY from waiting. The other caller is LiveController::settleFirstBytes(), a log
    // that opened EMPTY receiving its first bytes, which can be reached from inside
    // onIndexFinished() — i.e. from inside the IndexController's own `finished` — where
    // tearing the workers down would delete the controller that is emitting. That log
    // is new by definition, so its first bytes are few and the inline scan is cheap.
    const bool scanOnWorker = doc->isWaiting();

    ctx->model->beginFilterReset();
    if (ctx->digestModel)
        ctx->digestModel->beginFilterReset();
    const bool ok = doc->resume(provider, scanOnWorker ? Document::ResumeScan::Deferred
                                                       : Document::ResumeScan::Inline);
    if (ok && !scanOnWorker) {
        // The intern tables were built from scratch, exactly as after a rotation — and
        // so was the digest, which resume() cleared along with the filtered subset.
        doc->refreshHighlighting();
        if (doc->filters().anyActive() || doc->viewRestricted())
            doc->applyFilters();
    }
    if (ctx->digestModel)
        ctx->digestModel->endFilterReset();
    ctx->model->endFilterReset();

    // The log can go again between the watch tick that saw it and this open. That is
    // ordinary, not an error: the document is still waiting and the next tick retries.
    if (!ok)
        return;

    if (scanOnWorker) {
        // rebuildDocument()'s order: the live watch must not tick into a document whose
        // index a worker is about to fill, and onIndexFinished() re-arms it. We are inside
        // that controller's resumeRequested, which is a supported place to delete it —
        // the Chosen branch below always has — and it checks a QPointer on the way out.
        //
        // The controller is BUILT here and STARTED at the end, so ctx->indexing is true
        // across the format block: persistFileSettings() reads that as "the run selection
        // is not known yet" and leaves the stored one alone, where an empty index would
        // otherwise read as "all runs". A Chosen outcome rebuilds the document and
        // destroys this controller unstarted, which is why it is not started first.
        ctx->stopWorkers();
        buildIndexController(ctx);
        ctx->resumeScan = true;
        diagLog("wait", QStringLiteral("%1 is back — indexing on a worker")
                            .arg(doc->path()));
    }

    for (DocumentView *v : std::as_const(ctx->views)) {
        v->logView()->setPlaceholderText(QString());
        if (!scanOnWorker && v->logView()->following())
            v->logView()->followTail();
    }

    // `doc->formatSettled()` is the second half of the condition and the whole of the
    // fix: resume() settles a format only where there were BYTES to settle it against,
    // and a log that turned up empty — a file created a moment before its first record
    // is written, which is what a real logging application does — leaves it false. The
    // block below persists a pattern, raises Preferences and latches a notice, and every
    // one of those against a 0-byte sample is a judgement about a log nobody has seen:
    // the dialog previewed "No sample lines to preview." with Detect greyed out, and
    // declining it (or being a background tab, where nothing is asked) latched "format
    // not recognised" over a log whose every column then parsed perfectly. Doing none of
    // it leaves the prompt still owed and the flag still false, so the first growth tick
    // comes back through here with real bytes (LiveController::settleFirstBytes).
    if (settleFormat && doc->formatSettled()) {
        // The columns only exist from this line on. A waiting document has no compiled
        // format, so LogModel::columnCount() was 0 for the whole of the wait, and the
        // views built over it have a header with no sections: no viewport margin
        // reserved for a band, no geometry ever given to the header, and a construction
        // seed that had nothing to measure. This resume is where the count goes 0 → n
        // and there is no other signal saying so — leave it out and the tab renders
        // records with no header at all and every section at Qt's default 100 px, which
        // saveColumnState() then writes into the session and restoreColumnState() marks
        // as the user's own, out of reach of the scan-completion and font-change seeds
        // for ever after (bugs.md 29). Every view of the file, as onIndexFinished's seed
        // is, and the digest strip follows through columnLayoutChanged.
        //
        // Gated on `settleFormat && formatSettled()` — the format having JUST settled —
        // and deliberately not on the resume, which a log that comes and goes performs
        // over and over: a re-seed on every one of those would fight a width the reader
        // had dragged in between. Above the format-prompt block below rather than after
        // it, so a Preferences dialog is not raised over a headerless view.
        for (DocumentView *v : std::as_const(ctx->views))
            v->logView()->applyFormatChange();

        // CONSUMED UNCONDITIONALLY, before anything is decided with it. A document can
        // wait and resume any number of times — a host that comes and goes — and the
        // dialog is owed once, for the open the user actually performed.
        const bool owedADialog = ctx->pendingFormatPrompt;
        ctx->pendingFormatPrompt = false;

        // Whether the remembered pattern fits, decided by the same code an ordinary open
        // uses, so the two cannot disagree (offerFormat).
        //
        // The dialog is only ever raised for a log the user just opened AND is looking
        // at. §6.5's rule that nothing pops up on arrival is about the other case — a
        // watch tick bringing back a log in a tab that may not even be on screen — and
        // that case still raises nothing. For an interactive open the resume lands about
        // a second later, on the tab in front of them, which is the dialog they would
        // have got before the connect moved off this thread.
        const bool mayAsk = owedADialog && ctx == activeContext();
        FormatSettings settled = ctx->settings;
        // Statements rather than one expression, so formatFits() stays on the branch
        // that needs it: it reads and decodes 64 KB, offerFormat() asks it first thing
        // anyway, and this runs on every resume of a log that comes and goes. With
        // nobody to ask, the remembered format stands or falls on its own — Declined is
        // what aborts the open, the same answer a person gives by cancelling.
        FormatOutcome outcome = FormatOutcome::Declined;
        if (mayAsk)
            outcome = offerFormat(doc, doc->path(), &settled);
        else if (formatFits(doc, ctx->settings))
            outcome = FormatOutcome::Matched;

        switch (outcome) {
        case FormatOutcome::Matched:
            // It fits, and it has now been checked against real lines rather than
            // assumed — which is exactly the point at which it becomes worth
            // remembering. The waiting open deliberately persisted nothing.
            persistFileSettings(ctx);
            ctx->formatNotice.clear();
            break;
        case FormatOutcome::Chosen:
            // Reopened through the ordinary format-change path rather than by preparing
            // this document again: it is live, it has a controller and bound views, and
            // prepare() would reset its index and its waiting state underneath them.
            // Safe to use the active-context form, because the dialog was only offered
            // when this context IS the active one.
            ctx->formatNotice.clear();
            {
                // The scan built above for a resume from waiting is still unstarted.
                // A new pattern or encoding rebuilds the document, which destroys it and
                // scans again; a choice that changed only the zone or the display does
                // not, and then this one has to run or the tab stays empty for good.
                const QPointer<IndexController> pending =
                    scanOnWorker ? ctx->controller : nullptr;
                applySettings(settled);
                if (pending)
                    pending->start(); // idempotent if somebody already started it
            }
            return; // ctx and doc may be gone; applySettings reopened the file
        case FormatOutcome::Declined:
            // Either the user closed the dialog, or there was nobody to show one to. The
            // log stays readable as plain text and the status bar says where to fix it;
            // nothing is persisted, so reopening still offers the dialog properly.
            ctx->formatNotice = tr("format not recognised — File ▸ Preferences…");
            break;
        }
    }

    if (scanOnWorker) {
        // Everything after the scan — runs, filters, highlights, the digest, the panes,
        // the column seed, the views sent to the end, and the watch re-armed — is
        // onIndexFinished()'s, reached by the same signal an ordinary open reaches it by.
        updateTabTitles(ctx);
        updateStatus();
        ctx->controller->start();
        return;
    }

    // The panes describe the ACTIVE document only; a log arriving in a background tab
    // must not repopulate the subsystem lists of the one being read.
    if (ctx == activeContext()) {
        if (m_filterPane)
            m_filterPane->refreshDiscoveredLists();
        if (m_highlighterPane)
            m_highlighterPane->refreshDiscoveredLists();
        if (m_runPane)
            m_runPane->refresh();
    }
    updateTabTitles(ctx);
    updateStatus();
}

void MainWindow::applyFiltersFor(DocumentContext *ctx, KeepPosition keep)
{
    if (!ctx || !ctx->model)
        return;
    // A filtered set is a wholesale row remap, so reset the model around the
    // recompute: the view/header/selection refresh over the new visible set and
    // LogView rebuilds its line geometry (invariant #6). The predicate chain inside
    // applyFilters runs integer axes first, message text last (invariant #4).
    //
    // That remap is also what would throw the reader's place away, so each view of the
    // file brackets the reset with its own anchor in source-record terms (SPEC.md §6).
    // Each keeps ITS OWN position — scroll and selection are per-view state (invariant
    // #7). The digest strip is deliberately untouched: applyFilters() does not move the
    // digest index.
    if (keep == KeepPosition::Yes) {
        for (DocumentView *v : std::as_const(ctx->views))
            v->logView()->beginFilterUpdate();
    }
    ctx->model->beginFilterReset();
    ctx->doc->applyFilters();
    ctx->model->endFilterReset();
    if (keep == KeepPosition::Yes) {
        for (DocumentView *v : std::as_const(ctx->views))
            v->logView()->endFilterUpdate();
    }
    for (DocumentView *v : std::as_const(ctx->views)) {
        v->logView()->updateGeometry();
        v->logView()->viewport()->update();
    }
    if (ctx == activeContext())
        updateStatus();
}

void MainWindow::applyActiveFilters()
{
    DocumentContext *ctx = activeContext();
    applyFiltersFor(ctx);
    // The pane's own DEBOUNCED notification, and the only signal that a filter edit has
    // landed. Persisting here is what makes a filter durable without waiting for a tab
    // switch or a clean quit; the debounce is what keeps it off every keystroke, and the
    // funnel's change gate absorbs the rest.
    //
    // Here and NOT in applyFiltersFor(), which is reached from onIndexFinished(),
    // onRunSelected(), followLastRunIfMoved() and the record menu — none of which is a
    // filter edit, and the third of which runs on every ingest tick of a restarting log.
    persistFileSettings(ctx);

    // ...and the one place a filter edit can be put on this log's history (SPEC.md §6),
    // for the same reason. m_filterRebind is what keeps a pane REBIND and an undo's own
    // result off it — both of those land here too, through FilterPane::restoreState().
    if (ctx && m_filterPane && m_filterRebind == 0)
        ctx->filterUndo.record(m_filterPane->saveState(), m_filterPane->editIsContinuous());
    updateFilterUndoState();
}

void MainWindow::applyActiveHighlighters()
{
    DocumentContext *ctx = activeContext();
    if (!ctx)
        return;
    // The COLOUR action recolors visible rows in place (SPEC.md §7): no rows are added
    // or removed, so a viewport repaint is enough — no model reset, unlike filtering.
    // The DIGEST action is the opposite: its subset is a wholesale ordinal remap, so it
    // follows applyFiltersFor()'s shape and is bracketed by a model reset.
    if (ctx->digestModel)
        ctx->digestModel->beginFilterReset();
    ctx->doc->refreshHighlighting();
    if (ctx->digestModel)
        ctx->digestModel->endFilterReset();
    for (DocumentView *v : std::as_const(ctx->views))
        v->logView()->viewport()->update();
    // The density strip describes the WHOLE view, not what is on screen, so a repaint
    // does not reach it: which records a rule colours has moved, and its rule lane has to
    // be scanned again. Its find lane is left alone — that is invalidated by the Find
    // bar, and one gesture must not throw away the other's work.
    for (DocumentView *v : std::as_const(ctx->views))
        v->logView()->invalidateDensityRules();
    // Whether any rule still asks to be notified may have changed with that edit.
    updateTrayPresence();
    // The pane's own notification that a rule edit has landed, and the only one there is.
    // NOT in refreshHighlighting() or on the ingest path: HighlighterPane::refreshTime-
    // Bounds() runs there and already writes nothing unless a rule actually moved, and
    // that guard is now load-bearing for a file write as well as for the tab's marker.
    persistFileSettings(ctx);
}

// --- Copying another log's rules (SPEC.md §7, ARCHITECTURE.md §7.5) ---------------

QVector<DocumentContext *> MainWindow::otherLogContexts() const
{
    QVector<DocumentContext *> out;
    const DocumentContext *active = activeContext();
    // viewsInTabOrder(), never m_views and never a blind cast of m_tabs->widget(i):
    // m_views has carried no order since M22, and a page in the well may be a
    // ConfigView rather than a log at all.
    for (DocumentView *view : viewsInTabOrder()) {
        DocumentContext *ctx = view->context();
        // One entry per FILE: several views of one log are one offer, and the menu item
        // says "Log" rather than "Tab" precisely because of this line.
        if (!ctx || ctx == active || !ctx->doc || out.contains(ctx))
            continue;
        out.append(ctx);
    }
    return out;
}

void MainWindow::copyHighlightersFromAnotherLog()
{
    DocumentContext *target = activeContext();
    const QVector<DocumentContext *> sources = otherLogContexts();
    // Both surfaces are dead in these states; this is the race guard, not the gate.
    if (!target || !m_highlighterPane || sources.isEmpty())
        return;

    // SNAPSHOT BEFORE THE MODAL. exec() runs the event loop, so live ticks go on and a
    // context can in principle be reaped underneath it — nothing that survives exec()
    // may be a pointer into m_contexts. A rule list is a handful of small structs, so
    // copying every candidate's is cheaper than the alternative is safe.
    //
    // The rules are read off the source DOCUMENT and never off any pane state: the pane
    // holds one file's rules at a time and these are, by construction, the files it is
    // not bound to. That is persistFileSettings()' own rule, one seam over.
    QVector<CopyHighlightersDialog::Source> offer;
    QVector<QVector<HighlightRule>> rules;
    QVector<QTimeZone> zones;
    offer.reserve(sources.size());
    rules.reserve(sources.size());
    zones.reserve(sources.size());
    const QVector<HighlightRule> seeded = HighlighterSet::defaults().rules;
    for (DocumentContext *ctx : sources) {
        const QVector<HighlightRule> &r = ctx->doc->highlighters().rules;
        CopyHighlightersDialog::Source s;
        // updateTabTitles()' own fallback: a context with no view yet has no label.
        s.label = ctx->tabLabel.isEmpty() ? logSourceDisplayName(ctx->doc->path())
                                          : ctx->tabLabel;
        // logSourceDisplayPath(), NEVER doc->path(): a remote address can carry a
        // password, and this string goes on a tooltip.
        s.address = logSourceDisplayPath(ctx->doc->path());
        s.ruleCount = int(r.size());
        s.seeded = (r == seeded);
        offer.append(s);
        rules.append(r);
        zones.append(ctx->doc->displayZone());
    }

    const QString targetLabel = target->tabLabel.isEmpty()
        ? logSourceDisplayName(target->doc->path())
        : target->tabLabel;
    const int pick = CopyHighlightersDialog::chooseSource(
        offer, targetLabel, int(target->doc->highlighters().rules.size()), this);
    if (pick < 0 || pick >= rules.size())
        return; // cancelled: change nothing and say nothing
    // The world may have moved under the modal. Abandon silently rather than write one
    // log's rules onto whichever log is in front now.
    if (activeContext() != target)
        return;

    m_highlighterPane->adoptRules(rules.at(pick), zones.at(pick));
    // ...and nothing else. adoptRules() emits highlightersChanged(), which is already
    // wired to applyActiveHighlighters(): the digest's model-reset bracket, the
    // re-resolve, the viewport repaint, invalidateDensityRules(), updateTrayPresence()
    // and persistFileSettings() all follow, and no store's schema moves because nothing
    // new is being written — these are ordinary rules in the ordinary place.
}

// --- Highlight actions beyond colour (M19, SPEC.md §7, ARCHITECTURE.md §7.5) ------

void MainWindow::rebuildDigestFor(DocumentContext *ctx)
{
    if (!ctx || !ctx->digestModel)
        return;
    ctx->digestModel->beginFilterReset();
    ctx->doc->rebuildDigest();
    ctx->digestModel->endFilterReset();
}

bool MainWindow::isBeingRead(const DocumentContext *ctx) const
{
    // "Being looked at" is both halves: the right tab AND the window in front. A tab in
    // the foreground of a window behind three others is not being read.
    return ctx && ctx == activeContext() && isActiveWindow();
}

void MainWindow::handleAlerts(DocumentContext *ctx)
{
    if (!ctx || !ctx->live)
        return;
    const LiveController::BatchAlerts &batch = ctx->live->lastBatchAlerts();
    if (batch.tabMatches == 0 && batch.notifyMatches == 0)
        return;
    // A match in the log the user is already reading is not news; the rows are on
    // screen, in their rule's colours, and interrupting would be noise.
    if (isBeingRead(ctx))
        return;

    if (batch.tabMatches > 0 && !ctx->unseenMatch) {
        ctx->unseenMatch = true;
        updateTabTitles(ctx);
    }

    if (batch.notifyMatches > 0) {
        // Where the desktop offers no notification service, a Notify rule behaves as if
        // it carried Tab rather than being silently ignored — the pane has already said
        // so, and dropping the event entirely would be the one outcome the user cannot
        // tell from a broken rule.
        if (!m_tray) {
            if (!ctx->unseenMatch) {
                ctx->unseenMatch = true;
                updateTabTitles(ctx);
            }
            return;
        }
        const AlertPolicy::Decision d =
            ctx->alerts.recordBatch(m_alertClock.elapsed(), batch.notifyMatches);
        if (!d.notify)
            return;
        m_lastNotified = ctx;
        const QString title = logSourceDisplayName(ctx->doc->path());
        const QString body = d.count == 1
                                 ? tr("A highlight rule matched a new record.")
                                 : tr("%n matching records.", "", d.count);
        m_tray->showMessage(title, body, QSystemTrayIcon::Information);
    }
}

void MainWindow::clearUnseenMatch(DocumentContext *ctx)
{
    // Edge-triggered. Re-setting a tab's title relays out the whole bar, and this runs
    // from every activation event and every tab change — the same discipline the panes'
    // activityChanged uses, and for the same reason.
    if (!ctx || !ctx->unseenMatch || !isBeingRead(ctx))
        return;
    ctx->unseenMatch = false;
    updateTabTitles(ctx);
}

bool MainWindow::notificationsAvailable()
{
    // isSystemTrayAvailable() is false on a stock GNOME/Wayland session — no
    // StatusNotifierWatcher and no XEmbed tray — which is the reference desktop, so
    // this returning false is the ORDINARY answer there rather than an edge case.
    return QSystemTrayIcon::isSystemTrayAvailable() && QSystemTrayIcon::supportsMessages();
}

bool MainWindow::anyRuleWantsNotifications() const
{
    for (const auto &ctx : m_contexts)
        if (ctx->doc && ctx->doc->highlighters().anyEnabled(HighlightAction::Notify))
            return true;
    return false;
}

void MainWindow::updateTrayPresence()
{
    const bool wanted = notificationsAvailable() && anyRuleWantsNotifications();

    if (!wanted) {
        // Destroyed rather than merely hidden: an icon sitting in the user's tray for a
        // feature nothing is currently asking for is a claim on their desktop that
        // loftail has not earned.
        delete m_tray;
        m_tray = nullptr;
        m_lastNotified = nullptr;
        if (m_alertPump)
            m_alertPump->stop();
        return;
    }
    if (m_tray)
        return;

    m_tray = new QSystemTrayIcon(this);
    QIcon icon = windowIcon();
    if (icon.isNull())
        icon = style()->standardIcon(QStyle::SP_MessageBoxInformation);
    m_tray->setIcon(icon);
    m_tray->setToolTip(tr("loftail — a highlight rule is watching for matches"));
    connect(m_tray, &QSystemTrayIcon::messageClicked, this, [this] {
        // Raise the log the message was about. Qt gives a message no identity, so only
        // the most recent can be honoured — and the rate limiter makes that a
        // distinction without a difference.
        if (!m_lastNotified)
            return;
        for (DocumentView *v : std::as_const(m_lastNotified->views)) {
            if (const int index = m_tabs->indexOf(v); index >= 0) {
                m_tabs->setCurrentIndex(index);
                break;
            }
        }
        raise();
        activateWindow();
    });
    // showMessage() is a silent no-op on a hidden icon, so this show() is not
    // decoration — it is what makes the whole action work.
    m_tray->show();

    if (!m_alertClock.isValid())
        m_alertClock.start();
    if (!m_alertPump) {
        m_alertPump = new QTimer(this);
        m_alertPump->setInterval(5000);
        connect(m_alertPump, &QTimer::timeout, this, [this] {
            if (!m_tray)
                return;
            for (auto &ctx : m_contexts) {
                if (ctx->alerts.pending() <= 0 || isBeingRead(ctx.get()))
                    continue;
                const AlertPolicy::Decision d = ctx->alerts.poll(m_alertClock.elapsed());
                if (!d.notify)
                    continue;
                m_lastNotified = ctx.get();
                m_tray->showMessage(logSourceDisplayName(ctx->doc->path()),
                                    tr("%n matching records.", "", d.count),
                                    QSystemTrayIcon::Information);
            }
        });
    }
    m_alertPump->start();
}

void MainWindow::onRunSelected(int runIndex)
{
    DocumentContext *ctx = activeContext();
    if (!ctx)
        return;
    Document *doc = ctx->doc.get();

    // Every row travels as an ordinal, "All runs" as -1, and whether the pick also ARMS
    // the follow mode is decided in Document::selectRun() from whether it named the run
    // that is last (§3a) — never here, so that this pane and the record menu cannot come
    // to mean different things by the same gesture.
    doc->selectRun(runIndex);
    // The user PINNING a run, or letting go of one, is a choice about this log and is
    // remembered as one. Here and not in applyFiltersFor() below, which
    // followLastRunIfMoved() reaches on every ingest tick of a restarting log.
    persistFileSettings(ctx);
    // No anchor: every view is positioned explicitly at the end of this function, so
    // anchoring first would measure a wrapped selection and scroll to a place the very
    // next statement overwrites — one wasted pass and one visible jump.
    applyFiltersFor(ctx, KeepPosition::No);
    if (m_runPane)
        m_runPane->refresh();

    // In "seconds from run start" the two panes' time bounds are counted from the
    // SELECTED run's baseline (AxisEditor::secondsBaseMs), because a bound has to name
    // one instant and that is the run whose records are on screen. So moving the
    // selection moves what those digits mean, exactly as a display-mode change does —
    // and this re-renders them to keep naming the instant they named before. A no-op in
    // every other display mode, where the baseline is not consulted at all.
    if (m_filterPane)
        m_filterPane->refreshTimeBounds();
    if (m_highlighterPane)
        m_highlighterPane->refreshTimeBounds();

    // EVERY choice in this pane opens at the END of what it selects — a run or "All
    // runs" alike (§3a): a run is picked because of how it went, and what went
    // wrong is the last thing in it, since a crash writes its stack and stops. Opening
    // at the first record put the one part nobody is looking for on screen and left the
    // reader scrolling the whole run to reach the part they are.
    //
    // The last record is SELECTED and not merely scrolled to, so the reader lands on the
    // record they came for and walks back up from it with the keyboard — and it is the
    // same gesture for both, because "what happened at the end" is the same question
    // whichever of them was picked.
    //
    // What still differs is only what the end is worth afterwards. The newest run (or
    // "all runs") is still being written, so it FOLLOWS: the end moves and the view goes
    // with it. A finished run has a fixed end and nothing is ever appended to it, so
    // follow is left to the view's own rule (at the bottom = following) rather than
    // forced — there is nothing there for it to follow.
    const bool isLive = runIndex < 0 || runIndex == doc->lastRunIndex();
    for (DocumentView *v : std::as_const(ctx->views)) {
        LogView *log = v->logView();
        log->setCurrentRecord(log->recordCount() - 1);
        if (isLive)
            log->followTail(); // ...and stay on the end as it moves
    }
}

void MainWindow::followLastRunIfMoved(DocumentContext *ctx)
{
    if (!ctx || !ctx->doc->retargetLastRun())
        return;

    applyFiltersFor(ctx, KeepPosition::No);
    // Rebuilt, unlike on an explicit run switch: the digest is bounded by the selected
    // run, and here the run changed under a strip nobody asked to change — its rows
    // would go on being read as this run's matches while describing the previous one.
    rebuildDigestFor(ctx);

    // The panes describe the ACTIVE document only (as everywhere else on the ingest
    // path): a background log starting a new run must not repaint the pane the user is
    // reading. Its own pane state is rebuilt when its tab is next selected.
    if (ctx == activeContext()) {
        if (m_runPane)
            m_runPane->refresh();
        // "Seconds from run start" is counted from the SELECTED run, and the selected
        // run just moved — exactly the case onRunSelected() re-renders these for.
        if (m_filterPane)
            m_filterPane->refreshTimeBounds();
        if (m_highlighterPane)
            m_highlighterPane->refreshTimeBounds();
    }

    // The follow state is left alone rather than re-attached, exactly as after a
    // rotation (rescanned) — which is the same event from the view's side: every row
    // it held was replaced. A reader who had scrolled back stays detached.
    for (DocumentView *v : std::as_const(ctx->views)) {
        if (v->logView()->following())
            v->logView()->followTail();
    }
}

void MainWindow::updateModelTheme()
{
    const bool dark = palette().base().color().lightness() < palette().text().color().lightness();
    for (auto &ctx : m_contexts) {
        if (!ctx->model || dark == ctx->model->darkTheme())
            continue;
        ctx->model->setDarkTheme(dark);
        if (ctx->digestModel)
            ctx->digestModel->setDarkTheme(dark); // the strip paints rule colours too
        for (DocumentView *v : std::as_const(ctx->views)) {
            v->logView()->viewport()->update();
            v->digestView()->viewport()->update();
        }
    }
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)
        updateModelTheme();
    // Raising the window is the other half of "being looked at" (M19): a marked tab
    // that was already current must lose its mark when loftail comes to the front, not
    // only when the user clicks another tab and back.
    if (event->type() == QEvent::ActivationChange && isActiveWindow())
        clearUnseenMatch(activeContext());
}

void MainWindow::jumpToTime()
{
    LogView *view = activeLogView();
    LogModel *model = activeModel();
    Document *doc = activeDocument();
    if (!view || !model || !doc)
        return;
    // Every refusal goes to the TRANSIENT channel and never to m_statusLabel, which
    // updateStatus() rewrites from the active document on every ingest tick.
    constexpr int kNoticeMs = 5000;
    if (doc->format().dateGroup < 0) {
        statusBar()->showMessage(
            tr("This log's format has no timestamp, so there is no time to go to."),
            kNoticeMs);
        return;
    }
    const RecordIndex &rows = model->viewGeometry();
    const int last = lastTimestampedViewRow(rows);
    if (last < 0) {
        statusBar()->showMessage(tr("No record in view carries a time to go to."), kNoticeMs);
        return;
    }

    // Pre-filled with where the reader IS: the selected record's time, else the first
    // timestamped row in view. A jump is usually a correction of a few minutes, and
    // digits that start from the log's own date need only the tail edited.
    qint64 initial = Record::kNoTimestamp;
    const int current = view->currentRecord();
    if (current >= 0 && current < rows.recordCount())
        initial = rows.records.at(current).timestamp;
    if (initial == Record::kNoTimestamp)
        initial = rows.records.at(firstViewRowAtOrAfter(rows, std::numeric_limits<qint64>::min()))
                      .timestamp;

    JumpToTimeDialog::Terms terms;
    terms.zone = doc->displayZone();
    terms.mode = doc->timeDisplay();
    terms.baseMs = TimeTerms::secondsBaseMs(*doc);
    terms.hasMillis = doc->format().impliedDateFormat.hasMillis;
    // The dialog runs the event loop: nothing held across it may be trusted afterwards.
    // The view and the document are re-fetched, and the answer is in instants, which
    // mean the same thing whatever moved.
    const QPointer<LogView> asked = view;
    const std::optional<qint64> target = JumpToTimeDialog::ask(terms, initial, this);
    if (!target || !asked || asked != activeLogView())
        return;
    model = activeModel();
    if (!model)
        return;
    const RecordIndex &now = model->viewGeometry();
    int row = firstViewRowAtOrAfter(now, *target);
    if (row < 0) {
        row = lastTimestampedViewRow(now);
        if (row < 0)
            return;
        statusBar()->showMessage(
            tr("Nothing in view is at or after that time; showing the last record that is "
               "earlier."),
            kNoticeMs);
    }
    asked->jumpToRecord(row);
    asked->setFocus();
}

void MainWindow::runFind(bool forward, bool fromStart)
{
    // Find runs over the view whose bar asked for it. Focusing that bar already made
    // its view active, so the active view IS the requesting one.
    // The page in front decides what is searched. FIRST, above everything, because the
    // log view below is still bound while an editor page is current — searching it would
    // move the cursor in a tab the reader is not looking at and report into its hidden
    // bar.
    if (ConfigView *editor = activeConfigView()) {
        editor->runFind(forward, fromStart);
        return;
    }

    LogView *logView = activeLogView();
    LogModel *model = activeModel();
    FindBar *findBar = m_activeView ? m_activeView->findBar() : nullptr;
    if (!logView || !model || !findBar)
        return;

    // The bar goes on screen BEFORE anything is written into it. Every branch below —
    // `no search text`, `bad regex`, `no records`, `no match` and the match report
    // itself — answers into the bar's own label, and F3 can be pressed with the bar
    // closed (the shortcut is a window action, and Escape closes the bar without
    // touching the query): without this, a search runs, the cursor moves, the table
    // re-arms its marks, and the sentence explaining all of it is written to a widget
    // nobody can see (SPEC.md §5).
    //
    // reveal() and NOT activate(): activate() opens by clearing the status, so calling
    // it here would wipe the very report this exists to show, and it selects the query
    // for replacement, which on an already-open bar would arm the reader's next
    // keystroke to delete the text they are stepping through. reveal() is a no-op on an
    // open bar, so the focus a `no match` or a successful find leaves inside the bar
    // stays exactly where it was.
    // Land the debt a coalesced query edit leaves (FindBar.cpp): while the debounce is
    // engaged there may be a search owed to text already in the box, and it is a
    // `fromStart` one. F3 is the route that cannot cancel it for itself — the shortcut is
    // a window action that arrives here directly rather than through the bar — so an
    // uncancelled edit would fire 150 ms later and throw the reader back to the first
    // match. A search made THROUGH the bar has already cancelled its own, so this is a
    // no-op on every other path.
    findBar->cancelPendingSearch();
    findBar->reveal();
    // Every branch below either fails the standing query or does not, and the field's
    // red is the only place a failure is now said (SPEC.md §5) — so it is cleared once,
    // here, and set by the two branches that fail. Cleared at the TOP rather than per
    // branch, because the ones that succeed are the ones that would forget.
    findBar->setQueryFailed(false);

    const QString pattern = findBar->pattern();
    if (pattern.isEmpty()) {
        // Which of the two empty-query cases this is, is exactly `fromStart`. It is true
        // only when the query itself changed (typing, or a Regex/Case toggle), where the
        // reader has just deleted their own text and being told about it is a nag; it is
        // false for every deliberate navigation — F3, Shift+F3, Enter in the box, the two
        // arrow buttons — where the gesture asked a question and used to get silence.
        findBar->setStatus(fromStart ? QString() : tr("no search text"));
        logView->clearFindMatcher(); // an empty query marks everything, which marks nothing
        return;
    }

    // Find over the message column of the CURRENTLY-VISIBLE rows (the filtered
    // subset when a filter is active), reusing the filter's text matcher (SPEC.md
    // §5). Changes no filter state — it only moves the selection.
    TextMatcher matcher;
    matcher.set(pattern, findBar->regex(),
                findBar->caseSensitive() ? Qt::CaseSensitive : Qt::CaseInsensitive);
    if (!matcher.isValid()) {
        findBar->setStatus(tr("bad regex"));
        findBar->setQueryFailed(true); // the query is the thing that is wrong
        logView->clearFindMatcher();
        return;
    }

    const int count = model->rowCount();
    if (count == 0) {
        findBar->setStatus(tr("no records"));
        logView->clearFindMatcher();
        return;
    }

    // Search every visible column's text so Find matches anything on screen, but
    // fall back to a message-only scan when the format defines no columns. The predicate
    // itself is LogModel's, because the density strip's find lane runs the same one over
    // the whole view — a strip marking rows this search would not land on would be worse
    // than a strip with no find lane at all.
    auto rowMatches = [model, &matcher](int row) {
        return model->rowMatchesText(row, matcher);
    };

    const int from = fromStart ? -1 : logView->currentRecord();
    const int hit = Find::search(count, from, forward, /*wrap=*/true, rowMatches);
    if (hit < 0) {
        // The failure is told by the query field going red, and the label keeps the one
        // job it now has in every branch: how many there are. Nothing matched anywhere,
        // so that count is exactly 0 — `0 of 0` in the same wording a hit gets, rather
        // than a sentence the reader has to read to learn a number.
        findBar->setQueryFailed(true);
        findBar->setStatus(FindBar::describeNoMatch());
        logView->clearFindMatcher(); // nothing matched, so there is nothing to point at
        return;
    }
    logView->setCurrentRecord(hit);
    // Mark what matched, in the table this search ran over (SPEC.md §5). The MATCHER is
    // handed over, not a list of positions: the view re-runs it over the cells it paints
    // anyway, so the marks cost nothing off screen and survive every repaint
    // (ARCHITECTURE.md §7.1.4). The same object the search just used, so a mark can
    // never disagree with a hit about the regex or the case option.
    logView->setFindMatcher(matcher);

    // The search wraps (SPEC.md §5), and a wrap that says nothing is a teleport: F3 at
    // the last match jumps to the top and the reader has no way to tell it apart from
    // an ordinary step. Forward, the walk starts one row PAST the cursor and backward
    // one row before it, so landing at or behind it is exactly a wrap — and a search
    // that started from the end (from < 0) never wrapped.
    const bool wrapped = from >= 0 && (forward ? hit <= from : hit >= from);

    // Where this match sits among the others. Bounded (ARCHITECTURE.md §7.1.3): the
    // count decodes every visible record's text, so on a log too big to count in the
    // moment the total is a floor ("47+") and, when the match itself lies past where
    // counting stopped, there is no position to give and the bar just says it found one.
    const Find::Tally t = Find::tally(count, hit, kFindTallyRows, kFindTallyMs, rowMatches);
    // The wording lives on FindBar, shared with the config editor's own bar, so the two
    // cannot come to describe one gesture in two vocabularies.
    const QString status = FindBar::describeMatch(t.index, t.total, t.complete, wrapped, forward);
    findBar->setStatus(status); // the bar's own label: focus stays in it for the next F3
}

void MainWindow::highlightFind()
{
    // The button only exists on a log view's bar and pressing it made that view active,
    // so the active view IS the requesting one — the same reasoning runFind() opens with.
    FindBar *findBar = m_activeView ? m_activeView->findBar() : nullptr;
    if (!findBar || !m_highlighterPane || !activeDocument())
        return;

    // Every branch below answers into the bar's own label, for the reason runFind()'s do:
    // it is the surface this gesture was made on, and the window's status label is
    // rewritten from the active document on every ingest tick. Nothing needs revealing —
    // the button cannot be pressed on a bar that is not already on screen.
    const QString pattern = findBar->pattern();
    if (pattern.isEmpty()) {
        // The same sentence an F3 with an empty box gets, deliberately: this is a
        // deliberate gesture that asked a question, which is exactly runFind()'s rule for
        // when the empty query is worth mentioning rather than a nag.
        findBar->setStatus(tr("no search text"));
        return;
    }

    // The message-text axis and nothing else — the one-axis shape the record menu's
    // rules take (SPEC.md §7). The matcher is configured from the SAME three things the
    // search reads off this bar (the query, Regex, Case), so the rule colours exactly
    // the records the search was walking; build it from anything else and a rule can
    // come to disagree with the search that produced it.
    MatchCriteria criteria;
    criteria.text.enabled = true;
    criteria.text.matcher.set(pattern, findBar->regex(),
                              findBar->caseSensitive() ? Qt::CaseSensitive
                                                       : Qt::CaseInsensitive);
    if (!criteria.text.matcher.isValid()) {
        findBar->setStatus(tr("bad regex"));
        return;
    }

    // Appended and selected, in the first palette slot no rule is using — addRule's own
    // contract, shared with the record menu, so two rules made this way are told apart at
    // a glance and neither takes precedence from a rule the user placed deliberately.
    //
    // The Highlighters dock is deliberately NOT raised, exactly as the record menu does
    // not raise it: the log recolours under the reader on the spot, which is the answer
    // to the gesture, and the dock's own marker says the rules are now theirs. Stealing
    // the pane tab the reader had chosen to leave in front would be a second, unasked-for
    // thing to undo.
    m_highlighterPane->addRule(criteria);
    findBar->setStatus(tr("highlight rule added"));
}

void MainWindow::updateStatus()
{
    if (ConfigView *editor = activeConfigView()) {
        // The page in front is a config file, so the status line describes THAT rather
        // than the log still bound behind it. Above the document branch, because
        // activeDocument() is deliberately still non-null here.
        QString text = editor->displayName();
        if (!editor->fileExisted())
            text = tr("%1 — new file").arg(text);
        if (editor->isModified())
            text = tr("%1 — unsaved changes").arg(text);
        m_statusLabel->setText(text);
        return;
    }

    Document *doc = activeDocument();
    if (!doc) {
        m_statusLabel->setText(tr("No file open"));
        return;
    }
    if (doc->isWaiting()) {
        // A record count for a log that is not there would be an honest zero and a
        // useless one. Say what is actually going on instead (SPEC.md §3).
        QString text = doc->waitReason();
        if (const DocumentContext *ctx = activeContext();
            ctx && !ctx->sourceStatus.isEmpty() && ctx->sourceStatus != text) {
            // Not when they are the same sentence, which for a spooled document is the
            // ordinary case rather than a coincidence: both come from sourceStatusText()
            // over the same fetcher. Every remote open would otherwise read
            // "Connecting…  |  Connecting…".
            text += QStringLiteral("  |  ") + ctx->sourceStatus;
        }
        m_statusLabel->setText(text);
        return;
    }

    const int total = int(doc->index().records.size());
    // Filtered/total counts (SPEC.md §5, §6): show the shown-vs-total pair only
    // when a filter narrows the view, otherwise a plain record count.
    QString text;
    const DocumentContext *active = activeContext();
    if (active && active->indexing) {
        // The scan holds its records until it ends (§7.2), so `total` is a standing
        // zero here and "0 records" would read as an empty log. Say what is actually
        // happening — and fall through to the source/format notes below, so an
        // archive still reports that it is expanding.
        text = tr("%1  |  indexing %2%")
                   .arg(logSourceDisplayName(doc->path()))
                   .arg(active->progressPercent);
    } else if (doc->filters().anyActive()) {
        text = tr("%1  |  %2 of %3 records shown")
                   .arg(logSourceDisplayName(doc->path()))
                   .arg(doc->filtered().recordCount())
                   .arg(total);
        // With filter context on, "shown" counts the neighbours too. Say how many, or
        // the pair reads as a filter that matched far more than it did (SPEC.md §6).
        if (const int ctx = doc->filtered().contextCount(); ctx > 0)
            text += tr(" (%1 as context)").arg(ctx);
    } else {
        text = tr("%1  |  %2 records")
                   .arg(logSourceDisplayName(doc->path()))
                   .arg(total);
    }

    // What the source is doing, when it is doing anything worth mentioning: expanding
    // an archive, priming a remote log, or having failed at either. Appended rather
    // than replacing, so the record count stays visible throughout.
    if (const DocumentContext *ctx = activeContext()) {
        if (!ctx->sourceStatus.isEmpty())
            text += QStringLiteral("  |  ") + ctx->sourceStatus;
        // A log that arrived while being waited for, whose remembered pattern did not
        // fit it. Separate from sourceStatus so a fetcher's progress cannot erase it.
        if (!ctx->formatNotice.isEmpty())
            text += QStringLiteral("  |  ") + ctx->formatNotice;
    }

    m_statusLabel->setText(text);
}

void MainWindow::buildTimeDisplayMenu()
{
    // Parented to the window, NOT to a context menu: showColumnMenu builds its QMenu
    // on the stack per invocation, so this one is borrowed and must outlive it. The
    // actions being window children is also what lets tests findChild them without
    // opening a modal menu (precedent: newViewAction).
    m_timeDisplayMenu = new QMenu(tr("&Timestamp Format"), this);
    m_timeDisplayMenu->setObjectName(QStringLiteral("timeDisplayMenu"));
    auto *group = new QActionGroup(this);

    struct Item
    {
        TimeDisplay mode;
        const char *text;
        const char *name;
    };
    // QT_TR_NOOP marks the text for extraction where it is WRITTEN, since the tr() that
    // actually translates it is in the loop below and sees only `item.text`. This is the
    // one menu in the window built from a table rather than from a run of addAction
    // calls, and therefore the one a sweep for translatable strings walks straight past.
    // The object names beside them are the test contract and stay untranslated.
    static constexpr Item kItems[] = {
        { TimeDisplay::AsWritten,    QT_TR_NOOP("As &Written in the File"),
          "timeDisplayAsWrittenAction" },
        { TimeDisplay::LocalTime,    QT_TR_NOOP("&Local Time"), "timeDisplayLocalAction" },
        { TimeDisplay::Utc,          QT_TR_NOOP("&UTC"),        "timeDisplayUtcAction" },
        { TimeDisplay::EpochSeconds, QT_TR_NOOP("&Seconds"),    "timeDisplaySecondsAction" },
        { TimeDisplay::RunSeconds,   QT_TR_NOOP("Seconds from &Run Start"),
          "timeDisplayRunSecondsAction" },
        { TimeDisplay::SincePrevious, QT_TR_NOOP("Seconds Since &Previous Record"),
          "timeDisplaySincePreviousAction" },
    };
    for (const Item &item : kItems) {
        QAction *a = m_timeDisplayMenu->addAction(tr(item.text));
        a->setObjectName(QLatin1String(item.name));
        a->setCheckable(true);
        group->addAction(a);
        m_timeDisplayActions[int(item.mode)] = a;
        const TimeDisplay mode = item.mode;
        connect(a, &QAction::triggered, this, [this, mode]() { setTimeDisplay(mode); });
    }
    m_timeDisplayActions[int(TimeDisplay::AsWritten)]->setChecked(true);

    // The FORMAT the wall-clock modes render in, a second exclusive group in the same
    // submenu rather than a submenu of its own: it qualifies the first three entries
    // above, and a reader choosing "Local Time" is looking right at it. Built from a
    // table for the same translation reason as kItems.
    m_timeDisplayMenu->addSeparator();
    auto *styleGroup = new QActionGroup(this);
    struct StyleItem
    {
        DateStyle style;
        const char *text;
        const char *name;
    };
    static constexpr StyleItem kStyles[] = {
        { DateStyle::AsInFile, QT_TR_NOOP("Dates as in the &File"),
          "dateStyleAsInFileAction" },
        { DateStyle::Locale,   QT_TR_NOOP("Dates in the System L&ocale"),
          "dateStyleLocaleAction" },
    };
    for (const StyleItem &item : kStyles) {
        QAction *a = m_timeDisplayMenu->addAction(tr(item.text));
        a->setObjectName(QLatin1String(item.name));
        a->setCheckable(true);
        styleGroup->addAction(a);
        m_dateStyleActions[int(item.style)] = a;
        const DateStyle style = item.style;
        connect(a, &QAction::triggered, this, [this, style]() { setDateStyle(style); });
    }
    m_dateStyleActions[int(DateStyle::AsInFile)]->setChecked(true);
}

void MainWindow::setTimeDisplay(TimeDisplay mode)
{
    DocumentContext *ctx = activeContext();
    if (!ctx || ctx->settings.timeDisplay == mode)
        return;
    // Through applySettings, exactly like Preferences: that is what puts
    // the choice in the settings tree, so it survives a restart.
    FormatSettings s = ctx->settings;
    s.timeDisplay = mode;
    applySettings(s);
}

void MainWindow::setDateStyle(DateStyle style)
{
    DocumentContext *ctx = activeContext();
    if (!ctx || ctx->settings.dateStyle == style)
        return;
    FormatSettings s = ctx->settings;
    s.dateStyle = style;
    applySettings(s);
}

void MainWindow::updateTimeDisplayActions()
{
    if (!m_timeDisplayMenu)
        return;
    DocumentContext *ctx = activeContext();
    // With no file open the menu is unreachable anyway; leave it on the default so a
    // fresh open starts from a sane checkmark.
    const TimeDisplay mode = ctx ? ctx->settings.timeDisplay : TimeDisplay::AsWritten;
    if (QAction *a = m_timeDisplayActions[int(mode)])
        a->setChecked(true);
    const DateStyle style = ctx ? ctx->settings.dateStyle : DateStyle::AsInFile;
    if (QAction *a = m_dateStyleActions[int(style)])
        a->setChecked(true);
    // A seconds mode renders a number, not a date, so the style has nothing to act on
    // there. Greyed rather than hidden, so the submenu does not change shape under the
    // reader; these carry no shortcut, so a disabled action swallows nothing.
    const bool rendersDate = mode == TimeDisplay::AsWritten || mode == TimeDisplay::LocalTime
                          || mode == TimeDisplay::Utc;
    for (QAction *a : m_dateStyleActions)
        if (a)
            a->setEnabled(rendersDate);
}

// The two width commands on the column header menu (SPEC.md §5). Window-owned actions
// with object names, exactly like the timestamp submenu above and for the same two
// reasons: showColumnMenu builds its menu on the stack per invocation, and a test can
// then reach them without opening a modal menu.
//
// They act on the ACTIVE view rather than on a header remembered from the click, on the
// same argument the record menu makes: a right-click can only land in the visible tab.
void MainWindow::buildColumnWidthActions()
{
    m_fitColumnsAction = new QAction(tr("&Fit to Contents"), this);
    m_fitColumnsAction->setObjectName(QStringLiteral("fitColumnsAction"));
    connect(m_fitColumnsAction, &QAction::triggered, this, [this]() {
        if (m_activeView)
            m_activeView->logView()->fitColumnsToContents();
    });

    m_resetColumnWidthsAction = new QAction(tr("&Reset Widths"), this);
    m_resetColumnWidthsAction->setObjectName(QStringLiteral("resetColumnWidthsAction"));
    connect(m_resetColumnWidthsAction, &QAction::triggered, this, [this]() {
        if (m_activeView)
            m_activeView->logView()->resetColumnWidths();
    });
}

void MainWindow::showColumnMenu(const QPoint &pos)
{
    // The menu belongs to the header that asked for it, which may be any view's.
    auto *header = qobject_cast<QHeaderView *>(sender());
    LogModel *model = activeModel();
    if (!header || !model)
        return;
    QMenu menu(this);

    // Right-clicking the TIMESTAMP column also offers its display mode (SPEC.md §4).
    // A submenu rather than five more inline entries: the column toggles below are
    // independent checkboxes and these are an exclusive radio group, and flattened
    // together they would read as ten equivalent checkmarks. A click past the last
    // section gives -1 and simply yields the plain column menu.
    const int logical = header->logicalIndexAt(pos);
    const Document *doc = activeDocument();
    if (doc && logical >= 0 && logical < doc->format().fields.size()
        && doc->format().fields.at(logical).role == FieldRole::Date) {
        updateTimeDisplayActions();
        menu.addMenu(m_timeDisplayMenu); // borrowed; addMenu does not take ownership
        menu.addSeparator();
    }

    // Widths above the visibility list, and separated from it: one pair acts on every
    // column at once, the list acts on one column each, and run together they would read
    // as two more entries of the same kind.
    menu.addAction(m_fitColumnsAction);
    menu.addAction(m_resetColumnWidthsAction);
    menu.addSeparator();

    menu.addSection(tr("Columns"));
    for (int c = 0; c < model->columnCount(); ++c) {
        const QString name = model->headerData(c, Qt::Horizontal).toString();
        QAction *a = menu.addAction(name);
        a->setCheckable(true);
        a->setChecked(!header->isSectionHidden(c));
        connect(a, &QAction::toggled, this, [header, c](bool visible) {
            header->setSectionHidden(c, !visible);
        });
    }
    menu.exec(header->mapToGlobal(pos));
}

// --- The record context menu (SPEC.md §5) ----------------------------------
//
// Right-clicking a record turns that record's own field values into filter and
// highlight criteria. Every item is a `MatchCriteria` the panes already build and
// persist (M10) — the menu is an input method for them, not a second filtering
// system, which is what keeps presets, session restore and portability across a
// re-index applying to it with no work of its own.
//
// Two rules hold the design together. Items are OMITTED, never greyed, when the
// record or the format cannot speak for that axis. And every edit goes through the
// panes, so what the menu did is visible in the ticks — there is no undo stack, and
// the pane IS the undo.

void MainWindow::buildRecordMenu(QMenu *menu, DocumentView *view, int viewRow, int column)
{
    if (!menu || !view)
        return;
    // A right-click can only land in the visible tab, so the clicked view is the
    // active one and the panes below are bound to its file. Refuse rather than edit
    // some other file's filters if that ever stops being true (invariant #7).
    if (view != m_activeView)
        return;
    DocumentContext *ctx = view->context();
    if (!ctx || !ctx->doc)
        return;

    const Document *doc = ctx->doc.get();
    const int src = doc->filtered().sourceRow(viewRow);
    if (src < 0 || src >= doc->index().records.size())
        return;

    const Record    &rec = doc->index().records.at(src);
    const LogFormat &fmt = doc->format();
    const QString subsystem = doc->index().loggers.name(rec.loggerId);
    const QString thread = doc->index().threads.name(rec.threadId);
    const Priority prio = rec.priorityEnum();

    // An axis is offered only when THIS record can speak for it. An unparsed
    // plain-text line has no subsystem, thread, level or timestamp (SPEC.md §4), and
    // a pattern without %t or %d has none for any record (§6).
    const bool hasSubsystem = fmt.loggerGroup > 0 && !subsystem.isEmpty();
    const bool hasThread = fmt.threadGroup > 0 && !thread.isEmpty();
    const bool hasPriority = prio != Priority::Unknown;
    const bool hasTime = fmt.dateGroup > 0 && rec.timestamp != Record::kNoTimestamp;

    // The message's FIRST line, read through the very function the message-text axis
    // matches against (Document::messageText), so a rule built from it is guaranteed
    // to match the record it was made from. The first line only: the axis is a
    // substring match over the whole message, so it still matches a multi-line record,
    // and a stack trace's twenty lines are not a pattern anybody would edit. An
    // unparsed line has no %m, and messageText() answers its whole text, which the
    // axis searches too — so it is offered there as well.
    QString message = doc->messageText(rec);
    if (const qsizetype nl = message.indexOf(QLatin1Char('\n')); nl >= 0)
        message.truncate(nl);
    while (!message.isEmpty() && message.back().isSpace())
        message.chop(1);
    const bool hasMessage = !message.isEmpty();

    // A multi-record selection contributes exactly one item: the two bounds it
    // already names. Everything else reads the record that was clicked, because the
    // union of five records' subsystems is not a gesture anyone means.
    qint64 selLo = 0;
    qint64 selHi = 0;
    int    selTimed = 0;
    for (const QModelIndex &i : view->logView()->selectionModel()->selectedRows(0)) {
        const int s = doc->filtered().sourceRow(i.row());
        if (s < 0 || s >= doc->index().records.size())
            continue;
        const qint64 ts = doc->index().records.at(s).timestamp;
        if (ts == Record::kNoTimestamp)
            continue;
        selLo = selTimed ? qMin(selLo, ts) : ts;
        selHi = selTimed ? qMax(selHi, ts) : ts;
        ++selTimed;
    }
    const bool hasSelectedRange = fmt.dateGroup > 0 && selTimed > 1 && selLo < selHi;

    // Which axis the clicked column names leads the menu. The CONTENTS do not depend
    // on the column: a menu whose items move is learnable, one whose items appear and
    // disappear with the column is not.
    enum class Axis { Subsystem, Thread, Priority, Time, Message };
    QVector<Axis> order{Axis::Subsystem, Axis::Thread, Axis::Priority, Axis::Time,
                        Axis::Message};
    if (column >= 0 && column < fmt.fields.size()) {
        std::optional<Axis> clicked;
        switch (fmt.fields.at(column).role) {
        case FieldRole::Logger:   clicked = Axis::Subsystem; break;
        case FieldRole::Thread:   clicked = Axis::Thread; break;
        case FieldRole::Priority: clicked = Axis::Priority; break;
        case FieldRole::Date:     clicked = Axis::Time; break;
        case FieldRole::Message:  clicked = Axis::Message; break;
        default: break;
        }
        if (clicked) {
            order.removeAll(*clicked);
            order.prepend(*clicked);
        }
    }

    // Sections are added on first use so a record with nothing to offer produces an
    // empty menu the caller can decline to pop up, rather than two bare headings.
    bool filterSection = false;
    bool highlightSection = false;
    auto add = [this, menu](const QString &text, const char *name, auto &&fn) {
        QAction *act = menu->addAction(text);
        act->setObjectName(QLatin1String(name));
        connect(act, &QAction::triggered, this, fn);
    };

    for (Axis axis : order) {
        auto section = [&] {
            if (!filterSection) {
                menu->addSection(tr("Filter"));
                filterSection = true;
            }
        };
        switch (axis) {
        case Axis::Subsystem:
            if (!hasSubsystem)
                break;
            section();
            add(tr("Show Only Subsystem \"%1\"").arg(subsystem),
                "recordShowOnlySubsystem", [this, subsystem] {
                    m_filterPane->showOnlyValue(ValueAxis::Subsystem, subsystem);
                });
            add(tr("Hide Subsystem \"%1\"").arg(subsystem),
                "recordHideSubsystem", [this, subsystem] {
                    m_filterPane->hideValue(ValueAxis::Subsystem, subsystem);
                });
            break;
        case Axis::Thread:
            if (!hasThread)
                break;
            section();
            add(tr("Show Only Thread \"%1\"").arg(thread),
                "recordShowOnlyThread", [this, thread] {
                    m_filterPane->showOnlyValue(ValueAxis::Thread, thread);
                });
            add(tr("Hide Thread \"%1\"").arg(thread),
                "recordHideThread", [this, thread] {
                    m_filterPane->hideValue(ValueAxis::Thread, thread);
                });
            break;
        case Axis::Priority:
            if (!hasPriority)
                break;
            section();
            // The record's own level as the MINIMUM, which is the only shape the
            // priority axis has (SPEC.md §6): "at least this bad".
            add(tr("Show %1 and Above").arg(QString(priorityName(prio))),
                "recordPriorityFloor",
                [this, prio] { m_filterPane->setMinimumPriority(prio); });
            break;
        case Axis::Time:
            if (!hasTime && !hasSelectedRange)
                break;
            section();
            if (hasTime) {
                const qint64 ts = rec.timestamp;
                add(tr("Start Time Range Here"), "recordTimeStart",
                    [this, ts] { m_filterPane->setTimeBound(TimeBound::Start, ts); });
                add(tr("End Time Range Here"), "recordTimeEnd",
                    [this, ts] { m_filterPane->setTimeBound(TimeBound::End, ts); });
            }
            if (hasSelectedRange) {
                add(tr("Filter to Selected Time Range"), "recordTimeRange",
                    [this, selLo, selHi] { m_filterPane->setTimeRange(selLo, selHi); });
            }
            break;
        case Axis::Message:
            break; // highlight only; the Filters pane's message axis is a typed search
        }
    }

    // Highlighting takes the same values and does the opposite with them: a one-axis
    // rule, appended so existing rules keep their precedence (SPEC.md §7).
    auto highlight = [&](const QString &text, const char *name, const MatchCriteria &c) {
        if (!highlightSection) {
            menu->addSection(tr("Highlight"));
            highlightSection = true;
        }
        add(text, name, [this, c] { m_highlighterPane->addRule(c); });
    };
    for (Axis axis : order) {
        switch (axis) {
        case Axis::Subsystem: {
            if (!hasSubsystem)
                break;
            MatchCriteria c;
            c.loggerEnabled = true;
            c.loggerNames = QStringList{subsystem};
            c.loggerCoversAll = false;
            c.loggerRestrictive = true; // these names exactly, whatever turns up later
            highlight(tr("Highlight This Subsystem"), "recordHighlightSubsystem", c);
            break;
        }
        case Axis::Thread: {
            if (!hasThread)
                break;
            MatchCriteria c;
            c.threadEnabled = true;
            c.threadNames = QStringList{thread};
            c.threadCoversAll = false;
            c.threadRestrictive = true;
            highlight(tr("Highlight This Thread"), "recordHighlightThread", c);
            break;
        }
        case Axis::Priority: {
            if (!hasPriority)
                break;
            MatchCriteria c;
            c.priorityEnabled = true;
            c.minPriority = prio;
            highlight(tr("Highlight %1 and Above").arg(QString(priorityName(prio))),
                      "recordHighlightPriority", c);
            break;
        }
        case Axis::Time:
            break; // one record names one instant, and a rule needs two bounds
        case Axis::Message: {
            if (!hasMessage)
                break;
            // Plain text, case-sensitive: the literal line, nothing to escape, and
            // editable in the pane like any typed text rule.
            MatchCriteria c;
            c.text.enabled = true;
            c.text.matcher.set(message, false, Qt::CaseSensitive);
            highlight(tr("Highlight This Message"), "recordHighlightMessage", c);
            break;
        }
        }
    }

    // The clipboard actions live here too — a record menu is where people look for
    // them, and these are the window's own, so the shortcuts stay visible beside them.
    if (filterSection || highlightSection)
        menu->addSeparator();
    if (m_copyAction && m_copyColumnsAction && m_copyMessageAction) {
        menu->addAction(m_copyAction);
        menu->addAction(m_copyColumnsAction);
        menu->addAction(m_copyMessageAction);
    }
    // The whole of the CLICKED record in a window of its own (SPEC.md §5): offered for
    // every record, not only one the table cut short, because a line too long for its
    // column is the commoner case and the table has no other way to show it at once.
    // The view and the row are taken now; the action fires after the menu has closed.
    const QPointer<DocumentView> target(view);
    add(tr("Show &Whole Record…"), "recordShowWhole", [this, target, viewRow] {
        if (target)
            showWholeRecord(target, viewRow);
    });
}

void MainWindow::showWholeRecord(DocumentView *view, int viewRow)
{
    if (!view || !view->context() || !view->context()->doc)
        return;
    LogView *log = view->logView();
    if (viewRow < 0 || viewRow >= log->header()->model()->rowCount())
        return;
    const QString text = log->recordText(viewRow);
    auto *dlg = new RecordViewDialog(
        tr("Record %1 — %2").arg(viewRow + 1)
            .arg(logSourceDisplayName(view->context()->doc->path())),
        text, log->font(), this);
    dlg->show();
}

void MainWindow::showRecordMenu(DocumentView *view, int viewRow, int column,
                                const QPoint &globalPos)
{
    QMenu menu(this);
    buildRecordMenu(&menu, view, viewRow, column);
    if (!menu.isEmpty())
        menu.exec(globalPos);
}

// The one double-click gesture (SPEC.md §5). A Subsystem or a Thread cell is the only
// place in the table where a cell names a VALUE of an axis the filters have, so it is
// the only place a double-click has something obvious to mean: show only this one. Every
// other column does nothing, deliberately — a gesture invented for the Message or the
// Time column would be a second thing to learn and a second thing to undo.
//
// It builds the record menu and triggers the item by object name, and never touches a
// pane itself. That is the whole design: the gating is the menu's (an unparsed line, or
// a format with no %t, offers no item and the double-click is inert), the edit is the
// pane's, and the filter is applied by the same applyFiltersFor() the menu reaches — so
// the reader keeps their place (SPEC.md §6) with nothing here knowing that they do.
//
// Deliberately NOT a toggle. A second double-click on the same cell re-applies the same
// "show only", which is idempotent; making it undo instead would mean recognising the
// pane's current state as "exactly what my last double-click set" — untrue as soon as the
// user has touched the pane. Taking the edit back is the pane's job, and since
// M-filterundo it is also Escape's: the menu's edit lands through
// FilterPane::filtersChanged like a hand edit, so it goes on this log's filter history as
// one entry (FilterUndoStack.h) with nothing here to arrange it.
void MainWindow::activateRecordColumn(DocumentView *view, int viewRow, int column)
{
    if (!view || !view->context() || !view->context()->doc)
        return;
    const QVector<Field> &fields = view->context()->doc->format().fields;
    if (column < 0 || column >= fields.size())
        return;
    // Its OWN two-role gate, not applyRecordFilter()'s three: a double-click on a
    // Priority cell has always done nothing and goes on doing nothing, because the
    // gesture was invented for the columns where a cell names a value of a value axis.
    const char *wanted = nullptr;
    switch (fields.at(column).role) {
    case FieldRole::Logger: wanted = "recordShowOnlySubsystem"; break;
    case FieldRole::Thread: wanted = "recordShowOnlyThread"; break;
    case FieldRole::Message:
        // The "double-click to show it whole" a cut record's last line offers (SPEC.md
        // §5) — and ONLY for such a record. On a record the table shows in full the
        // message cell answers nothing, as it always has: a window appearing under a
        // double-click aimed at nothing in particular is a window nobody asked for.
        if (!view->logView()->recordIsCut(viewRow))
            return;
        wanted = "recordShowWhole";
        break;
    default: return;
    }
    triggerRecordMenuItem(view, viewRow, column, wanted);
}

// The two filter chords (SPEC.md §5). Ctrl+Alt+click is the Filters pane's own Ctrl+click
// — "show only this one" — moved onto the record, and Alt+click is unticking that value,
// which is the edit the pane is next most often wanted for. Priority takes the first and
// not the second: its axis is a MINIMUM level, so "at least this bad" is a thing to point
// at and "not this level" is not one the axis can express.
//
// Deliberately NOT toggles, for activateRecordColumn()'s own reason: undoing would mean
// recognising the pane's state as exactly what the last chord set, which stops being true
// the moment the reader touches the pane — and the pane is where these edits are undone.
void MainWindow::applyRecordFilter(DocumentView *view, int viewRow, int column,
                                   RecordFilterCommand command)
{
    if (!view || !view->context() || !view->context()->doc)
        return;
    const QVector<Field> &fields = view->context()->doc->format().fields;
    if (column < 0 || column >= fields.size())
        return;
    const bool only = command == RecordFilterCommand::ShowOnly;
    const char *wanted = nullptr;
    switch (fields.at(column).role) {
    case FieldRole::Logger:
        wanted = only ? "recordShowOnlySubsystem" : "recordHideSubsystem";
        break;
    case FieldRole::Thread:
        wanted = only ? "recordShowOnlyThread" : "recordHideThread";
        break;
    case FieldRole::Priority:
        if (!only)
            return;
        wanted = "recordPriorityFloor";
        break;
    default:
        return;
    }
    triggerRecordMenuItem(view, viewRow, column, wanted);
}

void MainWindow::triggerRecordMenuItem(DocumentView *view, int viewRow, int column,
                                       const char *objectName)
{
    QMenu menu(this);
    buildRecordMenu(&menu, view, viewRow, column);
    for (QAction *a : menu.actions()) {
        if (a->objectName() == QLatin1String(objectName)) {
            a->trigger();
            return;
        }
    }
}

// --- Recent files ----------------------------------------------------------

void MainWindow::rememberRecentFile(const QString &path)
{
    QSettings settings;
    QStringList recent = settings.value(QLatin1String(kRecentFilesKey)).toStringList();
    recent.removeAll(path);
    recent.prepend(path);
    while (recent.size() > kMaxRecentFiles)
        recent.removeLast();
    settings.setValue(QLatin1String(kRecentFilesKey), recent);

    // The machine too, when the log is on one Open Remote can list — whichever route opened
    // it (that dialog, Remote Hosts, the welcome page, Open Recent, the command line).
    const QStringList machines =
        settings.value(QLatin1String(kRecentRemotesKey)).toStringList();
    const QStringList updated = withRecentRemoteMachine(machines, path);
    if (updated != machines)
        settings.setValue(QLatin1String(kRecentRemotesKey), updated);
    refreshRecentFilesMenu();
}

void MainWindow::refreshRecentFilesMenu()
{
    // ONE ENUMERATION, TWO RENDERINGS, exactly as refreshRemoteHostsMenu() does it: the
    // list and the labels prefixedLabelsFor() derives from it are computed once and
    // handed to the menu and to the welcome screen together, so a log can never be named
    // one thing in the menu and another on the page. This function is already called at
    // every point the list can move — the constructor, every successful open, and Clear.
    const QStringList recent = QSettings().value(QLatin1String(kRecentFilesKey)).toStringList();
    const QStringList labels = recent.isEmpty() ? QStringList() : prefixedLabelsFor(recent);

    if (m_welcome) {
        QVector<WelcomeView::Entry> welcome;
        welcome.reserve(recent.size());
        for (int i = 0; i < recent.size(); ++i) {
            // The label VERBATIM: the '&' doubling below is a QMenu mnemonic escape and
            // must not travel, or a log whose name carries an ampersand shows a literal
            // "&&" on the page — silently, and only for those logs.
            welcome.append({labels.at(i), recent.at(i), recent.at(i), QString(), QString(),
                            QString()});
        }
        m_welcome->setRecent(welcome);
    }

    if (!m_recentMenu)
        return;
    m_recentMenu->clear();
    if (recent.isEmpty()) {
        QAction *none = m_recentMenu->addAction(tr("(none)"));
        none->setObjectName(QStringLiteral("recentEmptyAction"));
        none->setEnabled(false);
    } else {
        // What an entry is CALLED is decided against the whole list at once (TabLabels.h):
        // the log's own name, grown by the nearest parent directory that differs wherever
        // two entries would otherwise read alike. A raw address is unbounded in width —
        // an `ssh://` URL or a path continuing through an archive especially — and a menu
        // is as wide as its widest item, so the list used to size itself to the longest
        // path ever opened. The full address is not lost: it is the entry's tooltip,
        // which is also what makes shortening the label safe, exactly as it is on a tab.
        //
        // This is the PREFIX rule and not the tab's bracket rule, deliberately: an entry
        // is read against the other nine rather than against the logs open beside it, and
        // a path is what a person recognises a remembered file by.
        for (int i = 0; i < recent.size(); ++i) {
            const QString &path = recent.at(i);
            QString label = labels.at(i);
            label.replace(u'&', QLatin1String("&&")); // a menu reads '&' as a mnemonic
            QAction *a = m_recentMenu->addAction(label);
            // The address, for a test and for anything that has to say WHICH entry this
            // is without reading its visible text.
            a->setData(path);
            // The address VERBATIM, exactly as a tab's tooltip carries its document's
            // path: this string is what triggering the entry opens, so anything
            // re-spelled here would describe a different open.
            a->setToolTip(path);
            connect(a, &QAction::triggered, this, [this, path]() { openFile(path); });
        }
    }
    // Forgetting the list is the one thing the menu could not do, and a list of ten
    // addresses is exactly the kind of thing somebody wants off the screen. Always
    // present so it can be found, disabled while there is nothing to forget.
    //
    // Made ONCE and parented to the window, unlike every entry above it: triggering it
    // rebuilds this menu, and the rebuild starts with QMenu::clear(), which deletes the
    // actions the menu owns — this action, while its own triggered() is being emitted.
    if (!m_clearRecentAction) {
        m_clearRecentAction = new QAction(tr("Clear Recent Files"), this);
        // findChild, for tests
        m_clearRecentAction->setObjectName(QStringLiteral("clearRecentFilesAction"));
        connect(m_clearRecentAction, &QAction::triggered, this,
                &MainWindow::clearRecentFiles);
    }
    m_clearRecentAction->setEnabled(!recent.isEmpty());
    m_recentMenu->addSeparator();
    m_recentMenu->addAction(m_clearRecentAction);
}

void MainWindow::clearRecentFiles()
{
    QSettings settings;
    settings.remove(QLatin1String(kRecentFilesKey));
    // Forgetting what was opened forgets it everywhere it is remembered, or the order of Open
    // Remote would go on saying which machines these were with nothing left to clear it.
    settings.remove(QLatin1String(kRecentRemotesKey));
    refreshRecentFilesMenu(); // which repaints the menu and the welcome screen alike
}

// --- Drag and drop ---------------------------------------------------------

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent *event)
{
    // Every dropped file opens, each in its own tab (SPEC.md §3). A drop out of a
    // file manager's SSH mount arrives as an sftp:// (or ssh://) URL rather than a
    // local file, and opens as a remote log — openFile() normalizes the spelling.
    const QList<QUrl> urls = event->mimeData()->urls();
    QStringList paths;
    paths.reserve(urls.size());
    for (const QUrl &url : urls) {
        if (url.isLocalFile())
            paths.append(url.toLocalFile());
        else if (RemoteLocation::isRemote(url.toString()))
            paths.append(url.toString());
    }
    openFiles(paths);
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    // THE PROMPT COMES FIRST, above saveSession(), and the order is the whole point. A
    // cancelled quit must leave the window exactly as it was — and saveSession() does not
    // merely write the session: it calls persistFileSettings() for every context and
    // flushes the per-log pool. Asking afterwards would mean a "Cancel" that had already
    // performed half a quit.
    //
    // In tab order, so the questions arrive left to right the way the tabs read.
    for (int i = 0; i < m_tabs->count(); ++i) {
        if (auto *editor = qobject_cast<ConfigView *>(m_tabs->widget(i))) {
            // The retry is close() itself, which comes back through here — so the other
            // editors are still asked, and still before saveSession().
            if (!confirmDiscard(editor, [this]() { close(); })) {
                event->ignore();
                return;
            }
        }
    }

    // Persist the full session BEFORE teardown drops the view and unbinds the panes
    // (SPEC.md §10). Global state is last-writer-wins across instances (§8.1).
    saveSession();
    closeAllDocuments(Prompt::AlreadyAsked);
    event->accept();
}

// --- Log text size (SPEC.md §5, ARCHITECTURE.md §7.1.5) --------------------

void MainWindow::applyLogFontToViews()
{
    // Every open view at once, the DIGEST STRIPS INCLUDED: the strip's claim is that a
    // row is rendered exactly as it is in the log above it, and a strip in a different
    // size would read as a different kind of row rather than as a copy of one. Each view
    // invalidates its own geometry from the font change (LogView::applyFontChange).
    const QFont f = logTextFont();
    for (DocumentView *view : std::as_const(m_views)) {
        view->logView()->setFont(f);
        view->digestView()->setFont(f);
    }
    // The config editors too, or a zoom leaves every open config file behind at the old
    // size while the logs move — and "the editor font is the same as in logs" would then
    // be true only until somebody pressed Ctrl+=.
    for (ConfigView *editor : std::as_const(m_editors))
        editor->setLogFont(f);
}

void MainWindow::setLogFontSize(int points)
{
    if (!setLogFontPointSize(points)) {
        announceLogFontSize(); // unmoved, at a bound or already there — still say where
        return;
    }
    applyLogFontToViews();
    // Written immediately rather than at closeEvent: this is not window state, and a
    // second window opened meanwhile should come up at the size the reader just chose.
    QSettings().setValue(QLatin1String(kLogFontSizeKey), logFontPointSize());
    announceLogFontSize();
}

void MainWindow::setDensityStripVisible(bool visible)
{
    if (visible == m_densityStripOn)
        return;
    m_densityStripOn = visible;
    // Written immediately rather than at closeEvent, exactly as the log text size is:
    // this is not window state, and a second window opened meanwhile should come up the
    // way the reader just asked for.
    QSettings().setValue(QLatin1String(kDensityStripKey), m_densityStripOn);
    if (m_densityAction && m_densityAction->isChecked() != m_densityStripOn)
        m_densityAction->setChecked(m_densityStripOn);
    // EVERY view of every open log, not just the active one: the setting is
    // application-wide, and a background tab raised later must not still be wearing the
    // old answer.
    for (const auto &ctx : m_contexts)
        for (DocumentView *v : std::as_const(ctx->views))
            v->logView()->setDensityStripVisible(m_densityStripOn);
}

void MainWindow::stepLogFontSize(int steps)
{
    setLogFontSize(logFontPointSize() + steps);
}

void MainWindow::announceLogFontSize()
{
    // Through the status BAR rather than m_statusLabel: that label is rebuilt from the
    // document on every tick by updateStatus(), so a size written into it would be gone
    // by the next one. A transient message covers it and clears itself.
    statusBar()->showMessage(tr("Log text size: %1 pt").arg(logFontPointSize()), 2000);
}

void MainWindow::announceReload(ReloadCause cause, const QString &path)
{
    // Through the status BAR for the reason announceLogFontSize() gives above, and with
    // more force here: this fires FROM a watch tick, and updateStatus() runs on that same
    // tick from the rescanned handler — so a sentence written into m_statusLabel would be
    // overwritten by the very reload that produced it.
    //
    // It names the log even though only the active tab announces, because the temporary
    // message covers m_statusLabel, which is the one place the name otherwise appears.
    const QString name = logSourceDisplayName(path);
    const QString text = cause == ReloadCause::Truncated
                             ? tr("%1 was truncated — reloaded").arg(name)
                             : tr("%1 was replaced — reloaded").arg(name);
    // A writer rewriting in place faster than the notice expires would otherwise re-arm
    // the timer on every reload and keep m_statusLabel hidden for as long as it kept
    // going. Re-showing the same sentence says nothing new, so the FIRST timer is left to
    // run and the record count comes back five seconds after the first notice rather than
    // five seconds after the last.
    if (statusBar()->currentMessage() == text)
        return;
    statusBar()->showMessage(text, kReloadNoticeMs);
}

void MainWindow::announceRotationContinued(const SegmentMark &mark, const QString &path)
{
    // announceReload()'s channel and its same-sentence rule. Worded apart from it on purpose:
    // "reloaded" says the records went and came back, which is exactly what did not happen.
    const QString name = logSourceDisplayName(path);
    const QString text = mark.kind == SegmentMark::Kind::Gap
                             ? tr("%1 was rotated — continued below, some lines may be missing")
                                   .arg(name)
                             : tr("%1 was rotated — continued below").arg(name);
    if (statusBar()->currentMessage() == text)
        return;
    statusBar()->showMessage(text, kReloadNoticeMs);
}

// --- Session persistence ---------------------------------------------------

// THE WHOLE OF "TAB DOES NOT PERSIST" (SPEC.md §8, §10). saveState() records per-dock
// visibility verbatim, so a quit taken while the panes are hidden would come back with
// them hidden — and Tab is a gesture for clearing the screen for a minute, not a way of
// saying how the application should open from then on.
//
// It is a function rather than a line at the one call site so that a second caller cannot
// get it wrong: the failure is silent (the panes are simply gone at the next launch) and
// nothing on screen would say why. It is NOT answered by un-hiding in closeEvent()
// either, which prompts about unsaved config editors first and may still refuse the
// quit — the panes would flash back for a close the reader then cancels.
//
// It asks panesAway() and not m_panesHidden, which is the same rule for the second reason:
// a quit from the welcome page — the ordinary way to quit after Close All — has every pane
// put away, and recording that would make the next launch open with no panes at all, for
// good, the blob the replay restores being that same record.
QByteArray MainWindow::persistableWindowState() const
{
    return panesAway() ? m_panesPreHideState : saveState();
}

void MainWindow::saveSession()
{
    // The active file's pane state lives in the widgets, not in its context, until
    // the user switches away — so fold it back before reading the contexts.
    stashPaneState(activeContext());

    Session session;
    session.geometry = saveGeometry();
    // The pane layout: which panes are open, where, and how they are tabbed, split or
    // floated (SPEC.md §8, §10). Only the panes are docks, so this blob no longer
    // describes the open files — those are the `views` array below. Must be taken
    // while the docks still exist, i.e. before any teardown.
    session.windowState = persistableWindowState();

    // WHICH LOGS WERE OPEN, and in the views array which view showed which — and that is
    // all the session says about a file now (invariant #7 / §12.4). Its filters, its
    // highlight rules and its run are per-FILE state and live in its own record (M21),
    // which is what makes them survive closing the tab: the session only ever remembered
    // them while the log was open in one.
    //
    // The last flush of each record goes here, so a quit stores what the panes were
    // holding. It carries the three-way run branch that used to be written out in this
    // loop, one function over (runSelectionOf()), so the two cannot drift.
    QHash<const DocumentContext *, int> documentIndex;
    for (const auto &ctx : m_contexts) {
        persistFileSettings(ctx.get());

        SessionDocument d;
        d.path = ctx->doc->path();
        documentIndex.insert(ctx.get(), int(session.documents.size()));
        session.documents.append(d);
    }
    // Once for the gesture, after every record has had its say.
    m_fileStore.flush();

    // THE SAVED ORDER IS THE BAR'S ORDER, read off the bar. The `views` array carries
    // the tab layout and nothing else does, so this is where a dragged tab has to be
    // observed — and m_views is no longer the place to observe it from.
    const QVector<DocumentView *> ordered = viewsInTabOrder();
    for (DocumentView *view : ordered) {
        SessionView v;
        v.documentIndex = documentIndex.value(view->context(), 0);
        v.columnState = view->logView()->saveColumnState();
        v.wrapMode = int(view->logView()->wrapMode());
        session.views.append(v);
    }
    // Into the ORDERED list, for the same reason: activeView indexes `views`.
    session.activeView = qMax(0, int(ordered.indexOf(m_activeView)));

    // The editor pages, each with WHERE ON THE BAR it sat. The views array's order is
    // the whole layout a session used to need; with a second kind of page, order alone
    // cannot say how the two interleave, so an absolute position is what carries it.
    // Walked over the bar so the positions are the real ones.
    for (int i = 0; i < m_tabs->count(); ++i) {
        auto *editor = qobject_cast<ConfigView *>(m_tabs->widget(i));
        if (!editor)
            continue;
        SessionEditor e;
        e.address = editor->address();
        e.tabIndex = i;
        e.syntaxChosen = editor->syntaxWasChosen();
        e.syntax = int(editor->syntax());
        session.editors.append(e);
    }
    session.activeTab = qMax(0, m_tabs->currentIndex());

    QSettings store;
    SessionStore::save(store, session);
}

// Hold the restore's bulk-prompt mode open until every restored remote log has stopped
// being able to ask anything, then let it go.
//
// A fetcher can only prompt on the attempt the document's own opening granted it a
// prompter for; once it has left Connecting it has either got in, given up, or gone to
// its unattended retry loop, and none of those asks again without File ▸ Reconnect. So
// "still Connecting" is exactly the set worth waiting for.
//
// Polled rather than signalled, like everything else that watches a fetcher, and capped
// so that one wedged host cannot leave the mode armed for the session.
void MainWindow::armBulkRestore()
{
    if (!m_sshPrompter)
        return;

    const auto stillConnecting = [this]() {
        for (const auto &ctx : m_contexts) {
            if (!ctx->doc)
                continue;
            const auto *spooled = dynamic_cast<const SpooledLogSource *>(ctx->doc->source());
            if (!spooled)
                continue;
            const FetchStatus::State state = spooled->fetchStatus().state;
            if (state == FetchStatus::State::Connecting || state == FetchStatus::State::Idle)
                return true;
        }
        return false;
    };

    if (!stillConnecting()) {
        m_sshPrompter->endBulkRestore();
        return;
    }

    auto *timer = new QTimer(this);
    timer->setObjectName(QStringLiteral("bulkRestoreWatch")); // findChild, for tests
    timer->setInterval(kBulkRestoreWatchMs);
    auto since = std::make_shared<QElapsedTimer>();
    since->start();
    connect(timer, &QTimer::timeout, this, [this, timer, since, stillConnecting]() {
        if (since->elapsed() < kBulkRestoreCapMs && stillConnecting())
            return;
        if (m_sshPrompter)
            m_sshPrompter->endBulkRestore();
        timer->stop();
        timer->deleteLater();
    });
    timer->start();
}

void MainWindow::restoreSession(SessionRestore restore)
{
    QSettings store;
    const Session session = SessionStore::load(store);

    if (!session.geometry.isEmpty())
        restoreGeometry(session.geometry);

    // The pane layout goes back while only the pane docks exist — which is all of
    // them now that the documents are tabs, so there is nothing left to place
    // afterwards.
    if (!session.windowState.isEmpty()) {
        restoreState(session.windowState);
        m_layoutRestored = true;
        // A layout saved where panes could float — another platform, or this one
        // before the pane got wedged mid-drag — must not bring back a window this
        // platform cannot place. Pull any such pane back into the dock area. Shared
        // with the Tab restore, which replays a blob of exactly the same kind.
        unfloatPanesIfPlatformForbids();
    }

    // A launch that named files on the command line stops here: the shell it was set up
    // with comes back, the tabs it was reading do not (SPEC.md §3, §10). The cut is at
    // the DOCUMENTS and not at the whole restore, because geometry and pane layout are
    // how the application is arranged rather than what was open in it — and it is here
    // rather than in main() because the session is read in this constructor, before
    // show(), so there is no moment outside it at which the tabs could be declined.
    // Nothing below is skipped silently: the loop, the editors and the activation are
    // all about documents this launch is not asking for, and the empty state is what
    // main()'s openFiles() then fills in.
    //
    // The saved session is not rewritten here — it is overwritten at the next quit by
    // saveSession(), which writes whatever is open then, exactly as any other launch
    // that closed the old tabs would.
    if (restore == SessionRestore::ShellOnly) {
        updateEmptyState();
        return;
    }

    // Rebuild the files and their views in the saved order, which is the saved TAB
    // order. Opening is split: the synchronous half (open the source, compile the
    // format, build the model and the tab) runs for everything first, so every tab
    // exists before any of them starts indexing on a worker thread.
    // A restored session reopens every remote log too, prompting where a host needs
    // it. The storm that could be is contained structurally rather than by refusing
    // to restore: the credential cache means one prompt PER HOST however many of its
    // files were open, and the prompt grows "Skip This Host" / "Skip All Remaining"
    // so a host that is not available today cannot hold the launch hostage.
    if (m_sshPrompter)
        m_sshPrompter->beginBulkRestore();

    // Every refusal in the restore is one gesture's worth, exactly as a multi-file
    // open is: reported together, once, when the loop is done.
    beginOpenBatch();
    QStringList missing;
    QHash<int, DocumentContext *> byDocument;
    DocumentView *toActivate = nullptr;
    for (int i = 0; i < session.views.size(); ++i) {
        const SessionView &sv = session.views.at(i);
        const SessionDocument *d = session.documentFor(sv);
        if (!d || d->path.isEmpty())
            continue;

        DocumentContext *ctx = byDocument.value(sv.documentIndex, nullptr);
        if (!ctx) {
            // A file that is not there is no longer dropped from the restore. It comes
            // back as a WAITING tab, and the reason is not tidiness: saveSession()
            // writes only the files that are open, so a file skipped at launch was
            // silently forgotten at the next quit — an unmounted share or a host that
            // was down for an afternoon cost you the tab permanently. Waiting for it
            // keeps it in the session and picks it up when it returns (SPEC.md §3, §10).
            //
            // prepareContext() reaches Document::prepare(), which decides waitable vs
            // fatal for itself, so there is nothing to pre-check here any more.

            // The user asked to stop reopening remote logs: honor it for the rest of
            // the restore instead of asking again per file.
            if (RemoteLocation::isRemote(d->path) && m_sshPrompter
                && m_sshPrompter->restoreCancelled()) {
                if (!missing.contains(d->path)) {
                    missing.append(d->path);
                    reportOpenRefusal(logSourceDisplayPath(d->path),
                                      tr("Reopening remote logs was cancelled."));
                }
                continue;
            }
            QString reason;
            ctx = prepareContext(*d, &reason);
            if (!ctx) {
                // Genuinely refused rather than merely absent — a changed host key, an
                // archive naming no member, a dependency not built in. Listed rather
                // than errored, exactly as before. This now covers LOCAL failures too:
                // one used to vanish here without appearing in the list at all.
                if (!missing.contains(d->path)) {
                    missing.append(d->path);
                    reportOpenRefusal(logSourceDisplayPath(d->path), reason);
                }
                continue;
            }
            byDocument.insert(sv.documentIndex, ctx);
        }

        // Every saved view is created here — including the file's first, which is why
        // prepareContext() makes none.
        DocumentView *view = createView(ctx);
        view->logView()->setWrapMode(static_cast<LogView::WrapMode>(sv.wrapMode));
        if (!sv.columnState.isEmpty())
            view->logView()->restoreColumnState(sv.columnState);
        // Which view was active is a saved INDEX, and skipped files shift every index
        // after them — so resolve it here, against the views actually created.
        if (i == session.activeView)
            toActivate = view;
    }

    // BULK MODE STAYS ARMED until the last connect has settled, not until this loop
    // finishes. The loop used to be the whole restore — every connect ran inside it — and
    // now it merely creates the tabs, in milliseconds, while the connects run behind them.
    // Disarming here would take "Skip This Host" and "Skip All Remaining" off the very
    // dialogs they exist for, since none of them has appeared yet.
    armBulkRestore();

    if (!missing.isEmpty()) {
        // A local file that has gone and a remote host that would not answer are
        // different problems, so say which one this is rather than telling someone
        // their server's log "no longer exists".
        const bool anyRemote = std::ranges::any_of(missing,
                                           [](const QString &p) {
                                               return RemoteLocation::isRemote(p);
                                           });
        QStringList shown;
        shown.reserve(missing.size());
        for (const QString &p : std::as_const(missing))
            shown.append(logSourceDisplayPath(p));
        // "Could not be reopened", not "no longer available" — a file that is merely
        // absent now restores as a waiting tab and never reaches this list, so
        // everything in it was actively refused.
        m_welcome->setMessage(QStringLiteral("%1\n%2")
                                  .arg(anyRemote
                                           ? tr("These logs could not be reopened:")
                                           : tr("These files could not be reopened:"),
                                       shown.join(u'\n')));
        // No status-bar line beside it: the strip above the well already names every
        // one of them WITH its reason and stays there until dismissed, while this
        // sentence is only on screen while nothing else opened at all. It is cleared by
        // updateEmptyState() the moment anything does — the welcome screen, unlike the
        // label this used to write into, is on screen again after every close.
    }
    // The config-file editor pages, put back WHERE THEY SAT. In ascending tab order and
    // inserted rather than appended, which is what reproduces the interleaving exactly:
    // the log tabs are already in place, so inserting each editor at its recorded
    // position walks the bar back to the shape it had.
    //
    // The FILE is re-read from disk, never restored from the session: a session is not a
    // backing store for unsaved work, and resurrecting a buffer over a file somebody
    // changed in the meantime would be worse than losing it.
    QVector<SessionEditor> editors = session.editors;
    std::ranges::sort(editors,
              [](const SessionEditor &a, const SessionEditor &b) {
                  return a.tabIndex < b.tabIndex;
              });
    for (const SessionEditor &e : std::as_const(editors)) {
        // Through the SAME funnel openConfigAt() uses, never a copy of its body: this
        // loop used to call readConfigFile() unconditionally, which is the local reader
        // and refuses a remote address outright, so a config file on another machine was
        // never rebuilt and every launch reported "must be read over SSH" in the notice
        // strip instead (bugs.md 32). The funnel also brings back the writability check,
        // so a build with no SSH gets the "not compiled in" sentence rather than that one.
        //
        // It does not raise the page and does not take the focus: `session.activeTab`
        // below is what decides which page is in front. Any refusal stays on the notice
        // strip and is never a modal — this runs in the constructor, before show(), where
        // a dialog would be a stack of them over no window (SPEC.md §10).
        buildConfigTab(e.address, e.tabIndex,
                       e.syntaxChosen
                           ? std::optional<ConfigSyntax>(static_cast<ConfigSyntax>(e.syntax))
                           : std::nullopt);
    }

    endOpenBatch();
    updateEmptyState();
    if (m_contexts.empty() && m_editors.isEmpty())
        return;

    // Activate the saved view, which binds the panes to its file, then start every
    // scan. Indexing goes last so worker batches never race the layout settling.
    if (!m_contexts.empty())
        showView(toActivate ? toActivate : m_views.first());
    // The saved tab last, so an editor page that was in front comes back in front. After
    // showView() rather than instead of it: showView() is what binds the panes to a log,
    // and that has to happen whichever page ends up current.
    if (session.activeTab >= 0 && session.activeTab < m_tabs->count())
        m_tabs->setCurrentIndex(session.activeTab);
    if (m_contexts.empty())
        return;

    // Restored rules go straight onto their Documents rather than through the pane, so
    // nothing above has asked whether any of them wants notifications (M19).
    updateTrayPresence();

    for (auto &ctx : m_contexts) {
        if (ctx->controller)
            ctx->controller->start();
    }
}

} // namespace loftail
