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

"anchor" (Darwin) runs darwin/anchor.c, as this program's user and then as root through sudo where sudo asks for no
password, into OUTDIR/anchor.txt.
"eighth" runs py/leader_ends.py in the two passes "fourth" has, and on Darwin then darwin/anchor_more.c as "anchor"
runs darwin/anchor.c, into OUTDIR/anchor_more.txt.
"tenth" (Darwin) runs darwin/anchor_third.c as "anchor" runs darwin/anchor.c, into OUTDIR/anchor_third.txt.
"eleventh-a" (Darwin) runs darwin/anchor_grace.c's set a (the size of the target), as this program's user and then, for
its plain and mem-1g-random cases alone, as root, into OUTDIR/anchor_grace.txt. "eleventh-b" runs its set b (memory
pressure) as this program's user alone, then saves the kernel's log lines that name memorystatus over the pass
(through sudo where it asks for no password) into OUTDIR/memorystatus-log.txt. "eleventh-c" runs its set c (many
sessions closed and killed, a hangup the anchor cannot forward, the anchor's 200 turns), and close-many's first two
configurations again as root.
"twelfth" (Darwin) runs darwin/anchor_grace.c's set d (what a look at a target reads, and who refuses the looker; what
libproc answers under a sandbox rule by target), as this program's user and then as root, the program choosing each
pass's cases, into OUTDIR/anchor_grace.txt.
With GRACE_CASES in the environment (case names with spaces between), the user's pass of an eleventh word or of
"twelfth" runs those cases alone, and notes.txt says so.
"fifth" runs py/master_modes.py, py/proc_state_any.py, c/threads.c, c/spawn.c and, on Linux, linux/linuxmore.c, in
the two passes "fourth" has.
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
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
PYDIR = HERE / "py"           # where py() takes the Python probes from: a copy that nobody may read in a pass as nobody
WRAP = []                     # what a probe's command is run through in this pass: asuser.py, sudo, or nothing
OTHER = None                  # the user id refuse.py is given for its other user, where a pass names one (user2)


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
        if Path("/.dockerenv").exists():
            lines.append("container: docker (this program runs inside it)")
            try:
                lines.append(f"container process 1: {Path('/proc/1/comm').read_text().strip()}")
            except OSError as e:
                lines.append(f"container process 1: not read ({e.strerror})")
        if Path("/bin/sleep").exists():
            lines.append(f"sleep: {os.path.realpath('/bin/sleep')}")
        if "microsoft" in u.release.lower():
            lines.append(f"wsl: {'2' if 'wsl2' in u.release.lower() else '1'} (from the kernel's release)")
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
SCALE = float(os.environ.get("PROBE_TIME_SCALE") or 1)       # each probe's time limit is multiplied by this (an emulated guest is slower)


def run(out, outfile, label, cmd, timeout, env=None, own=False):
    """Runs one probe. Its command goes through the pass's WRAP, unless `own` says the probe sees to its own ids
    (refuse.py, pidreuse)."""
    wrap = [] if own else WRAP
    if wrap[:1] == ["sudo"] and env:
        extra = [f"{k}={v}" for k, v in env.items() if os.environ.get(k) != v]
        wrap = wrap + (["/usr/bin/env", *extra] if extra else [])       # a full path: asuser.py's execv does not search PATH
    cmd = wrap + list(cmd)
    timeout = int(timeout * SCALE)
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
            if cmd[:1] == ["sudo"]:                    # root's processes, sudo's own among them: this program may not signal them itself
                subprocess.run(["sudo", "-n", "kill", "-9", str(p.pid), *map(str, pids)], capture_output=True)    # (the pass's WRAP or the probe's own sudo)
            for pid in pids:
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
            try:
                p.kill()
            except OSError:                            # root's sudo, where the sudo above did not end it
                pass
            try:
                p.wait(timeout=10)
                f.write(f"##### timeout after {timeout} s\n")
            except subprocess.TimeoutExpired:
                f.write(f"##### timeout after {timeout} s, and SIGKILL did not end it\n")


FOLLOWUP = {"tty_master": ("queues-other-ways",)}
SEVENTH_WORDS = ("seventh", "seventh-user2", "seventh-rootfirst")   # seventh: the user's pass, refuse alone as root, the root's pass; -user2 and
                                                                    # -rootfirst: as user2 and rootfirst are to fourth (no refuse)     # the cases added after the last whole run; and spawn_fail with the word threads


def second(runs, out, notes, py, refuse=True):
    """The second batch (refuse.py left out when refuse is False)."""
    darwin = os.uname().sysname == "Darwin"
    sudo = has_sudo()
    uid = OTHER or os.getuid() or pwd.getpwnam("nobody").pw_uid          # run as root, the other user is nobody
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


USER2 = ("probeuser", 4242, 4242)


