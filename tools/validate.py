#!/usr/bin/env python3
"""Completeness check for one job's records against the manifest: the first gate ("evidence
collected") of every cell. Prints counts and failures only.

  validate.py --manifest manifest.json --job j003 --dir RESULTS [--summary summary.json]

Checks, per expected row: ROW.jsonl and ROW.arm.jsonl exist; every line is strict JSON (no NaN,
no duplicate keys) with schema 2, the row's own row/probe/arm and n = 1, 2, ... without gaps;
the first record is arm-start and the last arm-end with records_complete; the supervisor saw a
clean retirement; a completed arm has the record types its probe must produce. Unexpected
files are failures too. Exit 0 only if every row passes.

One exception: the arms in MAY_CRASH make a call that may end their own process. Such a row with a
risk record and no arm-end has status "crashed" and passes, provided the supervisor started it
inside its job, the watchdog did not fire, and the exit code is not one a finished arm returns:
the exit code is in the supervisor record, and processes it left behind are not counted against
it. The status "crashed" never comes from a record.
"""
import argparse
import json
import sys
from collections import Counter
from pathlib import Path

STATUS_BY_EXIT = {0: "completed", 1: "unsupported", 2: "setup-failed", 3: "cleanup-failed"}

# Arms whose call under test may end the arm's process (see the module text).
MAY_CRASH = {("hpcon", "refclose"), ("hpcon", "xrelease")}

# For a completed arm: record type -> minimum count.
REQUIRED = {
    "env": {"env": 1, "host": 1},
    "precond": {"precond": 1, "attach-helper": 1},
    "shmtest": {"shmtest": 1, "ring": 1},
    "eof": {"create": 1, "spawn": 1, "waits": 2, "output": 1, "ring": 1, "cleanup": 1},
    "closeinput": {"ready": 1, "barrier": 1, "waits": 2, "output": 1, "ring": 1, "cleanup": 1},
    "inputclose": {"ready": 1, "barrier": 1, "waits": 2, "output": 1, "ring": 1, "cleanup": 1},
    "ctrl": {"ready": 1, "op": 1, "output": 1, "ring": 1, "cleanup": 1},
    "quickexit": {"marker": 1, "marker-final": 1, "waits": 2, "output": 1, "ring": 1},
    "asuser": {"marker": 1, "output": 1, "ring": 1},
    "stdio": {"stdio": 1, "ring": 1},
    "leak": {"cycle": 20, "leak": 1},
    "ownerdeath": {"owner": 1, "terminate-owner": 1, "sample": 11, "ring": 1},
    "render": {"create": 1, "spawn": 1, "waits": 2, "output": 1, "ring": 1, "cleanup": 1},
    "vtout": {"create": 1, "spawn": 1, "waits": 2, "output": 1, "ring": 1, "cleanup": 1},
    "ops": {"ready": 1, "op": 1, "sample": 1, "output": 1, "ring": 1, "cleanup": 1},
    "signals": {"op": 1, "sample": 1, "output": 1, "ring": 1},
    "clearcompat": {"op": 2, "sample": 1, "output": 1, "ring": 1, "cleanup": 1},
    "pack": {"layout": 1, "output": 1, "ring": 1},
    "hpcon": {"hpcon-layout": 1, "layout": 1, "waits": 1, "output": 1, "ring": 1, "cleanup": 1},
    "flagged": {"flagged": 1, "create": 1, "output": 1, "ring": 1, "cleanup": 1},
    "duplex": {"duplex-pipe": 1, "duplex": 1, "duplex-host": 1, "ring": 1},
    "order": {"ready": 1, "order-arm": 1, "order-end": 1, "output": 1, "ring": 1, "cleanup": 1},
    "shutdown": {"shutdown-arm": 1, "close": 1, "output": 1, "ring": 1, "cleanup": 1},
    "query": {"ready": 1, "output": 1, "ring": 1, "cleanup": 1},
    "wake": {"ready": 1, "wake-chunk": 1, "output": 1, "ring": 1, "cleanup": 1},
    "input": {"ready": 1, "input-arm": 1, "item": 1, "input-end": 1, "output": 1, "ring": 1, "cleanup": 1},
    "tree": {"tree-setup": 1, "tree-ready": 1, "tree-watch": 1, "tree-end": 1, "ring": 1},
    "nest": {"tree-setup": 1, "tree-ready": 1, "output": 1, "ring": 1, "cleanup": 1, "nest-end": 1},
    "load": {"ready": 1, "load-run": 1, "waits": 1, "output": 1, "ring": 1, "cleanup": 1},
    "legacy": {"legacy-arm": 1, "waits": 2, "output": 1, "ring": 1, "cleanup": 1},
    "resize": {"ready": 1, "waits": 2, "output": 1, "ring": 1, "cleanup": 1},
}


def _no_constants(name):
    raise ValueError(f"non-standard JSON constant {name}")


def _no_dupes(pairs):
    d = {}
    for k, v in pairs:
        if k in d:
            raise ValueError(f"duplicate key {k}")
        d[k] = v
    return d


def strict_lines(path):
    """Yields (line number, record); raises ValueError on the first bad line."""
    data = path.read_bytes()
    if data and not data.endswith(b"\n"):
        raise ValueError("interrupted tail (no final newline)")
    for i, raw in enumerate(data.split(b"\n")[:-1] if data else [], 1):
        try:
            text = raw.decode("utf-8")
            rec = json.loads(text, parse_constant=_no_constants, object_pairs_hook=_no_dupes)
        except (UnicodeDecodeError, ValueError) as e:
            raise ValueError(f"line {i}: {e}") from None
        if not isinstance(rec, dict):
            raise ValueError(f"line {i}: not an object")
        yield i, rec


