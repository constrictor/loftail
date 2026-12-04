# loftail — Planned for Later Releases

**Status:** Draft, 2026-07-20.
**Scope:** User-visible features not yet built. `SPEC.md` describes what has shipped; genuine never-goals live in its §11. This file is the product roadmap — a list of intended features, not a schedule or a commitment to any order.

Each item notes what already-shipped code does to accommodate it, so that adding the feature later is additive rather than a rewrite. Those accommodations are obligations on the code as it stands, not future work — they are the reason these features stay cheap to add. Shipped items are struck through and kept, so the record of which accommodation paid off is not lost — including where it did not, which has been the more useful record so far.

---

## ~~Format autodetection~~ — shipped

Delivered in M8 and specified in `SPEC.md` §4: an unrecognized file's `ConversionPattern` is guessed and pre-filled into the format editor for confirmation, never applied silently, with manual entry remaining authoritative. The accommodation did its job — detection reaches the format layer through the existing `IFormatProvider` seam and produces a *pattern string* fed to the same `PatternCompiler` as manual entry, so it needed no new parsing path and no new UI. See `ARCHITECTURE.md` §9 for the three-layer design (candidate scoring → structural inference → fall back to manual).

## ~~Multiple open files~~ — shipped

Delivered in M9 and specified in `SPEC.md` §5a: several logs open at once as tabs in a central document area, with a second view onto one file available. The four accommodations this file used to list (a `Document` owning all per-file state, no "current file" global, panes binding by signal, a `documents` array in the settings schema) did their job — the work was additive, as intended. See `ARCHITECTURE.md` §12 for the implemented design.

Logs first shipped as dock widgets, which made them draggable into splits and floating windows; that was withdrawn because it put panes and logs in one shared arrangement, where an ordinary pane drag could land the Filters pane on top of the log being read. Side-by-side logs are worth having back — see below.

## Two logs side by side

Compare two logs, or two points in one log, without alt-tabbing: split the document area so two tabs are visible at once, vertically or horizontally.

**Already accommodated:** per-view state is entirely inside `DocumentView`/`LogView` (scroll, selection, wrap, columns, follow), several views onto one file already work, and the session stores views as an ordered array — so this is a layout change, not a state change. It belongs *inside* the document area (a splitter of tab groups, the shape every IDE uses), never by returning logs to the dock layout: what makes the current arrangement predictable is that the panes cannot reach into the document area, and that must survive. The session schema would gain a description of the split, which is why the `views` array is ordered rather than keyed by a layout blob.

## ~~Compressed logs~~ — shipped

~~Open rotated logs directly in their compressed form (`.gz` to start), without decompressing them by hand first.~~

**Shipped in M12**, and rather wider than `.gz`: zip, tar and every compressed tar too. The behavior is in `SPEC.md` §3 and the design in `ARCHITECTURE.md` §6.4.

**This entry's prediction was right, and it is the only one in this file that was.** "A local cache that the paint path reads from" is exactly what shipped, and because M11 had already built that cache the work really was *a second fetcher rather than a second mechanism* — `ArchiveFetcher` beside `SshFetcher`, behind the same spool. The single-forward-pass constraint paid for the second time, and more visibly than the first: an archived log fills in **as it expands** rather than freezing until it is done.

Two things the entry did not anticipate, both worth recording:

- **A compressed source needs a way to say its stream is finished**, which no other source needs and which nothing in `LogSource` could express. It arrived as a non-pure `isComplete()`, by exactly the route `wasReplaced()` took in M11 — the same pattern twice is now evidence that the interface's non-pure-virtual seam is the right shape for "only some sources can answer this".
- **An archive composes with a transport.** A log can be compressed *and* on another machine, and the two are orthogonal — a file type and a way of reaching a file. That fell out for free once the archive fetcher's input was itself an ordinary `LogSource`, but only because the address was spelled as a nested path rather than as a scheme of its own; `archive://` would have needed `archive+ssh://` next.

## Key files and key passphrases

`HostBookmark::keyFile` and `HostBookmark::Auth::KeyFile` have existed since M11 and are **dead**: nothing reads `keyFile` at connect time, and the Open Remote dialog's auth combo does not even offer the option. `SshSession::tryDefaultKeys()` walks `id_ed25519`, `id_ecdsa` and `id_rsa` with a deliberately **empty** passphrase, on the reasoning that a passphrase-protected key belongs in the agent and prompting for one would be a second, differently-shaped password dialog. So today a user whose key is not in an agent and does have a passphrase cannot use it at all, and has to fall back to password auth.

The accommodation that makes this cheap is already in place. M14's `SecretStore` is exactly what a passphrase needs — a place to keep a secret that is not the plain-text bookmark file — and `SshPrompter` already owns "ask a person for a secret, and decide where the answer is kept". The work is a named-key path through `authenticate()`, a second `askPassword()` shape whose prompt says *passphrase* and whose key in the store is the key file rather than the host, and the combo entry that has been missing since M11. Nothing about the seam changes.

