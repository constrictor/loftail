# Bugs

Defects in shipped behaviour — things that do the wrong thing, not things that
are missing. Gaps and rough edges belong in `improvements.md`.

A fixed entry is **removed** from this file rather than kept as prose. Numbers are
never reused, so one named here, in `CLAUDE.md` or in a commit message stays
findable in the git history — and the rule a fix established lives in `CLAUDE.md`
beside the code it binds, which is where it is of use, while the guard that holds
it down is named in `tests/GUARDS.md`.

Passes run and closed:

- **2026-08-18**, entries 1–22. Three agents driving the real UI (Xvfb + xdotool,
  screenshots measured with PIL) over the record table, the panes and the window,
  and a fourth reading the code.
- **2026-08-29**, entries 24–41. The same method, four agents over the working
  tree and the real application.
- **2026-09-07**, entries 42–49. No agent drove the UI at all: these came out of
  building test infrastructure — a coverage measurement, five libFuzzer targets
  over the parsers, a mutation harness — so every one was found by a machine
  rather than by somebody looking. The last five arrived in a chain, each the
  previous one's fix asserting a property whole and the fuzzer answering with
  another address that is not a fixed point of its own normal form, for a reason
  having nothing to do with the one before it.
- **2026-09-26**, entry 50 — the same chain's sixth link, found by the same fuzzer
  within a minute of M27's `serial://` scheme existing. `RemoteLocation::parse()`'s
  serial branch is hand-cut because `QUrl` lowercases a host, and it inherited none of
  `QUrl::StrictMode`'s refusals: an invalid percent escape was decoded *leniently* into
  different bytes, whose normal form then moved again on the next pass. Fixed by
  refusing it, and the general rule is in `CLAUDE.md` — a branch written by hand in
  place of a parser has to ask for each of that parser's refusals by name.

- **2026-10-19**, entries 51–53, found while building M28 and all fixed with it. 51 was
  `ConsoleFetcher` (then `SerialFetcher`) comparing a serial log's options before its first
  sign-in against a default-constructed copy, so any non-default preset waited for ever on
  "Applying the new settings"; a new test's 200 ms poll found it. 52 was the framed command's
  begin marker landing on the end of the shell's prompt once `stty -echo` had taken, so every
  command after the byte-safety probe went unanswered on a real console; 53 was telnet's CR LF
  leaving a stray `\r` on every command after `stty raw`. 52 and 53 were found only by driving
  the real application against a real pty — every fixture had written a newline of its own
  before each answer — and the fixtures now behave like a terminal.

- **2026-10-20**, entries 54–57, found while making a discovered log follow its device and
  all fixed with it. 54 was Avahi's resolver being freed after its first answer, so an
  address moving under a service that stays registered was never reported; 55 was the
  resolver that replaced it being let go on failure, so a device off its network for longer
  than Avahi's resolver timeout was never followed when it came back — found by the real
  application, a test's quick kill-and-republish never reaching the timeout. 56 was the end
  marker landing on an interactive shell's prompt after a multi-line command, so Restart App
  over any real console (serial since M27, telnet since M28) waited out its five-minute
  deadline with the script long finished; the fixture had never run a restart script, running
  each line of one as a shell of its own. 57 was a raw read a few bytes short of its bound
  being taken for a full one, the end marker's own line making up the difference, and read
  into the log as data. 55 and 56 were found only by driving the real application against a
  real Avahi daemon and a real shell on a pty.

- **2026-10-21**, entry 58 — the chain's seventh link, found by `fuzz_address` on the first CI
  run after M28 merged, and the same bill bugs.md 50 named for a different hand-cut branch.
  `discover://`'s parser took everything up to the first `/` as the type name, so
  `discover://u:secret@Type/id/p` parsed as a type called `u:secret@Type`, and
  `toDisplayString()` wrote it back verbatim: a password on screen, in the one shape every
  other reader of a URL calls userinfo, by a route `withoutPassword()` never sees because the
  address parsed. A raw `@` in the authority is refused now, as QUrl would have read it as
  userinfo the scheme does not have, and the display encodes an `@` a type name genuinely
  holds.

