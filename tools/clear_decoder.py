#!/usr/bin/env python3
"""Reference decoder for the pseudoconsole signal pipe (the clearcompat probe).

The writer (conpty.dll or kernel32) sends packets of 16-bit little-endian words:
  ShowHide  [1, show]            Clear  [2, keep]            Reparent  [3, hwnd as 4 words]
  Resize    [8, width, height]
Two reader models consume the concatenated words:
  "two-word"  the current reader: Clear carries one data word (keep).
  "one-word"  the older reader: Clear carries no data, so its keep word is read as the next
              signal id; an id it does not know ends the reader (E_UNEXPECTED).
Each model returns the signals it applies, in order, and where it stopped. This predicts the
observable outcome of a recorded sequence of operations; it is a model of the hypothesis, not of
the closed-source implementation.

  clear_decoder.py clear-keep resize-97x31        # prints both readers' predictions
"""
import json
import sys

KNOWN = {1: ("showhide", 1), 2: ("clear", None), 3: ("reparent", 4), 8: ("resize", 2)}


def packet(op, hwnd=0):
    """The words the writer sends for one operation name of the probes ('resize-97x31', ...)."""
    if op == "show":
        return [1, 1]
    if op == "hide":
        return [1, 0]
    if op == "clear-keep":
        return [2, 1]
    if op == "clear-nokeep":
        return [2, 0]
    if op in ("reparent", "reparent-null"):
        h = 0 if op == "reparent-null" else hwnd
        return [3] + [(h >> (16 * i)) & 0xFFFF for i in range(4)]
    if op.startswith("resize-"):
        w, h = op[7:].split("x")
        return [8, int(w), int(h)]
    raise ValueError(f"no packet for {op}")


def decode(words, reader):
    if reader not in ("one-word", "two-word"):
        raise ValueError(reader)
    events, i = [], 0
    while i < len(words):
        sid = words[i]
        if sid not in KNOWN:
            return {"events": events, "stopped": "unknown-id", "at": i, "id": sid, "unread": len(words) - i - 1}
        name, n = KNOWN[sid]
        if n is None:
            n = 1 if reader == "two-word" else 0
        data = words[i + 1:i + 1 + n]
        if len(data) < n:
            return {"events": events, "stopped": "waiting", "at": i, "id": sid, "unread": len(words) - i}
        if name == "showhide":
            events.append({"signal": "show" if data[0] else "hide", "word": data[0]})
        elif name == "clear":
            events.append({"signal": "clear", "keep": bool(data[0]) if data else None})
        elif name == "reparent":
            events.append({"signal": "reparent", "hwnd": sum(w << (16 * k) for k, w in enumerate(data))})
        else:
            events.append({"signal": "resize", "width": data[0], "height": data[1]})
        i += 1 + n
    return {"events": events, "stopped": None, "at": i, "id": None, "unread": 0}


def predict(ops, hwnd=0):
    words = [w for op in ops for w in packet(op, hwnd)]
    return {"ops": ops, "words": words, "one-word": decode(words, "one-word"), "two-word": decode(words, "two-word")}


def unique_observable(p):
    """True when the two readers predict different observable outcomes for this sequence."""
    a, b = p["one-word"], p["two-word"]
    return (a["events"], a["stopped"]) != (b["events"], b["stopped"])


def main():
    ops = sys.argv[1:]
    if not ops:
        print(__doc__)
        return 2
    hwnd = 0
    for o in list(ops):
        if o.startswith("hwnd="):
            hwnd = int(o[5:], 0)
            ops.remove(o)
    print(json.dumps(predict(ops, hwnd), indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
