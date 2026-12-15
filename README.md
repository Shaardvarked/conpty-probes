# conpty-probes

Programs that measure how the Windows pseudoconsole (ConPTY) behaves on the machine they run
on, so that Windows builds and host implementations can be compared. The workflow runs them on
GitHub's Windows runners: `windows-2022` (Windows Server 2022, build 20348, x64), `windows-2025`
(Windows Server 2025, build 26100, x64) and `windows-11-arm` (Windows 11, arm64).

## Host combinations

A pseudoconsole is either the one built into Windows (kernel32's functions and the inbox
`conhost.exe`) or Microsoft's open-source host from the NuGet package
`Microsoft.Windows.Console.ConPTY`: a `conpty.dll` that starts the `OpenConsole.exe` beside it,
or the inbox `conhost.exe` when there is none. A combination is named `inbox`, or
`<DLL release>--<OpenConsole release>`, or `<DLL release>--none` for the DLL alone, or
`<DLL release>--wt<Terminal release>` for a package DLL with the `OpenConsole.exe` of a Windows
Terminal release (the workflow input `hosts`; releases 1.17 to 1.22 have no package). The file comes
from the release's zip, or, for a release before 1.17, from its app bundle.

| Set | Combinations |
| --- | --- |
| `inbox` | the built-in pseudoconsole |
| `matched` | each release's DLL with its own OpenConsole |
| `dll` | each release's DLL alone |
| `mixed` | each DLL with every other release's OpenConsole (`env` only) |
| `mixed2` | the oldest DLL with the newest OpenConsole, and the reverse |
| `ref-matched`, `ref-dll` | reference releases: the oldest, the newest, and releases named in `manifest/config.json` |
| `abi-dll` | DLLs whose ShowHide declarations differ (`bool` or `BOOL`) |
| `wt-hosts` | the oldest release's DLL with the `OpenConsole.exe` of each Terminal release in `hosts` |
| `old-hosts` | `inbox`, `matched`, `dll-newest` and `wt-hosts`: run with one release as the versions and `--set old-hosts` |
| `wt-only` | `wt-hosts` alone: the named Terminal hosts and nothing else |

Each DLL's functions are called through the declarations of its own package's `conpty.h`; a
declaration the wrapper does not recognise is not called.

## Kinds of claim

- **inventory**: what exists on the machine (builds, versions, exports, the host that starts).
- **behaviour**: what documented functions do (`CreatePseudoConsole`, `ResizePseudoConsole`,
  `ClosePseudoConsole`, `ReleasePseudoConsole`, `CreatePseudoConsoleAsUser`), and what the
  functions exported by kernel32 or by the package without public documentation do
  (`ClearPseudoConsole`, `ShowHidePseudoConsole`, `ReparentPseudoConsole`). The result
  belongs to the combination measured, not to Windows in general.
- **implementation**: experiments that depend on a private layout (`pack`); run only where the
  layout is identified, and not a statement about any other implementation.
- **instrument**: tests of the harness itself.

## Probes

<!-- generated from manifest/config.json: do not edit -->

