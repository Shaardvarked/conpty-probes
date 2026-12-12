#!/usr/bin/env python3
"""Writes, or with --check verifies, the generated part of README.md from manifest/config.json:
the probe table (combination set, arms, repeats, kind of claim) between the markers below."""
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BEGIN, END = "<!-- generated from manifest/config.json: do not edit -->", "<!-- end of generated part -->"


def render(cfg):
    lines = ["| Probe | Combinations | Arms | Repeats | Claim | What it measures |", "| --- | --- | --- | --- | --- | --- |"]
    for key, p in cfg["probes"].items():
        sets = " + ".join(cfg["sets"].get(p["set"], [p["set"]]))
        reps = str(p["repeats"]) + (f" ({p['repeats_mixed2']} on mixed2)" if "repeats_mixed2" in p else "")
        name = f"`{key}`" if p.get("probe", key) == key else f"`{key}` (probe `{p['probe']}`)"
        if p.get("on_request"):
            name += ", only when named"
        lines.append(f"| {name} | {sets} | {len(p['arms'])} | {reps} | {p['claim']} | {p['about']} |")
    return "\n".join([BEGIN, "", *lines, "", END])


def main():
    cfg = json.loads((ROOT / "manifest/config.json").read_text())
    readme = (ROOT / "README.md").read_text()
    a, b = readme.find(BEGIN), readme.find(END)
    if a < 0 or b < a:
        print("README.md has no generated-part markers")
        return 1
    new = readme[:a] + render(cfg) + readme[b + len(END):]
    if "--check" in sys.argv:
        if new != readme:
            print("README.md is out of date: run tools/readme.py")
            return 1
        print("README.md is up to date")
        return 0
    (ROOT / "README.md").write_text(new)
    return 0


if __name__ == "__main__":
    sys.exit(main())
