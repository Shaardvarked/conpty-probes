#!/usr/bin/env python3
"""Stage two: the adaptive rows that stage one's results call for, by the rules below.

  python3 -I tools/triggers.py RESULTS_DIR [RESULTS_DIR ...] [--out manifest/adaptive.json]

RESULTS_DIR holds one downloaded run (results-*/job.json and the rows' JSONL). The output lists
rows for generate.py --adaptive; each carries the rule and the evidence that added it. Rules
(version 1, fixed before stage one's input, query, shutdown and order results were read; the wake
rule is the plan's own):

  fail      a row that did not complete (failed, setup failed, cleanup failed, watchdog or
            incomplete) runs once more.
  wake      a secondary base (10,000 trials per regime) with any event, a retired session, or
            sessions of one regime differing by 3 or more events is promoted to 50,000 trials per
            regime (chunks 3-10 of every regime). A retired session on any base gets one more chunk
            of its regime (the censored range is kept, not replaced).
  sampled   (input arms on sampled sets) on one runner, the child's exact signature (total and
            running hash over everything it read, from its final record) differing among the
            sampled matched releases expands the arm to every matched release; differing between
            the two DLL-alone releases expands it to every DLL-alone release; a mixed pair
            differing from the matched pair with the same OpenConsole expands it to every DLL with
            that OpenConsole.
  split     (query, shutdown) an arm whose outcome signature splits the matched releases of one
            runner into more than one group gets two more repeats on every matched release there.
  limit     (shutdown) a Close that hit its limit, a rescue of a blocked Close, or a failed cleanup
            gets two more repeats of that cell. (Version 1.1: since the probe also rescues sessions
            that linger after a returned Close, only a rescue with close_was_blocked counts; the
            rule's meaning is unchanged.)
  order     (order) a session in which either source's keys arrive out of order, or the acknowledged
            alternation is broken, gets five more repeats of that cell.
Caps: 4,000 rows and 120 jobs' worth of estimated time; rows past the cap are listed as deferred,
in rule order (fail, wake, limit, order, split, sampled).
"""
import argparse
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
KV = re.compile(r"(\w+)=(\S*)")
CAP_ROWS = 4000
CAP_EST_S = 120 * 1200
RULE_ORDER = ["fail", "wake", "limit", "order", "split", "sampled"]


def kv(text):
    return dict(KV.findall(text))


class Row:
    def __init__(self, meta, runner, recs):
        self.meta = meta
        self.runner = runner
        self.combo = meta["combo"]
        self.probe = meta["probe"]
        self.arm = meta["arm"]
        self.repeat = meta["repeat"]
        self.recs = recs
        end = next((r for r in reversed(recs) if r.get("rec") == "arm-end"), {})
        self.status = end.get("status", "incomplete")

    def of(self, kind):
        return [r for r in self.recs if r.get("rec") == kind]

    def one(self, kind):
        return next((r for r in self.recs if r.get("rec") == kind), None)

    def child(self, prefix=""):
        return [r.get("e", "") for r in self.recs if r.get("rec") == "child" and r.get("e", "").startswith(prefix)]

    def kind(self):
        if self.combo == "inbox":
            return "inbox"
        dll, host = self.combo.split("--")
        if host.startswith("wt"):
            return "wt"  # an OpenConsole.exe from a Windows Terminal release zip, with a package DLL
        return "dll" if host == "none" else ("matched" if dll == host else "mixed")


def load(run_dir):
    rows = []
    for art in sorted(p for p in Path(run_dir).iterdir() if p.is_dir()):
        jf = art / "job.json"
        if not jf.exists():
            continue
        job = json.loads(jf.read_text())
        for meta in job.get("rows", []):
            f = art / f"{meta['row']}.jsonl"
            recs = [json.loads(line) for line in f.read_text().splitlines()] if f.exists() else []
            rows.append(Row(meta, job.get("runner"), recs))
    return rows


def entries_by_arm(cfg):
    """(probe, arm) -> config entry key."""
    out = {}
    for key, p in cfg["probes"].items():
        if p.get("on_request"):
            continue
        for arm in p["arms"]:
            out.setdefault((p.get("probe", key), arm), key)
    return out


# ---------- signatures ----------

def input_signature(r):
    stop = [kv(e) for e in r.child("stop ")]
    if not stop:
        return None
    return (stop[-1].get("total"), stop[-1].get("H"))


def child_bytes(r):
    out = []
    for e in r.child("rd "):
        m = kv(e)
        if m.get("ok") == "1" and m.get("n") != "0":
            out.append(m.get("x", ""))
    return "".join(out)