def make_user(notes):
    """Makes the account USER2 (name, uid, gid) where this program is root or has sudo. Gives (uid, gid) and notes what
    was done; the ids are used even where no account could be made (setuid needs none)."""
    name, uid, gid = USER2
    sysname = os.uname().sysname
    sudo = [] if os.geteuid() == 0 else ["sudo", "-n"]
    try:
        pwd.getpwnam(name)
        notes.append(f"user {name} was there already")
        return uid, gid
    except KeyError:
        pass
    if sudo and not has_sudo():
        notes.append(f"no account {name} was made (this program is not root, and sudo asks for a password or is not there)")
        return uid, gid
    if sysname == "Darwin":
        steps = [["dscl", ".", "-create", f"/Groups/{name}", "PrimaryGroupID", str(gid)], ["dscl", ".", "-create", f"/Users/{name}"],
                 ["dscl", ".", "-create", f"/Users/{name}", "UniqueID", str(uid)], ["dscl", ".", "-create", f"/Users/{name}", "PrimaryGroupID", str(gid)],
                 ["dscl", ".", "-create", f"/Users/{name}", "UserShell", "/usr/bin/false"],
                 ["dscl", ".", "-create", f"/Users/{name}", "NFSHomeDirectory", "/var/empty"]]
    elif sysname in ("FreeBSD", "DragonFly"):
        steps = [["pw", "groupadd", name, "-g", str(gid)], ["pw", "useradd", name, "-u", str(uid), "-g", str(gid), "-d", "/nonexistent", "-s", "/usr/sbin/nologin"]]
    elif sysname in ("OpenBSD", "NetBSD"):
        steps = [["groupadd", "-g", str(gid), name], ["useradd", "-u", str(uid), "-g", str(gid), "-d", "/nonexistent", "-s", "/sbin/nologin", name]]
    elif shutil.which("useradd"):
        steps = [["groupadd", "-g", str(gid), name], ["useradd", "-u", str(uid), "-g", str(gid), "-M", "-d", "/nonexistent", "-s", "/usr/sbin/nologin", name]]
    else:                                                      # busybox (Alpine)
        steps = [["addgroup", "-g", str(gid), name], ["adduser", "-D", "-H", "-u", str(uid), "-G", name, "-s", "/sbin/nologin", name]]
    failed = []
    for cmd in steps:
        r = subprocess.run(sudo + cmd, capture_output=True, text=True)
        if r.returncode != 0:
            failed.append(f"{' '.join(cmd[:2])}: {(r.stderr or r.stdout).strip()[:160]}")
    if failed:
        notes.append(f"the account {name} (uid {uid}, gid {gid}) was not made whole; failed steps: {'; '.join(failed)}")
    else:
        notes.append(f"account {name} (uid {uid}, gid {gid}) made for this run")
    return uid, gid


def as_user(out, other=None):
    """Sets up a pass whose probes run as a user that is not root: nobody where this program is root, else this program's
    user; with other (uid, gid), that user, through sudo where this program is not root. Gives (whom they run as, a
    directory to remove); whom is None where the pass cannot be made."""
    global PYDIR, WRAP, BINDIR
    if os.geteuid() != 0 and other is None:
        PYDIR, WRAP, BINDIR = HERE / "py", [], None
        return f"this machine's user (uid {os.getuid()}), which is not root", None
    if os.geteuid() != 0 and not has_sudo():
        return None, None
    uid, gid = other or nobody()
    place = Path(tempfile.mkdtemp(prefix="probes-", dir="/tmp"))
    shutil.copytree(HERE / "py", place / "py", ignore=shutil.ignore_patterns("__pycache__"))
    (place / "bin").mkdir()
    (place / "c").mkdir()
    shutil.copy2(HERE / "c" / "winch.c", place / "c" / "winch.c")      # refuse.py's *-winch cases build it
    for d in (place, place / "py", place / "bin", place / "c"):
        d.chmod(0o755)
    for f in [*(place / "py").iterdir(), place / "c" / "winch.c"]:
        f.chmod(0o644)
    PYDIR, BINDIR = place / "py", place / "bin"
    WRAP = ([] if os.geteuid() == 0 else ["sudo", "-n"]) + [sys.executable, "-I", str(PYDIR / "asuser.py"), str(uid), str(gid), "--"]
    who = f"{USER2[0]}, a user made for this run" if other else "nobody"
    return f"{who} (uid {uid}, gid {gid}, no supplementary groups), but refuse.py, which runs as root", place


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
    uid = OTHER or os.getuid() or pwd.getpwnam("nobody").pw_uid          # run as root, the other user is nobody
    run(out, "refuse", f"refuse {runs}", (["sudo", "-n"] if sudo else []) + [sys.executable, "-I", str(src / "refuse.py"), str(runs), str(uid)], 300,
        own=True)
    if place:
        shutil.rmtree(place, ignore_errors=True)


