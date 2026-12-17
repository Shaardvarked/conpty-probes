#!/usr/bin/env python3
"""Builds and runs the probes on this machine and writes one text file per probe.

  python3 -I unix/run_native.py RUNS OUTDIR [all|pidreuse|sessid|second|followup|third|both|fourth|python-user|refuse|ending]

"all" (the default) is the first batch: the Python probes of py/ named in FIRST, c/sessid.c and c/pidreuse.c, and
on Linux the C probes of linux/. pidreuse runs through sudo where sudo asks for no password (Linux only), so that
it can set the next process number. All probes run one after the other in one session, led by this program's
child, which has no controlling terminal; their standard input is /dev/null. Nothing is installed, and nothing is
written outside OUTDIR. The machine's name is not recorded. With "pidreuse" only c/pidreuse.c is built and run,
with "sessid" only c/sessid.c, with "sidreuse" only c/sidreuse.c, with "facts" only c/ptyfacts.c, with "tiocsig"
only py/tiocsig_more.py. With "second" the second batch is run and nothing else: py/kq_signal.py,
kq_proc.py, kq_tty.py, proc_state.py, traced.py, refuse.py, tty_master.py and master_end.py, and on Darwin
darwin/spawn.c; on Linux, which has no kqueue, refuse.py, tty_master.py, master_end.py and linux/pidfdtrace.c.
traced.py's tracer, darwin/attach.c, is signed ad hoc with the debugger entitlement of darwin/debugger.plist;
refuse.py runs through sudo where sudo asks for no password. A probe that does not end at its time limit is
killed; one that SIGKILL does not end either is left, and the next probe starts. With "followup" only the cases
added to py/tty_master.py (FOLLOWUP) and py/kq_signal.py (exec) after the second batch's first runs are run.

"fourth" runs the second batch, py/tiocsig_more.py, c/ptyfacts.c and, on Linux, linux/pidfdstate.c, in two passes.
The first pass runs every probe as a user that is not root: where this program runs as root (a BSD guest), as
nobody, through py/asuser.py, from a copy of py/ and of the programs it built in a directory of its own that nobody
may read; elsewhere as the user this program runs as. refuse.py runs as root in that pass, as before. The second pass
runs the same probes but refuse.py as root, into OUTDIR/as-root, which has a system.txt of its own: directly where
this program is root, through sudo where sudo asks for no password, and not at all elsewhere. "python-user" runs the
first batch's Python probes once, as "fourth" runs its first pass. "refuse" runs py/refuse.py alone, as root (through
sudo where this program is not root), from a copy in a directory on a file system that honours set-id bits.
"ending" runs py/master_end.py as "fourth" runs its first pass, then refuse.py as "refuse" does, then master_end.py
as root into OUTDIR/as-root as "fourth" runs its second pass. Each system.txt says whom the probes ran as."""
import os
import platform
import pwd
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PYDIR = HERE / "py"           # where py() takes the Python probes from: a copy that nobody may read in a pass as nobody
WRAP = []                     # what a probe's command is run through in this pass: asuser.py, sudo, or nothing


def sh(cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=60).stdout.strip()
    except (OSError, subprocess.SubprocessError) as e:
        return f"({e.__class__.__name__})"