Worth doing when someone actually hits it; recorded here because two persisted fields that no code reads look like an oversight rather than a decision, and because the M14 seam is the reason this is now additive.

## ~~Remote log sources (SSH)~~ — shipped

~~Retrieve and follow logs from remote hosts over SSH, rather than only local files. Live updates work the same way — the remote file is polled or streamed for appends.~~

**Shipped in M11**; the behavior is in `SPEC.md` §3 and the design in `ARCHITECTURE.md` §6.3. The accommodation that paid off was *not* the one this entry named. `isRandomAccess()` was expected to become false for a remote source, and it did not: fetching forward into a local spool file makes a remote log randomly seekable after all, so the paint path needed no change whatsoever. What actually made this additive was the **single-forward-pass indexer** — because the indexer only ever scans forward and never seeks back, the spool can be filled and indexed at the same time, which is what turns a remote log into a live one rather than a download. The `LogSource` interface itself held up exactly as intended: two of its six methods gained a remote implementation and nothing above it changed.

## ~~Logs that are not there~~ — shipped

**Shipped in M13**, and it was never in this file, which is the point worth recording. Opening a log before it exists, and keeping one that is deleted while open, were not on the roadmap at all — they were asked for as a question about what loftail *did* when a file was missing, and the honest answer was "refuses, with a message". The behaviour is in `SPEC.md` §3 and the design in `ARCHITECTURE.md` §6.5.

No accommodation was named in advance, and yet it was additive anyway, for a reason worth carrying forward: the **non-pure-virtual seam on `LogSource`** absorbed it, exactly as it had absorbed `wasReplaced()` in M11 and `isComplete()` in M12. Three features, three questions only some sources can answer, one shape. That is now enough of a pattern to be treated as the intended way to extend the interface rather than a coincidence — and it is the accommodation to protect, more than any particular flag.

The prediction this file would have got wrong, had it made one, is where the work landed. It looks like a `LogSource` feature ("a source for a file that is not there") and is not one: what changes is not how bytes are read but whether there are any yet, which is the live controller's existing question. Waiting is a state of the live seam, and no new source type exists.

## ~~Filter with context (`grep -B`/`-A`)~~ — shipped

~~Show N records either side of each filter match, dimmed, so filtering to ERROR keeps what led to it instead of destroying it.~~

**Shipped in M15**, straight out of `ideas/ideas.md` Tier 1 without ever spending time in this file as an open item. The behaviour is in `SPEC.md` §6 and the design in `ARCHITECTURE.md` §7.2.1.

The accommodation named in `ideas/ideas.md` — "`FilteredIndex::setVisible()` takes any ascending list of source ordinals and rebuilds its own prefix sums, so neighbours are just more ordinals" — **was exactly right**, and it is the first prediction in this project's history that was right about the *hard* part rather than the easy one. Every piece of tested geometry, exact and estimated, ran over the widened subset unchanged; the new state really was one bit per visible row.

What it did not anticipate was the live path, and that is where all the work went. Two things fell out of the same property and neither is obvious:

- **Leading context is still a tail append.** Intuition says `-B` needs to insert *behind* rows already emitted, which `FilteredIndex` cannot do. It does not, because of a suffix invariant that makes a new match's leading window already present below the last emitted row — and that invariant needs the run bound to accept a *contiguous* range of ordinals, which turns a previously incidental property of run selection into a load-bearing one. Bookmarks, below, are the feature most likely to want a scattered restriction; if it ever does, this is the thing it breaks.
- **A growing trailing record can orphan the context it pulled in.** The provisional record is the only one whose bytes change, so without context at most its own row can be wrong. With `-B` it may have dragged neighbours in with it, and un-emitting them means re-scanning from where the pop stopped, not from the provisional — restarting at the provisional loses any match inside the popped window, permanently and silently.

## Bookmarks

Mark records of interest and jump between them, so a spot found once can be returned to without re-searching. Bookmarks would be per file and part of the remembered session, and would add a pane alongside filters, highlighters, and presets.

**Not yet accommodated in detail**, but low-risk: a bookmark is a record identity plus a note, and the pane follows the same active-document-binding pattern as the others (`ARCHITECTURE.md` §12.3). The one design point to settle when it is built is what identifies a bookmarked record across a reindex or rotation — a byte offset is not stable, so it likely keys on timestamp plus a content hash.

**One thing M15 added to this entry:** if bookmarks ever grow a *view* mode — "show only bookmarked records" — that restriction would be non-contiguous in ordinal, which is precisely what filter context's tail-append guarantee rules out (`ARCHITECTURE.md` §7.2.1). Composing the two would then need real mid-list insertion in `FilteredIndex`. Navigating between bookmarks, which is what this entry actually proposes, has no such problem.