def fourth_pass(runs, out, notes, py, refuse):
    """One pass of the fourth batch."""
    second(runs, out, notes, py, refuse)
    run(out, "tiocsig_more", f"tiocsig_more {runs}", py("tiocsig_more.py", str(runs)), 600)
    linux_c(runs, out, notes, ("pidfdstate",))
    exe = build(out, HERE / "c" / "ptyfacts.c", "ptyfacts", notes, first=("-lutil",))
    if exe:
        run(out, "ptyfacts", f"ptyfacts {runs}", [str(exe), str(runs)], 120)


LINUXMORE = ["epoll-pidfd", "epoll-master", "epoll-slave", "connector", "pidfd-thread", "leader-thread-exits", "seize", "vhangup"]


def fifth_pass(runs, out, notes, py):
    """One pass of the fifth batch: py/master_modes.py, py/proc_state_any.py, c/threads.c, c/spawn.c and, on Linux,
    linux/linuxmore.c."""
    run(out, "master_modes", f"master_modes {runs}", py("master_modes.py", str(runs)), 600)
    run(out, "proc_state_any", f"proc_state_any {runs}", py("proc_state_any.py", str(runs)), 600)
    exe = build(out, HERE / "c" / "spawn.c", "spawn_any", notes)
    if exe:
        run(out, "spawn_any", f"spawn_any {runs}", [str(exe), str(runs)], 300)
    exe = build(out, HERE / "c" / "threads.c", "threads", notes, first=("-pthread",))
    if exe:
        run(out, "threads", f"threads {runs}", [str(exe), str(runs)], 300)
    if os.uname().sysname == "Linux":
        exe = build(out, HERE / "linux" / "linuxmore.c", "linuxmore", notes, first=("-pthread",))
        for case in LINUXMORE if exe else []:
            for n in range(1, runs + 1):
                run(out, "linuxmore", f"linuxmore {case} {n}", [str(exe), case, str(n)], 120)


SEVENTH_PY = [("master_modes", 600), ("tiocsig_more", 600), ("master_end", 900), ("killpg", 600), ("exit_waits_reader", 600)]


def seventh_pass(runs, out, notes, py):
    """One pass of the seventh batch (the sixth batch's probes as revised after its review): py/master_modes.py,
    py/tiocsig_more.py, py/master_end.py, py/killpg.py, py/exit_waits_reader.py, c/spawn.c, c/threads.c, c/ptyfacts.c
    and, on Linux, linux/linuxmore.c."""
    for name, limit in SEVENTH_PY:
        run(out, name, f"{name} {runs}", py(f"{name}.py", str(runs)), limit)
    exe = build(out, HERE / "c" / "spawn.c", "spawn_any", notes)
    if exe:
        run(out, "spawn_any", f"spawn_any {runs}", [str(exe), str(runs)], 300)
    exe = build(out, HERE / "c" / "threads.c", "threads", notes, first=("-pthread",))
    if exe:
        run(out, "threads", f"threads {runs}", [str(exe), str(runs)], 300)
    exe = build(out, HERE / "c" / "ptyfacts.c", "ptyfacts", notes, first=("-lutil",))
    if exe:
        run(out, "ptyfacts", f"ptyfacts {runs}", [str(exe), str(runs)], 120)
    if os.uname().sysname == "Linux":
        exe = build(out, HERE / "linux" / "linuxmore.c", "linuxmore", notes, first=("-pthread",))
        for case in LINUXMORE if exe else []:
            for n in range(1, runs + 1):
                run(out, "linuxmore", f"linuxmore {case} {n}", [str(exe), case, str(n)], 120)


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


def anchor_more(runs, out, notes):
    """Darwin: darwin/anchor_more.c (the eighth batch), built with darwin/anchor.c, which it includes, signed and run as
    anchor is, into OUT/anchor_more.txt."""
    exe = build(out, HERE / "darwin" / "anchor_more.c", "anchor_more", notes)
    if not exe:
        return
    r = subprocess.run(["codesign", "-s", "-", "--entitlements", str(HERE / "darwin" / "debugger.plist"), "-f", str(exe)], capture_output=True, text=True)
    if r.returncode != 0:
        notes.append(f"codesign of anchor_more failed: {r.stderr.strip()[:300]}")
    run(out, "anchor_more", f"anchor_more {runs}", [str(exe), str(runs)], 1800)
    if os.geteuid() == 0:
        notes.append("anchor_more ran as root alone: this program is root")
    elif has_sudo():
        run(out, "anchor_more", f"anchor_more {runs} as root", ["sudo", "-n", str(exe), str(runs)], 1800)
    else:
        notes.append("no pass of anchor_more as root: sudo asks for a password or is not there")