def system(out, probes_as=None):
    u = os.uname()
    lines = [f"uname: {u.sysname} {u.release} {u.version} {u.machine}", f"python: {platform.python_version()}", f"runs as root: {'yes' if os.geteuid() == 0 else 'no'}"]
    if probes_as:
        lines.append(f"probes run as: {probes_as}")
    if u.sysname == "Darwin":
        lines += [f"sw_vers: {sh(['/usr/bin/sw_vers', '-productVersion'])} {sh(['/usr/bin/sw_vers', '-buildVersion'])}"]
        lines += [f"sdk: {sh(['xcrun', '--show-sdk-path'])} {sh(['xcrun', '--show-sdk-version'])}"]
    if u.sysname == "Linux":
        for line in Path("/etc/os-release").read_text().splitlines() if Path("/etc/os-release").exists() else []:
            if line.startswith("PRETTY_NAME="):
                lines.append("os-release: " + line.split("=", 1)[1].strip('"'))
        lines.append("libc: " + " ".join(platform.libc_ver()))
        for name in ("pid_max", "ns_last_pid"):
            p = Path("/proc/sys/kernel") / name
            lines.append(f"{name}: {p.read_text().strip() if p.exists() else 'absent'}")
        mounts = Path("/proc/mounts").read_text().splitlines() if Path("/proc/mounts").exists() else []
        lines += [f"devpts: {m.split()[1]} {m.split()[3]}" for m in mounts if m.split()[:1] == ["devpts"]] or ["devpts: not in /proc/mounts"]
    lines.append("cc: " + (sh(["cc", "--version"]).splitlines() or ["none"])[0])
    (out / "system.txt").write_text("\n".join(lines) + "\n")


def build(out, src, name, notes, first=()):
    """Compiles src into OUT/bin (or the pass's own directory for programs, BINDIR). `first` are options tried first
    and left out if the build fails with them."""
    exe = (BINDIR or out / "bin") / name
    for opts in ([list(first), []] if first else [[]]):
        r = subprocess.run(["cc", "-O2", "-Wno-deprecated-declarations", *opts, "-o", str(exe), str(src)], capture_output=True, text=True)
        if r.returncode == 0:
            if first and not opts:
                notes.append(f"{name} was built without {' '.join(first)}")
            return exe
    notes.append(f"build of {name} failed: {r.stderr.strip()[:400]}")
    return None


def has_sudo():
    """Whether sudo runs a command here without asking for a password. A BSD guest has no sudo at all."""
    try:
        return subprocess.run(["sudo", "-n", "true"], capture_output=True).returncode == 0
    except OSError:
        return False


def PYDIR_RESET():
    """Back to this checkout's own probes, run as this program runs."""
    global PYDIR, WRAP, BINDIR
    PYDIR, WRAP, BINDIR = HERE / "py", [], None


def descendants(pid):
    """The processes that have pid for an ancestor, as ps lists them now."""
    kids = {}
    for line in subprocess.run(["ps", "-ax", "-o", "pid=", "-o", "ppid="], capture_output=True, text=True).stdout.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0].isdigit() and parts[1].isdigit():
            kids.setdefault(int(parts[1]), []).append(int(parts[0]))
    out, todo = [], [pid]
    while todo:
        for k in kids.get(todo.pop(), []):
            out.append(k)
            todo.append(k)
    return out


BINDIR = None


def run(out, outfile, label, cmd, timeout, env=None, own=False):
    """Runs one probe. Its command goes through the pass's WRAP, unless `own` says the probe sees to its own ids
    (refuse.py, pidreuse)."""
    wrap = [] if own else WRAP
    if wrap[:1] == ["sudo"] and env:
        extra = [f"{k}={v}" for k, v in env.items() if os.environ.get(k) != v]
        wrap = wrap + (["env", *extra] if extra else [])
    cmd = wrap + list(cmd)
    with open(out / f"{outfile}.txt", "a") as f:
        f.write(f"##### {label}\n")
        f.flush()
        try:
            p = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, env=env, cwd="/" if wrap else None)
        except OSError as e:
            f.write(f"##### not run: {e}\n")
            return
        try:
            f.write(f"##### exit {p.wait(timeout=timeout)}\n")
        except subprocess.TimeoutExpired:
            pids = descendants(p.pid)                  # a probe's own children too; it is not there to end them
            if wrap[:1] == ["sudo"]:                   # root's processes: this program may not signal them itself
                subprocess.run(["sudo", "-n", "kill", "-9", *map(str, pids)], capture_output=True)
            for pid in pids:
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
            p.kill()
            try:
                p.wait(timeout=10)
                f.write(f"##### timeout after {timeout} s\n")
            except subprocess.TimeoutExpired:
                f.write(f"##### timeout after {timeout} s, and SIGKILL did not end it\n")


