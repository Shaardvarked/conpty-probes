#!/usr/bin/env python3
"""Turns one job's raw records into its public form, or refuses to.

  publish.py --raw RAW --out PUBLIC

RAW holds ROW.jsonl, ROW.arm.jsonl, job.json and summary.json. Rules:
  - keys not in tools/public_keys.txt are dropped and counted;
  - process ids become per-job tokens (p1, p2, ...), in pid keys and in child text;
  - absolute paths become root tokens ($CP, $WIN, $PF, $HOME, $TMP, $WS) or $PATH;
  - every string, and every decoded byte field, is then scanned for denied values: the runner's
    user, machine and profile names, token-shaped strings and any token in the environment.
    One hit blocks publication: OUT receives only publish-report.json, naming where the hits
    were (never their values), and the exit code is 1.
Output bytes are never rewritten; they are only scanned.
"""
import argparse
import base64
import json
import os
import re
import sys
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
PID_KEYS = {"pid", "host_pid"}
PATH_KEYS = {"host_image", "image_file", "child_image", "dll_file"}
TEXT_KEYS = {"line", "args", "e", "result", "leftover_images", "last_state", "note", "what", "why",
             "model_invalid_reason", "label", "ring"}
JOB_KEYS = {"job", "runner", "kind", "arch", "image_os", "image_version", "workflow_sha", "run_id", "run_attempt",
            "os_build", "os_ubr", "packages", "staged", "abi", "manifest_sha256", "versions", "rows"}
TOKEN_PATTERNS = [
    re.compile(r"gh[pousr]_[A-Za-z0-9]{20,}"),
    re.compile(r"github_pat_[A-Za-z0-9_]{20,}"),
    re.compile(r"eyJ[A-Za-z0-9_-]{20,}\.[A-Za-z0-9_-]{10,}"),
    re.compile(r"-----BEGIN [A-Z ]+-----"),
]
PATH_RE = re.compile(r"(?i)\b[a-z]:\\[^\s\"',;]*")
PID_TEXT_RE = re.compile(r"\b(pid|child|host)=(\d+)\b")


def allowed_keys():
    return {l.strip() for l in (HERE / "public_keys.txt").read_text().splitlines()
            if l.strip() and not l.startswith("#")}


