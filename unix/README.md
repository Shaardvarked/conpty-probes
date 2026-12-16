# Unix probes

Small programs that record what a kernel does around a pseudo-terminal's session: a session leader's exit, the
master's close, the last close of the slave, stopped jobs, orphaned process groups, signals to a group, and the reuse
of process numbers. They print what happened; they judge nothing.

- `py/`: Python 3, standard library only. They run on Darwin and Linux.
- `linux/`: C, for Linux and glibc. `init.c` is the first process of a guest booted by `qemu.sh`.
- `darwin/`: C, for Darwin.
- `c/`: C, for both.
- `run_native.py RUNS OUTDIR` builds and runs them on the machine it is started on.
- `qemu.sh VERSION RUNS OUTDIR` boots a mainline kernel build in QEMU and runs the Linux probes in it.

The workflow `unix-probes` runs `run_native.py` on GitHub's runners and `qemu.sh` once for each kernel build asked for.