- **2026-10-21**, entry 59 — the eighth, from the same fuzzer an hour later and older than
  M28. `sftp://h/;.xz%2f` was not an archive address as written, normalized to
  `ssh://h:22/;.xz/` once the encoded `/` was decoded, and that one is: a bare stream with
  nothing after the slash, whose own normal form is `ssh://h:22/;.xz`. Which layer an address
  belongs to is decided on its raw text (entry 49's ruling) while a remote path's normal form
  is decoded, and `%2F` is the one escape whose decoding moves that decision.
  `normalizeLogPath()` now runs to a fixed point, bounded, exactly as `cleanedToFixedPoint()`
  does for entry 47 — a repair rather than a refusal, a file name being unable to hold a `/`.

- **2026-11-12**, entry 60 — reported by the user, older than M28 and not specific to it. A
  remote log's open is granted ONE permission to ask a person something (a host key, a
  password, and through it the keychain rung), and `SshFetcher::reconnect()` consumed it on
  the first attempt whatever that attempt did. A session restored while the machine was off
  spent it on a refused connect or a device discovery could not find, so when the machine
  came up the retry was unattended and latched `remoteType:Ajax needs a password and there is
  no way to ask for one here.` for the life of the tab — with the password typed last session
  and one prompt (or one keychain read) away. The permission is now spent only by an attempt
  that reached a server (`SshSession::reachedServer()`), and carried to the next one until
  then, as an impatient retry rather than with the open's full timeout.