GRACE_ROOT = {"a": [f"grace-{k}-{s}{c}" for k in ("plain", "mem-1g-random") for s in ("hup", "kill") for c in ("", "-cpu")],
              "b": [],
              "c": [f"close-many-{k}{c}" for k in ("256m-touch-10", "plain-50") for c in ("", "-cpu")],
              "d": ["--set", "d"]}                     # the program runs other cases as root: the ones whose target has other ids


def memorystatus_log(out, notes, minutes):
    """The kernel's memorystatus lines over the last MINUTES (set b's pass), through sudo where it asks for no
    password, into OUT/memorystatus-log.txt, with the jetsam kills counted by their kind and reason: "killing_KIND pid N
    [NAME] (REASON ...)" on macOS 26 and 27, "killing_KIND pid N [NAME] jetsam_reason->osr_code: N" on macOS 15. Kills
    of idle processes happen without pressure too. Any failure here is noted, never raised."""
    cmd = ["/usr/bin/log", "show", "--last", f"{minutes}m", "--style", "compact", "--predicate", 'eventMessage CONTAINS[c] "memorystatus"']
    try:
        r = subprocess.run((["sudo", "-n"] if has_sudo() and os.geteuid() != 0 else []) + cmd, capture_output=True, text=True,
                           errors="replace", timeout=600)
    except (OSError, subprocess.SubprocessError) as e:
        notes.append(f"memorystatus log: not read: {type(e).__name__}: {e}")
        return
    lines = r.stdout.splitlines()
    (out / "memorystatus-log.txt").write_text("\n".join(lines[:5000]) + "\n")
    # macOS 26 and 27: "killing_KIND pid N [NAME] (REASON ..."; macOS 15: "killing_KIND pid N [NAME] jetsam_reason->osr_code: N"
    kills = [m for m in (re.search(r"memorystatus: killing_(\w+) pid \d+ \[([^\]]*)\](?: \((\S+)| jetsam_reason->osr_code: (\d+))?", x) for x in lines) if m]
    reasons = {}
    for m in kills:
        why = f"{m.group(1)} {m.group(3) or ('reason ' + m.group(4) if m.group(4) else 'no reason given')}"
        reasons[why] = reasons.get(why, 0) + 1
    ours = sorted({m.group(2) for m in kills if "anchor_grace" in m.group(2)})
    notes.append(f"memorystatus log lines over the pass: {len(lines)} (the first 5000 kept), exit {r.returncode}; jetsam kills: {len(kills)}"
                 + (" (" + ", ".join(f"{k} {v}" for k, v in sorted(reasons.items())) + ")" if reasons else "")
                 + (f"; of this probe's processes: {', '.join(ours)}" if ours else "; none of this probe's processes"))
    if r.returncode != 0:
        notes.append(f"memorystatus log: its stderr: {r.stderr.strip()[:400]}")


def anchor_grace(runs, out, notes, which):
    """Darwin: darwin/anchor_grace.c (the eleventh batch), built with darwin/anchor.c, which it includes, signed as anchor
    is; set `which` as this program's user (up to 90 minutes), then the cases of GRACE_ROOT as root (up to 30), into
    OUT/anchor_grace.txt."""
    if os.uname().sysname != "Darwin":
        notes.append("anchor_grace is for Darwin alone")
        return
    exe = build(out, HERE / "darwin" / "anchor_grace.c", "anchor_grace", notes)
    if not exe:
        return
    r = subprocess.run(["codesign", "-s", "-", "--entitlements", str(HERE / "darwin" / "debugger.plist"), "-f", str(exe)], capture_output=True, text=True)
    if r.returncode != 0:
        notes.append(f"codesign of anchor_grace failed: {r.stderr.strip()[:300]}")
    for key in ("hw.memsize", "hw.logicalcpu", "kern.maxfilesperproc", "kern.memorystatus_vm_pressure_level", "vm.swapusage"):
        notes.append(f"{key}: " + sh(["/usr/sbin/sysctl", "-n", key]))
    started = time.time()
    cases = (os.environ.get("GRACE_CASES") or "").split()      # these cases of the set alone, on a machine that is not to run all of it
    if cases:
        notes.append(f"anchor_grace set {which}: these cases alone (GRACE_CASES): {' '.join(cases)}")
    run(out, "anchor_grace", f"anchor_grace {runs} set {which}", [str(exe), str(runs), *(cases or ["--set", which])], 5400)
    if which == "b":
        memorystatus_log(out, notes, int((time.time() - started) / 60) + 2)
    if not GRACE_ROOT[which]:
        notes.append(f"no pass of anchor_grace set {which} as root: none is planned")
    elif os.geteuid() == 0:
        notes.append("anchor_grace ran as root alone: this program is root")
    elif has_sudo():
        run(out, "anchor_grace", f"anchor_grace {runs} set {which} as root", ["sudo", "-n", str(exe), str(runs), *GRACE_ROOT[which]],
            5400 if which == "d" else 1800)
    else:
        notes.append("no pass of anchor_grace as root: sudo asks for a password or is not there")
    notes.append("kern.memorystatus_vm_pressure_level after: " + sh(["/usr/sbin/sysctl", "-n", "kern.memorystatus_vm_pressure_level"]))
    notes.append("vm.swapusage after: " + sh(["/usr/sbin/sysctl", "-n", "vm.swapusage"]))


