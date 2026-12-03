#!/usr/bin/env python3
# A stand-in for glassine-predict (the line contract of GlassineOS/shell docs/predictor.md)
# that misbehaves on purpose. FAKE_MODE: ok (words from the typed word), slow (each
# predict answered after FAKE_DELAY s), crash (exits at the first predict), garbage
# (lines no client can use), stale (answers with an older id), hang (reads, never
# answers), v1 / v2 (speak version 1 / 2: no rerank). FAKE_LOG: every line read is appended there.
# Version 3 adds `rerank ID LANGS FIELD LINELANG BEFORE K TEXT INK CHAR ...` -> `rerank ID ORDER
# MARGIN`. FAKE_RR: ok (the order FAKE_RR_ORDER, default the recognizer's own), slow (after
# FAKE_RR_DELAY s), drop, error, badperm (a repeated index), wrongk (one index short), nanmargin,
# wrongid (answers with another id first, then the right one), none (reads, never answers).
import os, sys, time
mode = os.environ.get("FAKE_MODE", "ok")
log = os.environ.get("FAKE_LOG")
delay = float(os.environ.get("FAKE_DELAY", "1"))
rr = os.environ.get("FAKE_RR", "ok")
rr_delay = float(os.environ.get("FAKE_RR_DELAY", "0.3"))
out = sys.stdout
prev_id = None
def say(*f):
    try:
        out.write("\t".join(f) + "\n"); out.flush()
    except BrokenPipeError:                # the client went away: so do we
        os._exit(0)
def lines():
    try:
        for raw in sys.stdin: yield raw
    except (ConnectionResetError, BrokenPipeError):
        os._exit(0)
for raw in lines():
    line = raw.rstrip("\n")
    if log:
        with open(log, "a") as f: f.write(line + "\n")
    f = line.split("\t")
    verb, rid = f[0], (f[1] if len(f) > 1 else "-")
    if verb == "hello":
        say("hello", rid, {"v1": "1", "v2": "2"}.get(mode, "3")); continue
    if mode == "hang": continue
    if verb == "predict":
        word = f[5] if len(f) > 5 else ""
        base = word or "next"
        if mode == "crash": sys.exit(3)
        if mode == "garbage":
            out.write("predict\t" + rid + "\tonly-a-word\n")          # v2 needs a language
            out.write("x" * 70000 + "\n")                            # longer than any reply
            out.write("predict\t" + rid + "\tbad\\qescape\txx\n")      # a bad escape
            out.write("\x00\x01\x02 nonsense\n"); out.flush(); continue
        if mode == "slow": time.sleep(delay)
        if mode == "stale":
            if prev_id: say("predict", prev_id, "old", "xx")
            say("predict", "k999999", "wrong", "xx")
            prev_id = rid; continue
        if mode == "v1": say("predict", rid, base + "a", base + "b", base + "c")
        else: say("predict", rid, base + "a", "xx", base + "b", "xx", base + "c", "xx")
    elif verb == "rerank":
        k = int(f[6]) if len(f) > 6 and f[6].isdigit() else 0
        order = os.environ.get("FAKE_RR_ORDER") or ",".join(str(i) for i in range(k))
        if rr == "none": continue
        if rr == "slow": time.sleep(rr_delay)
        if rr == "drop": say("drop", rid); continue
        if rr == "error": say("error", rid, "bad-request"); continue
        if rr == "badperm": order = ",".join(["0"] * k)
        if rr == "wrongk": order = ",".join(order.split(",")[:-1])
        if rr in ("wrongid", "onlywrongid"): say("rerank", "k999999", order, "0.5")
        if rr == "onlywrongid": continue
        say("rerank", rid, order, "nan" if rr == "nanmargin" else "0.5")
    elif verb == "learn": say("learn", rid, "ok", "xx")
    elif verb == "remove": say("remove", rid, "ok")
    else: say("error", rid, "unknown-verb")