| Probe | Combinations | Arms | Repeats | Claim | What it measures |
| --- | --- | --- | --- | --- | --- |
| `env` | inbox + matched + dll + mixed | 1 | 1 | inventory | Build, update revision, edition, architecture; conhost and kernelbase versions and hashes; which pseudoconsole functions kernel32, kernelbase and the DLL export; which host binary actually starts. |
| `precond` | inbox | 1 | 1 | inventory | Preconditions for later probes: administrator rights, job membership, and whether a separate process can attach to a pseudoconsole child's console. |
| `shmtest` | inbox | 5 | 3 | instrument | The record ring itself: a producer killed before reserving, after reserving, mid-payload or before publishing must leave a hole, never a record. |
| `eof` | inbox + matched + dll + mixed2 | 2 | 3 (1 on mixed2) | behaviour | When the output pipe reaches end of file after a short-lived child exits, with and without ReleasePseudoConsole; child exit, host exit and EOF waited for separately before Close. |
| `closeinput` | inbox + matched + dll + mixed2 | 2 | 3 (1 on mixed2) | behaviour | A child blocked in ReadFile or ReadConsoleW when the host closes the input pipe: child exit, host exit and EOF, each from the same barrier. |
| `inputclose` | inbox + ref-matched + ref-dll | 18 | 1 | behaviour | Factorial over child state (idle, ReadFile, ReadConsoleW), input closed or open, and the handle released or retained (two release orders), plus arms matching an earlier harness exactly. |
| `ctrl` | inbox + matched + dll + mixed2 | 1 | 3 (1 on mixed2) | behaviour | Which control events the child receives when the host types Ctrl+C, and what Close does to a running child. |
| `quickexit` | inbox + matched + dll + mixed2 | 12 | 1 | behaviour | Whether a child's last output survives when it exits 0-300 ms after writing, or after a 20-line payload, with and without ReleasePseudoConsole. |
| `asuser` | inbox + matched + dll + mixed2 | 1 | 1 | behaviour | CreatePseudoConsoleAsUser with the probe's own token: which host starts and whether output arrives. |
| `stdio` | inbox + ref-matched + ref-dll | 4 | 1 | behaviour | Where a child's standard output and error land when the host's own are a file: the 2x2 of STARTF_USESTDHANDLES with NULL handles and handle inheritance. |
| `leak` | inbox + matched + dll | 1 | 1 | behaviour | Handles left in the host process, and hosts left running, after 20 create-run-close cycles. |
| `ownerdeath` | inbox + matched + dll + mixed2 | 1 | 3 (1 on mixed2) | behaviour | When the process owning a pseudoconsole is killed: whether its host and child keep running, sampled 0-2000 ms after the kill. |
| `render` | inbox + matched | 23 | 1 | behaviour | The exact bytes the host writes for each catalogue item in its own session (120x50), with requests answered and unanswered, PSEUDOCONSOLE_INHERIT_CURSOR, and a rectangular scroll under DA1 replies with and without conformance level 61. |
| `render-short` (probe `render`) | dll + mixed2 | 4 | 1 | behaviour | A subset of render for the DLL-alone and mixed combinations. |
| `ops` | inbox + matched + abi-dll + mixed2 | 38 | 1 | behaviour | Each operation (ShowHide, Reparent, Clear with and without keeping the cursor row, on interior, row-0 and blank rows) in fresh sessions in four arms (untouched, resize-only, operation-first, resize-first), then resize challenges, a child write that must arrive and process samples; one chained sequence last. |
| `signals` | inbox + ref-matched + ref-dll | 16 | 1 | behaviour | Signals sent before the child exists, while the host waits for its DA1 reply, and after the child is ready; and to a pseudoconsole that never gets a client. |
| `clearcompat` | matched + dll + mixed2 | 14 | 1 | behaviour | Clear(keep) and Clear(no keep) followed by nothing, a resize, Show, Hide, Reparent or another Clear: what the host does with the words that follow, compared with a reference decoder of two reader formats. |
| `pack` | matched + dll + mixed2 | 4 | 1 | implementation | ConptyPackPseudoConsole from duplicated handles, only where the private HPCON layout is identified: resize through the packed handle and both close orders, against a no-Pack control. |
| `input-diag` (probe `input`) | inbox + matched + dll + mixed2 | 22 | 1 | behaviour | What a read returns for one input of each kind (printable, UTF-8 of 2, 3 and 4 bytes, Enter, Escape alone, an arrow, a win32-input-mode key, an SGR mouse press and release), by read API (ReadFile, ReadConsoleW, ReadConsoleInputW) and console mode, with the read pending or the input queued first; cooked line input separately. |
| `input-mand` (probe `input`) | inbox + matched + dll + mixed2 | 98 | 1 | behaviour | Mechanism items each in a fresh session followed by a plain key: Ctrl+Z alone, leading and embedded; Ctrl+C; Ctrl+S, and Ctrl+S then Ctrl+Q; in the modes where each matters, read pending or queued. |
| `input-cat` (probe `input`) | inbox + ref-matched + ref-dll + mixed2 | 9 | 1 | behaviour | The input catalogue (control keys, cursor and function keys in their common forms, modified keys, win32-input-mode, SGR, X10 and urxvt mouse, focus, bracketed paste, kitty and modifyOtherKeys reports, malformed UTF-8 and stray sequences) through every read API and mode, one session per cell. |
| `input-big` (probe `input`) | inbox + ref-matched + ref-dll + mixed2 | 10 | 1 | behaviour | A 64 KiB bracketed paste and a 1 MiB burst, each in a fresh session: totals, hashes and read sizes. |
| `input-cancel` (probe `input`) | inbox + matched + dll + mixed2 | 4 | 1 | behaviour | CancelSynchronousIo on a pending console read, once and then twice in a row, between plain keys: what the cancelled read returns and which later keys reach later reads. |
| `wake-hp` (probe `wake`) | inbox + matched-ends | 150 | 1 | behaviour | Single bytes written while a child reads its console, 50,000 trials per read API and regime (written before the read; at its entry; at a random offset within 1 ms of it; 3 ms into it; or a cursor-position request the child sends itself), in sessions of 5,000 (allocation kept by the cost rule: smoke run 48933258715 measured 30-100 us per trial, 1.3 ms with the offset hold, 3 ms settled): stalls, delayed returns, rescues and lost bytes. |
| `wake` | matched-middle + dll-newest | 30 | 1 | behaviour | As wake-hp, 10,000 trials per read API and regime, on the other matched releases and the newest DLL alone. |
| `query-app` (probe `query`) | inbox + matched + dll + mixed2 | 46 | 1 | behaviour | One query from the child after the negotiation checkpoint (CPR, DA1, DA2, DA3, DSR 5, DECRQM private and ANSI, XTVERSION, OSC 10 and 11, kitty, DECRQSS, XTGETTCAP), with the terminal silent or giving one of two distinct valid replies, and a no-query baseline: what the terminal sees and what reaches the child. |
| `query-start` (probe `query`) | inbox + matched + dll + mixed2 | 14 | 1 | behaviour | Start-up negotiation with DA1 and CPR answered, answered 700 ms late or never, cursor inheritance off and on, answers sent once or twice: request order and timing, and when the child starts. |
| `query-stale` (probe `query`) | inbox + matched + dll + mixed2 | 7 | 1 | behaviour | Stale cursor reports: a resize with CPR unanswered or answered, then a late CPR or a Shift+F3 typed 3 s later; and two cursor requests from the child, back to back or one after the other. |
| `shutdown` | inbox + matched + dll | 15 | 1 | behaviour | ClosePseudoConsole with the output pipe undrained and full (an outstanding child write proven, the backlog measured, then a drain rescue), with the pipe broken, with the input writer blocked and cancelled, with both blocked; before any client, during unanswered negotiation, after a failed child creation, racing Release against attach, and with a close handler that writes; Release on and off where it exists, and a draining control. |
| `input-parse` (probe `input`) | inbox + ref-matched + ref-dll + mixed2 | 15 | 1 | behaviour | Parser state: eight sequences whole, split at their significant points 50 ms apart, split 600 ms apart, and twice in one write, in a cold session and after one win32-input-mode key; and one write in which a sequence straddles byte 4,095, 4,096 or 4,097. |
| `input-conv` (probe `input`) | inbox + ref-matched + ref-dll + mixed2 | 33 | 1 | behaviour | Conversion: UTF-8 input of each length, a combining sequence and a mix, read with the input code page 437, 1252 or 65001 and capacities of 1-4 units and 256; line input with each output code page; the default code pages and keyboard layout recorded. |
| `input-mfp` (probe `input`) | inbox + ref-matched + ref-dll + mixed2 | 9 | 1 | behaviour | Mouse (SGR, X10, urxvt, wheel, two buttons, batches, clicks 100 and 700 ms apart), focus and paste reports, forced and after the child's own mode requests, as records and as VT input. |
| `order` | inbox + matched + dll-newest | 15 | 3 | behaviour | Input through the pipe and through a helper attached to the console with WriteConsoleInputW: each alone, with an idle helper, alternating with acknowledgement, unfenced together, and the pipe after the helper detaches; and injected mouse and focus records. |
| `duplex` | inbox + matched + dll + mixed2 | 1 | 1 | behaviour | The transport reference (non-normative, outside the documented contract): one overlapped duplex pipe as Microsoft Terminal creates it, through gates for creation, a round trip, a write during a pending read, cancellation, liveness and close; a failed gate marks the capability unsupported. |
| `input-smoke` (probe `input`), only when named | inbox + matched + dll + mixed2 | 10 | 1 | behaviour | A few input arms, run only when named, to check the input harness on real hosts. |
| `wake-smoke` (probe `wake`), only when named | inbox + matched + dll + mixed2 | 15 | 1 | behaviour | The wake trials at 500 per session, run only when named, to time them before the full allocation. |
| `query-smoke` (probe `query`), only when named | inbox + matched + dll + mixed2 | 12 | 1 | behaviour | A few query arms, run only when named, to check the harness on real hosts. |
| `shutdown-smoke` (probe `shutdown`), only when named | inbox + matched + dll + mixed2 | 15 | 1 | behaviour | The shutdown arms on the pilot combinations, run only when named. |
| `order-smoke` (probe `order`), only when named | inbox + matched + dll + mixed2 | 15 | 1 | behaviour | The order arms on the pilot combinations, run only when named. |
| `shutdown-inblock` (probe `shutdown`), only when named | inbox + matched + dll | 1 | 1 | behaviour | The inblock arm alone, rerun after its idle child was given a 10-minute hold. |
| `shutdown-inlong` (probe `shutdown`), only when named | inbox + dll-newest | 2 | 3 | behaviour | Task 9 follow-up: input left unread, then ClosePseudoConsole, with the host watched for 120 s after Close where inblock watches 5 s; a writer limit of 64 MiB and of 4 MiB. The host's memory and processor time are sampled each second while it runs. Run only when named. |
| `shutdown-inend` (probe `shutdown`), only when named | inbox + dll-newest | 2 | 3 | behaviour | Task 9 follow-up: inlong with the watch starting as Close returns, the writer's own end recorded, and whatever is still running after the 120 s ended one step at a time (input end closed, output end closed, child terminated, host terminated). Run only when named. |
| `shutdown-inwrite` (probe `shutdown`), only when named | inbox + dll-newest | 2 | 3 | behaviour | Task 9 follow-up: ClosePseudoConsole while a thread is still writing input the child never reads (10 s of writes, no limit): when the writer ends by itself (inwrite) and whether CancelIoEx on the input handle ends it (incancel); a 60 s watch, then the same steps as shutdown-inend for what is still running. Run only when named. |
| `shutdown-instuck` (probe `shutdown`), only when named | dll-newest | 4 | 4 | behaviour | Task 9 follow-up for build 17763 with a package conpty.dll alone, where a session can outlive ClosePseudoConsole: nothing, 1, 4 or 16 MiB of unread input, a watch of 300 s (4 MiB) or 120 s, then the steps of shutdown-inend. Run only when named. |
| `fu-shutdown` (probe `shutdown`), only when named | inbox + matched + dll-newest | 7 | 2 | behaviour | Follow-ups to phase 1: console calls while the output is blocked (lock, with a reading control), Release before the child exists or after it is ready, and input backlogs with the host's memory sampled and an idle gap before Close. |
| `fu-query` (probe `query`), only when named | inbox + matched + dll-newest | 5 | 1 | behaviour | Follow-up: the start-up CPR never answered with the cursor inherited, Close, then a late answer, the child killed, the input pipe closed, the output pipe closed, or a 60 s wait: does the host exit. |
| `fu-input` (probe `input`), only when named | inbox + matched + dll-newest | 6 | 3 | behaviour | Follow-up: four cancellations in a row of a pending read, a line end 8 s later, then lines: how long each CancelSynchronousIo takes and what releases a late one; cancelsync: the reader starts its next read only after the cancelling call has returned. |
| `fu-wake` (probe `wake`), only when named | inbox + dll-newest | 40 | 1 | behaviour | Follow-up: entry-timed wake trials on the inbox host; each stall is given, at random, a 5 s wait, a resize, ESC[I, ESC[0n or a second byte: which of them release the stalled byte. |
| `fu-cancelsync` (probe `input`), only when named | inbox + matched + dll-newest | 3 | 3 | behaviour | Follow-up: cancelhang with the reader starting no read while the main thread is inside CancelSynchronousIo (for any read API). |
| `fu-scroll-ic` (probe `legacy`), only when named | inbox + matched | 18 | 2 | behaviour | Follow-up: the rectangular scrolls with PSEUDOCONSOLE_INHERIT_CURSOR (start-up CPR answered), under DA1 replies with and without 28: whether a host that skips the DA1 wait without cursor inheritance then sends DECCRA. |
| `tree` | inbox + matched + dll | 32 | 2 | behaviour | Process trees: what keeps the host alive with one and two clients, released and retained (root exit, root detach, last detach, Close, a client started later through the same pseudoconsole, a process attaching from outside); control events across process groups (typed, broadcast, Ctrl+Break to a group, reattaching); job objects around the client alone or around the whole pseudoconsole. |
| `nest` | inbox + matched-ends | 9 | 2 | behaviour | Nested pseudoconsoles: a relay inside the outer pseudoconsole runs an inner one (its implementation chosen separately) and forwards both ways unchanged. Bytes at each hop, who answers start-up requests, typed Ctrl+C with the relay's input processed or not, closing from inside and outside, outer resizes with and without forwarding, and the outer console's state before, between and after inner sessions; an unbridged relay as the negative control. |
| `load` | inbox + matched | 26 | 2 | behaviour | Output under load: 10,000 numbered lines, one line overwritten 10,000 times, 1,000 lines of mixed-width text and 2,000 rewrites of 20 fixed rows, written one item per write (counters only, or every write timed) or 64 per write, read fast or on slow schedules (16 KiB after 50 ms, 4 KiB after 10 ms) with every read logged; the child's writes, the bytes on the pipe, the console's own last rows (sample arms) and four end points timed separately; a paced control that writes each state only after the previous one is seen. |
| `legacy` | inbox + matched | 39 | 2 | behaviour | Old-style console calls in the child, one per session, each checked with its getter: text attributes, cursor position, WriteConsoleOutputW, the fill functions, cursor visibility, a second screen buffer (fresh CONOUT$ after each switch, and a resize while it is active), the title and WriteConsoleA with the input and output code pages set independently, character widths under the glyph-width creation flags, and ScrollConsoleScreenBuffer with clipping, overlap and no-op controls under two DA1 replies. |
| `resize` | inbox + matched | 6 | 2 | behaviour | Resizes: 20 paced resizes each acknowledged by the child's size event; a storm of 1,000 ending at a third size, waited until stable, then a liveness challenge; reflow of indexed lines (hard breaks, soft wraps, wide characters, main and alternate screen, wrap at end of line on and off) in the console's cells after each of three resizes. |
| `ident` | inbox + matched-ends + dll-newest | 1 | 1 | inventory | Who the probe process, its pseudoconsole host and a client run as: the user as a kind (no names), integrity level, session, elevation, process and native machine, image path. |
| `restrict` | inbox + matched-ends + dll-newest | 3 | 2 | behaviour | A client started with a restricted token: a duplicate of the probe's own token (control), the same at low integrity, and in a fresh AppContainer; the client reports through the console itself, so creating it, its log and its console use are recorded apart. |
| `s0-env` (probe `env`), only when named | inbox + matched-ends + dll-newest | 1 | 1 | inventory | env run as SYSTEM in session 0 through a scheduled task. |
| `ct-env` (probe `env`), only when named | inbox + matched-ends + dll-newest | 1 | 1 | inventory | env run inside a process-isolated servercore container (with a kernel32-only smoke test and a loader check in nanoserver and servercore first). |
| `s0-ident` (probe `ident`), only when named | inbox + matched-ends + dll-newest | 1 | 1 | inventory | ident run as SYSTEM in session 0 through a scheduled task. |
| `ct-ident` (probe `ident`), only when named | inbox + matched-ends + dll-newest | 1 | 1 | inventory | ident run inside a process-isolated servercore container (with a kernel32-only smoke test and a loader check in nanoserver and servercore first). |
| `s0-eof` (probe `eof`), only when named | inbox + matched-ends + dll-newest | 2 | 1 | behaviour | eof run as SYSTEM in session 0 through a scheduled task. |
| `ct-eof` (probe `eof`), only when named | inbox + matched-ends + dll-newest | 2 | 1 | behaviour | eof run inside a process-isolated servercore container (with a kernel32-only smoke test and a loader check in nanoserver and servercore first). |
| `s0-closeinput` (probe `closeinput`), only when named | inbox + matched-ends + dll-newest | 2 | 1 | behaviour | closeinput run as SYSTEM in session 0 through a scheduled task. |
| `ct-closeinput` (probe `closeinput`), only when named | inbox + matched-ends + dll-newest | 2 | 1 | behaviour | closeinput run inside a process-isolated servercore container (with a kernel32-only smoke test and a loader check in nanoserver and servercore first). |
| `s0-ctrl` (probe `ctrl`), only when named | inbox + matched-ends + dll-newest | 1 | 1 | behaviour | ctrl run as SYSTEM in session 0 through a scheduled task. |
| `ct-ctrl` (probe `ctrl`), only when named | inbox + matched-ends + dll-newest | 1 | 1 | behaviour | ctrl run inside a process-isolated servercore container (with a kernel32-only smoke test and a loader check in nanoserver and servercore first). |
| `s0-ops` (probe `ops`), only when named | inbox + matched-ends + dll-newest | 38 | 1 | behaviour | ops run as SYSTEM in session 0 through a scheduled task. |
| `ct-ops` (probe `ops`), only when named | inbox + matched-ends + dll-newest | 38 | 1 | behaviour | ops run inside a process-isolated servercore container (with a kernel32-only smoke test and a loader check in nanoserver and servercore first). |
| `s0-input-mand` (probe `input`), only when named | inbox + matched-ends + dll-newest | 98 | 1 | behaviour | input-mand run as SYSTEM in session 0 through a scheduled task. |
| `ct-input-mand` (probe `input`), only when named | inbox + matched-ends + dll-newest | 98 | 1 | behaviour | input-mand run inside a process-isolated servercore container (with a kernel32-only smoke test and a loader check in nanoserver and servercore first). |
| `vtout`, only when named | inbox + matched + dll-newest + mixed2-first | 184 | 2 | behaviour | Task 6, part A: one escape sequence per session (src/child/vtitems.h), written with VT processing on: the terminal's bytes between the item's markers, and the console state before and after (cursor, modes, title, colour table, rows and attributes). |
| `input-modes` (probe `input`), only when named | inbox + matched + dll-newest + mixed2-first | 60 | 1 | behaviour | Task 6, part B: input items after the child's own mode request (cursor keys, keypad, backarrow, kitty keyboard, modifyOtherKeys, win32-input-mode, and mouse, focus and paste set then reset), with the same items and no request as the baseline. |
| `query-more` (probe `query`), only when named | inbox + matched + dll-newest + mixed2-first | 112 | 1 | behaviour | Task 6, part C: more queries from the child after the negotiation checkpoint (DECXCPR, window reports, DECRQPSR, DECRQM of ten more modes alone and after a set, DECRQSS of margins, cursor style and protection, OSC 4 and 12, DSR ?996, XTGETTCAP Co and RGB, three DA1 at once), with the terminal silent or giving one of two answers. |
| `vtout-smoke` (probe `vtout`), only when named | inbox + matched + dll-newest + mixed2-first | 20 | 1 | behaviour | A few vtout items, run only when named, to check the vtout harness on real hosts. |
| `input-modes-smoke` (probe `input`), only when named | inbox + matched + dll-newest + mixed2-first | 6 | 1 | behaviour | A few input-modes arms, run only when named, to check the mode requests on real hosts. |
| `query-more-smoke` (probe `query`), only when named | inbox + matched + dll-newest + mixed2-first | 8 | 1 | behaviour | A few query-more arms, run only when named, to check the new requests and replies on real hosts. |
| `input-keys2` (probe `input`), only when named | inbox + matched + dll-newest + mixed2-first | 18 | 1 | behaviour | Task 9: more keys through the input pipe. esc: ESC with a control character (Alt with a control key), with each intermediate byte and with each sequence introducer, each followed by plain keys that show what it left behind. alt: ESC with each other printable character. keys2: function keys 13 to 20, more modified function, editing and arrow keys, Alt as an ESC prefix on named keys, keypad keys and kitty reports with sub-parameters. |
| `input-keys2-smoke` (probe `input`), only when named | inbox + matched + dll-newest + mixed2-first | 4 | 1 | behaviour | A few input-keys2 arms, run only when named, to check the new items on real hosts. |
| `order-keys` (probe `order`), only when named | inbox + matched + dll-newest + mixed2-first | 9 | 1 | behaviour | Task 9: key records of many kinds written by a helper with WriteConsoleInputW (a key-down or a key-up alone, modifier keys alone and around a key, named keys, a repeat count, character-only records, Ctrl+C as a record), each in one call, and what each kind of read returns for it. The last three items are runs of 16, 1,000 and 5,000 keys, each run one WriteConsoleInputW call. The two cooked arms read lines: each item is the letter q, the item and Enter, and the two long runs are left out. |
| `order-keys-smoke` (probe `order`), only when named | inbox + matched + dll-newest + mixed2-first | 6 | 1 | behaviour | Three order-keys arms and three order-modes arms, run only when named, to check the helper's records, the mode changes and the child's own mode changes on real hosts. |
| `hpcon`, only when named | inbox + matched + dll-newest + mixed2-first | 3 | 2 | implementation | Task 9: the heap block behind a pseudoconsole handle and what each pointer-sized slot of it holds, read before the child is created (layout); where slot 0 is a pipe, slot 1 a file handle and slot 2 the host process, slot 1 set to NULL and its handle closed in place of a release, right after the child is created (refclose); and kernel32's ReleasePseudoConsole on a conpty.dll's handle (xrelease). No Close until the waits have ended, as in eof. |
| `sigfill` (probe `shutdown`), only when named | inbox + matched + dll-newest + mixed2-first | 4 | 2 | behaviour | Task 9: calls that signal the host while the test program leaves the output unread: ResizePseudoConsole between two sizes with an idle child on a screen full of text, 2 ms apart (sigfill-idle), and back to back with a child flooding output (sigfill-flood); ClearPseudoConsole (sigfill-clear) and ShowHidePseudoConsole (sigfill-show) with the flooding child. One thread makes the calls until one has not returned for 2 s (watched 3 s more) or all have returned; how many returned, the bytes waiting in the output pipe, whether the call returned once the output was read again, and then Close. In a smoke run every arm runs once. |
| `duplex-split` (probe `duplex`), only when named | inbox + matched + dll-newest + mixed2-first | 2 | 2 | behaviour | Task 9: duplex's gates over two named pipes, one for each direction, whose test-program ends are opened for overlapped I/O; the ends given to CreatePseudoConsole are opened without FILE_FLAG_OVERLAPPED (split) or with it (split-ovl). |
| `duplex-teardown` (probe `duplex`), only when named | inbox + matched + dll-newest + mixed2-first | 5 | 10 | behaviour | Task 9 follow-up: what becomes of the host process after ClosePseudoConsole, by what the test program does with its own pipe ends. ref, split and split-ovl close them at once, without reading the output to its end; split-drain and split-ovl-drain read on until the output pipe ends and close them after that. Each row records when the host ended, counted from the return of ClosePseudoConsole, and ends a host that still runs 30 s after the pipe ends were closed. |
| `order-modes` (probe `order`), only when named | inbox + matched + dll-newest + mixed2-first | 4 | 2 | behaviour | Task 9: the console's input mode set to ten values in turn (the default 0x1f7; the mouse bit alone; with the extended flags, with and without Quick Edit, with window input, with VT input), each read back: by a helper attached to the child's console (inject-modes) or by the child itself (child-modes). The output's length before each change and 400 ms after it (a request for mouse reports or its withdrawal), and what a record reader gets for an SGR mouse press and release written to the input pipe under each mode. child-mouse-exit and child-mouse-kill: the child sets mode 0x90 and exits, or is ended with TerminateProcess, with the session left open: what the host writes then. |
| `flagged`, only when named | inbox + matched-ends | 54 | 1 | behaviour | Task 9: arms of other probes run with creation flags added to CreatePseudoConsole: 0x02 (PSEUDOCONSOLE_RESIZE_QUIRK), 0x04 (PSEUDOCONSOLE_WIN32_INPUT_MODE), both, 0x08 and 0x20, and with none added (f0: the same arms in the same run, for comparison). Paced resizes and two reflow arms, one input of each kind by three readers, the host's bytes for the sequences of render's emit-plain arm, the end of a short session, and the cursor's advance over wide, ambiguous-width and combined characters (legacy's width-0 arm). On the built-in hosts, with the oldest and the newest package as controls. |
| `flagged-smoke` (probe `flagged`), only when named | inbox + matched-ends | 9 | 1 | behaviour | Nine flagged arms, run only when named, to check the flag wrapper on real hosts. |
| `flagged-render` (probe `flagged`), only when named | inbox + matched-ends | 4 | 10 | behaviour | Task 9 follow-up: render's emit-plain arm with no creation flag added and with 0x02, 0x04 and both, ten times each, to tell what a flag changes in the final screen from what varies between rows. |

<!-- end of generated part -->

## How a run works

1. The `manifest` job lists the package's releases and generates the manifest
   (`manifest/generate.py`): every row is one runner, combination, probe, arm and repeat, and
   rows are shuffled with a fixed seed and packed into jobs. A run is defined by its manifest.
   Stage one is the configured matrix; stage two (mode `adaptive`) is the rows that
   `tools/triggers.py` chose from stage one's results by the rules in its header, checked in as
   `manifest/adaptive.json` with the rule and evidence for each row.
2. Each probe job regenerates the same manifest, builds the programs (`build.cmd`, which also
   runs the portable tests), stages its combinations under `C:\cp` and runs `run.ps1`.
3. `conprobe batch` runs each row as its own process in its own job object, with a watchdog;
   after the arm exits it waits for every process the arm started (host, child, helpers) to
   end, and records and contains any that remain.
4. `tools/validate.py` checks every expected row's records; `tools/publish.py` filters them for
   publication (below). The job fails if records are incomplete or publication is refused.

## Records

JSON lines, schema 2. Every record has `schema`, `rec` (its type), `row`, `probe`, `arm` and `n`
(1, 2, ... in its file). Times are raw QueryPerformanceCounter ticks (`qpf` is in `arm-start`).
Byte data is base64 (`*_b64`) with its length (`*_len`) and a lossy display string (`*_disp`)
that is for reading only. The child's own records come from a shared-memory ring (`child`
records, with `child-hole` for a slot a killed producer reserved but never published).

## Publication

Results are uploaded only after `tools/publish.py`: keys not in `tools/public_keys.txt` are
dropped; process ids become per-job tokens; absolute paths become root tokens (`$CP`, `$WIN`,
...); and every string, including decoded output bytes, is scanned for the runner's user and
machine names and for token-shaped strings. One hit refuses publication. Output bytes are never
rewritten. `tests/test_publish.py` checks this with synthetic secrets.

## Running it yourself

With Visual Studio and Python installed:

```
build.cmd
python manifest\generate.py --versions 1.24.260303001,... --pilot --out manifest.json
pwsh ./run.ps1 -Manifest manifest.json -Job j000 -Runner windows-2022
```

`bin\conprobe.exe run probe=eof arm=release row=x out=x.jsonl` runs one arm.
