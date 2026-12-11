# conpty-probes

Small programs that measure how the Windows pseudoconsole (ConPTY) behaves on the machine they
run on, so the behaviour of different Windows builds can be compared. They use only documented
kernel32 functions, looked up at run time, so one binary runs on every build from Windows 10
1809 on. `ReleasePseudoConsole` exists only on newer builds.

The workflow runs them on GitHub's Windows runners: `windows-2022` (Windows Server 2022, build
20348, x64), `windows-2025` (Windows Server 2025, build 26100, x64) and `windows-11-arm`
(Windows 11, arm64). Each job uploads `results-<runner>.jsonl`.

## What each probe measures

| Probe | Question |
| --- | --- |
| `env` | The build and update revision, edition, architecture, conhost and kernelbase versions, and which pseudoconsole functions kernel32 and kernelbase export. |
| `eof` | When the output pipe reaches end of file after the child exits: without `ReleasePseudoConsole`, and with it called right after the child starts. Also how long `ClosePseudoConsole` takes. |
| `closeinput` | What happens to a child blocked reading its console input (with `ReadFile` and with `ReadConsoleW`) when the host closes the input pipe: does the read end, fail, or does the child end? |
| `ctrl` | Which console control events the child receives when the host types Ctrl+C (byte 0x03), and then when the host calls `ClosePseudoConsole` while the child is still running. |
| `render` | The exact bytes the host writes for a fixed catalogue of child output (colours, titles set by OSC 0 and by `SetConsoleTitleW`, OSC 8 links, an unknown OSC, mode 2027, combining marks, emoji, CJK, a ZWJ sequence, BEL, a long line, CR, cursor moves, the alternate screen, focus-event mode). It covers three cases: requests left unanswered; cursor-position and device-attribute requests answered; and `PSEUDOCONSOLE_INHERIT_CURSOR`. It also records when the child's first output arrived, so a host that waits for a reply shows up as a delay. |
| `ownerdeath` | When the process that owns a pseudoconsole is killed, whether its conhost and its child keep running, and which control events the child gets. |
| `stdio` | With the host's own standard output redirected to a file, whether the child's output ever lands in that file instead of the pseudoconsole: with handle inheritance off and on. |
| `leak` | Whether each create-run-close cycle leaves a handle in the host process or a conhost running (20 cycles). |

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