class Publisher:
    def __init__(self, env=None):
        env = os.environ if env is None else env
        self.allowed = allowed_keys()
        self.pids = {}
        self.dropped = Counter()
        self.normalised = Counter()
        self.hits = []
        roots = [("CP", r"C:\cp")]
        for name, var in (("WS", "GITHUB_WORKSPACE"), ("TMP", "TEMP"), ("TMP", "TMP"), ("HOME", "USERPROFILE"),
                          ("WIN", "SystemRoot"), ("PF", "ProgramFiles(x86)"), ("PF", "ProgramFiles")):
            v = env.get(var)
            if v and len(v) > 3:
                roots.append((name, v.rstrip("\\")))
        roots.sort(key=lambda r: -len(r[1]))  # longest first: TEMP lies under USERPROFILE
        self.roots = roots
        denied = set()
        for var in ("USERNAME", "COMPUTERNAME", "USERDOMAIN", "RUNNER_NAME", "HOSTNAME", "USERPROFILE",
                    "GITHUB_TOKEN", "ACTIONS_RUNTIME_TOKEN", "ACTIONS_ID_TOKEN_REQUEST_TOKEN"):
            v = env.get(var, "")
            if len(v) >= 4:
                denied.add(v.lower())
                if var == "USERPROFILE":
                    denied.add(v.rstrip("\\").split("\\")[-1].lower())
        self.denied = sorted(denied, key=len, reverse=True)

    def pid(self, v):
        v = str(v)
        if v in ("0", ""):
            return v
        if v not in self.pids:
            self.pids[v] = f"p{len(self.pids) + 1}"
        return self.pids[v]

    def path(self, s):
        def one(m):
            p = m.group(0)
            for name, root in self.roots:
                if p.lower().startswith(root.lower()):
                    self.normalised["path:" + name] += 1
                    return "$" + name + p[len(root):]
            self.normalised["path:other"] += 1
            return "$PATH\\" + p.rstrip("\\").split("\\")[-1]
        return PATH_RE.sub(one, s)

    def text(self, s):
        s = self.path(s)
        return PID_TEXT_RE.sub(lambda m: f"{m.group(1)}={self.pid(m.group(2))}", s)

    def scan(self, where, s):
        low = s.lower()
        for d in self.denied:
            if d in low:
                self.hits.append(f"{where}: denied environment value")
                return
        for p in TOKEN_PATTERNS:
            if p.search(s):
                self.hits.append(f"{where}: token-shaped string")
                return

    def record(self, rec, where):
        out = {}
        for k, v in rec.items():
            if k not in self.allowed:
                self.dropped[k] += 1
                continue
            if k in PID_KEYS and isinstance(v, int):
                v = self.pid(v)
            elif k in PATH_KEYS and isinstance(v, str):
                v = self.path(v)
            elif k in TEXT_KEYS and isinstance(v, str):
                v = self.text(v)
            if isinstance(v, str):
                self.scan(f"{where} {k}", v)
                if k.endswith("_b64"):
                    try:
                        self.scan(f"{where} {k} (decoded)", base64.b64decode(v, validate=True).decode("latin-1"))
                    except ValueError:
                        self.hits.append(f"{where} {k}: not base64")
            out[k] = v
        return out

    def walk(self, v, where):
        if isinstance(v, dict):
            return {k: self.walk(x, f"{where}.{k}") for k, x in v.items()}
        if isinstance(v, list):
            return [self.walk(x, f"{where}[{i}]") for i, x in enumerate(v)]
        if isinstance(v, str):
            v = self.path(v)
            self.scan(where, v)
        return v

    def job(self, j):
        out = {}
        for k, v in j.items():
            if k not in JOB_KEYS:
                self.dropped["job:" + k] += 1
                continue
            out[k] = self.walk(v, f"job.json {k}")
        return out


def publish(raw, out, env=None):
    p = Publisher(env)
    files = {}
    unparsed = []
    for f in sorted(raw.glob("*.jsonl")):
        lines = []
        for i, line in enumerate(f.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            try:
                rec = json.loads(line)
            except ValueError:
                # a line that is not JSON cannot be scanned, so it is never published; the row stays
                # invalid (validate.py reports it) and the rest of the job is still published
                unparsed.append(f"{f.name}:{i}")
                continue
            lines.append(json.dumps(p.record(rec, f"{f.name}:{i}"), separators=(",", ":")))
        files[f.name] = "\n".join(lines) + "\n" if lines else ""
    job = p.job(json.loads((raw / "job.json").read_text())) if (raw / "job.json").exists() else None
    summary = (raw / "summary.json").read_text() if (raw / "summary.json").exists() else None
    report = {
        "blocked": bool(p.hits),
        "hits": p.hits[:200],
        "hit_count": len(p.hits),
        "dropped_keys": dict(p.dropped),
        "normalised": dict(p.normalised),
        "pid_tokens": len(p.pids),
        "files": len(files),
        "unparsed_lines": unparsed[:200],
        "unparsed_count": len(unparsed),
    }
    out.mkdir(parents=True, exist_ok=True)
    if not p.hits:
        for name, text in files.items():
            (out / name).write_text(text, encoding="utf-8")
        if job is not None:
            (out / "job.json").write_text(json.dumps(job, indent=1))
        if summary is not None:
            (out / "summary.json").write_text(summary)
    (out / "publish-report.json").write_text(json.dumps(report, indent=1))
    return report


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--raw", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    r = publish(Path(a.raw), Path(a.out))
    print(f"publish: {r['files']} files; blocked={r['blocked']} ({r['hit_count']} hits); "
          f"{sum(r['dropped_keys'].values())} keys dropped {sorted(r['dropped_keys'])[:10]}; "
          f"{r['pid_tokens']} pid tokens; {r['unparsed_count']} unparsed lines withheld")
    for h in r["hits"][:20]:
        print("  " + h)
    return 1 if r["blocked"] else 0


if __name__ == "__main__":
    sys.exit(main())
