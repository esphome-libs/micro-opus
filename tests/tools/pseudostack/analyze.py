#!/usr/bin/env python3
"""Summarize pseudostack probe CSVs, and derive the on-target case list from a host sweep.

    analyze.py device-cases HOST_FIXED.csv HOST_FLOAT.csv > device_cases.inc
    analyze.py spot-cases HOST_FIXED.csv HOST_FLOAT.csv > spot_cases.inc
    analyze.py report results/*.csv > report.md
    analyze.py compare A.csv B.csv          # per-case exact-HWM differences

"exact" (the verified pointer high-water mark) is used wherever it is set; rows without
verification fall back to the painted HWM.

Rows with status opus_error are configurations libopus rejects and are skipped. Rows with status
overflow (the case needed more than the whole probe buffer) or fatal mean the run is incomplete:
report flags them, and device-cases / spot-cases refuse to run.
"""
import csv
import sys
from collections import defaultdict

KEY = ["kind", "fs", "ch", "app", "frame_ms", "complexity", "bitrate", "mode", "bandwidth",
       "fec", "dtx", "cbr", "out_fs", "out_ch", "loss"]

APP_C = {"voip": "OPUS_APPLICATION_VOIP", "audio": "OPUS_APPLICATION_AUDIO",
         "lowdelay": "OPUS_APPLICATION_RESTRICTED_LOWDELAY",
         "r_silk": "OPUS_APPLICATION_RESTRICTED_SILK", "r_celt": "OPUS_APPLICATION_RESTRICTED_CELT"}
MODE_C = {"auto": "SM_AUTO", "silk": "SM_SILK", "hybrid": "SM_HYBRID", "celt": "SM_CELT",
          "switch": "SM_SWITCH"}
BW_C = {"auto": "OPUS_AUTO", "nb": "OPUS_BANDWIDTH_NARROWBAND", "mb": "OPUS_BANDWIDTH_MEDIUMBAND",
        "wb": "OPUS_BANDWIDTH_WIDEBAND", "swb": "OPUS_BANDWIDTH_SUPERWIDEBAND",
        "fb": "OPUS_BANDWIDTH_FULLBAND"}
LOSS_C = {"none": "LOSS_NONE", "plc": "LOSS_PLC", "fec": "LOSS_FEC"}


# path -> {"overflow": n, "fatal": n} for runs with incomplete measurements
INCOMPLETE = {}


def load(path, strict=False):
    rows = []
    bad = defaultdict(int)
    with open(path) as f:
        for r in csv.DictReader(f):
            status = r.get("status")
            if status in ("overflow", "fatal"):
                bad[status] += 1
            if status != "ok":
                continue
            r["hwm"] = int(r["exact"]) if r["verified"] == "1" else int(r["painted"])
            r["task_stack"] = int(r["task_stack"])
            r["dec_buf_ms"] = r.get("dec_buf_ms") or "0.0"
            r["ms"] = r.get("ms") or "0"
            rows.append(r)
    if bad:
        INCOMPLETE[path] = dict(bad)
        sys.stderr.write("WARNING: %s has %s; those configurations are missing from every "
                         "maximum (rerun with a bigger probe buffer)\n"
                         % (path, ", ".join("%d %s" % (n, s) for s, n in sorted(bad.items()))))
        if strict:
            sys.exit(1)
    return rows


def key(r):
    return tuple(r[k] for k in KEY) + (r.get("dec_buf_ms") or "0.0", r.get("ms") or "0")


def frame_x10(ms):
    return int(round(float(ms) * 10))


def case_init(r):
    kind = "KIND_ENCODE" if r["kind"] == "enc" else "KIND_DECODE"
    return ("{%s, %s, %s, %s, %d, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %d, %s}" % (
        kind, r["fs"], r["ch"], APP_C[r["app"]], frame_x10(r["frame_ms"]), r["complexity"],
        r["bitrate"], MODE_C[r["mode"]], BW_C[r["bandwidth"]], r["fec"], r["dtx"], r["cbr"],
        r["out_fs"], r["out_ch"], LOSS_C[r["loss"]], frame_x10(r.get("dec_buf_ms") or "0"),
        r.get("ms") or "0"))


def argmax_by(rows, kind, group_cols):
    best = {}
    for r in rows:
        if r["kind"] != kind:
            continue
        g = tuple(r[c] for c in group_cols)
        if g not in best or r["hwm"] > best[g]["hwm"]:
            best[g] = r
    return best


