#!/usr/bin/env python3
"""Summarise guest logs into results/*.md tables.

    python3 scripts/parse.py results/raw/perf.log ...

perf     "NUBFIO perf dev=D qd=Q rep=R rc=0 {json}"   -> median IOPS, p50/p99 total latency
batch    "NUBFIO batch ..." + "NUBPERF ..."              -> IOPS, io_uring_enter per I/O, CPU per I/O
recovery / repl / trace: "NUB {json}" lines
"""
import json
import re
import statistics as st
import sys
from collections import defaultdict
from pathlib import Path

RES = Path(__file__).resolve().parent.parent / "results"


def lines(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        for ln in f:
            yield ln.replace("\r", "").rstrip("\n")


def kv(s):
    return dict(re.findall(r"(\w+)=(\S+)", s))


def fio_lines(path, kind):
    """Yield (meta, job) for every NUBFIO line of a kind. A failed run has rc!=0."""
    for ln in lines(path):
        i = ln.find("NUBFIO " + kind + " ")
        if i < 0:
            continue
        ln = ln[i:]
        j = ln.find("{")
        meta = kv(ln[:j])
        if meta.get("rc") != "0" or j < 0:
            yield meta, None
            continue
        try:
            yield meta, json.loads(ln[j:])["jobs"][0]
        except (ValueError, KeyError, IndexError):
            yield meta, None


def rd(job):
    r = job["read"]
    pct = r["lat_ns"].get("percentile", {})
    return r["iops"], pct.get("50.000000", 0) / 1000, pct.get("99.000000", 0) / 1000


def med(xs):
    return st.median(xs) if xs else float("nan")


def perf(path):
    agg = defaultdict(list)
    for m, job in fio_lines(path, "perf"):
        if job:
            agg[(m["dev"], int(m["qd"]))].append(rd(job))
    devs = ["null_blk", "ublk-null", "brd", "nano_blk", "ublk-ram", "loop", "ublk-file"]
    out = ["| device | QD1 IOPS | QD1 p50 / p99 µs | QD32 IOPS | QD32 p99 µs | QD128 IOPS | QD128 p99 µs |",
           "|---|---:|---:|---:|---:|---:|---:|"]
    js = []
    for d in devs:
        row = [d]
        for qd in (1, 32, 128):
            v = agg.get((d, qd), [])
            iops, p50, p99 = med([x[0] for x in v]), med([x[1] for x in v]), med([x[2] for x in v])
            js.append({"dev": d, "qd": qd, "n": len(v), "iops": round(iops), "p50_us": p50, "p99_us": p99,
                       "iops_all": [round(x[0]) for x in v]})
            if qd == 1:
                row += [f"{iops/1000:.1f}k", f"{p50:.1f} / {p99:.1f}"]
            else:
                row += [f"{iops/1000:.1f}k", f"{p99:.1f}"]
        out.append("| " + " | ".join(row) + " |")
    n = max((len(v) for v in agg.values()), default=0)
    out.append(f"\nfio randread 4 KiB, O_DIRECT, io_uring engine, 1 job; median of {n} runs; "
               "latency = total (submit to completion), --lat_percentiles=1.")
    return "\n".join(out), js


def batch(path):
    fio = defaultdict(list)
    for m, job in fio_lines(path, "batch"):
        if job:
            fio[(m["be"], m["mode"], int(m["qd"]))].append(rd(job)[0])
    ps = defaultdict(list)
    for ln in lines(path):
        i = ln.find("NUBPERF ")
        if i < 0:
            continue
        ln = ln[i:]
        m = kv(ln)
        body = ln.split(" secs=")[1].split(" ", 1)[1] if " secs=" in ln else ""
        c = {}
        for rec in body.split("|"):
            f = rec.split(",")
            if len(f) > 2 and f[0] and f[0][0].isdigit():
                c[f[2]] = float(f[0])
        ps[(m["be"], m["mode"], int(m["qd"]))].append((int(m["secs"]), c))
    out = ["| backend | QD | mode | IOPS | io_uring_enter / I/O | server CPU µs / I/O | ctx switches / I/O |",
           "|---|---:|---|---:|---:|---:|---:|"]
    js = []
    for be in ("null", "ram"):
        for qd in (1, 32, 128):
            for mode in ("batch", "nobatch", "poll"):
                k = (be, mode, qd)
                iops = med(fio.get(k, []))
                enters, cpu, cs = [], [], []
                for secs, c in ps.get(k, []):
                    # perf counted `secs` seconds of a steady run: I/Os = IOPS * secs
                    ios = iops * secs
                    if ios > 0:
                        enters.append(c.get("syscalls:sys_enter_io_uring_enter", float("nan")) / ios)
                        cpu.append(c.get("task-clock", float("nan")) * 1e3 / ios)  # msec -> µs
                        cs.append(c.get("context-switches", float("nan")) / ios)
                row = dict(be=be, qd=qd, mode=mode, iops=round(iops) if iops == iops else None,
                           enter_per_io=med(enters), cpu_us_per_io=med(cpu), cs_per_io=med(cs), n=len(fio.get(k, [])))
                js.append(row)
                out.append(f"| {be} | {qd} | {mode} | {iops/1000:.1f}k | {row['enter_per_io']:.3f} | "
                           f"{row['cpu_us_per_io']:.2f} | {row['cs_per_io']:.3f} |")
    return "\n".join(out), js


def nub_json(path, test=None):
    for ln in lines(path):
        i = ln.find("NUB {")
        if i < 0:
            continue
        try:
            d = json.loads(ln[i + 4:])
        except ValueError:
            continue
        if test is None or d.get("test") == test:
            yield d


def main():
    for p in sys.argv[1:]:
        name = Path(p).stem
        if name == "perf":
            md, js = perf(p)
        elif name == "batch":
            md, js = batch(p)
        else:
            continue
        (RES / f"{name}.md").write_text(md + "\n", encoding="utf-8", newline="\n")
        (RES / f"{name}-summary.json").write_text(json.dumps(js, indent=1) + "\n", encoding="utf-8", newline="\n")
        print(md)


def overhead(path):
    agg = defaultdict(list)
    for m, job in fio_lines(path, "overhead"):
        if job:
            agg[m["mode"]].append(rd(job))
    out = ["| tracing | QD1 IOPS | p50 µs | p99 µs |", "|---|---:|---:|---:|"]
    js = []
    for mode in ("none", "ftrace", "bpftrace"):
        v = agg.get(mode, [])
        r = dict(mode=mode, n=len(v), iops=med([x[0] for x in v]), p50_us=med([x[1] for x in v]),
                 p99_us=med([x[2] for x in v]))
        js.append(r)
        out.append(f"| {mode} | {r['iops']/1000:.1f}k | {r['p50_us']:.1f} | {r['p99_us']:.1f} |")
    return "\n".join(out), js


def pct(xs, p):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(len(xs) * p))] if xs else float("nan")