FOLLOWUP = {"tty_master": ("queues-other-ways",)}     # the cases added after the last whole run; and spawn_fail with the word threads


def second(runs, out, notes, py, refuse=True):
    """The second batch (refuse.py left out when refuse is False)."""
    darwin = os.uname().sysname == "Darwin"
    sudo = has_sudo()
    uid = os.getuid() or pwd.getpwnam("nobody").pw_uid          # run as root, the other user is nobody
    if os.uname().sysname == "Linux":                 # no kqueue: the kq probes, proc_state and traced are not for Linux; linux/pidfdtrace.c is
        notes.append(f"sudo without a password: {'yes' if sudo else 'no'}")
        if refuse:
            run(out, "refuse", f"refuse {runs}", (["sudo", "-n"] if sudo else []) + py("refuse.py", str(runs), str(uid)), 300, own=True)
        run(out, "tty_master", f"tty_master {runs}", py("tty_master.py", str(runs)), 1800)
        run(out, "master_end", f"master_end {runs}", py("master_end.py", str(runs)), 900)
        linux_c(runs, out, notes, ("pidfdtrace",))
        return
    for name in ("kq_signal", "kq_proc", "kq_tty", "proc_state"):
        run(out, name, f"{name} {runs}", py(f"{name}.py", str(runs)), 900)
    env = dict(os.environ)
    exe = build(out, HERE / "darwin" / "attach.c", "attach", notes)      # traced.py's tracer; on Darwin it is signed too
    if exe and darwin:
        r = subprocess.run(["codesign", "-s", "-", "--entitlements", str(HERE / "darwin" / "debugger.plist"), "-f", str(exe)], capture_output=True, text=True)
        if r.returncode != 0:
            notes.append(f"codesign of attach failed: {r.stderr.strip()[:300]}")
    if exe:
        env["PROBE_ATTACH"] = str(exe)
    if darwin:
        notes.append("DevToolsSecurity: " + sh(["/usr/sbin/DevToolsSecurity", "-status"]))
    run(out, "traced", f"traced {runs}", py("traced.py", str(runs)), 900, env)
    if darwin:
        exe = build(out, HERE / "darwin" / "spawn.c", "spawn", notes)
        if exe:
            run(out, "spawn", f"spawn {runs}", [str(exe), str(runs)], 300)
    notes.append(f"sudo without a password: {'yes' if sudo else 'no'}")
    if refuse:
        run(out, "refuse", f"refuse {runs}", (["sudo", "-n"] if sudo else []) + py("refuse.py", str(runs), str(uid)), 300, own=True)
    run(out, "tty_master", f"tty_master {runs}", py("tty_master.py", str(runs)), 1800)
    run(out, "master_end", f"master_end {runs}", py("master_end.py", str(runs)), 900)


def nobody():
    """(uid, gid) of nobody: the user that is not root, where this program runs as root."""
    try:
        p = pwd.getpwnam("nobody")
        return p.pw_uid, p.pw_gid
    except KeyError:
        return 65534, 65534


def as_user(out):
    """Sets up a pass whose probes run as a user that is not root. Gives (whom they run as, a directory to remove)."""
    global PYDIR, WRAP, BINDIR
    if os.geteuid() != 0:
        PYDIR, WRAP, BINDIR = HERE / "py", [], None
        return f"this machine's user (uid {os.getuid()}), which is not root", None
    uid, gid = nobody()
    place = Path(tempfile.mkdtemp(prefix="probes-", dir="/tmp"))
    shutil.copytree(HERE / "py", place / "py", ignore=shutil.ignore_patterns("__pycache__"))
    (place / "bin").mkdir()
    for d in (place, place / "py", place / "bin"):
        d.chmod(0o755)
    for f in (place / "py").iterdir():
        f.chmod(0o644)
    PYDIR, BINDIR = place / "py", place / "bin"
    WRAP = [sys.executable, "-I", str(PYDIR / "asuser.py"), str(uid), str(gid), "--"]
    return f"nobody (uid {uid}, gid {gid}, no supplementary groups), but refuse.py, which runs as root", place


