# conpty-probes

Small programs that measure how the Windows pseudoconsole (ConPTY) behaves on the machine they
run on, so the behaviour of different Windows builds can be compared. They use only documented
kernel32 functions, looked up at run time, so one binary runs on every build from Windows 10
1809 on. `ReleasePseudoConsole` exists only on newer builds.

The workflow runs them on GitHub's Windows runners: `windows-2022` (Windows Server 2022, build
20348, x64), `windows-2025` (Windows Server 2025, build 26100, x64) and `windows-11-arm`
(Windows 11, arm64). Each job uploads `results-<runner>--<group>.jsonl`; every line carries a `combo` field (`inbox`, or `<dll release>--<OpenConsole release or none>`).

## Host combinations

Besides the pseudoconsole built into Windows (kernel32 and the inbox `conhost.exe`), applications
ship Microsoft's open-source host: a `conpty.dll` and the `OpenConsole.exe` it starts, published as
the NuGet package `Microsoft.Windows.Console.ConPTY`. The DLL starts the `OpenConsole.exe` beside it,
and the inbox `conhost.exe` when there is none. With `CONPROBE_DLL` set to a `conpty.dll`, conprobe
uses that DLL's `Conpty*` functions, and `env` records which host process actually started.

The workflow lists every release on NuGet and runs, on each runner:

| Group | Combinations |
| --- | --- |
| `inbox` | the built-in pseudoconsole; every probe |
| `matched:V` | release V's `conpty.dll` with release V's `OpenConsole.exe`; every probe |
| `dll:V` | release V's `conpty.dll` with no `OpenConsole.exe`, then with every other release's; a shorter set (`env`, `eof`, `closeinput`, `ctrl`, `render1` with requests answered and unanswered, `ops`, `asuser`, `ownerdeath`), so that which half decides each behaviour shows |

## What each probe measures

| Probe | Question |
| --- | --- |
| `env` | The build and update revision, edition, architecture, conhost and kernelbase versions, and which pseudoconsole functions kernel32 and kernelbase export. |
| `eof` | When the output pipe reaches end of file after the child exits: without `ReleasePseudoConsole`, and with it called right after the child starts. Also how long `ClosePseudoConsole` takes. |
| `closeinput` | What happens to a child blocked reading its console input (with `ReadFile` and with `ReadConsoleW`) when the host closes the input pipe: does the read end, fail, or does the child end? |
| `ctrl` | Which console control events the child receives when the host types Ctrl+C (byte 0x03), and then when the host calls `ClosePseudoConsole` while the child is still running. |
| `render` | The exact bytes the host writes for a fixed catalogue of child output (colours, titles set by OSC 0 and by `SetConsoleTitleW`, OSC 8 links, an unknown OSC, mode 2027, combining marks, emoji, CJK, a ZWJ sequence, BEL, a long line, CR, cursor moves, the alternate screen, focus-event mode). It covers three cases: requests left unanswered; cursor-position and device-attribute requests answered; and `PSEUDOCONSOLE_INHERIT_CURSOR`. It also records when the child's first output arrived, so a host that waits for a reply shows up as a delay. Each item also runs alone in its own session (`item-…` variants) on a 120×50 screen, since the host repaints its screen and a whole catalogue can overpaint earlier items. |
| `ops` | Every pseudoconsole operation in turn on a running child: resize to 100×30, 60×20, 0×0 (invalid) and back; clear, keeping the cursor row and not; show/hide; reparent to a window of the host's and back to none; duplicating the host process handle; and, with a `conpty.dll`, packing a new handle from the three underneath and resizing through it. After every operation that is not a resize, a check resize to 81×25 or 80×25 shows whether the host still handles signals. Each records whether the function exists, its result, and the bytes the host wrote; the child logs every change it sees in its window and buffer size, cursor, first rows, window visibility, owner and parent, and every input event (window-size, focus, key). |
| `asuser` | `CreatePseudoConsoleAsUser` with the probe's own token: which host starts, and whether a child's output arrives. |
| `quickexit` | A child that writes a marker and exits after 0, 10, 30, 100 or 300 ms, with and without `ReleasePseudoConsole`: does the marker reach the terminal? |
| `ownerdeath` | When the process that owns a pseudoconsole is killed, whether its conhost and its child keep running, and which control events the child gets. |
| `stdio` | With the host's own standard output redirected to a file, where a child writing to its standard output handle lands: in that file or in the pseudoconsole. Three ways of starting the child: as Microsoft's sample does (no standard handles given) with handle inheritance off and on, and with `STARTF_USESTDHANDLES` and NULL handles. |
| `leak` | Whether each create-run-close cycle leaves a handle in the host process or a conhost running (20 cycles). |

Every other probe starts the child with `STARTF_USESTDHANDLES` and NULL handles, and the child
talks to its console through `CONIN$` and `CONOUT$` whenever its standard handles are not console
handles, so a redirected host does not change what they measure.

The child, `conchild.exe`, writes what it observes (console modes, reads, control events, ticks) to
a side log file with timestamps. conprobe puts those timestamps on its own timeline, so results
show what the child saw even when nothing comes back through the pseudoconsole.

## Output

One JSON object per line. Every line has `probe`, `variant` and `run` (each timing-sensitive
probe runs three times). Times are milliseconds. In byte captures, every byte outside printable
ASCII is written `\xNN`.

## Running it yourself

From a Visual Studio developer prompt or any shell with Visual Studio installed:

```
build.cmd
pwsh ./run.ps1 -Out results.jsonl
```

`bin\conprobe.exe PROBE` runs one probe (`all` runs every probe once).