def query_signature(r):
    acts = tuple((a.get("req"), a.get("decision"), a.get("phase")) for a in r.of("action"))
    curs = tuple((m.get("x"), m.get("y")) for m in (kv(e) for e in r.child("cursor ")))
    return (r.status, acts, child_bytes(r), curs)


def shutdown_signature(r):
    cl = r.one("close") or {}
    rs = r.one("rescue") or {}
    ac = next((p for p in r.of("procs") if p.get("label") == "after-close"), {})
    mk = r.one("marker") or {}
    fe = next((f for f in r.of("flood") if f.get("what") == "end"), {})
    return (r.status, bool(cl.get("timed_out")), rs.get("close_returned"), ac.get("child_state"),
            ac.get("host_state"), fe.get("last_ok"), fe.get("last_err"), mk.get("seen"))


def order_chars(r):
    """The keys the child read, in order (key-down characters for records)."""
    api = (r.one("order-arm") or {}).get("api")
    out = []
    if api == "readinput":
        for e in r.child("ev "):
            m = kv(e)
            if " key " in e and m.get("d") == "1":
                c = int(m.get("ch", "0x0"), 16)
                if 0x20 < c < 0x7F:
                    out.append(chr(c))
    else:
        for hx in [kv(e).get("x", "") for e in r.child("rd ") if kv(e).get("ok") == "1"]:
            out.extend(chr(b) for b in bytes.fromhex(hx) if 0x20 < b < 0x7F)
    return "".join(out)


def order_broken(r):
    seq = order_chars(r)
    up = [c for c in seq if "A" <= c <= "T"]
    low = [c for c in seq if "a" <= c <= "t"]
    if up != sorted(up) or low != sorted(low):
        return "per-source order"
    case = (r.one("order-arm") or {}).get("case")
    if case == "both-ack":
        want = "".join(f"{chr(65 + i)}{chr(97 + i)}" for i in range(20))
        if "".join(c for c in seq if c.isalpha() and c.lower() <= "t") != want:
            return "acknowledged alternation"
    return None


# ---------- rules ----------