def as_root():
    """Sets up a pass whose probes run as root. Gives whom they run as, or None where this machine does not allow it."""
    global PYDIR, WRAP, BINDIR
    PYDIR, BINDIR = HERE / "py", None
    if os.geteuid() == 0:
        WRAP = []
        return "root"
    if has_sudo():
        WRAP = ["sudo", "-n"]
        return "root, through sudo"
    return None


def refuse_alone(runs, out, notes):
    """refuse.py alone, as root (through sudo where this program is not root). It runs from a copy of py/ in a directory that every user may enter, on
    a file system not mounted nosuid, where there is one: its setid-child case looks for such a directory in /tmp, /var/tmp and its own, and on some
    systems the first two are mounted nosuid."""
    place = None
    for base in ("/tmp", "/var/tmp", "/usr/local", "/opt", "/"):
        try:
            if os.path.isdir(base) and os.access(base, os.W_OK) and os.stat(base).st_mode & 0o001 and not os.statvfs(base).f_flag & os.ST_NOSUID:
                place = Path(tempfile.mkdtemp(prefix="probes-", dir=base))
                break
        except OSError:
            continue
    src = HERE / "py"
    if place:
        shutil.copytree(src, place / "py", ignore=shutil.ignore_patterns("__pycache__"))
        (place / "c").mkdir()
        shutil.copy2(HERE / "c" / "winch.c", place / "c" / "winch.c")      # refuse.py's *-winch cases build it
        for d in (place, place / "py", place / "c"):
            d.chmod(0o755)
        for f in [*(place / "py").iterdir(), place / "c" / "winch.c"]:
            f.chmod(0o644)
        src = place / "py"
        notes.append(f"refuse.py ran from a copy of the probes in {place.parent}")
    sudo = os.geteuid() != 0 and has_sudo()
    uid = os.getuid() or pwd.getpwnam("nobody").pw_uid          # run as root, the other user is nobody
    run(out, "refuse", f"refuse {runs}", (["sudo", "-n"] if sudo else []) + [sys.executable, "-I", str(src / "refuse.py"), str(runs), str(uid)], 300,
        own=True)
    if place:
        shutil.rmtree(place, ignore_errors=True)


def fourth_pass(runs, out, notes, py, refuse):
    """One pass of the fourth batch."""
    second(runs, out, notes, py, refuse)
    run(out, "tiocsig_more", f"tiocsig_more {runs}", py("tiocsig_more.py", str(runs)), 600)
    linux_c(runs, out, notes, ("pidfdstate",))
    exe = build(out, HERE / "c" / "ptyfacts.c", "ptyfacts", notes)
    if exe:
        run(out, "ptyfacts", f"ptyfacts {runs}", [str(exe), str(runs)], 120)


