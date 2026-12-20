# Unreleased changes

## Yank highlighting · 2026-12-20

- Added optional [yank highlighting](../README.md#yank-highlighting) for the
  Neovim backend. Enable it with `yank_highlight = true` in the settings
  table, or customize the duration and color. The default flash lasts 150 ms.
- Shared the overlay drawing code with EasyMotion. The flash follows the copied
  range without editing text, changing selection or creating undo entries.

## EasyMotion · 2026-12-20

- Added optional [Normal mode line jumps](../README.md#easymotion-line-jumps)
  to the Neovim backend. Users can map `motion.down` and `motion.up` from
  `require("vimpad.easymotion")` without installing a third-party plugin.
- Red labels mark the first nonblank character of each eligible visible line.
  Typing a prefix narrows the choices.
  Esc cancels without changing text or undo history.
- Added [portable and Wine checks](../plugin/tests/README.md#easymotion).
  Verify shortcut routing, theme contrast and high-DPI positioning in
  Notepad++ before release.

## Neovim synchronization and large files · 2026-12-20

- Guard the Notepad++ document against snapshots from a different Neovim buffer.
- Cancel an incomplete command and drain pending replies after external edits.
  Continue with the host text and replay queued keys. Concurrent edits are
  not merged.
- Confirm Neovim writes against the document, changedtick and host save result.
  Request state for deferred edits and saves even when no key follows.
- Avoid full text reads for ordinary movement in Notepad++ using Scintilla
  modification notifications. Use a segmented mirror for range updates.
- Split uploads and recovery into bounded RPCs, including very long lines.
  Keep the existing transport budgets and global failure policy.

See [architecture](architecture.md#document-synchronization) and the
[backend](../plugin/src/backends/neovim/neovim_backend.cpp).

### Verification before release

The portable checks, both Windows backend builds, all 102 Neovim functional
cases with a 200 ms wait and the focused Wine integration suite passed.
The [RPC harness](../plugin/tests/neovim/rpc_transport_test.cpp) loaded a
33 MiB document in Scintilla and verified the entire result after a deferred
8 MiB replacement forced paged recovery. It also checked a same-length
external edit during a pending find at 65,535, 65,536 and 65,537 lines.
The headless
[state test](../plugin/tests/neovim/state_snapshot_test.py) covers staged
pages, stale reads, foreign buffers, write acknowledgements and change
notifications. Separate local headless checks of the Lua helpers recovered
a 33 MiB line, 655,361 short lines and 100 MiB across 819,201 lines. These
checks do not establish an end-to-end file size limit.

Verify real Notepad++ saves,
cancelled Save As, same-length external edits, clone notifications and
large-file latency and memory before release. The Wine harness runs the
standalone DLL. Full recovery still assembles the text
in memory, and replacement can normalize mixed line endings.
