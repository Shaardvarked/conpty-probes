#!/usr/bin/env python3
"""Runs a command as another user: no supplementary groups, then the group id, then the user id (real, effective and
saved), then exec. For a probe that a machine's harness starts as root and that is to run as a user that is not.

  python3 -I asuser.py UID GID -- command [argument ...]

Nothing is printed: the command's output is the output."""
import os
import sys

uid, gid, sep, cmd = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], sys.argv[4:]
if sep != "--" or not cmd:
    sys.exit("usage: asuser.py UID GID -- command [argument ...]")
os.setgroups([])
os.setgid(gid)
os.setuid(uid)
if os.getuid() != uid or os.geteuid() != uid or os.getgid() != gid or os.getegid() != gid:
    sys.exit(f"asuser.py: the ids are {os.getuid()}/{os.geteuid()}/{os.getgid()}/{os.getegid()}, not {uid}/{gid}")
os.execv(cmd[0], cmd)
