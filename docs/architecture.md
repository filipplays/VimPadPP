# Architecture

## Components

- `plugin/src/notepadpp_plugin.cpp` implements the Notepad++ plugin interface
  and attaches the integration to the host's Scintilla views.
- `plugin/src/main.cpp` is the standalone Scintilla host.
- `plugin/src/backends/common/` contains the `Manager`, the `Backend`
  interface, and Scintilla/editor-text helpers. `Manager` intercepts messages
  for installed Scintilla windows using a window subclass. Native
  sessions belong to windows; Neovim sessions belong to Scintilla documents.
- `plugin/src/backends/native/` implements the native backend and `VimEngine`.
  The engine's commands, motions, actions, and operators are split across
  source files in that directory.
- `plugin/src/backends/neovim/` implements the Neovim backend. It manages a
  Neovim process and message exchange, synchronizing editor state with
  Scintilla. Its initialization script is `plugin/src/neovim_init.lua`.

The [Makefile](../plugin/Makefile) selects backend sources when building:
native targets define `ENABLE_NATIVE_BACKEND`; Neovim targets compile the
Neovim backend instead. `BACKENDS` changes the native output directory suffix;
it does not provide runtime backend selection. See
[Makefile commands](../plugin/makefile-commands.md) for targets and paths.

## Input and editor flow

The Notepad++ plugin attaches a `Manager` to its Scintilla views. The standalone
integration exposes `InstallVim` and `UninstallVim` for a Scintilla window.
The manager forwards window messages to the selected backend. The native
backend passes relevant keyboard input to `VimEngine`; the Neovim backend
communicates with its process and applies state to the editor. Shared editor
helpers wrap Scintilla messages.

For the Neovim backend, the manager creates a session on a document's first
activation (or first input in the standalone host) and keeps it across tab
switches. Each document
has its own embedded Neovim process; clones in both views share that process.
A session is attached to one view at a time, transferring on focus/input.
Inactive sessions retain their pipes, pending requests, and Vim input state, but
pause response polling. Responses are consumed when the document is attached
again; inactive documents do not receive background edits. Document references
prevent Scintilla pointer reuse until session cleanup. Notepad++ buffer activation
records the buffer identity, and the final close notification releases the session.
Disabling the plugin or shutting down releases all sessions.

A Neovim session failure disables VimPad++ globally. Input routing stops as
soon as the backend reports failure, so host shortcuts remain available during
the error dialog. The manager waits for its outermost dispatch to return before
releasing every session, document reference, view subclass, and keyboard hook;
this avoids destroying a backend during a reentrant callback. The Notepad++
integration then clears its enabled flag and menu checkmark. Visible host text
survives, and enabling VimPad++ again creates fresh sessions from that text.

Each Neovim backend session starts its own embedded Neovim process
and exchanges MessagePack-RPC messages over standard input and output pipes.
Requests have the form `[0, id, method, arguments]`, responses are
`[1, id, error, result]`, and notifications are `[2, method, arguments]`.
For example, the input key `j` is sent as the notification
`[2, "nvim_input", ["j"]]`; names such as `<Esc>` are Neovim key notation
inside the string. The encoder writes multi-byte numbers in big-endian order.

The process starts with the staged `vim-motions-init.lua`. That bootstrap
loads bundled defaults and then an optional user configuration. The first host upload pins the temporary
acwrite buffer and installs its buffer-local write handler, replacing the
legacy bootstrap handler where necessary. A foreign buffer fails synchronization
before its text can replace the host document. A write notification identifies
the buffer and changedtick. After applying that revision the host checks the
active document and the Notepad++ save result, then acknowledges the write
through Lua. Only a successful acknowledgement for the same tick clears
Neovim’s modified flag. Unconfirmed saves produce a Neovim error. Normal response polling uses a timer;
startup and synchronization that replaces Neovim text with the host's text also
make blocking RPC calls. Each blocking RPC has one five-second deadline shared
by its write, partial reads, and intervening notifications. Parent-to-child writes
use an overlapped named pipe and cancel pending I/O on timeout. Other input writes
also have a five-second deadline. Response polling limits each timer turn to
128 messages or ten milliseconds of reading, so a notification stream yields
back to the host.