def third(runs, out, notes):
    """The third batch (Darwin): a failing posix_spawn, the ceilings, and the time fork takes."""
    if os.uname().sysname != "Darwin":
        notes.append("the third batch is for Darwin alone")
        return
    exe = build(out, HERE / "darwin" / "spawn_fail.c", "spawn_fail", notes)
    if exe:
        run(out, "spawn_fail", f"spawn_fail {runs}", [str(exe), str(runs)], 1800)
    exe = build(out, HERE / "darwin" / "ceilings.c", "ceilings", notes)
    if exe:
        # the pty table is one for the whole system: that case runs on a runner's machine alone
        pty = ["pty"] if os.environ.get("GITHUB_ACTIONS") == "true" else []
        run(out, "ceilings", " ".join(["ceilings", str(runs), *pty]), [str(exe), str(runs), *pty], 600)
    exe = build(out, HERE / "darwin" / "fork_cost.c", "fork_cost", notes)
    if exe:
        run(out, "fork_cost", f"fork_cost {runs} plain", [str(exe), str(runs), "plain"], 600)
        signed = out / "bin" / "fork_cost_runtime"
        signed.write_bytes(exe.read_bytes())
        signed.chmod(0o755)
        r = subprocess.run(["codesign", "-s", "-", "-o", "runtime", "-f", str(signed)], capture_output=True, text=True)
        if r.returncode != 0:
            notes.append(f"codesign of fork_cost with the runtime option failed: {r.stderr.strip()[:300]}")
        else:
            run(out, "fork_cost", f"fork_cost {runs} runtime", [str(signed), str(runs), "runtime"], 600)
        signed = out / "bin" / "fork_cost_jit"
        signed.write_bytes(exe.read_bytes())
        signed.chmod(0o755)
        r = subprocess.run(["codesign", "-s", "-", "-o", "runtime", "--entitlements", str(HERE / "darwin" / "jit.plist"), "-f", str(signed)], capture_output=True, text=True)
        if r.returncode != 0:
            notes.append(f"codesign of fork_cost with the runtime option and the allow-jit entitlement failed: {r.stderr.strip()[:300]}")
        else:
            run(out, "fork_cost", f"fork_cost {runs} runtime-jit", [str(signed), str(runs), "runtime-jit"], 600)
    notes.append("DevToolsSecurity: " + sh(["/usr/sbin/DevToolsSecurity", "-status"]))
    sudo = has_sudo()
    notes.append(f"sudo without a password: {'yes' if sudo else 'no'}")


def sessid(runs, out, notes):
    exe = build(out, HERE / "c" / "sessid.c", "sessid", notes, first=("-DHAVE_WAITID",))
    if exe:
        run(out, "sessid", f"sessid {runs}", [str(exe), str(runs)], 300)


FIRST = ("leader_exit_hup", "leader_exit_stopped", "last_close", "holder_calls", "exit_waits_output", "stopped_signal", "orphaned_group", "killpg")
LINUX_C = [("hup", ["plain", "clocal", "second-holder", "clocal-second-holder"]), ("oldpgrp", ["a", "a2", "b", "b2"]), ("lastslave", ["devtty", "bare"]),
           ("leader", [None]), ("pidfdgrp", [None]), ("leaderexit", ["run", "stop", "orphaned-stop", "orphaned-stop-default"]),
           ("pidfdstate", ["life", "exec", "other"]), ("pidfdtrace", ["traceme", "attached", "tracer-ends"])]


def linux_c(runs, out, notes, names=None):
    """The C probes of unix/linux, all of them or those named; on Linux alone."""
    if os.uname().sysname != "Linux":
        return
    for name, cases in LINUX_C:
        exe = build(out, HERE / "linux" / f"{name}.c", name, notes) if names is None or name in names else None
        for case in cases if exe else []:
            for n in range(1, runs + 1):
                args = ([case] if case else []) + [str(n)]
                run(out, name, " ".join([name, *args]), [str(exe), *args], 120)


