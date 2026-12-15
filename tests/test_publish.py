#!/usr/bin/env python3
"""Tests of tools/publish.py and tools/validate.py on synthetic records. Run from the repository
root: python3 tests/test_publish.py"""
import base64
import glob
import json
import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import publish  # noqa: E402
import validate  # noqa: E402

ENV = {
    "USERNAME": "synthuser42",
    "COMPUTERNAME": "SYNTH-HOST-9",
    "USERPROFILE": r"C:\Users\synthuser42",
    "TEMP": r"C:\Users\synthuser42\AppData\Local\Temp",
    "SystemRoot": r"C:\Windows",
    "GITHUB_WORKSPACE": r"D:\a\conpty-probes\conpty-probes",
    "GITHUB_TOKEN": "ghs_" + "S" * 36,
}
fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("FAIL", what)


def rec(n, kind, **kw):
    r = {"schema": 2, "rec": kind, "row": "r1", "probe": "eof", "arm": "release", "n": n}
    r.update(kw)
    return r


def write(d, name, recs):
    (d / name).write_text("".join(json.dumps(r) + "\n" for r in recs), encoding="utf-8")


def run(recs, env=ENV, job=None):
    with tempfile.TemporaryDirectory() as t:
        raw, out = Path(t) / "raw", Path(t) / "out"
        raw.mkdir()
        write(raw, "r1.jsonl", recs)
        if job:
            (raw / "job.json").write_text(json.dumps(job))
        report = publish.publish(raw, out, env)
        text = (out / "r1.jsonl").read_text() if (out / "r1.jsonl").exists() else None
        jtext = (out / "job.json").read_text() if (out / "job.json").exists() else None
        return report, text, jtext


def b64(s):
    return base64.b64encode(s.encode()).decode()


# every key the host can write is allowed
src = "".join(open(f).read() for f in sorted(glob.glob(str(ROOT / "src/host/*.c"))))
plain = set(re.findall(r'rec_(?:str|wstr|int|hex|bool|null|raw)\("([a-z0-9_]+)"', src))
missing = plain - publish.allowed_keys()
check(not missing, f"keys written by the host but not allowed: {sorted(missing)}")

# clean records pass; pids become tokens, paths become root tokens
r, text, _ = run([
    rec(1, "arm-start", pid=4242, t=1),
    rec(2, "create", host_pid=777, host_image=r"C:\Windows\System32\conhost.exe"),
    rec(3, "child", e="start pid=4243 mode=short"),
    rec(4, "supervisor", line=r"probe=eof arm=release row=r1 dll=C:\cp\combos\1.24--none\conpty.dll"),
    rec(5, "output", bytes_b64=b64("\x1b]0;C:\\cp\\bin\\conchild.exe short\x07SHORT-MARKER"), bytes_len=40),
])
check(not r["blocked"], f"clean records blocked: {r['hits']}")
check(text and "4242" not in text and '"pid":"p1"' in text, "pid key not tokenised")
check(text and "pid=p3" in text, "pid in child text not tokenised")
check(text and "$WIN\\\\System32\\\\conhost.exe" in text, "system path not normalised")
check(text and "dll=$CP\\\\combos" in text, "probe path not normalised")

# an unknown key is dropped, not published
r, text, _ = run([rec(1, "env", secret_field="x", product="Windows")])
check(not r["blocked"] and r["dropped_keys"].get("secret_field") == 1, "unknown key not dropped")
check(text and "secret_field" not in text, "unknown key published")

# a user profile path is normalised; the bare user name anywhere else blocks publication
r, text, _ = run([rec(1, "create", host_image=r"C:\Users\synthuser42\x\OpenConsole.exe")])
check(not r["blocked"] and text and "$HOME" in text and "synthuser42" not in text, "profile path not normalised")
r, _, _ = run([rec(1, "spawn", args="hello synthuser42")])
check(r["blocked"], "user name in text not blocked")
r, _, _ = run([rec(1, "child", e="host SYNTH-HOST-9 here")])
check(r["blocked"], "machine name not blocked")