The Neovim backend separately evaluates `config/vimpad.lua` through its existing
Lua RPC connection when the backend is installed on an editor. The file returns
a table of plugin settings. A missing file uses empty defaults; invalid settings
stop backend setup with an error. Neovim options and mappings go in its init
files. See the [configuration paths](../plugin/makefile-commands.md#neovim-configuration).
The shared manager's message hook checks each session's configured physical
shortcuts before intercepting Ctrl accelerators. Configured shortcuts go straight
to the host's shortcut handling.
Saving writes the current Scintilla text, even if Neovim is waiting for a mapping
or motion character. Later applied edits make the document modified again.
If no host shortcut handles the key, its keydown and translated character
messages pass through to Scintilla. Reloading configurations releases all document
sessions and recreates the visible sessions. This also discards pending Vim input
in those sessions. The native backend currently has no plugin-config loader.

## Yank highlighting

The optional [yank setting](../README.md#yank-highlighting) registers a
buffer-local Lua `TextYankPost` callback during Neovim configuration.
Only explicit yanks outside macro playback send a `vimpad_yank` notification.
It carries the buffer ID, changedtick, first and last marked lines, timeout,
packed ARGB color, view epoch and range information. It never includes register contents. Resuming a
document advances the view epoch so queued notifications from an earlier
attachment cannot flash in the new view.

After applying matching state, the backend maps visible Scintilla display
rows to the inclusive line range. Linewise yanks cover full rows. For
characterwise yanks the callback derives the exclusive end byte from the
last copied string. Block yanks use virtual columns. Scintilla maps the
endpoints to pixels and the overlay paints each visible span separately.
The [shared editor overlay](../plugin/src/backends/common/editor_overlay.cpp)
clips the translucent band to the text area. EasyMotion uses the same window
and bitmap code with a separate painter. A new yank replaces the previous
flash. The existing response timer expires it. Edits, view changes and
EasyMotion activation clear it early.

## EasyMotion line jumps

The [bundled module](../plugin/src/plugins/easymotion/) is available in both
Neovim DLLs. Staging copies its Lua entry point to
`neovim/lua/vimpad/easymotion.lua`. A startup command adds the distribution
directory to the runtime path before loading even a preserved bootstrap.
[Mappings](../README.md#easymotion-line-jumps) are opt-in.

Lua requests `vimpad_jump_begin` with the direction, buffer, tick and cursor.
The shared MessagePack reader answers reverse requests during polling and
blocking calls. The host checks the active view and synchronized revision,
then maps visible Scintilla display rows to unique logical lines. It skips
blank lines, hidden contents and clipped targets. The C++ motion component
assigns prefix-free labels nearest first. A nonactivating layered Win32
window draws a dimmer and opaque red labels over the text area.

The host returns a token immediately. Lua reads the next key with
`getcharstr()`, preserving fast typeahead in Neovim. Each `vimpad_jump_key`
request rechecks the token, view geometry and text. The response cancels,
narrows the labels or gives a one-based row and zero-based byte column.
Lua rechecks the buffer, tick and cursor before moving. Neovim may answer
an outstanding state request during a reverse call, before the move.
The final `vimpad_jump_clear` notification schedules another state sample
so the Scintilla caret updates without another key.

View detachment, losing focus, a click or invalidated geometry cancels the
overlay and interrupts the input wait. Ordinary pending Vim commands retain
their document-session behavior. The overlay never writes to the document.

## Document synchronization

Initial load and external changes use a host snapshot. The backend normalizes
line endings as it stages Lua strings of up to 1 MiB or 32,768 line breaks per
RPC. The final atomic request checks buffer identity, joins partial lines, sets
the buffer in batches, positions the cursor and establishes the checkpoint.
The final request still has a five-second deadline. Staging and recovery use
memory proportional to the document size. The atomic call serializes the
operations without providing transactional rollback.

When host text changes during pending input, the next key uses the same fast
mode query and cancellation path as mouse preparation. It drains outstanding
requests, uploads the host text and sends queued keys followed by the new key.
Host text wins a conflict. An incomplete motion is cancelled and uncommitted
Neovim edits are not merged with external edits.

The Neovim state helper is installed during authoritative host-to-Neovim
synchronization. Per-key requests invoke it with the last applied buffer,
`changedtick`, journal epoch, and edit sequence. The nine-field result is
`[buffer, changedtick, epoch, base-sequence, sequence, kind, payload, cursor,
[mode, visual-anchor, selection-option]]`. Kind 0 omits text, kind 1 carries a
full line snapshot, and kind 2 carries ordered
`[sequence, first-line, last-line, replacement-lines]`
updates. Kind 3 carries the line count for paged recovery when the snapshot
exceeds 32,768 lines or 1 MiB. The host fetches bounded ranges, splitting
oversized lines by byte offset. Each request checks buffer and tick. A stale
page discards the assembled text and requests another snapshot. The host
applies a complete recovery only after rechecking the document.
Line ranges are zero-based and end-exclusive; `[-1, -1, []]` marks a
sequence entry where only `changedtick` advanced.

The helper uses `nvim_buf_attach()` callbacks to retain actual edits rather
than inferring a command's scope. Issuing a response does not release edits:
a later request acknowledging an issued checkpoint releases its older history.
This lets discarded state responses be retried without losing text changes.
Retention is bounded to 1,024 entries and approximately 4 MiB of payload plus
per-entry and per-line accounting. Oversized edits invalidate the journal
before collecting replacement lines. A coalesced change notification schedules
a state request through the response timer, including for edits and writes
initiated without keyboard input. Expired checkpoints, reloads, detach, buffer switches,
and untracked tick changes fall back to a full snapshot with a fresh baseline
where needed. The epoch distinguishes journal lifetimes; the sequence orders
callbacks independently of buffer ticks.

The host validates an entire update batch against the acknowledged baseline
and evolving line count before applying it. It maps line boundaries through
Scintilla, uses one line-ending style for replacement text, and
limits prefix/suffix comparisons to replacement ranges. Both editors retain
one empty logical line after a delete-all update. Full recovery snapshots use
the same replacement helper over the whole document. Notepad++ forwards insert/delete
SCN_MODIFIED events from both views to the session for the actual Scintilla
document. Backend writes are guarded. Unchanged revisions and length avoid
full reads. A changed revision, resumed view, masked notifications or standalone
host triggers comparison against a mirror of up to 64 KiB per block using
SCI_GETRANGEPOINTER. Replacements rebuild the touched blocks. The first
line ending on upload sets the replacement style, with editor mode as fallback. Mixed line endings
can change during replacement; see the
[line-ending review finding](neovim-review-findings.md#7-p2-edits-silently-change-existing-mixed-line-endings).

The acknowledged buffer/tick/epoch/sequence advances only after text and
cursor/selection state are applied, or after authoritative Scintilla text is
successfully pushed to Neovim. Stale and skipped responses do not advance it;
a mismatched delta baseline requests a full snapshot. The host's input revision
counters remain separate and continue to reject outdated state replies.

Ordinary mouse selections are owned by Scintilla until button release or loss
of mouse capture. Before a gesture, the backend queries Neovim's fast
`nvim_get_mode` API, which responds even while a state request waits for input.
Blocking input, an unfinished operator, or a command-line entry consumes the
first click solely to cancel the command, including any drag and release.
The next gesture proceeds normally. An outstanding state reply alone does not
consume a click. The backend drains pending edits before the gesture, ignores
caret notifications generated during it, and rejects state replies that could
restore an older selection. It samples the final anchor and caret after
Scintilla processes the mouse message, including in the standalone host.
A nonempty range becomes characterwise Visual mode through a Lua RPC;
subsequent keys wait for this operation to finish. Conversion preserves drag
direction and accounts for Neovim's inclusive/exclusive selection option and
Scintilla's half-open byte positions. Rectangular and multiple selections are
outside this path. An empty click preserves Insert mode or exits Visual mode.

Incoming RPC bytes, including blocking calls, pass through a persistent MessagePack frame
scanner before value decoding. It preserves progress across pipe chunks and
skips payload bytes without constructing values. Complete messages are decoded
once. Arrays use `array16` or `array32` according to their length. Frames are
limited to 32 MiB, individual payloads to 16 MiB, and complete value trees to
524,288 values. Decoding additionally budgets 64 MiB for value storage and
string payloads across the whole tree; allocation failure becomes an ordinary
communication failure. These are per-message limits. A document can span multiple messages.
An invalid frame still triggers global failure cleanup.
The existing response timer still schedules polling.

## Verification boundaries

The [functional harness](../plugin/tests/README.md) loads the standalone Vim
DLL, creates a Scintilla control, sends Windows input messages, and checks
document text and caret position. It does not load the Notepad++ plugin DLL or
test its lifecycle. [Differential fuzzing](../plugin/tests_fuzzing/README.md)
uses this harness and a local Neovim reference, with documented limitations
for text-changing sequences and Unicode coverage.

Notepad++ integration needs separate coverage for plugin loading and shutdown,
view and document switches, Unicode input, shortcuts, and interactions with
other plugins. Tests that send messages directly to Scintilla can exercise the
subclass while bypassing Notepad++ keyboard routing and shortcuts; exercise
the normal application input path as well when testing those interactions.

The [RPC transport runner](../plugin/tests/neovim/rpc_transport_test.py)
includes a `paged` case. A temporary Lua mapping schedules an 8 MiB change
after input stops. The Windows harness compares every byte of the resulting
33 MiB Scintilla document. This covers both directions of paged transfer
and idle edit delivery through the standalone DLL.

Build and test targets write files. Functional test targets format all JSON
fixtures; fuzzing replaces generated output and may remove `plugin/.nvimlog`.
Follow the authorization rules in [AGENTS.md](../AGENTS.md) before running them.
