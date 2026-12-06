# loftail — a desktop viewer for log4cplus logs.
# Copyright (C) 2026 Valentyn Pavliuchenko
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
# SPDX-License-Identifier: GPL-3.0-or-later

# One trivial test wiring CTest to Qt Test. Core logic is testable without a
# QApplication, so tests link loftail_core only (never the UI).
qt_add_executable(tst_scaffold
    tst_scaffold.cpp
)

target_link_libraries(tst_scaffold PRIVATE
    loftail_core
    Qt6::Test
)

add_test(NAME tst_scaffold COMMAND tst_scaffold)

# M1 — PatternCompiler. Table-driven, links loftail_core only (no QApplication).
qt_add_executable(tst_patterncompiler
    tst_patterncompiler.cpp
)

target_link_libraries(tst_patterncompiler PRIVATE
    loftail_core
    Qt6::Test
)

add_test(NAME tst_patterncompiler COMMAND tst_patterncompiler)

# The other half of a compiled %d{...}: the token list PatternCompiler emits and
# TimestampParser reads back. Core-only, no QApplication.
qt_add_executable(tst_timestampparser
    tst_timestampparser.cpp
)

target_link_libraries(tst_timestampparser PRIVATE
    loftail_core
    Qt6::Test
)

add_test(NAME tst_timestampparser COMMAND tst_timestampparser)

# M2a — the spine. All link loftail_core only; none needs a QApplication.
foreach(unit decoder indexer logmodel localedateformat)
    qt_add_executable(tst_${unit} tst_${unit}.cpp)
    target_link_libraries(tst_${unit} PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_${unit} COMMAND tst_${unit})
endforeach()

# The format round trip: render a record, index it back, assert every field —
# including the timestamp AS DISPLAYED, which is the half bugs.md 37 lived in
# (the two default date constants swapped, so the Time column rendered
# `%Y-%15-%27 %10:%8:%S` with parsing correct throughout). Core-only, table
# driven, no QApplication. The property complement to tests/fuzz.
qt_add_executable(tst_formatroundtrip tst_formatroundtrip.cpp)
target_link_libraries(tst_formatroundtrip PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_formatroundtrip COMMAND tst_formatroundtrip)

# M2b — worker-thread indexing controller. Core-only, GUILESS (QCoreApplication
# event loop drives the queued cross-thread signals).
qt_add_executable(tst_indexcontroller tst_indexcontroller.cpp)
target_link_libraries(tst_indexcontroller PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_indexcontroller COMMAND tst_indexcontroller)

# The density strip's bucketed map. Pure integer bookkeeping over a caller-supplied
# probe, so it is applesless like the geometry test below and asserts the one thing that
# has to hold on a live log: growth never rescans, and coarsening never loses a mark.
qt_add_executable(tst_densitymap tst_densitymap.cpp)
target_link_libraries(tst_densitymap PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_densitymap COMMAND tst_densitymap)

# M2c — estimated geometry math (wrap-always-on). Pure integer/vector logic, no
# decoding and no QApplication (QTEST_APPLESS_MAIN); links loftail_core only.
qt_add_executable(tst_estimatedgeometry tst_estimatedgeometry.cpp)
target_link_libraries(tst_estimatedgeometry PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_estimatedgeometry COMMAND tst_estimatedgeometry)

# M3 — the log-format seam: ManualFormatProvider round-trip, the pure preview /
# field-breakdown builder, and the source-zone timestamp reparse. The per-file memory
# that used to be tested here is one level of the settings tree now — tst_logsettings.
# Core-only, no QApplication.
foreach(unit formatprovider formatpreview documentzone)
    qt_add_executable(tst_${unit} tst_${unit}.cpp)
    target_link_libraries(tst_${unit} PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_${unit} COMMAND tst_${unit})
endforeach()

# M8 — format autodetection: candidate-library match-rate scoring, the priority-
# anchored structural-inference fallback, and the DetectingFormatProvider behind the
# IFormatProvider seam. Core-only, no QApplication.
qt_add_executable(tst_formatdetector tst_formatdetector.cpp)
target_link_libraries(tst_formatdetector PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_formatdetector COMMAND tst_formatdetector)

# M4 — filtering core: the predicate chain (integers before text), each axis, the
# FilteredIndex geometry over the visible subset, Document::applyFilters end to end,
# and the Find walk. Core-only, GUILESS (a temp file + QCoreApplication).
qt_add_executable(tst_filter tst_filter.cpp)
target_link_libraries(tst_filter PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_filter COMMAND tst_filter)

# M15 — filter with context (grep -B/-A): the pure emitter, Document::applyFilters
# over real bytes (including composition with a selected run), and the LIVE path,
# where the incremental emitter has to reach the same answer as a one-shot scan
# across arbitrary write boundaries. Core-only, GUILESS.
#
# UNGATED, unlike tst_tail beside which the live cases would otherwise sit: nothing
# here needs mmap-sees-appends, an unlink or a rename — only appends, which
# BufferedLogSource serves too — and the emission rule must hold on Windows.
qt_add_executable(tst_filtercontext tst_filtercontext.cpp)
target_link_libraries(tst_filtercontext PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_filtercontext COMMAND tst_filtercontext)

# M5 — highlight core (palette-index persistence, first-match-wins roles with the
# default fallback) and the session `documents`-array round-trip. Both core-only; the
# highlight test is even QApplication-free (QColor is a value type). The preset store,
# the third member of this group until presets went behind a build option, is registered
# separately below.
#
# `matchcriteria` covers the portable form of the five match axes that the Filters
# pane and every highlight rule share: its JSON keys (unchanged from FilterPane's, so
# existing presets and sessions keep loading) and the two arguments where filtering
# and highlighting deliberately disagree — the absent-field exemption and whether a
# no-op axis collapses.
foreach(unit highlight matchcriteria session)
    qt_add_executable(tst_${unit} tst_${unit}.cpp)
    target_link_libraries(tst_${unit} PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_${unit} COMMAND tst_${unit})
endforeach()

# The preset store (schema-versioned JSON, atomic writes, export/import portability).
#
# GATED, unlike tst_secretstore and tst_archivelocation beside their own gates: those stay
# ungated because a seam survives in both configurations and has to behave identically in
# each, and a rule tested in one configuration is a rule that holds in one configuration.
# Presets leave no seam behind — PresetStore is simply not compiled — so there is nothing
# for this to assert about a build without them.
if(LOFTAIL_HAVE_PRESETS)
    qt_add_executable(tst_presetstore tst_presetstore.cpp)
    target_link_libraries(tst_presetstore PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_presetstore COMMAND tst_presetstore)
endif()

# loftail's own log (SPEC.md §3 "Diagnostics"). UNGATED and core-only: nothing in it
# needs SSH, an archive or a keychain, and the file it produces is what a bug report is
# built around, so it must behave identically in every configuration. Includes the
# concurrency case — fetcher threads write to it — driven with std::thread for
# ARCHITECTURE.md §13.1's reason.
qt_add_executable(tst_diaglog tst_diaglog.cpp)
target_link_libraries(tst_diaglog PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_diaglog COMMAND tst_diaglog)

# M11 — remote sources, path layer. The ssh:// URL value type, the one-spelling
# normalization every entry point relies on, the display/availability helpers, and
# the settings key that used to mangle a URL into a working-directory-dependent
# string. No libssh2 and no network, so it runs in every build configuration.
qt_add_executable(tst_remotelocation tst_remotelocation.cpp)
target_link_libraries(tst_remotelocation PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_remotelocation COMMAND tst_remotelocation)

# M12 — archived sources, path layer. The nested-path value type, the resolution rule
# (where the container ends) and the collapse rule (a bare compressed stream keeps its
# plain path), plus the same display/availability/settings-key obligations the remote
# path layer carries. UNGATED: recognising, normalizing, persisting and displaying an
# archived path must be identical with and without libarchive, or the two builds would
# disagree about what a settings file means.
qt_add_executable(tst_archivelocation tst_archivelocation.cpp)
target_link_libraries(tst_archivelocation PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_archivelocation COMMAND tst_archivelocation)

