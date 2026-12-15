#!/usr/bin/env python3
"""Generates the run manifest: every row (runner, combination, probe, arm, repeat) and the jobs
they are packed into. Deterministic: the same config, release list and options give the same
manifest, so a run is defined by its manifest.

  generate.py --versions 1.24.260303001,... [--pilot] [--probes eof,ops] [--runners windows-2022]
              [--hosts 1.17.11461.0,...] [--out manifest.json]

Combinations: "inbox", "V--V" (matched), "V--none" (V's DLL alone), "V--W" (mixed), and "V--wtT": the oldest
release's DLL with the OpenConsole.exe of Windows Terminal release T (from its GitHub release zip; --hosts, set
element "wt-hosts"). A probe with inner_set gets one row per combination of its set and of its inner set (row
field "inner").
"""
import argparse
import hashlib
import json
import random
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def version_key(v):
    base, _, pre = v.partition("-")
    return tuple(int(x) for x in base.split(".")), pre == "", pre


def combo_sets(versions, named, hosts=()):
    vs = sorted(versions, key=version_key)
    oldest, newest = vs[0], vs[-1]
    sets = {
        "inbox": ["inbox"],
        "matched": [f"{v}--{v}" for v in vs],
        "dll": [f"{v}--none" for v in vs],
        "mixed": [f"{d}--{h}" for d in vs for h in vs if d != h],
        # with one release there is no mixed pair (oldest--newest would be the matched pair again)
        "mixed2": [f"{oldest}--{newest}", f"{newest}--{oldest}"] if oldest != newest else [],
    }
    ref = [oldest, named.get("harness_ref"), named.get("first_no_da1_wait"), newest]
    sets["ref-matched"] = [f"{v}--{v}" for v in dict.fromkeys(r for r in ref if r in vs)]
    sets["ref-dll"] = [f"{v}--none" for v in dict.fromkeys([oldest, newest])]
    sets["matched-ends"] = [f"{oldest}--{oldest}", f"{newest}--{newest}"]
    sets["matched-middle"] = [f"{v}--{v}" for v in vs[1:-1]]
    sets["dll-newest"] = [f"{newest}--none"]
    sets["mixed2-first"] = sets["mixed2"][:1]
    sets["wt-hosts"] = [f"{oldest}--wt{h}" for h in sorted(hosts, key=version_key)]
    abi = [named.get("abi_bool"), named.get("abi_BOOL_first_1_24"), newest]
    sets["abi-dll"] = [f"{v}--none" for v in dict.fromkeys(a for a in abi if a in vs)]
    pilot = {
        "inbox": "inbox",
        "newest-matched": f"{newest}--{newest}",
        "oldest-dll": f"{oldest}--none",
        "dll-newest": f"{newest}--none",
        "oldest-matched": f"{oldest}--{oldest}",
        "mixed2-first": sets["mixed2"][0] if sets["mixed2"] else None,
        # with --hosts, the pilot also runs the oldest and the newest Terminal host
        "wt-ends": list(dict.fromkeys(sets["wt-hosts"][:1] + sets["wt-hosts"][-1:])),
    }
    return sets, pilot


def expand(set_name, cfg_sets, sets):
    out = []
    for part in cfg_sets.get(set_name, [set_name]):
        out += sets[part]
    return list(dict.fromkeys(out))


def row_id(*parts):
    return "r" + hashlib.sha1("|".join(parts).encode()).hexdigest()[:12]


def adaptive_rows(path, probes=None, runners=None):
    """Stage two: the rows tools/triggers.py chose from stage one's results."""
    doc = json.loads(Path(path).read_text())
    rows = []
    for a in doc["rows"]:
        if (probes and a["probe"] not in probes) or (runners and a["runner"] not in runners):
            continue
        row = {
            "row": row_id(a["runner"], a["combo"], a["probe"], a["arm"], str(a["repeat"]), "adaptive"),
            "runner": a["runner"],
            "combo": a["combo"],
            "probe": a["probe"],
            "arm": a["arm"],
            "repeat": a["repeat"],
            "est_s": a["est_s"],
        }
        if "watchdog_s" in a:
            row["watchdog_s"] = a["watchdog_s"]
        if a.get("kind"):
            row["kind"] = a["kind"]
        if a.get("inner"):
            row["inner"] = a["inner"]
            row["row"] = row_id(a["runner"], a["combo"], a["probe"], a["arm"], str(a["repeat"]), "adaptive",
                                f"inner={a['inner']}")
        rows.append(row)
    return rows