def recovery(path):
    rows = defaultdict(list)
    for d in nub_json(path, "recovery"):
        rows[d["variant"]].append(d)
    out = ["| variant | trials | recovered | kill→ready ms (median, max) | EBUSY wait ms (median) | app write errors | acked blocks lost or zeroed |",
           "|---|---:|---:|---:|---:|---:|---:|"]
    for v in ("file-reissue", "file-fail", "ram-reissue", "file-none"):
        r = rows.get(v, [])
        if not r:
            continue
        rec = sum(x["recovered"] == "ok" for x in r)
        k = [x["kill_to_ready_ms"] for x in r if x["recovered"] == "ok"]
        eb = [x["ebusy_ms"] for x in r if isinstance(x.get("ebusy_ms"), (int, float))]
        errs = [x["writer"]["errors"] for x in r if x.get("writer")]
        lost = [x["check"].get("lost", 0) + x["check"].get("corrupt", 0) for x in r if "blocks" in x.get("check", {})]
        out.append(f"| {v} | {len(r)} | {rec} | {med(k):.0f}, {max(k) if k else float('nan'):.0f} | {med(eb):.1f} | "
                   f"{min(errs)}–{max(errs)} | {'–'.join(map(str, sorted({min(lost), max(lost)}))) if lost else 'device gone'} |")
    return "\n".join(out), rows


def repl(path):
    rows = defaultdict(list)
    for d in nub_json(path, "repl"):
        rows[(d["kind"], d["fence"], d["timeout_ms"])].append(d)
    out = ["| fault | fencing | timeout | trials | failover stall ms (median, max) | writer max latency ms (median) | lost acked blocks (total) | trials with loss | stale writes rejected / applied |",
           "|---|---|---:|---:|---:|---:|---:|---:|---:|"]
    for key in (("kill", "fence", 200), ("stop", "fence", 200), ("stop", "nofence", 200), ("stop", "fence", 50)):
        r = rows.get(key, [])
        if not r:
            continue
        st_ = [float(re.search(r"stall_ms=([0-9.]+)", x["failover"]).group(1)) for x in r if "stall_ms" in x["failover"]]
        ml = [x["writer"]["max_lat_ms"] for x in r]
        lost = [x["check"]["lost"] + x["check"]["corrupt"] for x in r]
        fen = sum(x["backup"]["fenced"] for x in r)
        stale = sum(x["backup"]["stale_applied"] for x in r)
        out.append(f"| {'kill -9' if key[0] == 'kill' else 'SIGSTOP'} primary | {key[1]} | {key[2]} | {len(r)} | "
                   f"{med(st_):.1f}, {max(st_):.1f} | {med(ml):.1f} | {sum(lost)} | {sum(1 for x in lost if x)} | {fen} / {stale} |")
    return "\n".join(out), rows


def trace(path):
    out = ["| run | requests | issue → server sees it | server work | commit → complete | total |",
           "|---|---:|---:|---:|---:|---:|"]
    for d in nub_json(path, "ftrace"):
        f = lambda k: f"{d[k][0]/1000:.1f} / {d[k][1]/1000:.1f}"
        out.append(f"| {d['label']} | {d['requests']} | {f('issue_to_fetch_ns')} | {f('fetch_to_commit_ns')} | "
                   f"{f('commit_to_complete_ns')} | {f('total_ns')} |")
    out.append("\nµs, p50 / p99. ftrace: block_rq_issue/complete + the server's trace_marker lines, TSC clock, joined by sector.")
    md2, js = overhead(path)
    return "\n".join(out) + "\n\n" + md2, js


EXTRA = {"recovery": recovery, "repl": repl, "trace": trace}
_main = main


def main():  # noqa: F811
    _main()
    for p in sys.argv[1:]:
        name = Path(p).stem
        if name in EXTRA:
            md, _ = EXTRA[name](p)
            (RES / f"{name}.md").write_text(md + "\n", encoding="utf-8", newline="\n")
            print(md)


if __name__ == "__main__":
    main()
