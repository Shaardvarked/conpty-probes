#!/usr/bin/env python3
"""Tests of manifest/generate.py: Terminal-release hosts (--hosts, wt-hosts, old-hosts, wt-ends) and a run of a
single release. Run from the repository root."""
import json
import subprocess
import sys
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "manifest"))
from generate import combo_sets, generate  # noqa: E402

fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("FAIL", what)


cfg = json.loads((ROOT / "manifest" / "config.json").read_text())
named = cfg.get("named_releases", {})
V1 = "1.23.250925001"
V2 = "1.26.261109003-preview"
HOSTS = ["1.22.12111.0", "1.17.11461.0", "1.20.11781.0"]


def rows(m):
    return [r for j in m["jobs"] for r in j["rows"]]


# wt-hosts pairs the oldest release's DLL with each host, in release order; wt-ends is the first and the last
sets, pilot = combo_sets([V2, V1], named, HOSTS)
check(sets["wt-hosts"] == [f"{V1}--wt1.17.11461.0", f"{V1}--wt1.20.11781.0", f"{V1}--wt1.22.12111.0"],
      f"wt-hosts {sets['wt-hosts']}")
check(pilot["wt-ends"] == [f"{V1}--wt1.17.11461.0", f"{V1}--wt1.22.12111.0"], f"wt-ends {pilot['wt-ends']}")
check(combo_sets([V1], named, HOSTS[:1])[1]["wt-ends"] == [f"{V1}--wt1.22.12111.0"], "wt-ends of one host")
check(combo_sets([V1], named)[1]["wt-ends"] == [], "wt-ends without hosts")
check(sets["mixed2"] == [f"{V1}--{V2}", f"{V2}--{V1}"], "mixed2 of two releases")

# One release: no mixed pair, so the matched control keeps its full repeats and row ids stay unique
sets1, pilot1 = combo_sets([V1], named, HOSTS)
check(sets1["mixed2"] == [] and pilot1["mixed2-first"] is None, f"mixed2 of one release {sets1['mixed2']}")
try:
    m = generate(cfg, [V1])
    check(len(rows(m)) > 0, "one release without --set made no rows")
except SystemExit as e:
    check(False, f"one release without --set: {e}")
m = generate(cfg, [V1], set_override="old-hosts", hosts=HOSTS)
rs = rows(m)
check(len({r["row"] for r in rs}) == len(rs), "duplicate row ids under old-hosts")
by = Counter((r["probe"], r["combo"]) for r in rs)
for probe in ("eof", "closeinput", "ctrl", "ownerdeath"):
    counts = {c: n for (p, c), n in by.items() if p == probe}
    check(len(set(counts.values())) == 1, f"{probe}: repeats differ between combinations {counts}")
combos = {r["combo"] for r in rs}
check(combos == {"inbox", f"{V1}--{V1}", f"{V1}--none"} | set(sets1["wt-hosts"]), f"old-hosts combinations {combos}")

# The pilot runs the first and the last host besides its usual combinations
mp = generate(cfg, [V1], pilot=True, set_override="old-hosts", hosts=HOSTS, probes=["render"])
pc = {r["combo"] for r in rows(mp)}
check({f"{V1}--wt1.17.11461.0", f"{V1}--wt1.22.12111.0"} <= pc and f"{V1}--wt1.20.11781.0" not in pc,
      f"pilot combinations {pc}")

# The pilot holds both ends of each kind: the DLL alone of the oldest and of the newest release, and both matched pairs
mq = generate(cfg, [V1, V2], pilot=True, probes=["env"])
pq = {r["combo"] for r in rows(mq)}
check({"inbox", f"{V1}--{V1}", f"{V2}--{V2}", f"{V2}--none"} <= pq, f"pilot combinations of env {pq}")
VM = "1.24.260710001"
for vs in ([V1], [V1, V2], [V1, VM, V2]):
    old, new = vs[0], vs[-1]
    pe = {r["combo"] for r in rows(generate(cfg, vs, pilot=True, probes=["hpcon"]))}  # set escapes
    want = {"inbox", f"{old}--{old}", f"{new}--{new}", f"{new}--none"} | ({f"{old}--{new}"} if old != new else set())
    check(pe == want, f"pilot combinations of an escapes probe with {len(vs)} releases: {sorted(pe)}")
    pd = {r["combo"] for r in rows(generate(cfg, vs, pilot=True, probes=["shutdown"]))}  # set core: every DLL alone
    check({f"{old}--none", f"{new}--none"} <= pd and (len(vs) < 3 or f"{VM}--none" not in pd),
          f"pilot DLL-alone combinations with {len(vs)} releases: {sorted(pd)}")