def generate(cfg, versions, pilot=False, probes=None, runners=None, adaptive=None, kind_override=None,
             set_override=None, hosts=()):
    sets, pilot_map = combo_sets(versions, cfg.get("named_releases", {}), hosts)
    mixed2 = set(sets["mixed2"])
    pilot_combos = {pilot_map[k] for k in cfg["pilot"]["combos"] if pilot_map[k]} | set(pilot_map["wt-ends"])
    rows = adaptive_rows(adaptive, probes, runners) if adaptive else []
    for runner in [] if adaptive else runners or cfg["runners"]:
        for key, p in cfg["probes"].items():
            probe = p.get("probe", key)
            if probes and probe not in probes and key not in probes:
                continue
            if p.get("on_request") and not (probes and key in probes):
                continue
            if p.get("runners") and runner not in p["runners"]:
                continue
            if kind_override and p.get("kind", "normal") != "normal":
                continue
            for kind in kind_override or [p.get("kind", "normal")]:
                # inner_set: a second combination per row (the inner pseudoconsole of a nested arm)
                inners = expand(p["inner_set"], cfg["sets"], sets) if "inner_set" in p else [None]
                for combo in expand(set_override or p["set"], cfg["sets"], sets):
                    if pilot and combo not in pilot_combos:
                        continue
                    reps = p.get("repeats_mixed2", p["repeats"]) if combo in mixed2 else p["repeats"]
                    if pilot:
                        reps = cfg["pilot"]["repeats"]
                    for inner in inners:
                        for arm in p["arms"]:
                            for rep in range(1, reps + 1):
                                ident = [runner, combo, probe, arm, str(rep)] + \
                                    ([f"inner={inner}"] if inner else []) + \
                                    ([f"kind={kind}"] if kind != "normal" else [])
                                row = {
                                    "row": row_id(*ident),
                                    "runner": runner,
                                    "combo": combo,
                                    "probe": probe,
                                    "arm": arm,
                                    "repeat": rep,
                                    "est_s": p.get("est_arm_s", {}).get(arm, p["est_s"]),
                                }
                                if inner:
                                    row["inner"] = inner
                                if kind != "normal":
                                    row["kind"] = kind
                                if "watchdog_s" in p:
                                    row["watchdog_s"] = p["watchdog_s"]
                                rows.append(row)
    if set_override:
        # entries of one probe that differ only in their set give the same rows under one forced set
        rows = list({r["row"]: r for r in reversed(rows)}.values())[::-1]
    ids = [r["row"] for r in rows]
    if len(ids) != len(set(ids)):
        raise SystemExit("duplicate row ids")
    rng = random.Random(cfg["seed"])
    jobs = []
    # jobs hold one runner and one kind: normal, session0 (run as SYSTEM through a scheduled task),
    # container (inside a process-isolated container of the runner's own LTSC image) or hv-TAG (inside a
    # Hyper-V isolated servercore:TAG container); a container job's budget leaves room for pulls, and a
    # Hyper-V job's rows count 1.5 times their estimate
    kinds = ["normal", "session0", "container"] + \
        sorted({r["kind"] for r in rows if r.get("kind", "").startswith("hv-")})
    for runner in runners or cfg["runners"]:
        for kind in kinds:
            mine = [r for r in rows if r["runner"] == runner and r.get("kind", "normal") == kind]
            boxed = kind == "container" or kind.startswith("hv-")
            # a Hyper-V job may have its own, larger budget: each one pulls a servercore image first
            whole = cfg.get("hv_job_budget_s", cfg["job_budget_s"]) if kind.startswith("hv-") else cfg["job_budget_s"]
            budget = whole - (cfg.get("container_setup_s", 600) if boxed else 0)
            scale = 1.5 if kind.startswith("hv-") else 1
            rng.shuffle(mine)
            job, used = [], 0
            for r in mine:
                if job and used + r["est_s"] * scale > budget:
                    jobs.append((runner, kind, job))
                    job, used = [], 0
                job.append(r)
                used += r["est_s"] * scale
            if job:
                jobs.append((runner, kind, job))
    out_jobs = []
    for i, (runner, kind, job) in enumerate(jobs):
        out_jobs.append({
            "id": f"j{i:03d}",
            "runner": runner,
            "docker": False,
            "kind": kind,
            "est_s": sum(r["est_s"] for r in job),
            "rows": job,
        })
    # the Docker precondition jobs go with precond; a run of Terminal hosts alone (--hosts with a set that holds
    # nothing else) never has them
    wt_only = bool(hosts) and bool(set_override) and cfg["sets"][set_override] == ["wt-hosts"]
    if (not probes or "precond" in probes) and not adaptive and not kind_override and not wt_only:
        for runner in cfg["docker_runners"]:
            if runners and runner not in runners:
                continue
            out_jobs.append({"id": f"j{len(out_jobs):03d}", "runner": runner, "docker": True, "kind": "docker",
                             "est_s": 900, "rows": []})
    # cells the plan marks structurally impossible: listed with their reason, never run
    impossible = {key: p["impossible"] for key, p in cfg["probes"].items()
                  if p.get("impossible") and (not probes or p.get("probe", key) in probes or key in probes)}
    if len(out_jobs) > 256:
        raise SystemExit(f"{len(out_jobs)} jobs: more than one dispatch is needed")
    return {
        "schema": 2,
        "seed": cfg["seed"],
        "pilot": pilot,
        "adaptive": bool(adaptive),
        "versions": sorted(versions, key=version_key),
        "watchdog_s": cfg["watchdog_s"],
        "impossible": impossible,
        "jobs": out_jobs,
        "totals": {
            "rows": len(rows),
            "jobs": len(out_jobs),
            "est_s": sum(r["est_s"] for r in rows),
            "by_probe": {p: sum(1 for r in rows if r["probe"] == p) for p in sorted({r["probe"] for r in rows})},
        },
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", default=str(HERE / "config.json"))
    ap.add_argument("--versions", required=True, help="comma-separated NuGet releases")
    ap.add_argument("--pilot", action="store_true")
    ap.add_argument("--probes", default="", help="comma-separated probe names (default: all)")
    ap.add_argument("--runners", default="", help="comma-separated runners (default: all)")
    ap.add_argument("--out", default="manifest.json")
    ap.add_argument("--matrix", default="", help="also write the job matrix JSON here")
    ap.add_argument("--adaptive", default="", help="stage two: the rows in this file (from tools/triggers.py)")
    ap.add_argument("--kind", default="", help="run every selected probe as each of these job kinds, comma-separated "
                    "(hv-TAG: inside a Hyper-V isolated servercore:TAG container, TAG a name such as 1809 or a build such as "
                    "10.0.17763.316); probes of another fixed kind are "
                    "left out")
    ap.add_argument("--set", default="", help="use this combination set for every selected probe")
    ap.add_argument("--hosts", default="", help="comma-separated Windows Terminal releases (e.g. 1.17.11461.0) whose "
                    "OpenConsole.exe (from the release zip, or from the app bundle of a release before 1.17) the set "
                    "element wt-hosts pairs with the oldest release's DLL")
    a = ap.parse_args()
    if a.kind and not all(re.fullmatch(r"normal|container|hv-[0-9A-Za-z]+(\.[0-9]+)*", k) for k in a.kind.split(",")):
        raise SystemExit(f"bad kind {a.kind!r}")
    cfg = json.loads(Path(a.config).read_text())
    if a.set and a.set not in cfg["sets"]:
        raise SystemExit(f"unknown set {a.set!r}")
    versions = [v for v in a.versions.split(",") if v]
    hosts = a.hosts.split(",") if a.hosts else []
    if not all(re.fullmatch(r"\d+\.\d+\.\d+\.\d+", h) for h in hosts):
        raise SystemExit(f"bad hosts {a.hosts!r}")
    # wt-hosts without --hosts would run none of them, and --hosts without a set using wt-hosts would be ignored
    uses_wt = bool(a.set) and "wt-hosts" in cfg["sets"][a.set]
    if uses_wt != bool(hosts):
        raise SystemExit("--hosts needs --set with wt-hosts (old-hosts or wt-only), and that set needs --hosts")
    m = generate(cfg, versions, a.pilot, [p for p in a.probes.split(",") if p] or None,
                 [r for r in a.runners.split(",") if r] or None, a.adaptive or None,
                 [k for k in a.kind.split(",") if k] or None, a.set or None, hosts)
    Path(a.out).write_text(json.dumps(m, indent=1))
    if a.matrix:
        Path(a.matrix).write_text(json.dumps([{"id": j["id"], "runner": j["runner"], "docker": j["docker"],
                                                "kind": j["kind"]} for j in m["jobs"]], separators=(",", ":")))
    t = m["totals"]
    print(f"{t['rows']} rows, {t['jobs']} jobs, ~{t['est_s'] / 3600:.1f} runner-hours of probes", file=sys.stderr)
    for p, n in t["by_probe"].items():
        print(f"  {p}: {n}", file=sys.stderr)


if __name__ == "__main__":
    main()
