# Unix probes

Small programs that record what a kernel does around a pseudo-terminal's session: a session leader's exit, the
master's close, the last close of the slave, stopped jobs, orphaned process groups, signals to a group, and the reuse
of process numbers. They print what happened; they judge nothing.

- `py/`: Python 3, standard library only. They run on Darwin, Linux and the BSDs.
- `linux/`: C, for Linux and glibc. `init.c` is the first process of a guest booted by `qemu.sh`.
- `darwin/`: C, for Darwin.
- `c/`: C, for all of them.
- Every probe prints one line for each run of each of its cases: `case run N: item; item; ...`, an item being
  `what: result`. `py/kit.py` and `linux/common.h` hold what the probes share.
- `run_native.py RUNS OUTDIR` builds and runs the first batch on the machine it is started on: `c/sessid.c`, the
  Python probes `leader_exit_hup`, `leader_exit_stopped`, `last_close`, `holder_calls`, `exit_waits_output`,
  `stopped_signal`, `orphaned_group` and `killpg`, on Linux the C probes of `linux/`, and `c/pidreuse.c`.
- `run_native.py RUNS OUTDIR sessid` runs `c/sessid.c` alone: what `getsid` and `getpgid` answer about a process of a
  session whose leader is alive, has exited, and has been reaped, asked from inside and from outside that session.
- `run_native.py RUNS OUTDIR sidreuse` runs `c/sidreuse.c` alone: whether a new process that is given the number of
  a session's leader that has exited can start a session of its own while a process of the old session lives.
- `run_native.py RUNS OUTDIR second` runs the second batch alone: kqueue watches on processes, signals and terminal
  descriptors (`py/kq_proc.py`, `kq_signal.py`, `kq_tty.py`), what the system answers about a process in each of its
  states (`py/proc_state.py`), a traced child and a debugger's attach (`py/traced.py`, `darwin/attach.c`), a process
  with other user ids (`py/refuse.py`), what the master's side does to a session (`py/tty_master.py`) and
  `posix_spawn`'s attributes (`darwin/spawn.c`).
- `run_native.py RUNS OUTDIR third` runs the third batch alone (Darwin): what a failing `posix_spawn` does to the
  caller's SIGCHLD and children (`darwin/spawn_fail.c`), what the system answers at the pty, descriptor and process
  ceilings (`darwin/ceilings.c`; the pty case on a runner's machine alone), and how long `fork` and `posix_spawn`
  take with and without the hardened runtime, with memory that is written between forks, and with memory mapped with
  MAP_JIT (`darwin/fork_cost.c`, three copies: as built, signed with the runtime option, and signed with it and the
  entitlement of `darwin/jit.plist`).
- `run_native.py RUNS OUTDIR both` runs the second and the third batch, one after the other.
- `run_native.py RUNS OUTDIR followup` runs the cases added after the last whole run: the `tty_master` cases named in
  `FOLLOWUP`, and on Darwin `spawn_fail RUNS threads` (a failing `posix_spawn` on a second thread).
- `run_native.py RUNS OUTDIR fourth` runs, in two passes, the second batch, `py/tiocsig_more.py`, `c/ptyfacts.c` and,
  on Linux, `linux/pidfdstate.c`: first with every probe but `refuse.py` running as a user that is not root (as
  nobody, through `py/asuser.py`, where `run_native.py` runs as root), then again, but `refuse.py`, as root, into
  `OUTDIR/as-root`, where the machine allows it (root, or sudo without a password). `python-user` runs the first
  batch's Python probes as the first pass of `fourth` runs its probes. `refuse` runs `py/refuse.py` alone, as root,
  from a copy in a directory on a file system not mounted nosuid. `ending` runs `py/master_end.py` as the first pass
  of `fourth` runs its probes, then `refuse.py` as `refuse` does, then `master_end.py` as root into `OUTDIR/as-root`.
  `rootfirst` runs `fourth` with the pass as root first; `user2` runs `fourth`'s first pass as a user made for the run
  (`probeuser`, uid 4242), through sudo where `run_native.py` is not root; `pidmax` (Linux) runs `c/pidreuse.c` with
  `kernel.pid_max` lowered to 32768 for the run; `yama` (Linux) runs `linux/pidfdtrace.c` under each Yama
  `ptrace_scope`, 0 to 3, into `OUTDIR/yama-N`; `facts-sdk` (Darwin) builds `c/ptyfacts.c` with each Xcode's macOS SDK,
  into `OUTDIR/sdk-VERSION`; `fifth` runs `py/master_modes.py`, `c/threads.c` and (Linux) `linux/linuxmore.c` in the
  two passes `fourth` has. `seventh` runs the sixth batch's probes as revised after its review (`py/master_modes.py`,
  `py/tiocsig_more.py`, `py/master_end.py`, `py/killpg.py`, `py/exit_waits_reader.py`, `c/threads.c`, `c/spawn.c`,
  `c/ptyfacts.c`, and on Linux `linux/linuxmore.c`) in those two passes, with `refuse.py` alone as root between them
  as `ending` has it; `seventh-rootfirst` and `seventh-user2` are to `seventh` what `rootfirst` and `user2` are to
  `fourth`, without `refuse.py`. `system.txt` says whom the probes ran as.
- `qemu.sh VERSION RUNS OUTDIR [WHAT]` boots a mainline kernel build in QEMU, of the machine's own architecture
  (x86_64, or aarch64 on an arm64 runner), and runs the Linux probes in it; 4.x builds are taken too; with
  `fourth`, `ending`, `fifth` and `seventh` it boots the kernel twice, for the two passes; `facts-user` runs
  `c/ptyfacts.c` alone, as nobody; `threadcheck` runs `c/threadcheck.c`, built static and dynamic.

The workflow `unix-probes` runs `run_native.py` on GitHub's runners and `qemu.sh` once for each kernel build asked for
(x86_64 on `qemu_runner`, aarch64 on ubuntu-24.04-arm), and `run_native.py` in the BSD guests (x86_64 or aarch64),
under WSL 1 or 2 (Ubuntu 24.04 on windows-2025) and in an Alpine container (musl) with `--privileged`.