# The config-file editor, path layer: the configured path placed on the filesystem the
# log is on, resolved against the log's own directory. The highest-value test in that
# feature, because a wrong answer here does not SHOW a wrong file, it WRITES one — at a
# path nobody asked for, possibly on somebody else's server. UNGATED for the reason the
# two location tests above are: the answer must not depend on which optional
# dependencies were compiled in.
qt_add_executable(tst_configlocation tst_configlocation.cpp)
target_link_libraries(tst_configlocation PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_configlocation COMMAND tst_configlocation)

# M23 — the restart script, path layer: which machine the script runs on, and what
# LOGFILE/ARCHIVE/MEMBER are. The same kind of test as the one above and for a sharper
# reason: a wrong answer there writes a file at a path nobody asked for, a wrong answer
# here RUNS A SCRIPT on a machine nobody asked for. UNGATED, so the answer cannot depend
# on which optional dependencies were compiled in.
# WHY a log on another machine is not there, in the one place that words it. UNGATED for
# tst_sshexec's reason: a build with no libssh2 says these sentences too — a restored
# session naming a remote log reaches them — and four surfaces used to word this for
# themselves, which is exactly how they came to disagree.
qt_add_executable(tst_pathtrouble tst_pathtrouble.cpp)
target_link_libraries(tst_pathtrouble PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_pathtrouble COMMAND tst_pathtrouble)

# Continuous rotation's pure half: what a rotated-out log is called, and which of the
# files that name could be is believed. UNGATED — the template and the overlap rule must
# answer identically in every build. The recovery case linking the archive target only
# where it exists is what reaches the libarchive expander; without it the same binary
# asserts that a compressed rotated file is reported as a gap rather than misread.
qt_add_executable(tst_rotationscheme tst_rotationscheme.cpp)
target_link_libraries(tst_rotationscheme PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_rotationscheme COMMAND tst_rotationscheme)

qt_add_executable(tst_rotationrecovery tst_rotationrecovery.cpp)
target_link_libraries(tst_rotationrecovery PRIVATE loftail_core Qt6::Test)
if(LOFTAIL_HAVE_ARCHIVE)
    target_link_libraries(tst_rotationrecovery PRIVATE ${LOFTAIL_ARCHIVE_TARGET})
endif()
add_test(NAME tst_rotationrecovery COMMAND tst_rotationrecovery)

qt_add_executable(tst_restarttarget tst_restarttarget.cpp)
target_link_libraries(tst_restarttarget PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_restarttarget COMMAND tst_restarttarget)

# M27 — the serial login conversation. UNGATED, and this is the file the milestone is
# either right or wrong in: recognising a login prompt, a password prompt and a shell in a
# stream of somebody else's console output is the whole of what a tty adds over an exec
# channel, and it has no analogue anywhere else in the tree.
#
# It needs no port, no device, no QApplication and no waiting, because the machine is a
# pure decision with an injected clock — which is why it was written that way round rather
# than inside the QSerialPort code it drives.
# M28 — device discovery without a platform responder: the match rules every backend shares,
# the WS-Discovery messages, the connect-time lookup through the browser seam, and the ONVIF
# browser against a real multicast responder on loopback where the machine routes one. POSIX for
# that responder's sockets; the rest would run anywhere.
if(NOT WIN32)
    qt_add_executable(tst_discovery tst_discovery.cpp)
    target_link_libraries(tst_discovery PRIVATE loftail_core Qt6::Test Qt6::Network)
    add_test(NAME tst_discovery COMMAND tst_discovery)
endif()

# M28 — the Avahi backend against a real daemon. Built only with that backend, and skipped unless
# LOFTAIL_TEST_MDNS=1, which packaging/test-mdns/run-mdns-tests.sh sets after starting a private
# system bus, avahi-daemon and two published services — tst_keychainlive's arrangement.
if(LOFTAIL_HAVE_MDNS AND LOFTAIL_MDNS_BACKEND STREQUAL "avahi")
    qt_add_executable(tst_avahilive tst_avahilive.cpp)
    target_link_libraries(tst_avahilive PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_avahilive COMMAND tst_avahilive)
endif()

# M28 — the telnet layer with nothing listening: IAC stripping across reads, negotiation that
# answers only a change of state, binary mode and the NVT CR NUL. Pure, so ungated.
qt_add_executable(tst_telnetprotocol tst_telnetprotocol.cpp)
target_link_libraries(tst_telnetprotocol PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_telnetprotocol COMMAND tst_telnetprotocol)

# M28 — the telnet transport against a real TCP connection into a real /bin/sh, tst_serialdevice's
# twin: the far end is a std::thread speaking telnet on loopback, so IAC negotiation, a doubled
# 0xFF in a log, binary refused, and a host not listening are all genuine. POSIX for the fixture's
# sockets and popen(); the transport itself is not platform-specific.
if(NOT WIN32)
    qt_add_executable(tst_telnetsession tst_telnetsession.cpp)
    target_link_libraries(tst_telnetsession PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_telnetsession COMMAND tst_telnetsession)
    set_tests_properties(tst_telnetsession PROPERTIES LABELS threading)

    # M28 — a discover:// log end to end below the window: a scripted browser for the network,
    # a real telnet server and /bin/sh for the device, and the device MOVING under an open log.
    qt_add_executable(tst_discoveredfetcher tst_discoveredfetcher.cpp)
    target_link_libraries(tst_discoveredfetcher PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_discoveredfetcher COMMAND tst_discoveredfetcher)
    set_tests_properties(tst_discoveredfetcher PROPERTIES LABELS threading)

    # A log CONTINUED across a rotation by a spooled fetcher: the telnet console fetcher against
    # a real telnet server and /bin/sh, the file rotated under it by rename, copy-and-truncate,
    # to a compressed name, and past where it was read to (SPEC.md §3).
    qt_add_executable(tst_rotationcontinued tst_rotationcontinued.cpp)
    target_link_libraries(tst_rotationcontinued PRIVATE loftail_core Qt6::Test)
    if(LOFTAIL_HAVE_ARCHIVE)
        target_link_libraries(tst_rotationcontinued PRIVATE ${LOFTAIL_ARCHIVE_TARGET})
    endif()
    add_test(NAME tst_rotationcontinued COMMAND tst_rotationcontinued)
    set_tests_properties(tst_rotationcontinued PROPERTIES LABELS threading)
endif()

qt_add_executable(tst_serialloginmachine tst_serialloginmachine.cpp)
target_link_libraries(tst_serialloginmachine PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_serialloginmachine COMMAND tst_serialloginmachine)