def rules(rows, cfg, versions):
    add = []  # (rule, runner, combo, probe, arm, repeat, reason)
    entries = entries_by_arm(cfg)
    max_rep = defaultdict(int)
    for r in rows:
        k = (r.runner, r.combo, r.probe, r.arm)
        max_rep[k] = max(max_rep[k], r.repeat)

    def more(rule, r, n, reason, arm=None, combo=None):
        k = (r.runner, combo or r.combo, r.probe, arm or r.arm)
        for _ in range(n):
            max_rep[k] += 1
            add.append((rule, k[0], k[1], k[2], k[3], max_rep[k], reason))

    # fail
    for r in rows:
        if r.status not in ("completed", "unsupported"):
            more("fail", r, 1, f"status {r.status}")

    # wake
    wake_secondary = set(cfg["probes"].get("wake", {}).get("arms", []))
    bases = defaultdict(list)
    for r in rows:
        if r.probe == "wake":
            api = r.arm.split("-")[0]
            bases[(r.runner, r.combo, api)].append(r)
    for (runner, combo, api), rs in bases.items():
        secondary = all(r.arm in wake_secondary for r in rs) and rs
        events, retired, by_reg = 0, [], defaultdict(list)
        for r in rs:
            c = r.one("wake-chunk") or {}
            bad = sum(c.get(o, 0) for o in ("delayed", "rescued_both", "rescued_original", "original_lost",
                                              "unresolved", "not_armed"))
            events += bad
            by_reg[r.arm.split("-")[1]].append(bad)
            if c.get("retired"):
                retired.append(r)
        varies = any(max(v) - min(v) >= 3 for v in by_reg.values() if len(v) > 1)
        if secondary and (events or retired or varies):
            reason = f"{events} events, {len(retired)} retired, variation {varies}"
            for regime in sorted(by_reg):
                for k in range(3, 11):
                    arm = f"{api}-{regime}-c{k}"
                    add.append(("wake", runner, combo, "wake", arm, 1, reason))
        for r in retired:
            regime = r.arm.split("-")[1]
            add.append(("wake", runner, combo, "wake", f"{api}-{regime}-c11", 1, f"retired session {r.arm}"))

    # limit
    for r in rows:
        if r.probe != "shutdown":
            continue
        cl, rs, cu = r.one("close") or {}, r.one("rescue"), r.one("cleanup") or {}
        if rs is not None and "close_was_blocked" in rs:
            rs = rs if rs.get("close_was_blocked") else None
        if cl.get("timed_out") or rs or cu.get("ok") is False:
            more("limit", r, 2, f"close limit {bool(cl.get('timed_out'))}, rescue {bool(rs)}, cleanup {cu.get('ok')}")

    # order
    for r in rows:
        if r.probe == "order" and r.status == "completed":
            why = order_broken(r)
            if why:
                more("order", r, 5, why)

    # split (query, shutdown): matched releases of one runner in more than one outcome group
    groups = defaultdict(lambda: defaultdict(list))
    for r in rows:
        if r.probe in ("query", "shutdown") and r.kind() == "matched":
            sig = query_signature(r) if r.probe == "query" else shutdown_signature(r)
            groups[(r.runner, r.probe, r.arm)][sig].append(r)
    for (runner, probe, arm), g in groups.items():
        if len(g) > 1:
            for sig, rs in g.items():
                for r in rs:
                    more("split", r, 2, f"{len(g)} outcome groups among matched releases")

    # sampled (input on sampled sets)
    sampled_keys = {k for k, p in cfg["probes"].items() if p.get("probe", k) == "input" and p["set"] == "input-cat"}
    by = defaultdict(dict)
    for r in rows:
        if r.probe == "input" and entries.get(("input", r.arm)) in sampled_keys and r.status == "completed":
            by[(r.runner, r.arm)][r.combo] = input_signature(r)
    have = defaultdict(set)
    for r in rows:
        have[(r.runner, r.probe, r.arm)].add(r.combo)
    for (runner, arm), sig in by.items():
        matched = {c: s for c, s in sig.items() if c != "inbox" and c.split("--")[0] == c.split("--")[1]}
        dll = {c: s for c, s in sig.items() if c.endswith("--none")}
        targets = []
        if len(set(matched.values())) > 1:
            targets += [(f"{v}--{v}", "matched releases differ") for v in versions]
        if len(set(dll.values())) > 1:
            targets += [(f"{v}--none", "DLL-alone releases differ") for v in versions]
        for c, s in sig.items():
            if c == "inbox" or c.endswith("--none") or c.split("--")[0] == c.split("--")[1]:
                continue
            host = c.split("--")[1]
            ref = sig.get(f"{host}--{host}")
            if ref is not None and s != ref:
                targets += [(f"{v}--{host}", f"mixed {c} differs from matched") for v in versions]
        seen = set()
        for combo, why in targets:
            if combo in seen or combo in have[(runner, "input", arm)]:
                continue
            seen.add(combo)
            add.append(("sampled", runner, combo, "input", arm, 1, why))
    return add


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--config", default=str(HERE.parent / "manifest" / "config.json"))
    ap.add_argument("--out", default=str(HERE.parent / "manifest" / "adaptive.json"))
    a = ap.parse_args()
    cfg = json.loads(Path(a.config).read_text())
    rows, versions, sources = [], set(), []
    for d in a.runs:
        rows += load(d)
        sources.append(Path(d).name)
    for r in rows:
        for part in r.combo.split("--"):
            # a Terminal-release host (wtX) is not a package release: no matched or DLL-alone pair exists for it
            if part not in ("inbox", "none") and not part.startswith("wt"):
                versions.add(part)
    versions = sorted(versions)
    add = rules(rows, cfg, versions)
    add.sort(key=lambda x: RULE_ORDER.index(x[0]))
    entries = entries_by_arm(cfg)
    out, deferred, est = [], [], 0
    seen = set()
    for rule, runner, combo, probe, arm, rep, reason in add:
        key = (runner, combo, probe, arm, rep)
        if key in seen:
            continue
        seen.add(key)
        p = cfg["probes"].get(entries.get((probe, arm), ""), {})
        e = p.get("est_arm_s", {}).get(arm, p.get("est_s", 10))
        row = {"runner": runner, "combo": combo, "probe": probe, "arm": arm, "repeat": rep, "est_s": e,
               "rule": rule, "reason": reason}
        if "watchdog_s" in p:
            row["watchdog_s"] = p["watchdog_s"]
        if len(out) < CAP_ROWS and est + e <= CAP_EST_S:
            out.append(row)
            est += e
        else:
            deferred.append(row)
    doc = {"schema": 2, "rules_version": "1.1", "sources": sources, "rows": out, "deferred": deferred}
    Path(a.out).write_text(json.dumps(doc, indent=1) + "\n")
    counts = defaultdict(int)
    for r in out:
        counts[r["rule"]] += 1
    print(f"{len(out)} adaptive rows (~{est / 3600:.1f} runner-hours), {len(deferred)} deferred: {dict(counts)}",
          file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