- **2026-12-01**, entry 61 — reported by the user, with a screenshot of `top` on the device: a
  column of `tail -c +1 /media/depot/logs/vmsapp.log` processes, all children of one SSH
  connection, all asleep. The exec transport's streaming read (`streamReadCommand()`, fix (d)
  of the SSH-speed work) dropped a stream by closing its channel, on the written belief that
  the server would close the pipe and the `tail` would die of SIGPIPE. OpenSSH does — and
  every server in the harness was OpenSSH. Dropbear keeps a session channel open until its
  process exits, so a `tail` blocked writing into a window nobody would read again slept
  for the life of the connection. The fetcher's stall probe read 4 KB at offset 0 every
  30 s on an idle log, started a `tail -c +1` to do it and gave it up at the next read: one
  leaked process per probe per open log, on exactly the servers the fallback exists for.
  Fixed twice over: a read nothing follows (`ReadPattern::Isolated` — the head probe, the
  size ladder's proof read) runs the bounded `readCommand()`, which `head` ends on the far
  end; and a stream announces its PID (`echo $$; exec tail …`) and is `kill`ed by it before
  its channel is closed. A Dropbear server joined the harness, which is the only place
  the second half can be seen failing.

Entry 23 is what is left, and it is not waiting on a patch: it is a standing
product decision nobody has taken.

---

### 23. The Highlighters pane imposes a ~450 px minimum width on the whole pane dock under Breeze

`HighlighterPane::minimumSizeHint()` measures **417×231 under Fusion and 450×255
under Breeze** (measured at HEAD on 2026-09-07), against `FilterPane`'s 68×68 and
83×83. The width comes from the button row under the rule table — `New`, `Remove`,
`Clear`, `↑`, `↓`, `Copy From…` — where Fusion floors a *text* button at 80 px
whatever it says, plus the spacing between them and the 2 × 6 px of
`AxisEditor::kSideMargin` the row is indented by. Turning `Up` and `Down` into
glyphs has already been done and bought ~19 px under Fusion but only ~6 under
Breeze, so the floor stands: a `QPushButton` with a word in it has a size hint,
and a size hint is a floor.

Because the panes are **tabbed into one dock area** (`MainWindow.cpp`,
`tabifyDockWidget`), that floor is the whole pane dock's floor — it applies while
the Filters or Runs tab is the one on screen just as much as while the
Highlighters tab is. So on a Breeze desktop, which is the reference KDE desktop
and what the user runs, the pane dock cannot be dragged narrower than about
450 px, and it takes those pixels from the log view for the whole session. The
Filters pane, whose five axes live in a `QScrollArea`, imposes no such floor: its
minimum is two orders smaller and it answers a narrow dock with a scrollbar.

Present since M19 put the button row there. Not something to fix blind — the
answers are all product decisions with costs: iconise the buttons that are still
words (which loses the words that say what they do, and `AxisEditor` already
reversed an auto-raise experiment on the argument that a frameless glyph does not
read as a button), wrap the row onto two lines, put the less-used three behind a
menu, or accept the floor and say so. Worth a decision rather than a patch.

It interacts with entry 19's work on the log view's own width budget: the seed
that keeps the message column on screen is measured against the viewport it is
given, and a dock that cannot be narrowed below 450 px is the other half of how
that viewport gets small in the first place.

---

## Seen but not confirmed

Not findings. Recorded so the next pass knows where to look rather than
rediscovering them.

- **The application exited twice, silently.** No output on stdout or stderr, no
  message, both times shortly after a screenshot-and-drag sequence in the panes.
  Not reproducible deliberately afterwards — the same drag ran clean repeatedly.
  Distinct from entry 2, which aborts loudly with a stack trace.
- **The empty rule table's placeholder may not be muted.** It measured at full
  text brightness (peak 252,252,252, brighter than the New button's label at 240)
  while the pane's `placeholderText` role measured `#42464a` after show. That
  looks like `applyPlaceholderColour()` reading the palette during `buildUi()`,
  before the widget's final palette resolves — but it could not be separated
  cleanly from subpixel antialiasing in the capture.
- **The Notify degrade path is still unexercised.** The review box has a live
  session bus, so notifications reported as supported and the bell buttons
  behaved normally. Whether a disabled Notify button is drawn distinguishably
  from an off one remains unknown, on what `CLAUDE.md` says is the common path on
  a stock GNOME/Wayland session.

Six more, all noticed while fixing the 2026-08-29 entries and none of them driven
against a running application. They are adjacent to what was fixed rather than part
of it, which is why they were left rather than folded in.

- **`Document::messageText()` searches text the Message column does not show.**
  It returns the whole tail past `recordStartRe`'s match, so under a pattern that
  writes a field after `%m` — `%m (%c)%n` — the text axis and Find search
  `hello (a.b.c)` while the column shows `hello`, contradicting that function's own
  comment. Named in entry 24 and deliberately not taken with it: entry 24's fix is
  about which regex supplies a *field*, and this is about where the message ends.
- **`Document::reparseTimestamps()` skips a multi-line record under the same kind of
  pattern.** It matches `recordRe` against a record's first line, and `recordRe` is
  anchored, so a record whose message runs to several lines does not match it and
  keeps its old-zone timestamp when the source zone is changed. Same root as entry 24
  and outside its fix for the same reason.
- **A format that compiles to zero fields leaves the tab with no header until it is
  resized.** Entry 29's repair is on the resume path. `onIndexFinished` re-seeds the
  widths but never re-lays the chrome, so a log opened under an empty or uncompilable
  pattern — which is supported, and renders as plain text — still has no header band
  when the pattern is corrected in Preferences, the column count going 0 to n by a
  route entry 29's funnel is not on.
- **One poll of silence survives entry 30 on the exec transport.** `runCommand()`
  latches the dead-session flag when its read is cut short even though it returns
  true, because whether partial output is an *answer* is decidable only in the caller
  that parses it. A blip therefore costs the rest of that poll, and only becomes
  visible if the very next poll's stat also fails.
- **A failed `beginGeneration()` in the rotation branch leaves the session's handle on
  the new file and the published generation on the old.** Entry 40's fix stops the
  fetch and keeps the error, which is the visible half; a later poll that does not
  re-detect the rotation could still append new-file bytes at old offsets. The
  exposure is unchanged from before the fix rather than introduced by it.
- **A filtered live log's provisional record loses its selection highlight every
  tick.** The per-tick pop and re-add is a removal as far as `QItemSelectionModel` is
  concerned, so the row is dropped from the selection while remaining the current
  record. Noticed while writing entry 33's filtered regression case, which works
  around it; it predates that work.
- **`SshFetchOptions`' process-global hash is unsynchronised, and is correct today only
  by accident of when it is used.** `setSshFetchOptions()` writes it from the GUI thread
  before the fetcher exists and `sshFetchOptions()` is read once, inside `start()`, so
  nothing races — but nothing in the type says so, and the moment anything reads it
  again from a worker it is a data race. M27's serial equivalent DOES read its options
  on every poll (that is what makes "change the settings on the fly" work), so
  `SerialFetchOptions` is mutex-guarded from the start; this one is not. Found by
  reading rather than by a failure, and no sanitizer would reach it, because no test
  edits a saved host's poll cadence while a tab on that host is open.
- **`remove()` on a store file from the future answers TRUE, having done nothing.**
  `HostBookmarkStore::remove()`, `PresetStore`'s equivalent and
  `SerialProfileStore::removePreset()`/`forgetPath()` all read the list, find no such
  entry in what this build can see — a file from the future reads as empty by design
  (`SchemaVersion.h`) — and return "nothing to do" without reaching a write funnel. The
  file is correctly left alone, which is the half that matters; what is wrong is only
  the answer, and a caller that reports success on it tells the user an entry was
  removed while it is still there. Noticed while adding the third store to that rule
  rather than by a failure, and deliberately NOT fixed in one store alone: two stores
  disagreeing about one question is worse than the shared wart. The fix is the guard in
  all of them, which wants one commit of its own.