# secrets inside output bytes block publication; nothing but the report is written
r, text, _ = run([rec(1, "output", bytes_b64=b64("abc ghp_" + "A" * 36 + " def"), bytes_len=46)])
check(r["blocked"] and text is None, "token in decoded bytes not blocked")
check(all("ghp_" not in h for h in r["hits"]), "report repeats the secret")
r, _, _ = run([rec(1, "output", bytes_disp="x " + ENV["GITHUB_TOKEN"])])
check(r["blocked"], "environment token not blocked")
r, _, _ = run([rec(1, "output", bytes_b64="!!notbase64")])
check(r["blocked"], "malformed base64 not blocked")

# a line that is not JSON is withheld and counted; the rest of the job is still published
with tempfile.TemporaryDirectory() as t:
    raw, out = Path(t) / "raw", Path(t) / "out"
    raw.mkdir()
    write(raw, "r1.jsonl", [rec(1, "arm-start", t=1)])
    (raw / "r2.jsonl").write_text(json.dumps(rec(1, "arm-start", t=1)) + "\n{\"schema\":2,\"rec\":\"ready\"\n",
                                  encoding="utf-8")
    r = publish.publish(raw, out, ENV)
    check(not r["blocked"] and r["unparsed_count"] == 1 and r["unparsed_lines"] == ["r2.jsonl:2"],
          "unparsed line not withheld and counted")
    check((out / "r1.jsonl").exists() and (out / "r2.jsonl").read_text().count("\n") == 1,
          "the job's parseable lines were not published")

# job.json: unknown keys dropped, paths normalised, secrets blocked
r, _, jtext = run([rec(1, "arm-start")], job={"job": "j1", "runner_name": "SYNTH-HOST-9",
                                            "staged": {"x": r"C:\cp\combos\a\conpty.dll"}})
check(not r["blocked"] and jtext and "runner_name" not in jtext and "$CP" in jtext, "job.json not filtered")

# validate: a correct row passes; gaps, wrong order and dupes fail
with tempfile.TemporaryDirectory() as t:
    d = Path(t)
    manifest = {"jobs": [{"id": "j1", "rows": [
        {"row": "r1", "probe": "shmtest", "arm": "clean", "combo": "inbox"},
        {"row": "r2", "probe": "shmtest", "arm": "clean", "combo": "inbox"},
        {"row": "r3", "probe": "shmtest", "arm": "clean", "combo": "inbox"}]}]}

    def recs(rid, *types, status="completed"):
        out = [{"schema": 2, "rec": "arm-start", "row": rid, "probe": "shmtest", "arm": "clean", "n": 1}]
        for i, ty in enumerate(types, 2):
            out.append({"schema": 2, "rec": ty, "row": rid, "probe": "shmtest", "arm": "clean", "n": i})
        out.append({"schema": 2, "rec": "arm-end", "row": rid, "probe": "shmtest", "arm": "clean",
                    "n": len(out) + 1, "status": status, "records_complete": True})
        return out

    sup = {"schema": 2, "rec": "supervisor", "row": "x", "probe": "shmtest", "arm": "-", "n": 1,
           "exit_code": "0x00000000", "watchdog_fired": False, "cleanup_ok": True}
    write(d, "r1.jsonl", recs("r1", "shmtest", "ring"))
    write(d, "r2.jsonl", recs("r2", "shmtest"))  # missing its ring record
    (d / "r3.jsonl").write_text('{"schema":2,"rec":"arm-start","row":"r3","probe":"shmtest","arm":"clean","n":1,"n":1}\n')
    for rid in ("r1", "r2", "r3"):
        write(d, f"{rid}.arm.jsonl", [sup])
    s = validate.validate(manifest, "j1", d)
    check("r1" not in s["failures"], f"good row failed: {s['failures'].get('r1')}")
    check("r2" in s["failures"] and any("ring" in p for p in s["failures"]["r2"]["problems"]), "missing record not caught")
    check("r3" in s["failures"] and any("duplicate" in p for p in s["failures"]["r3"]["problems"]), "duplicate key not caught")
    check(not s["ok"], "job with failures passed")