def work(runs, out, only="all"):
    (out / "bin").mkdir(parents=True, exist_ok=True)
    notes = []
    sysname = os.uname().sysname

    def py(name, *args):
        return [sys.executable, "-I", str(PYDIR / name), *args]

    if only in ("fourth", "python-user", "ending"):
        whom, place = as_user(out)
        system(out, whom)
        if only == "fourth":
            fourth_pass(runs, out, notes, py, True)
        elif only == "ending":
            run(out, "master_end", f"master_end {runs}", py("master_end.py", str(runs)), 900)
        else:
            for name in FIRST:
                run(out, name, f"{name} {runs}", py(f"{name}.py", str(runs)), 1500)
        if place:
            shutil.rmtree(place, ignore_errors=True)
        if only == "ending":
            refuse_alone(runs, out, notes)
        if only in ("fourth", "ending"):
            whom = as_root()
            if whom is None:
                notes.append("no pass as root: this program is not root, and sudo asks for a password or is not there")
            else:
                second_out = out / "as-root"
                (second_out / "bin").mkdir(parents=True, exist_ok=True)
                system(second_out, whom)
                root_notes = []
                if only == "fourth":
                    fourth_pass(runs, second_out, root_notes, py, False)
                else:
                    run(second_out, "master_end", f"master_end {runs}", py("master_end.py", str(runs)), 900)
                (second_out / "notes.txt").write_text("\n".join(dict.fromkeys(root_notes)) + ("\n" if root_notes else ""))
                for f in (second_out / "bin").iterdir():
                    f.unlink()
                (second_out / "bin").rmdir()
        PYDIR_RESET()
    elif only == "refuse":
        system(out, "root" if os.geteuid() == 0 else "root, through sudo" if has_sudo() else "this machine's user, which is not root (no sudo)")
    else:
        system(out)
    if only in ("fourth", "python-user", "ending"):
        pass
    elif only == "refuse":
        refuse_alone(runs, out, notes)
    elif only == "second":
        second(runs, out, notes, py)
    elif only == "third":
        third(runs, out, notes)
    elif only == "both":
        second(runs, out, notes, py)
        third(runs, out, notes)
    elif only == "followup":
        for name, cases in FOLLOWUP.items():
            run(out, name, f"{name} {runs} followup", py(f"{name}.py", str(runs), *cases), 600)
        exe = build(out, HERE / "darwin" / "spawn_fail.c", "spawn_fail", notes) if sysname == "Darwin" else None
        if exe:
            run(out, "spawn_fail", f"spawn_fail {runs} threads", [str(exe), str(runs), "threads"], 1800)
    elif only == "sessid":
        sessid(runs, out, notes)
    elif only == "python":
        for name in FIRST:
            run(out, name, f"{name} {runs}", py(f"{name}.py", str(runs)), 1500)
    elif only == "pidfdstate":
        linux_c(runs, out, notes, ("pidfdstate",))
    elif only == "tiocsig":
        run(out, "tiocsig_more", f"tiocsig_more {runs}", py("tiocsig_more.py", str(runs)), 600)
    elif only == "facts":
        exe = build(out, HERE / "c" / "ptyfacts.c", "ptyfacts", notes)
        if exe:
            run(out, "ptyfacts", f"ptyfacts {runs}", [str(exe), str(runs)], 120)
    elif only == "sidreuse":
        exe = build(out, HERE / "c" / "sidreuse.c", "sidreuse", notes)
        if exe:
            run(out, "sidreuse", f"sidreuse {runs}", [str(exe), str(runs)], 3600)
    elif only != "pidreuse":
        sessid(runs, out, notes)
        for name in FIRST:
            run(out, name, f"{name} {runs}", py(f"{name}.py", str(runs)), 1500)
        linux_c(runs, out, notes)
    exe = build(out, HERE / "c" / "pidreuse.c", "pidreuse", notes) if only in ("all", "pidreuse") else None
    if exe:
        sudo = sysname == "Linux" and has_sudo()
        run(out, "pidreuse", "pidreuse 1", (["sudo", "-n"] if sudo else []) + [str(exe), "1"], 3300, own=True)
    notes = list(dict.fromkeys(notes))                   # a note that two batches wrote alike is kept once
    (out / "notes.txt").write_text("\n".join(notes) + ("\n" if notes else ""))
    for f in (out / "bin").iterdir():
        f.unlink()
    (out / "bin").rmdir()


def main():
    runs, out = int(sys.argv[1]), Path(sys.argv[2]).resolve()
    only = sys.argv[3] if len(sys.argv) > 3 else "all"
    if only not in ("all", "pidreuse", "sessid", "sidreuse", "python", "pidfdstate", "facts", "tiocsig", "second", "followup", "third", "both", "fourth",
                    "python-user", "refuse", "ending"):
        sys.exit(f"unknown choice {only!r}: all, pidreuse, sessid, sidreuse, python, pidfdstate, facts, tiocsig, second, followup, third, both, "
                 "fourth, python-user, refuse or ending")
    out.mkdir(parents=True, exist_ok=True)
    pid = os.fork()
    if pid == 0:
        os.setsid()
        work(runs, out, only)
        os._exit(0)
    _, status = os.waitpid(pid, 0)
    sys.exit(0 if status == 0 else 1)


main()