def anchor_third(runs, out, notes):
    """Darwin: darwin/anchor_third.c (the tenth batch), built with darwin/anchor.c, which it includes, signed and run as
    anchor is, into OUT/anchor_third.txt."""
    if os.uname().sysname != "Darwin":
        notes.append("anchor_third is for Darwin alone")
        return
    exe = build(out, HERE / "darwin" / "anchor_third.c", "anchor_third", notes)
    if not exe:
        return
    r = subprocess.run(["codesign", "-s", "-", "--entitlements", str(HERE / "darwin" / "debugger.plist"), "-f", str(exe)], capture_output=True, text=True)
    if r.returncode != 0:
        notes.append(f"codesign of anchor_third failed: {r.stderr.strip()[:300]}")
    run(out, "anchor_third", f"anchor_third {runs}", [str(exe), str(runs)], 2400)
    if os.geteuid() == 0:
        notes.append("anchor_third ran as root alone: this program is root")
    elif has_sudo():
        run(out, "anchor_third", f"anchor_third {runs} as root", ["sudo", "-n", str(exe), str(runs)], 2400)
    else:
        notes.append("no pass of anchor_third as root: sudo asks for a password or is not there")
    notes.append("logical CPUs (hw.logicalcpu): " + sh(["/usr/sbin/sysctl", "-n", "hw.logicalcpu"]))
    notes.append("DevToolsSecurity: " + sh(["/usr/sbin/DevToolsSecurity", "-status"]))
    notes.append("lldb: " + (sh(["/usr/bin/lldb", "--version"]).splitlines() or ["(no answer)"])[0])


def anchor(runs, out, notes):
    """Darwin: darwin/anchor.c, the calls a session's anchor makes on macOS, signed ad hoc with the debugger
    entitlement of darwin/debugger.plist; run as this program's user, then as root through sudo where sudo asks for no
    password (its case names then end in -root), both into OUT/anchor.txt."""
    if os.uname().sysname != "Darwin":
        notes.append("anchor is for Darwin alone")
        return
    exe = build(out, HERE / "darwin" / "anchor.c", "anchor", notes)
    if not exe:
        return
    r = subprocess.run(["codesign", "-s", "-", "--entitlements", str(HERE / "darwin" / "debugger.plist"), "-f", str(exe)], capture_output=True, text=True)
    if r.returncode != 0:
        notes.append(f"codesign of anchor failed: {r.stderr.strip()[:300]}")
    run(out, "anchor", f"anchor {runs}", [str(exe), str(runs)], 1800)
    if os.geteuid() == 0:
        notes.append("anchor ran as root alone: this program is root")
    elif has_sudo():
        run(out, "anchor", f"anchor {runs} as root", ["sudo", "-n", str(exe), str(runs)], 1800)
    else:
        notes.append("no pass of anchor as root: sudo asks for a password or is not there")
    notes.append("DevToolsSecurity: " + sh(["/usr/sbin/DevToolsSecurity", "-status"]))
    notes.append(f"sudo without a password: {'yes' if has_sudo() else 'no'}")
    notes.append("lldb: " + (sh(["/usr/bin/lldb", "--version"]).splitlines() or ["(no answer)"])[0])


def sessid(runs, out, notes):
    exe = build(out, HERE / "c" / "sessid.c", "sessid", notes, first=("-DHAVE_WAITID",))
    if exe:
        run(out, "sessid", f"sessid {runs}", [str(exe), str(runs)], 300)


FIRST = ("leader_exit_hup", "leader_exit_stopped", "last_close", "holder_calls", "exit_waits_output", "stopped_signal", "orphaned_group", "killpg",
         "leader_calls")