mh = generate(cfg, [V1, V2], pilot=True, probes=["hpcon"], set_override="inbox-hosts")
check({r["combo"] for r in rows(mh)} == {"inbox", f"{V2}--none"}, "the pilot drops the newest DLL alone from inbox-hosts")

# Without --hosts nothing changes: no Terminal host appears
check(not any("--wt" in r["combo"] for r in rows(generate(cfg, [V1, V2]))), "a wt combination without --hosts")


# The command line refuses empty or malformed hosts, and hosts without a set using them (and the reverse)
def cli(*args):
    r = subprocess.run([sys.executable, "-I", str(ROOT / "manifest" / "generate.py"), "--config",
                        str(ROOT / "manifest" / "config.json"), "--versions", V1, "--out", "/dev/null", *args],
                       capture_output=True, text=True)
    return r.returncode, r.stderr


for bad in (",", "1.17.11461.0,,1.22.12111.0", "1.17", "v1.17.11461.0"):
    code, err = cli("--set", "old-hosts", "--hosts", bad)
    check(code != 0 and "bad hosts" in err, f"--hosts {bad!r} accepted")
code, err = cli("--set", "old-hosts")
check(code != 0 and "needs --hosts" in err, "old-hosts without --hosts accepted")
code, err = cli("--hosts", "1.17.11461.0")
check(code != 0 and "needs --set" in err, "--hosts without a set using wt-hosts accepted")
code, err = cli("--set", "old-hosts", "--hosts", "1.17.11461.0,1.22.12111.0", "--probes", "env")
check(code == 0, f"a good --hosts run failed: {err}")
code, err = cli("--set", "wt-only", "--hosts", "1.15.2874.0", "--probes", "env")
check(code == 0, f"a wt-only run failed: {err}")
mw = generate(cfg, [V1], set_override="wt-only", hosts=HOSTS, probes=["env"])
check({r["combo"] for r in rows(mw)} == set(sets1["wt-hosts"]), "wt-only holds a combination that is not a Terminal host")

# A run of Terminal hosts alone has no Docker precondition job, even with every probe; a run with other
# combinations keeps them
check(not any(j["docker"] for j in generate(cfg, [V1], set_override="wt-only", hosts=HOSTS[:1])["jobs"]),
      "a wt-only run has a Docker job")
check(any(j["docker"] for j in generate(cfg, [V1], probes=["precond"])["jobs"]), "precond lost its Docker jobs")

# Every flagged arm names an arm its inner probe has, and each flag value has its f0 twin
fl = cfg["probes"]["flagged"]["arms"]
known = {(p.get("probe", k), a) for k, p in cfg["probes"].items() for a in p["arms"]}
for a in fl + cfg["probes"]["flagged-smoke"]["arms"]:
    f, probe, inner = a.split(".", 2)
    check((probe, inner) in known, f"flagged arm {a}: {probe} has no arm {inner}")
    check("f0." + a.split(".", 1)[1] in fl, f"flagged arm {a} has no f0 twin")
    check(probe not in ("flagged", "duplex", "nest"), f"flagged arm {a}: {probe} is refused as an inner probe")
    check(f[0] == "f" and 0 <= int(f[1:], 16) <= 0xff, f"flagged arm {a}: bad flag value")

# A kind may name a container tag or an exact build; anything else is refused
for good in ("hv-1809", "hv-20H2", "hv-10.0.17763.316", "hv-1809,hv-10.0.20348.169"):
    code, err = cli("--kind", good, "--set", "inbox-hosts", "--probes", "env")
    check(code == 0, f"--kind {good!r} refused: {err}")
for bad in ("hv-", "hv-10..0", "hv-10.0.", "hv-1809;x", "hv-10.0.17763.316/x"):
    code, err = cli("--kind", bad, "--set", "inbox-hosts", "--probes", "env")
    check(code != 0 and "bad kind" in err, f"--kind {bad!r} accepted")

print("generate tests:", "FAILED" if fails else "ok", f"({fails} failures)")
sys.exit(1 if fails else 0)