# validate: an arm that may end its own process passes as "crashed" once its risk record is written; an arm of
# another probe that ends the same way fails, and so does a risky arm that ended before its risk record
with tempfile.TemporaryDirectory() as t:
    d = Path(t)
    manifest = {"jobs": [{"id": "j1", "rows": [
        {"row": "c1", "probe": "hpcon", "arm": "xrelease", "combo": "a--none"},
        {"row": "c2", "probe": "hpcon", "arm": "xrelease", "combo": "a--none"},
        {"row": "c3", "probe": "eof", "arm": "release", "combo": "inbox"}]}]}

    def cut(rid, probe, arm, *types):
        return [{"schema": 2, "rec": ty, "row": rid, "probe": probe, "arm": arm, "n": i}
                for i, ty in enumerate(("arm-start",) + types, 1)]

    died = {"schema": 2, "rec": "supervisor", "row": "x", "probe": "hpcon", "arm": "-", "n": 1, "started": True,
            "in_job": True, "exit_code": "0xc0000005", "watchdog_fired": False, "cleanup_ok": False,
            "leftover_processes": 1}
    write(d, "c1.jsonl", cut("c1", "hpcon", "xrelease", "create", "hpcon-layout", "spawn", "risk"))
    write(d, "c2.jsonl", cut("c2", "hpcon", "xrelease", "create", "hpcon-layout"))
    write(d, "c3.jsonl", cut("c3", "eof", "release", "create", "spawn", "risk"))
    for rid in ("c1", "c2", "c3"):
        write(d, f"{rid}.arm.jsonl", [died])
    s = validate.validate(manifest, "j1", d)
    check("c1" not in s["failures"] and s["statuses"].get("crashed") == 1, f"a crashed risky arm failed: {s['failures'].get('c1')}")
    check("c2" in s["failures"], "a risky arm that ended before its risk record passed")
    check("c3" in s["failures"], "an unfinished arm of another probe passed")

# validate: the crashed rule holds for refclose too, and only for a real crash
with tempfile.TemporaryDirectory() as t:
    d = Path(t)
    names = ["k1", "k2", "k3", "k4", "k5", "k6", "k7", "k8"]
    arms = {"k1": "refclose", "k2": "layout"}
    manifest = {"jobs": [{"id": "j1", "rows": [
        {"row": n, "probe": "hpcon", "arm": arms.get(n, "xrelease"), "combo": "a--none"} for n in names]}]}

    def cut(rid, *types):
        return [{"schema": 2, "rec": ty, "row": rid, "probe": "hpcon", "arm": arms.get(rid, "xrelease"), "n": i}
                for i, ty in enumerate(("arm-start",) + types, 1)]

    def sup(**kw):
        base = {"schema": 2, "rec": "supervisor", "row": "x", "probe": "hpcon", "arm": "-", "n": 1, "started": True,
                "in_job": True, "exit_code": "0xc0000005", "watchdog_fired": False, "cleanup_ok": False}
        base.update(kw)
        return [base]

    body = ("create", "hpcon-layout", "spawn", "risk")
    for n in names:
        write(d, f"{n}.jsonl", cut(n, *body))
        write(d, f"{n}.arm.jsonl", sup())
    write(d, "k3.arm.jsonl", sup(exit_code="0x00000000"))        # an ordinary exit without an end record
    write(d, "k4.arm.jsonl", sup(watchdog_fired=True, exit_code="0x0000dead"))
    write(d, "k5.arm.jsonl", sup(in_job=False))
    (d / "k6.jsonl").write_text((d / "k6.jsonl").read_text() + '{"schema":2,"rec":"x","row":"k6"')  # a cut line
    k7 = cut("k7", *body)                                         # an end record that calls itself crashed
    k7.append({"schema": 2, "rec": "arm-end", "row": "k7", "probe": "hpcon", "arm": "xrelease", "n": len(k7) + 1,
               "status": "crashed", "records_complete": True})
    write(d, "k7.jsonl", k7)
    k8 = cut("k8", *body)                                         # a gap in the record numbers
    k8[-1]["n"] += 1
    write(d, "k8.jsonl", k8)
    s = validate.validate(manifest, "j1", d)
    check("k1" not in s["failures"], f"a crashed refclose failed: {s['failures'].get('k1')}")
    for n, what in (("k2", "an unfinished layout arm"), ("k3", "an ordinary exit code without an end record"),
                    ("k4", "a crashed arm whose watchdog fired"), ("k5", "a crashed arm outside its job"),
                    ("k6", "a crashed arm with a cut line"), ("k7", "an end record with the status crashed"),
                    ("k8", "a crashed arm with a gap in its records")):
        check(n in s["failures"], f"{what} passed")

print("publish/validate tests:", "FAILED" if fails else "ok", f"({fails} failures)")
sys.exit(1 if fails else 0)