LINUX_C = [("hup", ["plain", "clocal", "second-holder", "clocal-second-holder"]), ("oldpgrp", ["a", "a2", "b", "b2", "a-clocal", "b-clocal"]),
           ("lastslave", ["devtty", "bare", "devtty-clocal", "bare-clocal"]),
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


def eio(runs, out, notes):
    """The thirteenth batch. macOS: darwin/fgzombie.c (a signal to a foreground group that is a zombie alone) and darwin/excmask.c
    (inherited exception ports cleared in one call). Linux: linux/eio_again.c (a reader that waits for output after EIO) linux/empty_group.c (the null
    signal to an empty foreground group, beside TIOCSIG) and linux/exit_after_eio.c (what wakes that reader at the leader's exit)."""
    if os.uname().sysname == "Darwin":
        for name, cases in (("fgzombie", [None]), ("excmask", ["inherit", "clear"])):
            exe = build(out, HERE / "darwin" / f"{name}.c", name, notes)
            for case in cases if exe else []:
                for n in range(1, runs + 1):
                    run(out, name, " ".join([name, case or "", f"run {n}"]), [str(exe)] + ([case] if case else []), 60)
        return
    if os.uname().sysname != "Linux":
        notes.append("thirteenth: not here (it is for Linux and macOS)")
        return
    for name, args in (("eio_again", ["1000"]), ("empty_group", []), ("exit_after_eio", ["100"])):
        exe = build(out, HERE / "linux" / f"{name}.c", name, notes)
        for n in range(1, runs + 1) if exe else []:
            run(out, name, f"{name} run {n}", [str(exe), *args], 300)


def exc_back(runs, out, notes):
    """The sixteenth batch. macOS: darwin/excback.c, a child that gives its parent's exception ports back before its exec."""
    if os.uname().sysname != "Darwin":
        notes.append("sixteenth: not here (it is for macOS)")
        return
    exe = build(out, HERE / "darwin" / "excback.c", "excback", notes)
    for host in ("untouched", "faults", "resource", "corpse", "every") if exe else ():
        for n in range(1, runs + 1):
            run(out, "excback", f"excback {host} run {n}", [str(exe), host], 60)


def kinfo_exit(runs, out, notes):
    """The seventeenth batch. macOS: darwin/kinfoexit.sh, whether sysctl's KERN_PROC_PID says that a process is in its exit when
    libproc's short record does, and which of a sandbox's rules refuse each (darwin/kinfoexit.c, heldexit.c, portexec.c)."""
    if os.uname().sysname != "Darwin":
        notes.append("seventeenth: not here (it is for macOS)")
        return
    exes = [build(out, HERE / "darwin" / f"{name}.c", name, notes) for name in ("kinfoexit", "heldexit", "portexec")]
    for n in range(1, runs + 1) if all(exes) else []:
        run(out, "kinfoexit", f"kinfoexit run {n}", ["sh", str(HERE / "darwin" / "kinfoexit.sh"), *map(str, exes)], 300)


def fg_bsd(runs, out, notes):
    """The fifteenth batch. The four BSDs: bsd/fgzombie_bsd.c, a foreground group with a living member, a zombie alone, or none."""
    if os.uname().sysname not in ("FreeBSD", "OpenBSD", "NetBSD", "DragonFly"):
        notes.append("fifteenth: not here (it is for the BSDs)")
        return
    exe = build(out, HERE / "bsd" / "fgzombie_bsd.c", "fgzombie_bsd", notes)
    for n in range(1, runs + 1) if exe else []:
        run(out, "fgzombie_bsd", f"fgzombie_bsd run {n}", [str(exe)], 60)


def write_after_eio(runs, out, notes):
    """The fourteenth batch. Linux: linux/write_after_eio.c, the master's writes while no slave is open and the leader lives."""
    if os.uname().sysname != "Linux":
        notes.append("fourteenth: not here (it is for Linux)")
        return
    exe = build(out, HERE / "linux" / "write_after_eio.c", "write_after_eio", notes)
    for n in range(1, runs + 1) if exe else []:
        run(out, "write_after_eio", f"write_after_eio run {n}", [str(exe)], 60)


def pidmax(out, notes):
    """Linux: pidreuse with kernel.pid_max lowered to 32768 for the run, so that its sweep runs where the bound is higher."""
    p = Path("/proc/sys/kernel/pid_max")
    sudo = [] if os.geteuid() == 0 else ["sudo", "-n"]
    if os.uname().sysname != "Linux" or not p.exists() or (sudo and not has_sudo()):
        notes.append("pidmax: not here (it is for Linux, with root or sudo)")
        return
    was = p.read_text().strip()
    r = subprocess.run(sudo + ["sysctl", "-w", "kernel.pid_max=32768"], capture_output=True, text=True)
    notes.append(f"kernel.pid_max was {was}; set to {p.read_text().strip()} for pidreuse ({'ok' if r.returncode == 0 else r.stderr.strip()[:120]})")
    exe = build(out, HERE / "c" / "pidreuse.c", "pidreuse", notes)
    if exe:
        run(out, "pidreuse", "pidreuse 1", sudo + [str(exe), "1"], 3300, own=True)
    subprocess.run(sudo + ["sysctl", "-w", f"kernel.pid_max={was}"], capture_output=True)
    notes.append(f"kernel.pid_max set back to {p.read_text().strip()}")


def yama(runs, out, notes):
    """Linux: linux/pidfdtrace.c under each Yama ptrace_scope, 0 to 3, into OUT/yama-N (3 last: it cannot be undone)."""
    p = Path("/proc/sys/kernel/yama/ptrace_scope")
    sudo = [] if os.geteuid() == 0 else ["sudo", "-n"]
    if os.uname().sysname != "Linux" or not p.exists() or (sudo and not has_sudo()):
        notes.append("yama: not here (it is for Linux with Yama, with root or sudo)")
        return
    notes.append(f"kernel.yama.ptrace_scope was {p.read_text().strip()}")
    for scope in ("0", "1", "2", "3"):
        r = subprocess.run(sudo + ["sysctl", "-w", f"kernel.yama.ptrace_scope={scope}"], capture_output=True, text=True)
        sub = out / f"yama-{scope}"
        (sub / "bin").mkdir(parents=True, exist_ok=True)
        system(sub, f"this machine's user (uid {os.getuid()})" + (", which is not root" if os.getuid() else ", root"))
        with open(sub / "system.txt", "a") as f:
            f.write(f"yama ptrace_scope: {p.read_text().strip()} (asked for {scope}: {'ok' if r.returncode == 0 else r.stderr.strip()[:120]})\n")
        sub_notes = []
        linux_c(runs, sub, sub_notes, ("pidfdtrace",))
        (sub / "notes.txt").write_text("\n".join(sub_notes) + ("\n" if sub_notes else ""))
        for f in (sub / "bin").iterdir():
            f.unlink()
        (sub / "bin").rmdir()


def facts_sdk(runs, out, notes):
    """Darwin: c/ptyfacts.c built with each Xcode's macOS SDK on this machine, into OUT/sdk-VERSION."""
    if os.uname().sysname != "Darwin":
        notes.append("facts-sdk: not here (it is for Darwin)")
        return
    seen = set()
    for xcode in sorted(Path("/Applications").glob("Xcode*.app")):
        env = dict(os.environ, DEVELOPER_DIR=str(xcode / "Contents" / "Developer"))
        sdk = subprocess.run(["xcrun", "--sdk", "macosx", "--show-sdk-path"], capture_output=True, text=True, env=env).stdout.strip()
        ver = subprocess.run(["xcrun", "--sdk", "macosx", "--show-sdk-version"], capture_output=True, text=True, env=env).stdout.strip()
        if not sdk or ver in seen:
            continue
        seen.add(ver)
        sub = out / f"sdk-{ver}"
        sub.mkdir(parents=True, exist_ok=True)
        system(sub)
        cc = subprocess.run(["xcrun", "--find", "clang"], capture_output=True, text=True, env=env).stdout.strip()
        with open(sub / "system.txt", "a") as f:
            f.write(f"built with: {xcode.name}, SDK {sdk} {ver}, {cc}\n")
        exe = sub / "ptyfacts"
        r = subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-O2", "-o", str(exe), str(HERE / "c" / "ptyfacts.c")], capture_output=True, text=True, env=env)
        if r.returncode != 0:
            notes.append(f"build with {xcode.name} failed: {r.stderr.strip()[:300]}")
            continue
        run(sub, "ptyfacts", f"ptyfacts {runs}", [str(exe), str(runs)], 120)
        exe.unlink()
    notes.append(f"SDKs: {', '.join(sorted(seen)) or 'none found'}")


def work(runs, out, only="all"):
    (out / "bin").mkdir(parents=True, exist_ok=True)
    notes = []
    if SCALE != 1:
        notes.append(f"time limits: each probe's limit multiplied by {SCALE:g} (PROBE_TIME_SCALE)")
    sysname = os.uname().sysname

    def py(name, *args):
        return [sys.executable, "-I", str(PYDIR / name), *args]

    def root_pass(first):
        whom = as_root()
        if whom is None:
            notes.append("no pass as root: this program is not root, and sudo asks for a password or is not there")
            return
        second_out = out / "as-root"
        (second_out / "bin").mkdir(parents=True, exist_ok=True)
        system(second_out, whom)
        root_notes = ["the pass as root ran first, before the pass as a user that is not root"] if first else []
        if only == "ending":
            run(second_out, "master_end", f"master_end {runs}", py("master_end.py", str(runs)), 900)
        elif only == "eighth":
            run(second_out, "leader_ends", f"leader_ends {runs}", py("leader_ends.py", str(runs)), 900)
        elif only == "fifth":
            fifth_pass(runs, second_out, root_notes, py)
        elif only in SEVENTH_WORDS:
            seventh_pass(runs, second_out, root_notes, py)
        else:
            fourth_pass(runs, second_out, root_notes, py, False)
        (second_out / "notes.txt").write_text("\n".join(dict.fromkeys(root_notes)) + ("\n" if root_notes else ""))
        for f in (second_out / "bin").iterdir():
            f.unlink()
        (second_out / "bin").rmdir()

    global OTHER
    if only in ("fourth", "python-user", "ending", "rootfirst", "user2", "fifth", "eighth") + SEVENTH_WORDS:
        if only in ("rootfirst", "seventh-rootfirst"):
            root_pass(True)
            notes.append("the pass as root ran first (out/as-root), then the pass as a user that is not root")
        other = None
        if only in ("user2", "seventh-user2"):
            other = make_user(notes)
            OTHER = other[0]
        whom, place = as_user(out, other)
        if whom is None:
            system(out, "nobody: this program is not root, and sudo asks for a password or is not there")
            notes.append("no pass as the user made for this run: it needs root or sudo")
            (out / "notes.txt").write_text("\n".join(notes) + "\n")
            return
        system(out, whom)
        if only in ("fourth", "rootfirst", "user2"):
            fourth_pass(runs, out, notes, py, True)
        elif only == "fifth":
            fifth_pass(runs, out, notes, py)
        elif only in SEVENTH_WORDS:
            seventh_pass(runs, out, notes, py)
        elif only == "ending":
            run(out, "master_end", f"master_end {runs}", py("master_end.py", str(runs)), 900)
        elif only == "eighth":
            run(out, "leader_ends", f"leader_ends {runs}", py("leader_ends.py", str(runs)), 900)
        else:
            for name in FIRST:
                run(out, name, f"{name} {runs}", py(f"{name}.py", str(runs)), 1500)
        if place:
            shutil.rmtree(place, ignore_errors=True)
        if only in ("ending", "seventh"):
            refuse_alone(runs, out, notes)
        if only in ("fourth", "ending", "fifth", "seventh", "eighth"):
            root_pass(False)
        PYDIR_RESET()
        if only == "eighth" and sysname == "Darwin":
            anchor_more(runs, out, notes)
    elif only == "refuse":
        system(out, "root" if os.geteuid() == 0 else "root, through sudo" if has_sudo() else "this machine's user, which is not root (no sudo)")
    else:
        system(out)
    if only in ("fourth", "python-user", "ending", "rootfirst", "user2", "fifth", "eighth") + SEVENTH_WORDS:
        pass
    elif only == "pidmax":
        pidmax(out, notes)
    elif only == "yama":
        yama(runs, out, notes)
    elif only == "facts-sdk":
        facts_sdk(runs, out, notes)
    elif only == "refuse":
        refuse_alone(runs, out, notes)
    elif only == "second":
        second(runs, out, notes, py)
    elif only == "third":
        third(runs, out, notes)
    elif only == "both":
        second(runs, out, notes, py)
        third(runs, out, notes)
    elif only == "anchor":
        anchor(runs, out, notes)
    elif only == "tenth":
        anchor_third(runs, out, notes)
    elif only in ("eleventh-a", "eleventh-b", "eleventh-c"):
        anchor_grace(runs, out, notes, only[-1])
    elif only == "twelfth":
        anchor_grace(runs, out, notes, "d")
    elif only == "thirteenth":
        eio(runs, out, notes)
    elif only == "fourteenth":
        write_after_eio(runs, out, notes)
    elif only == "fifteenth":
        fg_bsd(runs, out, notes)
    elif only == "sixteenth":
        exc_back(runs, out, notes)
    elif only == "seventeenth":
        kinfo_exit(runs, out, notes)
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
        exe = build(out, HERE / "c" / "ptyfacts.c", "ptyfacts", notes, first=("-lutil",))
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
                    "python-user", "refuse", "ending", "rootfirst", "user2", "pidmax", "yama", "facts-sdk", "fifth", "anchor", "eighth", "tenth",
                    "eleventh-a", "eleventh-b", "eleventh-c", "twelfth", "thirteenth", "fourteenth", "fifteenth", "sixteenth", "seventeenth") + SEVENTH_WORDS:
        sys.exit(f"unknown choice {only!r}: all, pidreuse, sessid, sidreuse, python, pidfdstate, facts, tiocsig, second, followup, third, both, "
                 "fourth, python-user, refuse, ending, rootfirst, user2, pidmax, yama, facts-sdk, fifth, anchor, seventh, seventh-user2, seventh-rootfirst, eighth, "
                 "tenth, eleventh-a, eleventh-b, eleventh-c, twelfth, thirteenth, fourteenth, fifteenth, sixteenth or seventeenth")
    out.mkdir(parents=True, exist_ok=True)
    pid = os.fork()
    if pid == 0:
        os.setsid()
        work(runs, out, only)
        os._exit(0)
    _, status = os.waitpid(pid, 0)
    sys.exit(0 if status == 0 else 1)


main()