## ~~A log on a device over a serial line~~ — shipped

**Shipped in M27**, and it was never in this file — which is the fourth time that has happened and is worth recording as a pattern rather than as an oversight. The behaviour is in `SPEC.md` §3 and the design in `ARCHITECTURE.md` §6.10–§6.11.

**No accommodation was named in advance, and it was additive anyway**, for the reason M13's entry already identifies: the seams absorbed it. `SourceFetcher` took a second transport with one branch in `defaultFetcher()`, `SpooledLogSource` derived every `LogSource` predicate from the same `FetchStatus`, and — the one that paid most — **`RemoteLocation::isRemote()` meaning "read through a spool" rather than "on the network"** made `logPathIsSpooled()`, the settings key, the file-pattern target, the display name, the waitable classification and archive composition all work with no edits at all.

**The prediction this file would have got wrong** is where the work landed. It looks like a transport feature and mostly is not: the transport itself is small, because the exec fallback had already solved reading a log with shell commands. What the milestone actually consists of is the three things a tty lacks that an exec channel has — a login, a private stdout with an exit status, and bytes that survive the trip — and all three turned out to be *decisions* rather than plumbing, which is why they are pure classes with their own tests.

**Two things it did not anticipate, both worth recording.** `QUrl` **normalises a host by lowercasing it**, so a device address routed through it parses, normalizes to a fixed point, satisfies every property the address fuzzer asserts, and names a node that does not exist — a whole class of silent failure that no existing rule in the tree predicted. And **`ARCHITECTURE.md` §6.3's "one connection per open file, which is what `scp` does anyway" is false for a UART**: a line permits one opener, so the arrangement that paragraph records as *rejected* for fetchers is the one this transport needs, and the clause that does not carry over had to be answered rather than inherited.

## The restart script and the config editor over a serial console

Both work over SSH and neither is offered on a serial device yet. The restart script *is* offered — see `SPEC.md` §4 — with its clean-run rule relaxed to the exit status alone, because a console carries one stream. The config-file editor's **read** works over the same framed read the log uses; its **write** needs `base64 -d` on the device, and gating it behaviourally on that being present — the ladder shape used three times already in this transport — is the remaining work.

**Already accommodated:** `ExecChannel`'s framing takes a `keepStdErr` flag precisely so the restart script can ask for what every other command discards, and `framedCommand()` already carries arbitrary shell source.

## ~~A serial device list on the welcome page~~ — shipped

`File ▸ Serial` lists what is plugged in, freshly each time it is opened. The welcome page does not, and the difference is deliberate rather than an omission: that page renders the two lists the menus already keep, and a live hardware poll is a different kind of thing.

**Already accommodated, and the obligation it creates is named:** `refreshRemoteHostsMenu()`'s **one enumeration, two renderings** shape is what this would follow. But a surface that is on screen *continuously* cannot be built on `aboutToShow`, so it would need a timer **with a change guard** — compare the enumerated list against the last and return early when equal, `updateTabTitles()`'s rule — or it allocates a `QAction` per device per tick for the life of the window.

**Shipped**, and the accommodation held exactly: one enumeration (`serialEntriesFor()`, now shared by the menu and the page), a two-second timer, and a change guard comparing the rows against the last ones shown. What the entry did not say is *when* the timer may run — only while the welcome page is the page shown, since it is the first timer in the window that runs with nothing open — and that the remembered logs must come from the cached `m_serialDevices` rather than a `serial.json` parse per tick. The section appears only while a device is plugged in. See `SPEC.md` §3 and `ARCHITECTURE.md` §12.2.

## One fetcher per device, serving several logs

Today a device's logs share one session and take turns over it, so two logs on one board halve each other's throughput (`SPEC.md` §3). One fetcher per *device* multiplexing into several spools would read the board once and split the result.

**Not yet accommodated, and the thing it changes is named:** `SourceSpool`'s one-key-one-fetcher model. `SerialDeviceRegistry` already gives a device a single owner, which is the half that exists; what does not is a fetcher that publishes more than one `FetchStatus`.

---

## Relationship to other documents

- `SPEC.md` — what has shipped. When a feature here ships, its user-visible behavior moves into `SPEC.md` and its entry here is struck through, as "Multiple open files" now is.
- `ARCHITECTURE.md` — the accommodations referenced above are implemented, not deferred.
- `PLAN.md` — milestone M8 implemented format autodetection, M9 multiple open files (including the move from dock widgets to a document area), M11 remote logs over SSH, M12 compressed and archived logs, M13 logs that are not there, and M15 filter with context. The remaining items here have no scheduled milestone yet and are listed in that file's "Deliberately deferred" section.
- `ideas/ideas.md` — the brainstorm an item is promoted *from*. M15 came straight out of it, which is what that file is for; the rest of its list is not a commitment.
