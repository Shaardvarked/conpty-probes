#!/usr/bin/env python3
"""Builds and runs the probes on this machine and writes one text file per probe.

  python3 -I unix/run_native.py RUNS OUTDIR [all|pidreuse]

Darwin: the Python probes, darwin/holder_ioctl.c and c/pidreuse.c. Linux: the Python probes, the C probes of
linux/ and c/pidreuse.c (through sudo when sudo asks for no password, so that it can set the next process
number). Each probe runs in a session led by this program's child, with no controlling terminal. Nothing is
installed, and nothing is written outside OUTDIR. The machine's name is not recorded. With "pidreuse" only
c/pidreuse.c is built and run."""
import os
import platform
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def sh(cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=60).stdout.strip()
    except (OSError, subprocess.SubprocessError) as e:
        return f"({e.__class__.__name__})"


def system(out):
    u = os.uname()
    lines = [f"uname: {u.sysname} {u.release} {u.version} {u.machine}", f"python: {platform.python_version()}"]
    if u.sysname == "Darwin":
        lines += [f"sw_vers: {sh(['/usr/bin/sw_vers', '-productVersion'])} {sh(['/usr/bin/sw_vers', '-buildVersion'])}"]
    if u.sysname == "Linux":
        for line in Path("/etc/os-release").read_text().splitlines() if Path("/etc/os-release").exists() else []:
            if line.startswith("PRETTY_NAME="):
                lines.append("os-release: " + line.split("=", 1)[1].strip('"'))
        lines.append("libc: " + " ".join(platform.libc_ver()))
        for name in ("pid_max", "ns_last_pid"):
            p = Path("/proc/sys/kernel") / name
            lines.append(f"{name}: {p.read_text().strip() if p.exists() else 'absent'}")
    lines.append("cc: " + (sh(["cc", "--version"]).splitlines() or ["none"])[0])
    (out / "system.txt").write_text("\n".join(lines) + "\n")


def build(out, src, name, notes):
    exe = out / "bin" / name
    r = subprocess.run(["cc", "-O2", "-o", str(exe), str(src)], capture_output=True, text=True)
    if r.returncode != 0:
        notes.append(f"build of {name} failed: {r.stderr.strip()[:400]}")
        return None
    return exe


def run(out, outfile, label, cmd, timeout):
    with open(out / f"{outfile}.txt", "a") as f:
        f.write(f"##### {label}\n")
        f.flush()
        try:
            r = subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=timeout)
            f.write(f"##### exit {r.returncode}\n")
        except subprocess.TimeoutExpired:
            f.write(f"##### timeout after {timeout} s\n")
        except OSError as e:
            f.write(f"##### not run: {e}\n")


def work(runs, out, only="all"):
    (out / "bin").mkdir(parents=True, exist_ok=True)
    system(out)
    notes = []
    sysname = os.uname().sysname

    def py(name, *args):
        return [sys.executable, "-I", str(HERE / "py" / name), *args]

    if only != "pidreuse":
        for variant in ("close-first", "exit-first"):
            for _ in range(runs):
                run(out, "leader_exit_hup", f"leader_exit_hup {variant}", py("leader_exit_hup.py", variant), 120)
        run(out, "leader_exit_unread", "leader_exit_unread", py("leader_exit_unread.py"), 300)
        for _ in range(runs):
            run(out, "holder_calls", "holder_calls", py("holder_calls.py"), 60)
        for name in ("leader_exit_stopped", "last_close", "exit_waits_output", "stopped_signal", "orphaned_group", "killpg"):
            run(out, name, f"{name} {runs}", py(f"{name}.py", str(runs)), 600)

        if sysname == "Darwin":
            exe = build(out, HERE / "darwin" / "holder_ioctl.c", "holder_ioctl", notes)
            for _ in range(runs if exe else 0):
                run(out, "holder_ioctl", "holder_ioctl", [str(exe)], 60)
        if sysname == "Linux":
            cases = ([("hup", [a, b]) for a in "01" for b in "01"] + [("oldpgrp", [m]) for m in ("a", "a2", "b", "b2")]
                     + [("lastslave", []), ("leader", []), ("pidfdgrp", [])] + [("leaderexit", [m]) for m in ("run", "stop")])
            exes = {}
            for name, args in cases:
                if name not in exes:
                    exes[name] = build(out, HERE / "linux" / f"{name}.c", name, notes)
                for _ in range(runs if exes[name] else 0):
                    run(out, name, " ".join([name, *args]), [str(exes[name]), *args], 120)
    exe = build(out, HERE / "c" / "pidreuse.c", "pidreuse", notes)
    if exe:
        sudo = sysname == "Linux" and subprocess.run(["sudo", "-n", "true"], capture_output=True).returncode == 0
        run(out, "pidreuse", "pidreuse", (["sudo", "-n"] if sudo else []) + [str(exe)], 3300)
    (out / "notes.txt").write_text("\n".join(notes) + ("\n" if notes else ""))
    for f in (out / "bin").iterdir():
        f.unlink()
    (out / "bin").rmdir()


def main():
    runs, out = int(sys.argv[1]), Path(sys.argv[2]).resolve()
    only = sys.argv[3] if len(sys.argv) > 3 else "all"
    if only not in ("all", "pidreuse"):
        sys.exit(f"unknown choice {only!r}: all or pidreuse")
    out.mkdir(parents=True, exist_ok=True)
    pid = os.fork()
    if pid == 0:
        os.setsid()
        work(runs, out, only)
        os._exit(0)
    _, status = os.waitpid(pid, 0)
    sys.exit(0 if status == 0 else 1)


main()