def device_cases(paths):
    chosen = {}
    for p in paths:
        rows = load(p, strict=True)
        for r in argmax_by(rows, "enc", ["ms", "ch", "fs", "frame_ms"]).values():
            chosen[key(r)] = r
        for r in argmax_by(rows, "dec", ["ms", "out_ch", "out_fs", "frame_ms"]).values():
            chosen[key(r)] = r
    # Native task stack is not measured on the host, so add a fixed grid that walks each coding
    # path (SILK with FEC, hybrid, CELT) at both channel counts.
    extra = []
    for ch in ("1", "2"):
        for fs in ("16000", "48000"):
            for fr in ("20.0", "60.0"):
                for app, mode, fec, br in (("voip", "auto", "0", 32000), ("audio", "silk", "1", 10000),
                                           ("audio", "hybrid", "1", 32000),
                                           ("audio", "celt", "0", 128000),
                                           ("lowdelay", "auto", "0", 128000)):
                    for cx in ("0", "10"):
                        extra.append(dict(kind="enc", fs=fs, ch=ch, app=app, frame_ms=fr,
                                          complexity=cx, bitrate=str(br * int(ch)), mode=mode,
                                          bandwidth="auto", fec=fec, dtx="0", cbr="0", out_fs="0",
                                          out_ch="0", loss="none"))
    for r in extra:
        chosen.setdefault(key(r), r)
    out = sorted(chosen.values(), key=lambda r: (r["kind"], r.get("ms") or "0", int(r["ch"]), int(r["fs"]),
                                                 int(r["out_ch"]), int(r["out_fs"]),
                                                 float(r["frame_ms"])))
    print("// Generated by analyze.py device-cases from the host sweeps: for each (API, channels,")
    print("// rate, frame) group the configuration with the highest pseudostack use, per arithmetic,")
    print("// plus a grid that walks every coding path for the native task-stack measurement.")
    print("// %d cases." % len(out))
    for r in out:
        print(case_init(r) + ",")


def fmt_kb(b):
    return "%.1f" % (b / 1024.0)


def variant_of(rows):
    return rows[0]["variant"] if rows else "?"


def table(rows, kind, row_cols, col_col, val="hwm"):
    cells = defaultdict(int)
    rkeys, ckeys = set(), set()
    for r in rows:
        if r["kind"] != kind:
            continue
        rk = tuple(r[c] for c in row_cols)
        ck = r[col_col]
        cells[(rk, ck)] = max(cells[(rk, ck)], r[val])
        rkeys.add(rk)
        ckeys.add(ck)
    ckeys = sorted(ckeys, key=lambda x: float(x))
    def num_or_str(x):
        try:
            return (0, float(x), "")
        except ValueError:
            return (1, 0.0, x)
    rkeys = sorted(rkeys, key=lambda t: tuple(num_or_str(x) for x in t))
    lines = ["| " + " | ".join(row_cols) + " | " + " | ".join(ckeys) + " |",
             "|" + "---|" * (len(row_cols) + len(ckeys))]
    for rk in rkeys:
        vals = [fmt_kb(cells[(rk, c)]) if (rk, c) in cells else "" for c in ckeys]
        lines.append("| " + " | ".join(rk) + " | " + " | ".join(vals) + " |")
    return "\n".join(lines)


def spot_cases(paths):
    chosen = {}
    for p in paths:
        rows = load(p, strict=True)
        for r in argmax_by(rows, "enc", ["ms", "ch"]).values():
            chosen[key(r)] = r
        for r in argmax_by(rows, "dec", ["ms", "out_ch"]).values():
            chosen[key(r)] = r
    print("// Generated by analyze.py spot-cases from the host sweeps: the worst configuration of")
    print("// each (kind, API, channels) group, per arithmetic. %d cases." % len(chosen))
    for r in sorted(chosen.values(), key=key):
        print(case_init(r) + ",")


def group_name(r):
    if r["ms"] != "0":
        return r["variant"] + " multistream"
    if float(r["dec_buf_ms"]) != 0:
        return r["variant"] + " wrapper"
    return r["variant"]


def describe(r):
    if r["kind"] == "enc":
        return "%s Hz %sch %s ms %s cx%s %s bps mode=%s fec=%s dtx=%s cbr=%s" % (
            r["fs"], r["ch"], r["frame_ms"], r["app"], r["complexity"], r["bitrate"], r["mode"],
            r["fec"], r["dtx"], r["cbr"])
    return "%sch %s/%s stream %s ms -> %s Hz %sch, loss=%s" % (
        r["ch"], r["mode"], r["bandwidth"], r["frame_ms"], r["out_fs"], r["out_ch"], r["loss"])