# M27 — which serial ports are worth offering and what a device is called. UNGATED for the
# reason the struct exists at all: QSerialPortInfo cannot be constructed, so the filter and
# the stable-id ladder are pure functions over a plain value and this is what reaches them.
# M27 — whether a log'''s bytes survive the way back. tst_execsizeprobe's shape and its
# argument: the decision is what can be tested, the two seams stand in for the far end, and
# a real /bin/sh over real files is what makes the answer mean something.
# M27 — one command on a console becomes one answer. The two cases worth the file are both
# silent in production: a payload holding the run'''s own token (which LENGTH-delimiting is what
# prevents truncating), and the echo of the command opening the frame early on every device
# with echo on.
# M27 — the serial transport against a REAL QSerialPort, with no hardware, no docker and no
# root: openpty() gives the pair and the test is the board on the other end, handing every
# framed line to a real /bin/sh with a PATH holding exactly the tools that board is supposed to
# have. This is the first transport in the tree with automated coverage of its own conversation.
#
# Gated on serial support and on POSIX (openpty), and it carries its own caveat: A PTY IS NOT A
# UART. Baud, parity and flow control are no-ops on one, so this proves the conversation, the
# framing, the ladders, the byte safety, the reboot recovery and the shared session — and
# nothing whatever about the line settings, which need a board.
if(LOFTAIL_HAVE_SERIAL AND NOT WIN32)
    qt_add_executable(tst_serialdevice tst_serialdevice.cpp)
    target_link_libraries(tst_serialdevice PRIVATE loftail_core Qt6::Test)
    if(NOT APPLE)
        target_link_libraries(tst_serialdevice PRIVATE util)
    endif()
    add_test(NAME tst_serialdevice COMMAND tst_serialdevice)
    set_tests_properties(tst_serialdevice PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# M27 — the named presets and the remembered devices. HostBookmarkStore'''s rules asserted for the
# store that copies them, including the two that are silent when broken: an added key must not
# bump the schema, and SerialProfile::operator== must see every field or an edit to the one it
# misses is dropped by every change guard that asks whether anything moved.
# M27 — a serial log through a real MainWindow, over the fake transport. UNGATED, and it works at
# all because isRemote() means "read through a spool" rather than "on the network": FakeRemoteFarm
# intercepts a serial address with no change of its own, and so do the tab label, the waiting
# state, the settings key and the refusal strip. The conversation itself is tst_serialdevice's.
qt_add_executable(tst_serialopen tst_serialopen.cpp)
target_link_libraries(tst_serialopen PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_serialopen COMMAND tst_serialopen)
set_tests_properties(tst_serialopen PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(tst_serialstore tst_serialstore.cpp)
target_link_libraries(tst_serialstore PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_serialstore COMMAND tst_serialstore)

qt_add_executable(tst_serialframing tst_serialframing.cpp)
target_link_libraries(tst_serialframing PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_serialframing COMMAND tst_serialframing)

qt_add_executable(tst_execbytesafety tst_execbytesafety.cpp)
target_link_libraries(tst_execbytesafety PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_execbytesafety COMMAND tst_execbytesafety)

qt_add_executable(tst_serialdevices tst_serialdevices.cpp)
target_link_libraries(tst_serialdevices PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_serialdevices COMMAND tst_serialdevices)

# M23 — running a restart script LOCALLY. A real shell and real scripts; no ssh server,
# no network and no libssh2, which is what the whole local branch needs and all it needs.
# The case worth the file on its own is the backgrounded child holding stdout: with pipes
# the stream never reaches EOF, so a "restart the service" script looks hung for ever —
# and closing loftail's read end would SIGPIPE the daemon it had just started. Labelled
# `threading` so the by-hand TSan sweep picks it up: it drives a QProcess and a timer.
qt_add_executable(tst_restartrunner tst_restartrunner.cpp)
target_link_libraries(tst_restartrunner PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_restartrunner COMMAND tst_restartrunner)
set_tests_properties(tst_restartrunner PROPERTIES LABELS threading)

# M23 — File ▸ Restart App as the user meets it: the shortcut sweep, the gating, the
# explanation a log with no script gets, and the dialog's two rules — a clean run closes
# itself, anything else stays up. Through a real MainWindow for the menu half and a
# stack-built dialog for the rest, because a modal exec()'d from a test is a nested event
# loop looking for somewhere to deadlock.
qt_add_executable(tst_restartgui tst_restartgui.cpp)
target_link_libraries(tst_restartgui PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_restartgui COMMAND tst_restartgui)
set_tests_properties(tst_restartgui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The config-file editor, syntax layer: which grammar a config file is coloured in, and
# whether those colours can be read. The extension decides where it says anything and the
# contents only where it does not — and the contrast half is measured in BOTH themes,
# because a hue that clears 4.5:1 on white routinely fails on near-black and nothing in
# the rendered page says so. Links loftail_ui for UiColors, so offscreen.
qt_add_executable(tst_configsyntax tst_configsyntax.cpp)
target_link_libraries(tst_configsyntax PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_configsyntax COMMAND tst_configsyntax)
set_tests_properties(tst_configsyntax PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The config-file editor as a page in the document well, through a real MainWindow. Most
# of it is about the SEAM rather than about editing text: a second kind of page in a well
# that has held one kind since M9. What that seam gets wrong it gets wrong SILENTLY — an
# action that acts on the log behind the editor, a tab whose close button does nothing, a
# font that stops following the zoom — so every case asserts on the surface the failure
# would actually show up on.
qt_add_executable(tst_configeditor tst_configeditor.cpp)
target_link_libraries(tst_configeditor PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
if(WIN32)
    # On Windows a test's output never reaches ctest, and this suite fails there only
    # in ctest's own run: every rerun after the failure passes, so a report taken from
    # a rerun names nothing. The run ctest makes writes one of its own as well, and the
    # Windows CI step prints it. Several -o loggers are allowed; stdout is unchanged.
    add_test(NAME tst_configeditor COMMAND tst_configeditor
        -o "$<TARGET_FILE_DIR:tst_configeditor>/tst_configeditor.report.txt,txt" -o -,txt)
else()
    add_test(NAME tst_configeditor COMMAND tst_configeditor)
endif()
set_tests_properties(tst_configeditor PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M11 — the spooled source: the committed-size clamp that stands in for a lock
# between the GUI thread and the fetcher thread, and generation-based rotation. Uses
# tests/FakeFetcher.h, so no network and no libssh2 — this runs everywhere.
qt_add_executable(tst_spooledsource tst_spooledsource.cpp)
target_link_libraries(tst_spooledsource PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_spooledsource COMMAND tst_spooledsource)

# M17 — THE test for the milestone: opening a remote log must not block the thread that
# opened it. Uses a transport that genuinely takes a second, because a fake that returns
# instantly satisfies the old contract just as well as the new one. Network-free.
qt_add_executable(tst_asyncconnect tst_asyncconnect.cpp)
target_link_libraries(tst_asyncconnect PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_asyncconnect COMMAND tst_asyncconnect)

# M17 — a question asked on a fetcher's thread, answered on the application's. Pins
# where the answer runs, that only one question is in flight at a time, and that a
# cancel unblocks a waiter instead of stranding it. No network and no libssh2.
qt_add_executable(tst_promptrelay tst_promptrelay.cpp)
target_link_libraries(tst_promptrelay PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_promptrelay COMMAND tst_promptrelay)

# M17 — the same gate under concurrent pressure, aimed at the window tst_promptrelay
# does not open: a cancel landing while calls are queued and running on other threads.
# Checks rules 2 and 3 from OUTSIDE the gate (was any caller released while its work was
# still in flight? did two ever run at once?), so a lifetime bug fails as an assertion
# rather than as a use-after-free that needs the right 1-in-28 timing to crash.
# Ungated and network-free.
qt_add_executable(tst_gatestress tst_gatestress.cpp)
target_link_libraries(tst_gatestress PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_gatestress COMMAND tst_gatestress)

# M17 — a dead spool is retired, not joined. Pins the promise the async open rests on:
# dropping the last handle returns at once even while the fetcher's thread is still
# winding up, and the directory is removed only once it has. Also network-free.
qt_add_executable(tst_spoolretire tst_spoolretire.cpp)
target_link_libraries(tst_spoolretire PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_spoolretire COMMAND tst_spoolretire)

# M11 — `tail -f` over a remote log: tst_tail's matrix (append with a split
# multi-line record, truncate, rotate, filtered/highlighted append) run again over a
# SpooledLogSource, plus the two cases with no local counterpart — uncommitted bytes
# staying invisible, and a rescan mid-tail not reconnecting. Also network-free, and
# NOT gated on POSIX: the spool is an ordinary local file on every platform.
qt_add_executable(tst_remotetail tst_remotetail.cpp)
target_link_libraries(tst_remotetail PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_remotetail COMMAND tst_remotetail)

# M11 — a remote log through the REAL MainWindow, offscreen and network-free (the
# transport is FakeFetcher.h). Covers the promise that an ssh:// URL works wherever a
# path does: one tab however it is spelled, the tab/title/status wording, recent
# files, the session round trip, and the menu's behavior in a build without SSH.
qt_add_executable(tst_remoteopen tst_remoteopen.cpp)
target_link_libraries(tst_remoteopen PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_remoteopen COMMAND tst_remoteopen)
set_tests_properties(tst_remoteopen PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The same dialog as a piece of user interface rather than as a route into MainWindow:
# which controls are live in which state (Open refusing an incomplete address, Save and
# Remove refusing an empty form), what the sign-in section discloses about where a
# password would go, and that a host's remembered paths are visible and prunable
# instead of accumulating out of sight. Ungated — the backend is FakeSecretStore.h.
qt_add_executable(tst_remotedialog tst_remotedialog.cpp)
target_link_libraries(tst_remotedialog PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_remotedialog COMMAND tst_remotedialog)
set_tests_properties(tst_remotedialog PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M28 — File ▸ Open Remote is a browser: discovered devices under their types, saved hosts, a
# filter over both, and an address typed outright that opens the host form. A scripted browser
# stands in for the network through the factory seam.
qt_add_executable(tst_remotebrowser tst_remotebrowser.cpp)
target_link_libraries(tst_remotebrowser PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_remotebrowser COMMAND tst_remotebrowser)
set_tests_properties(tst_remotebrowser PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M28 — File ▸ Remote Parameters: every type field round-trips, a password waits for an
# account and goes where the consent note said, and the hosts page is the host form.
qt_add_executable(tst_remoteparameters tst_remoteparameters.cpp)
target_link_libraries(tst_remoteparameters PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_remoteparameters COMMAND tst_remoteparameters)
set_tests_properties(tst_remoteparameters PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Which language the interface is in, and specifically that QT'S OWN strings end up in
# the same one. loftail ships no catalogue, so its own strings need no help; the
# standard dialog buttons do, because qtbase_<lang> is loaded for the system locale by
# a layer above loftail. Asserts the override ordering against a stand-in catalogue.
qt_add_executable(tst_uilanguage tst_uilanguage.cpp)
target_link_libraries(tst_uilanguage PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_uilanguage COMMAND tst_uilanguage)
set_tests_properties(tst_uilanguage PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M11 — saved hosts and, more to the point, the containment rules around a password
# the user chose to keep in clear text: written only when asked for, erased when
# unasked, owner-only on disk, and never present in any of the path strings that get
# written to the session, the recent-files list or a window title.
qt_add_executable(tst_hostbookmarks tst_hostbookmarks.cpp)
target_link_libraries(tst_hostbookmarks PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_hostbookmarks COMMAND tst_hostbookmarks)

# M20 — the settings TREE: defaults, an ordered list of file patterns, per-file nodes,
# and the one JSON file behind them. The matcher's semantics are pinned here rather
# than left to Qt: the wildcard dialect is written out because the option that would
# have bought it from QRegularExpression is Qt 6.6, above this project's floor. Core
# only — no QApplication, no widgets.
qt_add_executable(tst_logsettings tst_logsettings.cpp)
target_link_libraries(tst_logsettings PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_logsettings COMMAND tst_logsettings)

# M21 — the per-log settings POOL: one JSON record per log under fileSettings/, indexed by
# a map, bounded at 500 slots and reused least-recently-opened. What is pinned here is the
# part that has no other witness: the redundancy rule that decides a record exists at all,
# the presence-not-emptiness reading of a stored rule list, and the two robustness rules a
# crash or a second instance can reach — a slot whose file names a DIFFERENT log is never
# served, and a lost map is rebuilt from the records rather than surrendered. Core only.
qt_add_executable(tst_logfilestore tst_logfilestore.cpp)
target_link_libraries(tst_logfilestore PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_logfilestore COMMAND tst_logfilestore)

# The golden corpus: LITERAL bytes of every store's file at every version that has ever
# shipped, read through this build. Every other version test in the tree writes
# kSchemaVersion -- the constant -- so a bump takes those tests with it and they go on
# passing while saying nothing about the old format. These do not move.
qt_add_executable(tst_schema tst_schema.cpp)
target_link_libraries(tst_schema PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_schema COMMAND tst_schema)

# The three write paths when the write does NOT work, and what a crash between two of
# them leaves behind. AtomicJson.cpp was 60% covered and ConfigFileIO.cpp 49%, and the
# uncovered remainder in both was exactly the failure handling; nothing anywhere tested
# the claim that a crash in LogFileStore always leaves an unreferenced file rather than a
# map entry naming another log's record. Core only, and NO test-only seam in src/ — every
# failure is provoked from outside with the filesystem itself.
#
# POSIX-only, beside tst_tail and for the same shape of reason: the provocations are
# setrlimit, SIGXFSZ and a mode of 000. The rules are platform-neutral and the Windows leg
# simply does not see them.
if(NOT WIN32)
    qt_add_executable(tst_writefailure tst_writefailure.cpp)
    target_link_libraries(tst_writefailure PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_writefailure COMMAND tst_writefailure)
endif()

# M14 — the seam a remembered password goes through. UNGATED, and for the same reason
# tst_sshexec is: what it pins is a rule about CONSENT — a keychain that refuses is
# reported, never quietly downgraded to a plain-text file — and a rule tested in one build
# configuration is a rule that holds in one build configuration. Nothing here needs
# QtKeychain; the backend is FakeSecretStore.h.
qt_add_executable(tst_secretstore tst_secretstore.cpp)
target_link_libraries(tst_secretstore PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_secretstore COMMAND tst_secretstore)

# M14 — the password prompt's three destinations and where a ticked box actually writes.
# UNGATED for the same reason as the above: the backend is FakeSecretStore.h, so none of
# this needs QtKeychain, and the wording that tells a user where their secret is going has
# to read the same in every build.
qt_add_executable(tst_sshcredentials tst_sshcredentials.cpp)
target_link_libraries(tst_sshcredentials PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_sshcredentials COMMAND tst_sshcredentials)
set_tests_properties(tst_sshcredentials PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M14 — the live keychain harness, and the ONLY place QtKeychain is exercised beyond
# linking. Gated twice, exactly like tst_sshlive: not built without keychain support, and
# it QSKIPs unless LOFTAIL_TEST_KEYCHAIN is set, because it writes to whatever keyring
# answers on the machine running it.
#
# CI DOES run it now, through packaging/test-keychain/run-keychain-tests.sh, which sets
# that variable and points the whole run at a throwaway GNOME Keyring on a session bus of
# its own — so the keyring it writes to is one dbus-run-session created a moment earlier.
# The plain ctest entry below stays gated: a developer's `ctest` must not open their own
# keyring, and on a KDE box QtKeychain would choose KWallet rather than the daemon the
# harness starts. What still cannot be reached from a Linux runner is the macOS Keychain,
# the Windows Credential Manager and KWallet (CLAUDE.md).
if(LOFTAIL_HAVE_KEYCHAIN)
    qt_add_executable(tst_keychainlive tst_keychainlive.cpp)
    target_link_libraries(tst_keychainlive PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_keychainlive COMMAND tst_keychainlive)
endif()

# M11 — the live SSH harness, and the ONLY place libssh2 is exercised beyond linking.
# Gated twice: it is not built without SSH support, and it QSKIPs unless
# LOFTAIL_TEST_SSH_URL names a disposable remote path — so `ctest` alone still runs
# nothing of it, and that is deliberate: the ordinary suite needs no server.
#
# CI DOES RUN IT NOW, in a job of its own: packaging/test-ssh/run-ssh-tests.sh starts
# three containerised sshd servers (stock, no sftp-server, and busybox with no `stat`),
# points this binary at each in turn, and NAMES THE FUNCTIONS THAT MUST HAVE PASSED per
# server, since a QSKIP is a zero exit status. What is still verified only by hand is
# what no container supplies — password and keyboard-interactive auth, an agent, a
# host-key prompt, and a real network.
if(LOFTAIL_HAVE_SSH AND NOT WIN32)
    # The TCP half of SshSession::connectTo(), with no server of any kind: what the
    # connect does before libssh2 is reached had no coverage that ever ran, tst_sshlive
    # being skipped everywhere but the three-container harness. POSIX only, because the
    # fixture is a raw listening socket whose accept queue is deliberately full.
    qt_add_executable(tst_sshconnect tst_sshconnect.cpp)
    target_link_libraries(tst_sshconnect PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_sshconnect COMMAND tst_sshconnect)
endif()

if(LOFTAIL_HAVE_SSH)
    qt_add_executable(tst_sshlive tst_sshlive.cpp)
    target_link_libraries(tst_sshlive PRIVATE loftail_core Qt6::Network Qt6::Test)
    add_test(NAME tst_sshlive COMMAND tst_sshlive)
endif()

# M12 — a source that can prove its stream is finished, and the live seam's response.
# UNGATED: isComplete() and the take-before-refresh / act-after-ingest ordering are a
# contract of LiveController, not of libarchive, so they are driven through the fake
# fetcher and covered in a build with no codec linked at all.
qt_add_executable(tst_complete tst_complete.cpp)
target_link_libraries(tst_complete PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_complete COMMAND tst_complete)

# M12 — the archive layer, exercised for real. THE CONTRAST WITH tst_sshlive ABOVE IS
# THE POINT: this needs no network, no credentials and no disposable remote path, so
# unlike M11's transport it runs in CI on every push. The fixtures are built at runtime
# by libarchive's own write side (tests/ArchiveFixtures.h) — nothing binary is
# committed — which is why these link the dependency directly as well: loftail_core
# links it PRIVATE, and the fixtures call it.
if(LOFTAIL_HAVE_ARCHIVE)
    foreach(unit archivemembers archivefetcher archivetail archivewaiting)
        qt_add_executable(tst_${unit} tst_${unit}.cpp)
        target_link_libraries(tst_${unit} PRIVATE loftail_core Qt6::Test ${LOFTAIL_ARCHIVE_TARGET})
        add_test(NAME tst_${unit} COMMAND tst_${unit})
    endforeach()

    # The same, through the real MainWindow: one tab per member however it is spelled,
    # the picker shown only when there is a genuine choice, and a remembered format.
    qt_add_executable(tst_archiveopen tst_archiveopen.cpp)
    target_link_libraries(tst_archiveopen
        PRIVATE loftail_ui Qt6::Test Qt6::Widgets ${LOFTAIL_ARCHIVE_TARGET})
    add_test(NAME tst_archiveopen COMMAND tst_archiveopen)
    set_tests_properties(tst_archiveopen PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# M6 — the tail harness: append (incl. a multi-line record split across writes),
# truncate, rotate, and filtered/highlighted append, all driven synchronously via
# LiveController::checkNow() against a real temp file. Core-only, GUILESS.
#
# POSIX-only: the harness relies on mmap seeing appended bytes and on renaming an
# open file (rotation), plus stat-based path identity. Windows uses BufferedLogSource,
# whose rotation and file-sharing semantics are exercised separately by the two ungated
# tests just below — tst_sharedreadfile and tst_pathidentity.
if(NOT WIN32)
    qt_add_executable(tst_tail tst_tail.cpp)
    target_link_libraries(tst_tail PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_tail COMMAND tst_tail)

    # A LOCAL log continued across its rotations (ChainedLogSource): renamed, renamed with
    # the new file late, copied and truncated, copied to a compressed name, and truncated
    # with nothing to recover from. A binary of its own so that tst_tail stays UNALTERED,
    # which is the evidence a log with no scheme behaves as it always has. POSIX for
    # tst_tail's reason; it also reads /proc to see that a rotated-out file is let go.
    qt_add_executable(tst_localrotation tst_localrotation.cpp)
    target_link_libraries(tst_localrotation PRIVATE loftail_core Qt6::Test)
    if(LOFTAIL_HAVE_ARCHIVE)
        target_link_libraries(tst_localrotation PRIVATE ${LOFTAIL_ARCHIVE_TARGET})
    endif()
    add_test(NAME tst_localrotation COMMAND tst_localrotation)

    # M13 — a log that is not there: opening a path before it exists, a log deleted
    # while open, and the grace period that keeps a rotation from flashing an empty
    # view. Beside tst_tail and NOT WIN32 for the same reason — it leans on POSIX
    # mmap + unlink semantics, and Windows must be exercised separately.
    qt_add_executable(tst_waiting tst_waiting.cpp)
    target_link_libraries(tst_waiting PRIVATE loftail_core Qt6::Test)
    add_test(NAME tst_waiting COMMAND tst_waiting)
endif()

# The two above are POSIX-only because of what they lean on; THIS one is what the note
# above owes Windows, and it is therefore UNGATED and deliberately platform-shaped: the
# claim is that appending to, renaming and deleting a log all still succeed while loftail
# holds it open (invariant #5). On POSIX those are free and pass trivially. On Windows
# they are a share mode that has to be asked for, and were not until the file-sharing
# violation surfaced in CI as a delete that would not go through.
qt_add_executable(tst_sharedreadfile tst_sharedreadfile.cpp)
target_link_libraries(tst_sharedreadfile PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_sharedreadfile COMMAND tst_sharedreadfile)

# The other half of what that note owed Windows: rotation-by-replace. pathIdentity() was
# stubbed to 0 there for eight milestones, so a rolled log kept the old file's records
# until its size happened to shrink. UNGATED and at the SOURCE level rather than the
# controller's, because that is the layer the stub was in and the only layer where the
# two platforms differ — tst_tail drives the same question through LiveController, and
# is POSIX-only for reasons that have nothing to do with identity.
qt_add_executable(tst_pathidentity tst_pathidentity.cpp)
target_link_libraries(tst_pathidentity PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_pathidentity COMMAND tst_pathidentity)

# The exec transport's commands and parsing, for a server that will not do SFTP.
# UNGATED: the quoting is a security boundary and must be tested in every build, and the
# injection cases run the generated commands through a real /bin/sh rather than merely
# comparing strings. Needs Qt6::Test only — no libssh2, no network.
qt_add_executable(tst_sshexec tst_sshexec.cpp)
target_link_libraries(tst_sshexec PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_sshexec COMMAND tst_sshexec)

# M16 — which of those commands can measure the file on THIS server, and the proof that
# the answer is usable. UNGATED for the same reason and one stronger: this is the only
# decision the exec transport makes, and the transport itself needs libssh2, a server
# with no working SFTP, and — for the rungs below `stat` — a server missing a utility
# every developer machine has. The two injected seams stand in for all of that, running
# the real commands through a real /bin/sh against real files.
qt_add_executable(tst_execsizeprobe tst_execsizeprobe.cpp)
target_link_libraries(tst_execsizeprobe PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_execsizeprobe COMMAND tst_execsizeprobe)

# Whether an unattended reconnect keeps trying after the far end suddenly wants a person.
# UNGATED, and the case it stands for is one nothing else in the tree can reach: a remote
# machine rebooting, which needs a machine, a reboot and several minutes. The clock is a
# parameter, so the whole window is exercised in microseconds without a server.
qt_add_executable(tst_sshretry tst_sshretry.cpp)
target_link_libraries(tst_sshretry PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_sshretry COMMAND tst_sshretry)

# Who owns a reused SSH connection, when it stops being reusable, and what happens to one
# at shutdown. UNGATED for the fifth time on the same argument: the transport that consumes
# it needs libssh2, a server and a network, so a rule compiled only there is a rule tested
# only there. The cache holds its sessions behind an interface and names no libssh2 type, so
# the whole of the bookkeeping runs here against a fake, with the clock as a parameter.
qt_add_executable(tst_sshsessioncache tst_sshsessioncache.cpp)
target_link_libraries(tst_sshsessioncache PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_sshsessioncache COMMAND tst_sshsessioncache)

# Whether a remote fetch asks the far end to compress, and the rule that says an errand
# never does. UNGATED for the sixth time on the same argument, and here the argument is
# the sharpest it has been: what a compressed connect does can only be seen against a
# real sshd (tst_sshlive), but the DECISION is constexpr and lives in the always-compiled
# header, so a build with no libssh2 states it exactly as well as one with it.
qt_add_executable(tst_sshoptions tst_sshoptions.cpp)
target_link_libraries(tst_sshoptions PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_sshoptions COMMAND tst_sshoptions)

# Whether a libssh2 error code means the SESSION is finished, and the latch that remembers
# it. UNGATED for the fourth time on the same argument, and the situation it stands for is
# the one nothing in CI can stage at all: a machine that goes away under a tab which is
# already connected, which needs a server to connect to and then a server to take away.
# The decision is a pure function of the error code, so the whole of it runs here in
# microseconds with no libssh2 anywhere (bugs.md 30).
qt_add_executable(tst_sshsessionhealth tst_sshsessionhealth.cpp)
target_link_libraries(tst_sshsessionhealth PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_sshsessionhealth COMMAND tst_sshsessionhealth)

# Why the SSH transport takes its socket away from Qt. UNGATED and network-free
# (loopback only): the behaviour worked around is Qt's own, so it must be pinned in a
# build with no SSH support too — and a Qt that stopped doing it would make the whole
# workaround unnecessary, which is worth being told by a failing test.
qt_add_executable(tst_socketdetach tst_socketdetach.cpp)
target_link_libraries(tst_socketdetach PRIVATE loftail_core Qt6::Test Qt6::Network)
add_test(NAME tst_socketdetach COMMAND tst_socketdetach)

# Chrome colours on a dark theme: the placeholder role Qt leaves unset (which rendered
# every hint black on a dark field), and the error/warning/muted hues that used to be
# hardcoded against a light theme. Needs a QApplication — offscreen.
qt_add_executable(tst_uicolors tst_uicolors.cpp)
target_link_libraries(tst_uicolors PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_uicolors COMMAND tst_uicolors)
set_tests_properties(tst_uicolors PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The side panes' title-bar chrome: no name repeated under the tab that already carries
# it, and the measured Qt constraints that made repainting the bar the only option
# (a dock drags only from its own title bar). Needs a QApplication — offscreen.
qt_add_executable(tst_panechrome tst_panechrome.cpp)
target_link_libraries(tst_panechrome PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_panechrome COMMAND tst_panechrome)
set_tests_properties(tst_panechrome PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Help ▸ About: the running binary's own answer to "which build is this", which until
# now lived only in --version. Needs a QApplication for the menu bar — offscreen.
qt_add_executable(tst_about tst_about.cpp)
target_link_libraries(tst_about PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_about COMMAND tst_about)
set_tests_properties(tst_about PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M13 — the same waiting contract for a SPOOLED log: a host that is down, and one that
# goes away mid-tail. Ungated and network-free, over the fake fetcher — the transport
# is the only fake part, exactly as tst_remotetail arranges it.
qt_add_executable(tst_waitingremote tst_waitingremote.cpp)
target_link_libraries(tst_waitingremote PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_waitingremote COMMAND tst_waitingremote)

# Run selection — a run-start regexp splits a file into runs; detection, subset
# restriction + sourceRow mapping, composition with filters, and the live cases
# (append inside the last run, a new run freezing the watched run, an earlier run
# untouched, rescan re-detect). Core-only, GUILESS (LiveController::checkNow()).
qt_add_executable(tst_runselect tst_runselect.cpp)
target_link_libraries(tst_runselect PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_runselect COMMAND tst_runselect)

# M6 — live smoke: the REAL QFileSystemWatcher + poll path under a running event
# loop (a background timer appends "like another process"; the model must grow with
# no manual poke). Core-only, GUILESS.
qt_add_executable(tst_livegui tst_livegui.cpp)
target_link_libraries(tst_livegui PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_livegui COMMAND tst_livegui)

# M2b — the production LogView. Links the UI layer; the geometry mapping and
# clipboard builders are pure, and the header-state round-trip needs QWidget, so
# the test runs under an offscreen QApplication (forced in its own main()).
# The density marks inside the scrollbar, through a real MainWindow. Almost every case
# reads RENDERED PIXELS, because where a mark sits is the whole feature and every widget
# holds the same values whether it is drawn in the right place or not.
qt_add_executable(tst_densitybar tst_densitybar.cpp)
target_link_libraries(tst_densitybar PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_densitybar COMMAND tst_densitybar)

# The wrapped-height memo's COST, counted: ASCII filled eagerly, everything else
# measured once per CODEPOINT however many records carry it, and the whole memo dropped
# by a font change. Links the UI layer (WrapMetrics is font state, so it lives in the
# view) and runs offscreen; it needs a QApplication for QFontMetricsF and nothing else.
qt_add_executable(tst_wrapmetrics tst_wrapmetrics.cpp)
target_link_libraries(tst_wrapmetrics PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_wrapmetrics COMMAND tst_wrapmetrics)
set_tests_properties(tst_wrapmetrics PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(tst_logview tst_logview.cpp)
target_link_libraries(tst_logview PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_logview COMMAND tst_logview)
set_tests_properties(tst_logview PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The Filters pane's defaults: the subsystem and priority axes ship enabled
# (SPEC.md §6), which is only safe if an all-inclusive axis stays inactive, later
# discoveries arrive checked, and a rebind forgets the previous file's names.
# Links the UI layer, runs offscreen.
qt_add_executable(tst_filterpane tst_filterpane.cpp)
target_link_libraries(tst_filterpane PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_filterpane COMMAND tst_filterpane)
set_tests_properties(tst_filterpane PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The Runs pane: the detected runs are a LIST, it takes the pane's spare height, the
# selection travels on the current row (so the arrow keys work), and a repopulation
# during live tail is not a user choice. Links the UI layer, runs offscreen.
qt_add_executable(tst_runpane tst_runpane.cpp)
target_link_libraries(tst_runpane PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_runpane COMMAND tst_runpane)
set_tests_properties(tst_runpane PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The Highlighters pane, where the same axis editor drives one rule among several
# rather than the whole file: a typed regex must reach the rule, selecting another
# rule must show THAT rule's subsystems (the Filters pane's "newly discovered arrives
# checked" rule is wrong here), and an invalid regex must be visible rather than
# silently coloring nothing. Links the UI layer, runs offscreen.
qt_add_executable(tst_highlighterpane tst_highlighterpane.cpp)
target_link_libraries(tst_highlighterpane PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_highlighterpane COMMAND tst_highlighterpane)
set_tests_properties(tst_highlighterpane PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M19 — a highlight rule's effect is a SET of actions, and colour is one of them.
#
# The digest is a second visible subset of one document: last match per opted-in rule,
# bounded by the run and deliberately not by the filters, fenced at a fixed look-back.
# Core-only and guiless like tst_filtercontext, because the derivation is per FILE — the
# view that draws it is the only per-view part. Its live cases are the ones that earn
# their keep: the incremental update has to agree with a one-shot scan while the
# trailing record is still being re-read.
qt_add_executable(tst_digest tst_digest.cpp)
target_link_libraries(tst_digest PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_digest COMMAND tst_digest)

# The rate limit behind the Notify action. UNGATED and clock-injected, because the
# DELIVERY path has no honest CI coverage — the runners are headless with no tray and no
# notification server, so isSystemTrayAvailable() is false and showMessage() is
# unreachable (the tst_sshlive / tst_keychainlive shape). What decides whether a
# notification happens, and what it says, is testable without a desktop and is here.
qt_add_executable(tst_alertpolicy tst_alertpolicy.cpp)
target_link_libraries(tst_alertpolicy PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_alertpolicy COMMAND tst_alertpolicy)

# The digest STRIP: that it is exactly as tall as its rows and not scrolled, that it
# appears and vanishes with its content, that it tracks the table's columns and
# horizontal scroll, and that a digest row wears its own rule's colours while the log
# above stays uncoloured. Links the UI layer, runs offscreen.
qt_add_executable(tst_digestview tst_digestview.cpp)
target_link_libraries(tst_digestview PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_digestview COMMAND tst_digestview)
set_tests_properties(tst_digestview PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M5 — full session round-trip through the real MainWindow (open a file, set
# filters + highlighters, quit, relaunch, confirm restored) and graceful handling
# of a missing last file. Drives two MainWindow instances under an isolated config
# home; links the UI layer and runs offscreen.
qt_add_executable(tst_sessiongui tst_sessiongui.cpp)
target_link_libraries(tst_sessiongui PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_sessiongui COMMAND tst_sessiongui)
set_tests_properties(tst_sessiongui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M3 — the open flow around the Preferences dialog: Esc cancels the open (SPEC.md
# §4) and an accepted pattern opens the file. Drives the real MainWindow and
# dismisses the modal dialog from a timer; UI layer, offscreen, isolated config.
# M18 added the two cases that pin the DEFAULT format end to end — a saved default
# opening a never-seen log with no dialog, and a default that cannot parse one still
# asking. Both need the real open path, because "no dialog appeared" is only
# observable there.
# View ▸ Reload / F5 (SPEC.md §3 "Reloading by hand"). Drives the real MainWindow, because
# the claim is about what SURVIVES a reload — the tab, its views, the filters, the
# highlight rules, and the live watch that stopWorkers() destroys on the way through —
# and none of that lives on the Document alone.
qt_add_executable(tst_reload tst_reload.cpp)
target_link_libraries(tst_reload PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_reload COMMAND tst_reload)
set_tests_properties(tst_reload PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# File ▸ Open Recent (SPEC.md §3): what an entry is CALLED, the tooltip that makes a
# short label safe, and the item that empties the list. Drives the real MainWindow —
# the menu is built in its constructor and rebuilt on every open — and finds everything
# by object name or by the address stashed on each action, never by visible text.
qt_add_executable(tst_recentfiles tst_recentfiles.cpp)
target_link_libraries(tst_recentfiles PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_recentfiles COMMAND tst_recentfiles)
set_tests_properties(tst_recentfiles PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The welcome screen (SPEC.md §3): what a window with no log open shows. Drives a real
# MainWindow, because the page is built and refreshed by that window's own two menu
# funnels and what is under test is what those produce.
qt_add_executable(tst_welcome tst_welcome.cpp)
target_link_libraries(tst_welcome PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_welcome COMMAND tst_welcome)
set_tests_properties(tst_welcome PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(tst_openflow tst_openflow.cpp)
target_link_libraries(tst_openflow PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_openflow COMMAND tst_openflow)
set_tests_properties(tst_openflow PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M18 — the default log format: the store that decides what a default IS, and the
# Preferences dialog where one is entered. What it DOES on an open is tst_openflow's.
qt_add_executable(tst_preferences tst_preferences.cpp)
target_link_libraries(tst_preferences PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_preferences COMMAND tst_preferences)
set_tests_properties(tst_preferences PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The scan indicator and its stop button (SPEC.md §3). Cancelling a scan moved out of
# the File menu and onto the progress bar, so what needs pinning is that the pair
# appears exactly while a scan runs and that the button reaches the cancel seam — the
# partial index a cancel leaves behind is tst_indexcontroller's. Needs the real window,
# since the two are shown by updateStatus() and hidden by onIndexFinished().
qt_add_executable(tst_scanprogress tst_scanprogress.cpp)
target_link_libraries(tst_scanprogress PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_scanprogress COMMAND tst_scanprogress)
set_tests_properties(tst_scanprogress PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M9 — several logs open at once as tabs, and several views onto one log
# (SPEC.md §3, §5a). Covers what multi-document changes: an open adds a tab rather
# than replacing, pane rebinding on a FILE switch but not a view switch, and a file
# closing with its last view. Drives the real MainWindow; UI layer, offscreen.
qt_add_executable(tst_multidoc tst_multidoc.cpp)
target_link_libraries(tst_multidoc PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_multidoc COMMAND tst_multidoc)
set_tests_properties(tst_multidoc PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# What each open log is CALLED on its tab (SPEC.md §3). The rule is a statement about
# the whole SET of open logs, so it is a free function over a list of addresses and is
# driven here directly — every address shape at once, which a window test cannot do
# without a server and an archive. That a real window applies it, and shortens the
# survivors when a log closes, is tst_multidoc's.
qt_add_executable(tst_tablabels tst_tablabels.cpp)
target_link_libraries(tst_tablabels PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_tablabels COMMAND tst_tablabels)
set_tests_properties(tst_tablabels PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The record context menu (SPEC.md §5): what a record offers, and that triggering an
# item reaches the same per-file state a click in the pane would. The pane-level half
# — what each edit MEANS, including that "show only" must not widen as the scan finds
# more — is in tst_filterpane; this covers the assembly, which is the part that needs
# a real window, a real format and a real record. Offscreen, isolated config.
qt_add_executable(tst_recordmenu tst_recordmenu.cpp)
target_link_libraries(tst_recordmenu PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_recordmenu COMMAND tst_recordmenu)
set_tests_properties(tst_recordmenu PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# File ▸ Export Visible (SPEC.md §5): the visible rows written as the log's own bytes.
qt_add_executable(tst_exportvisible tst_exportvisible.cpp)
target_link_libraries(tst_exportvisible PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_exportvisible COMMAND tst_exportvisible)
set_tests_properties(tst_exportvisible PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# What the Find bar REPORTS (SPEC.md §5): which match of how many, that a search wrapped
# round to the other end, and that a query matched nothing. A successful find used to
# report nothing at all, so a wrap read as a teleport. Drives a real MainWindow and finds
# the label by object name; the bounded half of the count is Find::tally's own contract
# and lives in tst_filter, where the bound can be made small rather than the log huge.
qt_add_executable(tst_find tst_find.cpp)
target_link_libraries(tst_find PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_find COMMAND tst_find)
set_tests_properties(tst_find PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Go to Time (SPEC.md §5): the scan that names a row for a time, and what typed digits
# mean in each of the time column's terms. Pure, no QApplication.
qt_add_executable(tst_timejump tst_timejump.cpp)
target_link_libraries(tst_timejump PRIVATE loftail_core Qt6::Test)
add_test(NAME tst_timejump COMMAND tst_timejump)

# Go to Time through a real window: Ctrl+G, the landing at the top, a filtered view, the
# seconds terms, the past-the-end notice, and the fading band read off the pixels.
qt_add_executable(tst_jumptotime tst_jumptotime.cpp)
target_link_libraries(tst_jumptotime PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_jumptotime COMMAND tst_jumptotime)
set_tests_properties(tst_jumptotime PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Changing a filter must not move the reader (SPEC.md §6): the selected record keeps its
# place on screen if it survives, the viewport still shows the same part of the file if it
# does not, and follow is neither attached nor detached by the change. The mechanism is
# pinned view-side in tst_logview; this drives the REAL routes into a re-apply — the
# Filters pane's own controls and View ▸ Clear Filters — plus the two things only a window
# can show: that each of two views of one file keeps its own place (invariant #7), and
# that the one caller which opts out of the anchor still lands where it means to.
# Offscreen, isolated config.
# The filter undo history (SPEC.md §6). Half of it is the rule for what counts as one
# entry, which is value logic and drives FilterUndoStack directly; the other half needs a
# real window, because the history is per LOG, must survive a tab round trip, must not
# record a pane REBIND as an edit, and must leave Escape to the Find bar — and a QAction
# shortcut on Escape breaks that last one with nothing else able to see it.
qt_add_executable(tst_filterundo tst_filterundo.cpp)
target_link_libraries(tst_filterundo PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_filterundo COMMAND tst_filterundo)
set_tests_properties(tst_filterundo PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

qt_add_executable(tst_filteranchor tst_filteranchor.cpp)
target_link_libraries(tst_filteranchor PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_filteranchor COMMAND tst_filteranchor)
set_tests_properties(tst_filteranchor PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Following the newest run (SPEC.md §3a): what the Runs pane opens on is a standing instruction and not a
# run, so a live append that starts a new run moves the view onto it — including on a tab
# in the BACKGROUND — while a run the user pinned is left alone by the same tick. The
# document half is core-side in tst_runselect; this is the wiring that gives it a meaning.
# Offscreen, isolated config.
qt_add_executable(tst_lastrun tst_lastrun.cpp)
target_link_libraries(tst_lastrun PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_lastrun COMMAND tst_lastrun)
set_tests_properties(tst_lastrun PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# M9 — the tab arrangement itself round-trips: the same tabs come back in the same
# order, each view keeping its own column layout and wrap mode.
# Two MainWindow instances over one isolated settings store, offscreen.
qt_add_executable(tst_tabsession tst_tabsession.cpp)
target_link_libraries(tst_tabsession PRIVATE loftail_ui Qt6::Test Qt6::Widgets)
add_test(NAME tst_tabsession COMMAND tst_tabsession)
set_tests_properties(tst_tabsession PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# --- The `threading` label: what ThreadSanitizer is run over ----------------
#
# ARCHITECTURE.md §13. TSan is a supported build (-DLOFTAIL_SANITIZE=thread) but it is
# gated in CI over THIS SUBSET, not the whole suite, and the reason is a property of the
# system Qt rather than of the tests: Qt is not built with TSan, so its internal locking
# is invisible and anything driving widgets and a real event loop reports Qt's own
# queued-connection and glib internals as races. Measured on the UI tests: 11-23 reports
# each, none of them loftail's. Gating on those would mean a suppression file broad
# enough to hide real findings too.
#
# These are the tests that exercise loftail's OWN threads — the indexer, the fetchers,
# the spool registry, the live seam and the call gate — which is where every concurrency
# bug in this project has been. They run at ZERO reports with tests/tsan.supp, so a new
# one means a new bug rather than more noise. Keep that true: a test added here that
# cannot reach zero belongs outside the label, with a note saying why.
set(loftail_threading_tests
    tst_indexcontroller
    tst_spooledsource
    tst_asyncconnect
    tst_promptrelay
    tst_gatestress
    tst_spoolretire
    tst_remotetail
    tst_remoteopen
    tst_waitingremote
    tst_serialopen
    tst_serialdevice  # serial-only
    tst_complete
    tst_livegui
    tst_runselect
    tst_tail            # POSIX-only
    tst_waiting         # POSIX-only
    tst_archivemembers  # libarchive-only
    tst_archivefetcher  # libarchive-only
    tst_archivetail     # libarchive-only
    tst_archivewaiting  # libarchive-only
)
# Label only what this configuration actually defined — several above are conditional,
# and set_tests_properties on a test that does not exist is a configure error.
get_property(loftail_defined_tests DIRECTORY PROPERTY TESTS)
foreach(t IN LISTS loftail_threading_tests)
    if(t IN_LIST loftail_defined_tests)
        set_property(TEST ${t} APPEND PROPERTY LABELS threading)
    endif()
endforeach()

# --- The `perf` label: the wall clock, and the one thing that is NOT counted --
#
# src/bench/bench_index has existed since M2a and was in no CTest case and no CI job, so
# the §11 cost targets it measures were checked exactly as often as somebody remembered
# to run it by hand. `--selftest` writes its own log, runs the same measurements and
# fails on ceilings an ORDER OF MAGNITUDE off those targets — 10 MB/s against 100,
# 166 ms/frame against 16.6 — so what trips one is a complexity regression and not a
# busy machine.
#
# It is DISABLED by default and gates nothing, which is deliberate and is the whole
# reason the counted cases beside it exist. A wall-clock threshold on a shared runner is
# a flake generator: CLAUDE.md records tst_asyncconnect going red at 543 ms with the code
# correct, and that budget is a loose SECOND for exactly that reason. Every cost contract
# that can be stated exactly is stated as a COUNT somewhere in tests/ instead —
# tst_wrapmetrics (glyph measurements per codepoint), tst_estimatedgeometry and
# tst_logview (records re-measured per tick and per frame), tst_densitymap and
# tst_densitybar (rows scanned per slice), tst_filter (rows asked per tally) — and those
# do gate, because a count is exact and fails by an order of magnitude.
#
#   cmake -S . -B build -DLOFTAIL_PERF_TESTS=ON && ctest --test-dir build -L perf
option(LOFTAIL_PERF_TESTS "Run the wall-clock bench_index self-test as a CTest case" OFF)
if(TARGET bench_index)
    add_test(NAME bench_index_selftest COMMAND bench_index --selftest)
    set_tests_properties(bench_index_selftest PROPERTIES LABELS perf)
    if(NOT LOFTAIL_PERF_TESTS)
        set_tests_properties(bench_index_selftest PROPERTIES DISABLED TRUE)
    endif()
endif()

# --- Console subsystem on Windows ------------------------------------------
#
# Qt 6's qt_add_executable() sets WIN32_EXECUTABLE on Windows, which makes the
# target a GUI-subsystem binary with NO console attached. A GUI-subsystem process
# writes nothing to a redirected stdout, so on Windows every one of these test
# binaries ran silently: `ctest --output-on-failure` reported a failure with an
# empty output block, and there was no way to tell an assertion from a crash.
#
# Test binaries are console programs. Say so explicitly, for the same reason
# src/bench is described as console-only. Harmless everywhere else — the property
# is ignored off Windows, and MACOSX_BUNDLE would likewise hide the output in a
# .app rather than printing it.
get_property(loftail_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(target IN LISTS loftail_test_targets)
    if(target MATCHES "^tst_")
        set_target_properties(${target} PROPERTIES
            WIN32_EXECUTABLE FALSE
            MACOSX_BUNDLE FALSE
        )
    endif()
endforeach()

# --- GUARDS.md: the rule-to-guard index, checked mechanically ---------------
#
# CLAUDE.md names on the order of two hundred load-bearing decisions and usually
# names the test case that pins each one. Nothing checked that mapping, so a case
# could be renamed, deleted or weakened and the prose went quietly stale — the
# failure CLAUDE.md itself records for everyColumnStartsWideEnoughForItsOwnHeading
# and severalPickedMembersOpenAsSeveralTabs, both of which guarded nothing while
# appearing to. tests/GUARDS.md is that index; this is what keeps it honest.
#
# Python rather than shell because ctest runs this on the Windows leg too, where
# there is no bash — and the parsing is a table walk plus one `-functions` exec
# per binary, which is a script rather than a program.
#
# A binary the current configuration did not build (the SSH, archive, keychain
# and presets gates, and the two POSIX-only tail tests) is SKIPPED rather than
# failed, decided by whether tests/tst_<x>.cpp exists — so a genuine typo in
# GUARDS.md still fails loudly, and the no-optional-deps leg stays green.
#
# Which binaries THIS configuration defined is read off the directory's own test
# list rather than off the filesystem: a binary left behind by an earlier
# configuration (a presets build, say) is still on disk, and taking that for
# "built here" would fail an entry the current build cannot see.
get_property(loftail_guard_tests DIRECTORY PROPERTY TESTS)
string(REPLACE ";" "\n" loftail_guard_test_lines "${loftail_guard_tests}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/guards_defined_tests.txt
     "${loftail_guard_test_lines}\n")

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME guards_index
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/check_guards.py
                --guards ${CMAKE_CURRENT_SOURCE_DIR}/GUARDS.md
                --source-dir ${CMAKE_CURRENT_SOURCE_DIR}
                --binary-dir ${CMAKE_CURRENT_BINARY_DIR}
                --defined-tests ${CMAKE_CURRENT_BINARY_DIR}/guards_defined_tests.txt)
    set_tests_properties(guards_index PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    message(STATUS "GUARDS.md guard index check: ENABLED")
else()
    message(STATUS "GUARDS.md guard index check: DISABLED (no Python 3 interpreter)")
endif()

# The fuzz targets and their corpus-replay regression cases. The replay half is
# built in every configuration; the libFuzzer half only under -DLOFTAIL_FUZZ=ON.
# Added last, below the guards block, because these are not tst_ binaries of this
# directory and must not be swept by the loops above.
add_subdirectory(fuzz)
