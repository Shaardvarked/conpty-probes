#!/usr/bin/env python3
"""Tests of tools/clear_decoder.py. Run from the repository root."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from clear_decoder import decode, packet, predict, unique_observable  # noqa: E402

fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("FAIL", what)


# Clear(keep) then resize 97x31
p = predict(["clear-keep", "resize-97x31"])
old, new = p["one-word"], p["two-word"]
check([e["signal"] for e in old["events"]] == ["clear", "show"], f"old reader events {old['events']}")
check(old["events"][1]["word"] == 8, "the 8 is read as the show flag")
check(old["stopped"] == "unknown-id" and old["id"] == 97, "the width ends the old reader")
check([e["signal"] for e in new["events"]] == ["clear", "resize"] and new["stopped"] is None, "new reader")
check(new["events"][1] == {"signal": "resize", "width": 97, "height": 31}, "new reader applies the resize")
check(unique_observable(p), "the readers differ")

# Clear(no keep): the old reader stops at the 0
p = predict(["clear-nokeep"])
check(p["one-word"]["stopped"] == "unknown-id" and p["one-word"]["id"] == 0, "nokeep stops the old reader")
check(p["two-word"]["events"] == [{"signal": "clear", "keep": False}], "nokeep on the new reader")

# Clear(keep) alone: the old reader waits for the flag word of a ShowHide it thinks began
p = predict(["clear-keep"])
check(p["one-word"]["stopped"] == "waiting" and p["one-word"]["id"] == 1, "keep alone leaves a pending ShowHide")

# no Clear: both readers agree
p = predict(["resize-97x31", "hide", "show", "resize-83x27"])
check(not unique_observable(p), "readers agree without Clear")

# Reparent words come from the recorded handle
check(packet("reparent", 0x1234_5678_9abc) == [3, 0x9abc, 0x5678, 0x1234, 0], "hwnd words")
p = predict(["clear-keep", "reparent"], hwnd=0x00010002)
# old: clear; id 1 (keep) -> showhide with flag 3 (the reparent id); then 2 (clear) ; then 1 -> showhide flag 0; then 0 -> stop
check([e["signal"] for e in p["one-word"]["events"]] == ["clear", "show", "clear", "hide"], f"{p['one-word']}")
check(p["one-word"]["stopped"] == "unknown-id" and p["one-word"]["id"] == 0, "then the zero word")

# a resize whose words are valid ids would be ambiguous; the probes avoid them
for w, h in ((97, 31), (83, 27), (101, 33), (86, 27), (70, 20), (85, 26), (91, 29), (90, 28)):
    check(w not in (1, 2, 3, 8) and h not in (1, 2, 3, 8), f"resize {w}x{h} uses a signal id")

check(decode([], "one-word")["stopped"] is None, "empty input")
print("clear decoder tests:", "FAILED" if fails else "ok", f"({fails} failures)")
sys.exit(1 if fails else 0)