def check_row(row, d):
    """Returns (status, problems)."""
    problems = []
    rid, probe, arm = row["row"], row["probe"], row["arm"]
    path, armp = d / f"{rid}.jsonl", d / f"{rid}.arm.jsonl"
    status = None
    crashed = False  # set only below, for a risky arm that ended after its risk record: never taken from a record
    if not path.exists():
        problems.append("no records file")
    else:
        recs = []
        try:
            for i, r in strict_lines(path):
                if r.get("schema") != 2:
                    problems.append(f"line {i}: schema {r.get('schema')!r}")
                if (r.get("row"), r.get("probe"), r.get("arm")) != (rid, probe, arm):
                    problems.append(f"line {i}: keys {r.get('row')}/{r.get('probe')}/{r.get('arm')}")
                if r.get("n") != i:
                    problems.append(f"line {i}: n={r.get('n')!r}")
                recs.append(r)
        except ValueError as e:
            problems.append(str(e))
        if not recs:
            problems.append("no records")
        else:
            if recs[0].get("rec") != "arm-start":
                problems.append(f"first record {recs[0].get('rec')!r}")
            end = recs[-1]
            if end.get("rec") != "arm-end" and (probe, arm) in MAY_CRASH and any(r.get("rec") == "risk" for r in recs):
                crashed = True
                status = "crashed"
            elif end.get("rec") != "arm-end":
                problems.append(f"last record {end.get('rec')!r} (arm did not finish)")
            else:
                status = end.get("status")
                if end.get("records_complete") is not True:
                    problems.append("records_complete false")
            if status == "completed":
                have = Counter(r.get("rec") for r in recs)
                for t, k in REQUIRED.get(probe, {}).items():
                    if have[t] < k:
                        problems.append(f"{t}: {have[t]} of {k}")
    if not armp.exists():
        problems.append("no supervisor record")
    else:
        try:
            sup = [r for _, r in strict_lines(armp) if r.get("rec") == "supervisor"]
        except ValueError as e:
            sup = []
            problems.append(f"supervisor: {e}")
        if len(sup) != 1:
            problems.append(f"{len(sup)} supervisor records")
        else:
            s = sup[0]
            if s.get("watchdog_fired"):
                problems.append("watchdog fired")
            code = int(s.get("exit_code", "0xffffffff"), 16)
            if crashed:
                # the process must have run inside its job and ended abnormally: an ordinary exit code without an
                # end record is an unfinished arm, not a crash
                if not (s.get("started") and s.get("in_job")):
                    problems.append("crashed arm was not started inside its job")
                if code in STATUS_BY_EXIT:
                    problems.append(f"no end record, but an ordinary exit code {code:#x}")
            else:
                if not s.get("cleanup_ok"):
                    problems.append(f"retirement failed: {s.get('leftover_processes')} left ({s.get('leftover_images')})")
                if status and STATUS_BY_EXIT.get(code) != status:
                    problems.append(f"exit code {code:#x} but status {status}")
    return status or "incomplete", problems


def validate(manifest, job_id, d):
    job = next((j for j in manifest["jobs"] if j["id"] == job_id), None)
    if job is None:
        raise SystemExit(f"job {job_id} not in the manifest")
    expected = {r["row"] for r in job["rows"]}
    statuses, failures = Counter(), {}
    for row in job["rows"]:
        st, probs = check_row(row, d)
        statuses[st] += 1
        if probs or st == "incomplete":
            failures[row["row"]] = {"probe": row["probe"], "arm": row["arm"], "combo": row["combo"],
                                    "status": st, "problems": probs}
    extra = sorted(p.name for p in d.glob("*.jsonl")
                   if p.name.split(".")[0] not in expected and p.name != "environment.jsonl")
    by_probe = {}
    for row in job["rows"]:
        c = by_probe.setdefault(row["probe"], Counter())
        c["rows"] += 1
        if row["row"] in failures:
            c["failed"] += 1
    return {
        "job": job_id,
        "rows": len(job["rows"]),
        "statuses": dict(statuses),
        "failed_rows": len(failures),
        "unexpected_files": extra,
        "by_probe": {p: dict(c) for p, c in sorted(by_probe.items())},
        "failures": failures,
        "ok": not failures and not extra,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--job", required=True)
    ap.add_argument("--dir", required=True)
    ap.add_argument("--summary", default="")
    a = ap.parse_args()
    s = validate(json.loads(Path(a.manifest).read_text()), a.job, Path(a.dir))
    if a.summary:
        Path(a.summary).write_text(json.dumps(s, indent=1))
    print(f"job {s['job']}: {s['rows']} rows; statuses {s['statuses']}; {s['failed_rows']} failed; "
          f"{len(s['unexpected_files'])} unexpected files")
    for rid, f in list(s["failures"].items())[:40]:
        print(f"  {rid} {f['probe']}/{f['arm']} {f['combo']}: {f['status']}; {'; '.join(f['problems'][:4])}")
    if len(s["failures"]) > 40:
        print(f"  ... {len(s['failures']) - 40} more in the summary")
    return 0 if s["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