def report(paths):
    by_variant = {}
    for p in paths:
        for r in load(p):
            by_variant.setdefault(group_name(r), []).append(r)
    for p, bad in sorted(INCOMPLETE.items()):
        print("> **Incomplete: %s** has %s. Those configurations needed more than the probe "
              "buffer and are missing from the maxima below.\n"
              % (p, ", ".join("%d %s rows" % (n, s) for s, n in sorted(bad.items()))))

    print("## Worst case per variant (KB = 1024 bytes)\n")
    print("| variant | encode mono | encode stereo | decode mono out | decode stereo out |"
          " native stack enc | native stack dec | cases |")
    print("|---|---|---|---|---|---|---|---|")
    for v, rows in sorted(by_variant.items()):
        def mx(kind, col, val):
            vals = [r[ "hwm" if val == "hwm" else "task_stack"] for r in rows
                    if r["kind"] == kind and (col is None or col(r))]
            return max(vals) if vals else 0
        em = mx("enc", lambda r: r["ch"] == "1", "hwm")
        es = mx("enc", lambda r: r["ch"] == "2", "hwm")
        dm = mx("dec", lambda r: r["out_ch"] == "1", "hwm")
        ds = mx("dec", lambda r: r["out_ch"] == "2", "hwm")
        te = mx("enc", None, "task")
        td = mx("dec", None, "task")
        print("| %s | %s | %s | %s | %s | %s | %s | %d |" % (
            v, fmt_kb(em), fmt_kb(es), fmt_kb(dm), fmt_kb(ds),
            fmt_kb(te) if te else "-", fmt_kb(td) if td else "-", len(rows)))
    print()
    for v, rows in sorted(by_variant.items()):
        print("### %s\n" % v)
        for kind, groups in (("enc", ["ch"]), ("dec", ["out_ch"])):
            for g, r in sorted(argmax_by(rows, kind, groups).items()):
                print("- %s %s=%s worst: %d B - %s" % (kind, groups[0], g[0], r["hwm"],
                                                         describe(r)))
        print()
        print("Encoder pseudostack, max over every other setting (KB):\n")
        print(table(rows, "enc", ["ch", "frame_ms"], "fs"))
        print()
        for buf in sorted({r["dec_buf_ms"] for r in rows if r["kind"] == "dec"}, key=float):
            sub = [r for r in rows if r["kind"] == "dec" and r["dec_buf_ms"] == buf]
            how = ("raw opus_decode(), packet-sized buffer" if float(buf) == 0 else
                   "OpusPacketDecoder, %s ms output buffer" % buf)
            print("Decoder pseudostack (%s), max over stream channels, mode and loss (KB):\n"
                  % how)
            print(table(sub, "dec", ["out_ch", "frame_ms"], "out_fs"))
            print()
        if any(r["task_stack"] for r in rows):
            print("Native task stack per libopus call, max (KB):\n")
            print(table(rows, "enc", ["ch", "mode", "app"], "fs", val="task_stack"))
            print()
            print(table(rows, "dec", ["out_ch", "mode"], "out_fs", val="task_stack"))
            print()


def compare(a, b):
    ra = {key(r): r for r in load(a)}
    rb = {key(r): r for r in load(b)}
    common = set(ra) & set(rb)
    diffs = defaultdict(int)
    worst = 0
    for k in sorted(common):
        d = rb[k]["hwm"] - ra[k]["hwm"]
        diffs[d] += 1
        worst = max(worst, abs(d))
    print("%d common cases; %s - %s difference histogram:" % (len(common), b, a))
    for d, n in sorted(diffs.items()):
        print("  %+6d B: %d" % (d, n))
    for kind in ("enc", "dec"):
        ma = max((ra[k]["hwm"] for k in common if k[0] == kind), default=0)
        mb = max((rb[k]["hwm"] for k in common if k[0] == kind), default=0)
        print("  %s max: %d vs %d" % (kind, ma, mb))


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "device-cases":
        device_cases(args)
    elif cmd == "spot-cases":
        spot_cases(args)
    elif cmd == "report":
        report(args)
    elif cmd == "compare":
        compare(args[0], args[1])
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == "__main__":
    main()
